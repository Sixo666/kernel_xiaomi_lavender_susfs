#!/bin/bash
set -e

if [ ! -f "fs/super.c" ] || [ ! -f "fs/namespace.c" ]; then
    echo "Error: Jalankan skrip ini dari dalam direktori utama source kernel!"
    exit 1
fi

echo "=== Menerapkan Patch Universal System Remount RW ==="

python3 -c '
import re

# 1. Patch fs/super.c (Buka kunci block device set_disk_ro saat remount RW)
with open("fs/super.c", "r") as f:
    s = f.read()

if "#include <linux/genhd.h>" not in s:
    if "#include <linux/blkdev.h>" in s:
        s = s.replace("#include <linux/blkdev.h>\n", "#include <linux/blkdev.h>\n#include <linux/genhd.h>\n", 1)
    else:
        s = "#include <linux/genhd.h>\n" + s

if "set_disk_ro(sb->s_bdev->bd_disk, 0)" not in s:
    s_new, count_s = re.subn(
        r"(if\s*\(!\(flags\s*&\s*MS_RDONLY\)\s*&&\s*bdev_read_only\(sb->s_bdev\)\))",
        r"if (!(flags & MS_RDONLY) && sb->s_bdev && bdev_read_only(sb->s_bdev)) {\n\t\tset_disk_ro(sb->s_bdev->bd_disk, 0);\n\t}\n\t\1",
        s
    )
    if count_s > 0:
        with open("fs/super.c", "w") as f:
            f.write(s_new)
        print(f"[OK] fs/super.c berhasil di-patch ({count_s} lokasi).")
    else:
        print("[!] Target bdev_read_only tidak ditemukan di fs/super.c.")
else:
    print("[SKIP] fs/super.c sudah ter-patch sebelumnya.")

# 2. Patch fs/namespace.c (Izinkan CAP_SYS_ADMIN melewati MNT_LOCK_READONLY)
with open("fs/namespace.c", "r") as f:
    n = f.read()

if "!capable(CAP_SYS_ADMIN)" not in n:
    n_new, count_n = re.subn(
        r"(if\s*\(\(mnt->mnt\.mnt_flags\s*&\s*MNT_LOCK_READONLY\)\s*&&\s*!\(mnt_flags\s*&\s*MNT_READONLY\))(\))",
        r"\1 && !capable(CAP_SYS_ADMIN)\2",
        n, count=1
    )
    if count_n > 0:
        with open("fs/namespace.c", "w") as f:
            f.write(n_new)
        print("[OK] fs/namespace.c berhasil di-patch.")
    else:
        print("[!] Target MNT_LOCK_READONLY tidak ditemukan di fs/namespace.c.")
else:
    print("[SKIP] fs/namespace.c sudah ter-patch sebelumnya.")
'

echo "=== Selesai! Kernel siap dikompilasi ==="
