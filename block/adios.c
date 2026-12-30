// SPDX-License-Identifier: GPL-2.0
/*
 * Adaptive Deadline I/O Scheduler (ADIOS) - Port for Linux 4.4 (lavender)
 * Based on ADIOS 3 concepts by firelzrd, adapted to legacy elevator_ops
 */

#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/blkdev.h>
#include <linux/elevator.h>
#include <linux/bio.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/init.h>
#include <linux/compiler.h>
#include <linux/rbtree.h>
#include <linux/ktime.h>

#define ADIOS_VERSION "3.3.0-4.4-lavender"

/* Default tunables (in nanoseconds) */
#define ADIOS_DEF_GLOBAL_LAT_WIN    16000000ULL  /* 16 ms */
#define ADIOS_DEF_LAT_TARGET_READ   2000000ULL   /* 2 ms */
#define ADIOS_DEF_LAT_TARGET_WRITE  4000000ULL   /* 4 ms */
#define ADIOS_DEF_LAT_TARGET_DISC   8000000ULL   /* 8 ms */
#define ADIOS_DEF_LAT_LIMIT         500000000ULL /* 500 ms */
#define ADIOS_DEF_BATCH_READ        64
#define ADIOS_DEF_BATCH_WRITE       32
#define ADIOS_DEF_BATCH_DISC        16
#define ADIOS_DEF_READ_PRIO         8
#define ADIOS_DEF_SHRINK_KREQS      10000

enum adios_op_type {
	ADIOS_READ = 0,
	ADIOS_WRITE = 1,
	ADIOS_DISCARD = 2,
	ADIOS_OP_COUNT = 3
};

struct adios_lat_model {
	u64 base_ns;       /* Base latency in ns */
	u64 slope_ns_kb;   /* Slope in ns per KiB */
	u64 samples;
	spinlock_t lock;
};

struct adios_rq_data {
	u64 deadline_ns;
	u64 start_ns;
	u64 pred_lat_ns;
	int op_type;
	bool in_rbtree;
};

struct adios_data {
	struct request_queue *queue;

	/* Tier 0: Emergency / Flush FIFO */
	struct list_head prio_queue0;

	/* Tier 1 (Sync) & Tier 2 (Async): Deadline-sorted red-black tree */
	struct rb_root dl_tree;
	struct rb_node *rb_leftmost;

	/* Batch dispatch queues */
	struct list_head batch_queue[ADIOS_OP_COUNT];
	unsigned int batch_count[ADIOS_OP_COUNT];
	unsigned int batch_actual_max[ADIOS_OP_COUNT];

	/* Adaptive latency models */
	struct adios_lat_model model[ADIOS_OP_COUNT];

	/* Tunables */
	u64 global_latency_window;
	u64 lat_target[ADIOS_OP_COUNT];
	u64 lat_model_latency_limit;
	unsigned int batch_limit[ADIOS_OP_COUNT];
	unsigned int bq_refill_below_ratio;
	int read_priority;
	unsigned int compliance_flags;
	unsigned int shrink_at_kreqs;
};

static inline struct adios_rq_data *adios_rq_priv(struct request *rq)
{
	return (struct adios_rq_data *)rq->elv.priv[0];
}

static inline int adios_get_op_type(struct request *rq)
{
	if (rq->cmd_flags & REQ_DISCARD)
		return ADIOS_DISCARD;
	return (rq_data_dir(rq) == READ) ? ADIOS_READ : ADIOS_WRITE;
}

static inline bool adios_is_sync(struct request *rq)
{
	return (rq_data_dir(rq) == READ) || (rq->cmd_flags & REQ_SYNC);
}

/* Predict completion latency based on operation type and request size */
static u64 adios_predict_latency(struct adios_data *ad, int op, unsigned int bytes)
{
	struct adios_lat_model *m = &ad->model[op];
	u64 kb = max_t(u64, bytes >> 10, 1);
	u64 pred;
	unsigned long flags;

	spin_lock_irqsave(&m->lock, flags);
	pred = m->base_ns + (m->slope_ns_kb * kb);
	spin_unlock_irqrestore(&m->lock, flags);

	return pred;
}

