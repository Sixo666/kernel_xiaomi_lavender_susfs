# Catatan Build Kernel 4.4 (`lavender`): Rave-BORE + BakaSU + SuSFS v2.4.0

* **Target Perangkat:** Xiaomi Redmi Note 7 (`lavender` / `sdm660`)
* **Base Kernel:** `4.4.302-Rave-BORE-oldcam-v4.9` (Non-GKI)
* **Scheduler:** BORE (*Burst-Oriented Response Enhancer*) `3.1.4`
* **Environment Build:** Ubuntu (`proot-distro` di Termux ARM64) dengan Ubuntu Clang 21.1.8

---

## 1. Integrasi BakaSU & SuSFS v2.4.0 (`static_key` Inline Hook)

### 1.1. Metode Hooking
* Menggunakan **SuSFS Inline Hook** terbaru berbasis `static_key` (`CONFIG_KSU_SUSFS=y`, `CONFIG_KSU_MANUAL_HOOK=n`).
* Folder driver berada di `KernelSU/kernel` dengan *symlink* `drivers/kernelsu -> ../KernelSU/kernel`.

### 1.2. File Hook Kernel yang Disinkronkan ke Versi `static_key`
Untuk memenuhi pemeriksaan `KernelSU/kernel/tools/inline_hook_check.mk` dan mencegah *kernel panic* pointer argumen saat *booting*:
* `fs/exec.c`: Menggunakan `static_branch_likely(&ksu_su_compat_enabled)` dan `susfs_is_current_proc_no_su()` di `do_execveat_common()`.
* `fs/open.c`: Memperbarui `ksu_handle_faccessat` di `SYSCALL_DEFINE3(faccessat, ...)` agar menerima `struct filename **fname` (mencegah *kernel panic* pada `ksu_handle_post_execveat`).
* `fs/read_write.c`: Menggunakan `ksu_handle_sys_read` dengan `ksu_is_init_rc_hook_enabled`.
* `fs/stat.c`: Menggunakan `ksu_handle_vfs_fstat` dengan `ksu_is_init_rc_hook_enabled`.
* `drivers/input/input.c`: Menggunakan `ksu_handle_input_handle_event` dengan `ksu_is_input_hook_enabled`.

---

## 2. Perbaikan Wajib Kompilasi & Booting

1. **Cegah NULL Pointer Panic di `fs/susfs.c`:**
   Menambahkan pengecekan `NULL` pada awal fungsi `susfs_spoof_cmdline_or_bootconfig()`:
   ```c
   if (!fake_cmdline_or_bootconfig)
       return;
   ```
2. **Guard Tracepoint di `drivers/gpu/msm/kgsl_trace.c`:**
   Menambahkan makro kosong `#ifndef CONFIG_TRACEPOINTS` untuk `EXPORT_TRACEPOINT_SYMBOL`.
3. **Topologi CPU Snapdragon 660 & BORE (`arch/arm64/configs/lavender_defconfig`):**
   * Mengunci `CONFIG_NR_CPUS=8` untuk mencegah error `#error "Unsupported NR_CPUS for lb tracepoint."`.
   * Menetapkan `CONFIG_LITTLE_CPU_MASK=15` (CPU 0–3) dan `CONFIG_BIG_CPU_MASK=240` (CPU 4–7).
4. **Header UAPI untuk `preinit/runner.elf`:**
   Menjalankan `make O=out ARCH=arm64 headers_install` sebelum kompilasi penuh agar `asm/types.h` ditemukan oleh `nolibc`.

---

## 3. Konfigurasi Utama di `arch/arm64/configs/lavender_defconfig`

```makefile
# BakaSU & SuSFS v2.4.0
CONFIG_KSU=y
CONFIG_KSU_MANUAL_HOOK=n
CONFIG_KSU_SUSFS=y
CONFIG_KSU_SUSFS_SUS_PATH=y
CONFIG_KSU_SUSFS_SUS_MOUNT=y
CONFIG_KSU_SUSFS_SUS_KSTAT=y
CONFIG_KSU_SUSFS_SPOOF_UNAME=y
CONFIG_KSU_SUSFS_ENABLE_LOG=y
CONFIG_KSU_SUSFS_HIDE_KSU_SUSFS_SYMBOLS=y
CONFIG_KSU_SUSFS_SPOOF_CMDLINE_OR_BOOTCONFIG=y
CONFIG_KSU_SUSFS_OPEN_REDIRECT=y
CONFIG_KSU_SUSFS_SUS_MAP=y
CONFIG_KSU_SUSFS_PRIORITY_UID_FILTER=y

# Dependensi Wajib BakaSU
CONFIG_SECCOMP=y
CONFIG_SECCOMP_FILTER=y
CONFIG_DEBUG_KERNEL=y
CONFIG_KALLSYMS=y
CONFIG_KALLSYMS_ALL=y

# Topologi CPU & BORE
CONFIG_SCHED_BORE=y
CONFIG_NR_CPUS=8
CONFIG_LITTLE_CPU_MASK=15
CONFIG_BIG_CPU_MASK=240
```

---

## 4. Perintah Kompilasi Ulang (Jika Clone dari Repo Ini)

```bash
make O=out ARCH=arm64 lavender_defconfig
make O=out ARCH=arm64 headers_install
make -j\$(nproc) O=out ARCH=arm64 \
    CC=clang \
    HOSTCFLAGS="-fcommon -std=gnu89" \
    CLANG_TRIPLE=aarch64-linux-gnu- \
    CROSS_COMPILE=aarch64-linux-gnu- \
    CROSS_COMPILE_ARM32=arm-linux-gnueabi- \
    KCFLAGS="-w -std=gnu89 -fno-builtin-stpcpy -Wno-incompatible-function-pointer-types"
```
