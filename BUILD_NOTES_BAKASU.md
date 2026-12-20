# Catatan Build Kernel 4.4 (`lavender`): BakaSU + SuSFS v2.4.0

* **Target Perangkat:** Xiaomi Redmi Note 7 (`lavender` / `sdm660`)
* **Base Kernel:** `4.4.280-neXus-HMP-old` (Non-GKI)
* **Environment Build:** Ubuntu (proot-distro di Termux ARM64) dengan Ubuntu Clang 21.1.8

---

## 1. Integrasi BakaSU & SuSFS Inline Hook

### 1.1. Metode Hooking yang Digunakan
* Menggunakan **SuSFS Inline Hook** (`CONFIG_KSU_SUSFS=y`, `CONFIG_KSU_MANUAL_HOOK=n`) karena BakaSU sudah menyertakan dukungan SuSFS bawaan di dalam `drivers/kernelsu/Kconfig`.
* Jangan mencampur *Manual Hook* dengan *SuSFS Inline Hook* untuk menghindari *double hook*.

### 1.2. Penerapan Patch Core & Inline Hook SuSFS
```bash
cd /root/nexus
patch -p1 < ~/NonGKI_Kernel_Build_2nd/Patches/Patch/susfs_patch_to_4.4.patch
bash ~/NonGKI_Kernel_Build_2nd/Patches/susfs_inline_hook_patches.sh
```

### 1.3. Menyambungkan BakaSU ke Sistem Build Kernel
Pastikan `drivers/Kconfig` dan `drivers/Makefile` memanggil direktori `kernelsu/`:
```bash
grep -q 'drivers/kernelsu/Kconfig' drivers/Kconfig || sed -i '/^endmenu/i source "drivers/kernelsu/Kconfig"\n' drivers/Kconfig
grep -q 'kernelsu/' drivers/Makefile || echo 'obj-\$(CONFIG_KSU) += kernelsu/' >> drivers/Makefile
```

---

## 2. Error & Solusi Selama Proses Build & Booting

### 2.1. Konflik Patch `.rej` di `fs/proc/cmdline.c` dan `fs/super.c`
* **Penyebab:** Konteks kode kustom pada kernel berbeda dengan baris *patch* SuSFS.
* **Solusi:**
  * Di `fs/proc/cmdline.c`, sisipkan blok `#ifdef CONFIG_KSU_SUSFS_SPOOF_CMDLINE_OR_BOOTCONFIG` secara manual ke bagian atas `cmdline_proc_show()` (pastikan karakter `'\n'` pada `seq_putc` tidak terpotong baris baru).
  * Di `fs/super.c`, tambahkan header berikut di bawah `#include <linux/export.h>` agar `struct task_struct`, `DEFAULT_KSU_MNT_MINOR_DEV`, dan `susfs_is_sdcard_android_data_not_decrypted` dikenali:
    ```c
    #ifdef CONFIG_KSU_SUSFS
    #include <linux/sched.h>
    #include <linux/susfs_def.h>
    extern struct static_key_true susfs_is_sdcard_android_data_not_decrypted;
    #endif
    ```

### 2.2. Error Kompilasi Clang 21 & GCC Host Modern
* **`-Wincompatible-function-pointer-types` di `drivers/cpufreq/cpufreq_interactivex.c`:**
  * **Solusi:** Tambahkan `-Wno-incompatible-function-pointer-types` dan `-std=gnu89` ke `KCFLAGS`.
* **`error: 'constexpr' in empty declaration` di `scripts/unifdef.c`:**
  * **Solusi:** Tambahkan `-std=gnu89` ke `HOSTCFLAGS` (`HOSTCFLAGS="-fcommon -std=gnu89"`).
* **`EXPORT_TRACEPOINT_SYMBOL` di `drivers/gpu/msm/kgsl_trace.c`:**
  * **Solusi:** Tambahkan *guard* makro kosong di bagian atas `drivers/gpu/msm/kgsl_trace.c` saat `CONFIG_TRACEPOINTS` tidak aktif:
    ```c
    #ifndef CONFIG_TRACEPOINTS
    #undef EXPORT_TRACEPOINT_SYMBOL
    #define EXPORT_TRACEPOINT_SYMBOL(name)
    #endif
    ```

### 2.3. Error `no member named 'mode' in 'struct seccomp'` di `drivers/kernelsu/policy/app_profile.c`
* **Penyebab:** `CONFIG_SECCOMP` dalam keadaan mati di `defconfig`.
* **Solusi:** Aktifkan `CONFIG_SECCOMP=y` dan `CONFIG_SECCOMP_FILTER=y`.

### 2.4. Mentok di Boot Splash (`Kernel panic` NULL Pointer di `strscpy`)
* **Penyebab:** Pada Linux 4.4 ARM64, cabang *static key* memanggil `susfs_spoof_cmdline_or_bootconfig()` saat `init` pertama kali membaca `/proc/cmdline`, ketika pointer `fake_cmdline_or_bootconfig` masih bernilai `NULL`.
* **Solusi:** Tambahkan pengecekan `NULL` tepat di awal fungsi `susfs_spoof_cmdline_or_bootconfig()` pada `fs/susfs.c`:
  ```c
  void susfs_spoof_cmdline_or_bootconfig(struct seq_file *m) {
      if (!fake_cmdline_or_bootconfig)
          return;
  ```

---

## 3. Konfigurasi Final di `arch/arm64/configs/lavender-perf_defconfig`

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
```

---

## 4. Perintah Kompilasi & Verifikasi

### 4.1. Kompilasi Kernel
```bash
cd /root/nexus
make O=out ARCH=arm64 lavender-perf_defconfig
make -j\$(nproc) O=out ARCH=arm64 \
    CC=clang \
    HOSTCFLAGS="-fcommon -std=gnu89" \
    CLANG_TRIPLE=aarch64-linux-gnu- \
    CROSS_COMPILE=aarch64-linux-gnu- \
    CROSS_COMPILE_ARM32=arm-linux-gnueabi- \
    KCFLAGS="-w -std=gnu89 -fno-builtin-stpcpy -Wno-incompatible-function-pointer-types"
```

### 4.2. Verifikasi Simbol & Ekspor Hasil Build
```bash
grep -E "ksu_handle_execveat|susfs_init" out/System.map
cp out/arch/arm64/boot/Image.gz-dtb /sdcard/
```

---

## 5. Catatan Tambahan Jika Ingin Menambahkan KPM (Opsional)
* Jika menggunakan header `<linux/set_memory.h>` yang belum ada di Linux 4.4, gunakan `#include <asm/cacheflush.h>` untuk `#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 19, 0)`.
* Gunakan `./kptools-android -p -i Image -k kpimg -o oImage` (bukan `patch_android`) agar tidak menimpa *inline hook* BakaSU/SuSFS, lalu bungkus ulang `oImage` bersama `dtb` menjadi `Image.gz-dtb`.

---

## 6. Status Akhir di Perangkat
* **Driver & Manajer BakaSU:** `v1.0.0-fa2d5e6d (35348/7)` — Mode **Built-in**, SELinux **Enforcing**
* **Versi SuSFS:** `v2.4.0` (Varian **NON-GKI**) — Seluruh 10 fitur aktif