/* Update latency model using Exponential Moving Average (EMA) & shrinkage */
static void adios_update_model(struct adios_data *ad, int op, unsigned int bytes, u64 actual_ns)
{
	struct adios_lat_model *m = &ad->model[op];
	u64 kb = max_t(u64, bytes >> 10, 1);
	u64 per_kb;
	unsigned long flags;

	if (actual_ns == 0 || actual_ns > ad->lat_model_latency_limit)
		return;

	spin_lock_irqsave(&m->lock, flags);

	if (m->samples == 0) {
		m->base_ns = actual_ns / 2;
		m->slope_ns_kb = (actual_ns - m->base_ns) / kb;
	} else {
		u64 est_base = min_t(u64, actual_ns, m->base_ns);
		m->base_ns = (m->base_ns * 7 + est_base) >> 3;

		if (actual_ns > m->base_ns) {
			per_kb = (actual_ns - m->base_ns) / kb;
			m->slope_ns_kb = (m->slope_ns_kb * 7 + per_kb) >> 3;
		}
	}

	m->samples++;
	if (ad->shrink_at_kreqs > 0 && m->samples >= (u64)ad->shrink_at_kreqs * 1000ULL)
		m->samples >>= 1;

	spin_unlock_irqrestore(&m->lock, flags);
}

/* Red-black tree insertion sorted by deadline_ns */
static void adios_rb_add(struct adios_data *ad, struct request *rq)
{
	struct adios_rq_data *rd = adios_rq_priv(rq);
	struct rb_node **p = &ad->dl_tree.rb_node;
	struct rb_node *parent = NULL;
	struct request *__rq;
	struct adios_rq_data *__rd;
	bool leftmost = true;

	while (*p) {
		parent = *p;
		__rq = rb_entry(parent, struct request, rb_node);
		__rd = adios_rq_priv(__rq);

		if (rd->deadline_ns < __rd->deadline_ns) {
			p = &(*p)->rb_left;
		} else {
			p = &(*p)->rb_right;
			leftmost = false;
		}
	}

	rb_link_node(&rq->rb_node, parent, p);
	rb_insert_color(&rq->rb_node, &ad->dl_tree);

	if (leftmost)
		ad->rb_leftmost = &rq->rb_node;

	rd->in_rbtree = true;
}

static void adios_rb_del(struct adios_data *ad, struct request *rq)
{
	struct adios_rq_data *rd = adios_rq_priv(rq);

	if (!rd || !rd->in_rbtree)
		return;

	if (ad->rb_leftmost == &rq->rb_node)
		ad->rb_leftmost = rb_next(&rq->rb_node);

	rb_erase(&rq->rb_node, &ad->dl_tree);
	RB_CLEAR_NODE(&rq->rb_node);
	rd->in_rbtree = false;
}

static void adios_add_request(struct request_queue *q, struct request *rq)
{
	struct adios_data *ad = q->elevator->elevator_data;
	struct adios_rq_data *rd = adios_rq_priv(rq);
	u64 now = ktime_get_ns();
	int op;
	u64 pred = 0;
	s64 prio_offset = 0;

	if (!rd) {
		elv_dispatch_add_tail(q, rq);
		return;
	}

	/* Tier 0: Emergency / Flush requests */
	if (rq->cmd_flags & (REQ_FLUSH | REQ_FUA)) {
		rd->start_ns = now;
		list_add_tail(&rq->queuelist, &ad->prio_queue0);
		return;
	}

	op = adios_get_op_type(rq);
	rd->start_ns = now;
	rd->op_type = op;
	rd->in_rbtree = false;

	/* Tier 1 (Sync) vs Tier 2 (Async) deadline calculation */
	if (adios_is_sync(rq)) {
		rd->pred_lat_ns = adios_predict_latency(ad, op, blk_rq_bytes(rq));
		rd->deadline_ns = now;
	} else {
		pred = adios_predict_latency(ad, op, blk_rq_bytes(rq));
		rd->pred_lat_ns = pred;

		if (ad->compliance_flags & 0x1)
			rd->deadline_ns = now + ad->lat_target[op];
		else
			rd->deadline_ns = now + ad->lat_target[op] + pred;
	}

	/* Apply read_priority bias */
	if (op == ADIOS_READ && ad->read_priority != 0) {
		prio_offset = (s64)ad->read_priority * 100000LL; /* 0.1ms per step */
		if ((s64)rd->deadline_ns > prio_offset)
			rd->deadline_ns -= prio_offset;
	}

	adios_rb_add(ad, rq);
}

