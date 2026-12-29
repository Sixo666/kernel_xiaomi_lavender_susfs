#!/bin/bash
set -e

echo "=== Memulai Kompilasi Kernel Ancient + BakaSU + SuSFS (lavender) ==="

make O=out ARCH=arm64 lavender-perf_defconfig

make -j$(nproc) O=out ARCH=arm64 \
    CC=clang \
    HOSTCFLAGS="-fcommon -std=gnu89" \
    CLANG_TRIPLE=aarch64-linux-gnu- \
    CLANG_TARGET_ARM32="--target=arm-linux-gnueabi" \
    CLANG_PREFIX32="--prefix=/usr/bin/arm-linux-gnueabi-" \
    CROSS_COMPILE=aarch64-linux-gnu- \
    CROSS_COMPILE_ARM32=arm-linux-gnueabi- \
    KCFLAGS="-w -std=gnu89 -fno-builtin-stpcpy -Wno-incompatible-function-pointer-types"

echo "=== Verifikasi Simbol BakaSU & SuSFS ==="
grep -E "ksu_handle_execveat|susfs_init" out/System.map

if [ -f "out/arch/arm64/boot/Image.gz-dtb" ]; then
    cp out/arch/arm64/boot/Image.gz-dtb /sdcard/
    echo "=== SUKSES! Image.gz-dtb telah disalin ke /sdcard/ ==="
else
    echo "=== GAGAL! File Image.gz-dtb tidak ditemukan ==="
    exit 1
fi