/* Fill batch queues from deadline tree within global_latency_window */
static void adios_fill_batches(struct adios_data *ad)
{
	u64 window_used = 0;
	struct rb_node *node;
	struct request *rq;
	struct adios_rq_data *rd;
	int op;

	while ((node = ad->rb_leftmost) != NULL) {
		rq = rb_entry(node, struct request, rb_node);
		rd = adios_rq_priv(rq);
		op = rd->op_type;

		if (ad->batch_count[op] >= ad->batch_limit[op])
			break;

		if (window_used > 0 && (window_used + rd->pred_lat_ns) > ad->global_latency_window)
			break;

		adios_rb_del(ad, rq);
		list_add_tail(&rq->queuelist, &ad->batch_queue[op]);
		ad->batch_count[op]++;
		window_used += max_t(u64, rd->pred_lat_ns, 10000ULL);

		if (ad->batch_count[op] > ad->batch_actual_max[op])
			ad->batch_actual_max[op] = ad->batch_count[op];
	}
}

static int adios_dispatch_requests(struct request_queue *q, int force)
{
	struct adios_data *ad = q->elevator->elevator_data;
	struct request *rq = NULL;
	int i;
	static const int op_order[ADIOS_OP_COUNT] = {
		ADIOS_READ, ADIOS_WRITE, ADIOS_DISCARD
	};

	/* 1. Tier 0: Always dispatch emergency FIFO first */
	if (!list_empty(&ad->prio_queue0)) {
		rq = list_first_entry(&ad->prio_queue0, struct request, queuelist);
		list_del_init(&rq->queuelist);
		elv_dispatch_add_tail(q, rq);
		return 1;
	}

	/* 2. Dispatch from batch queues (Read -> Write -> Discard) */
	for (i = 0; i < ADIOS_OP_COUNT; i++) {
		int op = op_order[i];
		if (!list_empty(&ad->batch_queue[op])) {
			rq = list_first_entry(&ad->batch_queue[op], struct request, queuelist);
			list_del_init(&rq->queuelist);
			ad->batch_count[op]--;
			elv_dispatch_add_tail(q, rq);
			return 1;
		}
	}

	/* 3. Refill batch queues from red-black tree and dispatch */
	if (ad->rb_leftmost) {
		adios_fill_batches(ad);
		for (i = 0; i < ADIOS_OP_COUNT; i++) {
			int op = op_order[i];
			if (!list_empty(&ad->batch_queue[op])) {
				rq = list_first_entry(&ad->batch_queue[op], struct request, queuelist);
				list_del_init(&rq->queuelist);
				ad->batch_count[op]--;
				elv_dispatch_add_tail(q, rq);
				return 1;
			}
		}
	}

	return 0;
}

static void adios_completed_request(struct request_queue *q, struct request *rq)
{
	struct adios_data *ad = q->elevator->elevator_data;
	struct adios_rq_data *rd = adios_rq_priv(rq);
	u64 now, actual_ns;

	if (!ad || !rd || rd->start_ns == 0)
		return;

	now = ktime_get_ns();
	if (now > rd->start_ns) {
		actual_ns = now - rd->start_ns;
		adios_update_model(ad, rd->op_type, blk_rq_bytes(rq), actual_ns);
	}
	rd->start_ns = 0;
}

static int adios_set_request(struct request_queue *q, struct request *rq,
			     struct bio *bio, gfp_t gfp_mask)
{
	struct adios_rq_data *rd;

	rd = kzalloc_node(sizeof(*rd), gfp_mask, q->node);
	if (!rd)
		return -ENOMEM;

	RB_CLEAR_NODE(&rq->rb_node);
	rq->elv.priv[0] = rd;
	return 0;
}

static void adios_put_request(struct request *rq)
{
	if (rq->elv.priv[0]) {
		kfree(rq->elv.priv[0]);
		rq->elv.priv[0] = NULL;
	}
}

static void adios_merged_requests(struct request_queue *q, struct request *rq,
				  struct request *next)
{
	struct adios_data *ad = q->elevator->elevator_data;
	struct adios_rq_data *rd = adios_rq_priv(rq);
	struct adios_rq_data *next_rd = adios_rq_priv(next);

	if (rd && next_rd && next_rd->deadline_ns < rd->deadline_ns) {
		if (rd->in_rbtree) {
			adios_rb_del(ad, rq);
			rd->deadline_ns = next_rd->deadline_ns;
			adios_rb_add(ad, rq);
		} else {
			rd->deadline_ns = next_rd->deadline_ns;
		}
	}

	adios_rb_del(ad, next);
	if (!list_empty(&next->queuelist))
		list_del_init(&next->queuelist);
}

static int adios_init_queue(struct request_queue *q, struct elevator_type *e)
{
	struct adios_data *ad;
	struct elevator_queue *eq;
	int i;

	eq = elevator_alloc(q, e);
	if (!eq)
		return -ENOMEM;

	ad = kzalloc_node(sizeof(*ad), GFP_KERNEL, q->node);
	if (!ad) {
		kobject_put(&eq->kobj);
		return -ENOMEM;
	}

	ad->queue = q;
	INIT_LIST_HEAD(&ad->prio_queue0);
	ad->dl_tree = RB_ROOT;
	ad->rb_leftmost = NULL;

	for (i = 0; i < ADIOS_OP_COUNT; i++) {
		INIT_LIST_HEAD(&ad->batch_queue[i]);
		spin_lock_init(&ad->model[i].lock);
	}

	ad->global_latency_window = ADIOS_DEF_GLOBAL_LAT_WIN;
	ad->lat_target[ADIOS_READ] = ADIOS_DEF_LAT_TARGET_READ;
	ad->lat_target[ADIOS_WRITE] = ADIOS_DEF_LAT_TARGET_WRITE;
	ad->lat_target[ADIOS_DISCARD] = ADIOS_DEF_LAT_TARGET_DISC;
	ad->lat_model_latency_limit = ADIOS_DEF_LAT_LIMIT;

	ad->batch_limit[ADIOS_READ] = ADIOS_DEF_BATCH_READ;
	ad->batch_limit[ADIOS_WRITE] = ADIOS_DEF_BATCH_WRITE;
	ad->batch_limit[ADIOS_DISCARD] = ADIOS_DEF_BATCH_DISC;

	ad->bq_refill_below_ratio = 20;
	ad->read_priority = ADIOS_DEF_READ_PRIO;
	ad->compliance_flags = 0;
	ad->shrink_at_kreqs = ADIOS_DEF_SHRINK_KREQS;

	eq->elevator_data = ad;
	spin_lock_irq(q->queue_lock);
	q->elevator = eq;
	spin_unlock_irq(q->queue_lock);

	return 0;
}

static void adios_exit_queue(struct elevator_queue *e)
{
	struct adios_data *ad = e->elevator_data;

	BUG_ON(!list_empty(&ad->prio_queue0));
	BUG_ON(ad->rb_leftmost != NULL);
	kfree(ad);
}

/* Sysfs interface */
static ssize_t adios_version_show(struct elevator_queue *e, char *page)
{
	return sprintf(page, "%s\n", ADIOS_VERSION);
}

static ssize_t adios_global_lat_win_show(struct elevator_queue *e, char *page)
{
	struct adios_data *ad = e->elevator_data;
	return sprintf(page, "%llu\n", ad->global_latency_window);
}

static ssize_t adios_global_lat_win_store(struct elevator_queue *e, const char *page, size_t count)
{
	struct adios_data *ad = e->elevator_data;
	u64 val;
	if (kstrtou64(page, 10, &val) || val < 100000ULL || val > 1000000000ULL)
		return -EINVAL;
	ad->global_latency_window = val;
	return count;
}

static ssize_t adios_lat_target_read_show(struct elevator_queue *e, char *page)
{
	struct adios_data *ad = e->elevator_data;
	return sprintf(page, "%llu\n", ad->lat_target[ADIOS_READ]);
}

static ssize_t adios_lat_target_read_store(struct elevator_queue *e, const char *page, size_t count)
{
	struct adios_data *ad = e->elevator_data;
	u64 val;
	if (kstrtou64(page, 10, &val) || val > 1000000000ULL)
		return -EINVAL;
	ad->lat_target[ADIOS_READ] = val;
	return count;
}

static ssize_t adios_lat_target_write_show(struct elevator_queue *e, char *page)
{
	struct adios_data *ad = e->elevator_data;
	return sprintf(page, "%llu\n", ad->lat_target[ADIOS_WRITE]);
}

static ssize_t adios_lat_target_write_store(struct elevator_queue *e, const char *page, size_t count)
{
	struct adios_data *ad = e->elevator_data;
	u64 val;
	if (kstrtou64(page, 10, &val) || val > 1000000000ULL)
		return -EINVAL;
	ad->lat_target[ADIOS_WRITE] = val;
	return count;
}

static ssize_t adios_batch_limit_read_show(struct elevator_queue *e, char *page)
{
	struct adios_data *ad = e->elevator_data;
	return sprintf(page, "%u\n", ad->batch_limit[ADIOS_READ]);
}

static ssize_t adios_batch_limit_read_store(struct elevator_queue *e, const char *page, size_t count)
{
	struct adios_data *ad = e->elevator_data;
	unsigned int val;
	if (kstrtouint(page, 10, &val) || val < 1 || val > 1024)
		return -EINVAL;
	ad->batch_limit[ADIOS_READ] = val;
	return count;
}

static ssize_t adios_batch_limit_write_show(struct elevator_queue *e, char *page)
{
	struct adios_data *ad = e->elevator_data;
	return sprintf(page, "%u\n", ad->batch_limit[ADIOS_WRITE]);
}

static ssize_t adios_batch_limit_write_store(struct elevator_queue *e, const char *page, size_t count)
{
	struct adios_data *ad = e->elevator_data;
	unsigned int val;
	if (kstrtouint(page, 10, &val) || val < 1 || val > 1024)
		return -EINVAL;
	ad->batch_limit[ADIOS_WRITE] = val;
	return count;
}

static ssize_t adios_read_priority_show(struct elevator_queue *e, char *page)
{
	struct adios_data *ad = e->elevator_data;
	return sprintf(page, "%d\n", ad->read_priority);
}

static ssize_t adios_read_priority_store(struct elevator_queue *e, const char *page, size_t count)
{
	struct adios_data *ad = e->elevator_data;
	int val;
	if (kstrtoint(page, 10, &val) || val < -20 || val > 19)
		return -EINVAL;
	ad->read_priority = val;
	return count;
}

static ssize_t adios_lat_model_read_show(struct elevator_queue *e, char *page)
{
	struct adios_data *ad = e->elevator_data;
	return sprintf(page, "%llu %llu\n",
		       ad->model[ADIOS_READ].base_ns,
		       ad->model[ADIOS_READ].slope_ns_kb);
}

static ssize_t adios_lat_model_write_show(struct elevator_queue *e, char *page)
{
	struct adios_data *ad = e->elevator_data;
	return sprintf(page, "%llu %llu\n",
		       ad->model[ADIOS_WRITE].base_ns,
		       ad->model[ADIOS_WRITE].slope_ns_kb);
}

static struct elv_fs_entry adios_attrs[] = {
	__ATTR(adios_version, S_IRUGO, adios_version_show, NULL),
	__ATTR(lat_model_read, S_IRUGO, adios_lat_model_read_show, NULL),
	__ATTR(lat_model_write, S_IRUGO, adios_lat_model_write_show, NULL),
	__ATTR(global_lat_win, S_IRUGO | S_IWUSR, adios_global_lat_win_show, adios_global_lat_win_store),
	__ATTR(lat_target_read, S_IRUGO | S_IWUSR, adios_lat_target_read_show, adios_lat_target_read_store),
	__ATTR(lat_target_write, S_IRUGO | S_IWUSR, adios_lat_target_write_show, adios_lat_target_write_store),
	__ATTR(batch_limit_read, S_IRUGO | S_IWUSR, adios_batch_limit_read_show, adios_batch_limit_read_store),
	__ATTR(batch_limit_write, S_IRUGO | S_IWUSR, adios_batch_limit_write_show, adios_batch_limit_write_store),
	__ATTR(read_priority, S_IRUGO | S_IWUSR, adios_read_priority_show, adios_read_priority_store),
	__ATTR_NULL
};

static struct elevator_type iosched_adios = {
	.ops = {
		.elevator_merge_req_fn      = adios_merged_requests,
		.elevator_dispatch_fn       = adios_dispatch_requests,
		.elevator_add_req_fn        = adios_add_request,
		.elevator_completed_req_fn  = adios_completed_request,
		.elevator_set_req_fn        = adios_set_request,
		.elevator_put_req_fn        = adios_put_request,
		.elevator_init_fn           = adios_init_queue,
		.elevator_exit_fn           = adios_exit_queue,
	},
	.elevator_attrs = adios_attrs,
	.elevator_name = "adios",
	.elevator_owner = THIS_MODULE,
};

static int __init adios_init(void)
{
	return elv_register(&iosched_adios);
}

static void __exit adios_exit(void)
{
	elv_unregister(&iosched_adios);
}

module_init(adios_init);
module_exit(adios_exit);

MODULE_AUTHOR("firelzrd (4.4 lavender port)");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Adaptive Deadline I/O Scheduler (ADIOS) for Linux 4.4");
