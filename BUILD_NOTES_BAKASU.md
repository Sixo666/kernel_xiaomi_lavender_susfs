# Catatan Build Kernel 4.4 (`lavender`): Ancient + BakaSU + SuSFS

* **Target Perangkat:** Xiaomi Redmi Note 7 (`lavender` / `sdm660`)
* **Base Kernel:** Ancient Kernel `4.4` (Non-GKI, Optimasi `-O3`)
* **Environment Build:** Ubuntu (proot-distro di Termux ARM64) dengan Ubuntu Clang 21

---

## 1. Integrasi BakaSU & SuSFS Inline Hook
* **Metode Hooking:** SuSFS Inline Hook (`CONFIG_KSU_SUSFS=y`, `CONFIG_KSU_MANUAL_HOOK=n`).
* **Penerapan Patch:**
  ```bash
  patch -p1 < ~/NonGKI_Kernel_Build_2nd/Patches/Patch/susfs_patch_to_4.4.patch
  bash ~/NonGKI_Kernel_Build_2nd/Patches/susfs_inline_hook_patches.sh
  ```

---

## 2. Error & Solusi Selama Proses Build & Booting

### 2.1. Konflik Patch `.rej` di `fs/proc/cmdline.c` dan `fs/super.c`
* **`fs/proc/cmdline.c`:** Menyisipkan `#include <linux/jump_label.h>` serta blok `#ifdef CONFIG_KSU_SUSFS_SPOOF_CMDLINE_OR_BOOTCONFIG` di bagian atas `cmdline_proc_show()`.
* **`fs/super.c`:** Menambahkan `#include <linux/sched.h>`, `#include <linux/susfs_def.h>`, `#include <linux/jump_label.h>`, serta deklarasi `extern` untuk `susfs_is_current_ksu_domain` dan `susfs_is_sdcard_android_data_not_decrypted`.

### 2.2. Pencegahan Bootloop (NULL Pointer di `fs/susfs.c`)
* Menambahkan pengecekan `if (!fake_cmdline_or_bootconfig) return;` di awal fungsi `susfs_spoof_cmdline_or_bootconfig()` untuk mencegah *kernel panic* saat `init` membaca `/proc/cmdline` pada tahap awal booting.

### 2.3. Error `unrecognized option '-mfloat-abi=soft'` pada `vdso32`
* **Penyebab:** `arch/arm64/kernel/vdso32/Makefile` membutuhkan variabel `CLANG_TARGET_ARM32` dan `CLANG_PREFIX32` agar tidak memanggil *assembler* 64-bit bawaan host.
* **Solusi:** Menambahkan `CLANG_TARGET_ARM32="--target=arm-linux-gnueabi"` dan `CLANG_PREFIX32="--prefix=/usr/bin/arm-linux-gnueabi-"` saat memanggil `make`.

---

## 3. Penyesuaian CPU Governor & Konfigurasi (`lavender-perf_defconfig`)
* Mengaktifkan `CONFIG_CPU_FREQ_GOV_INTERACTIVE=y` dan `CONFIG_CPU_FREQ_GOV_PERFORMANCE=y` (menonaktifkan `powersave`, `userspace`, `ondemand`, dan `conservative`).
* Mengaktifkan seluruh fitur SuSFS beserta dependensi BakaSU (`CONFIG_SECCOMP=y`, `CONFIG_SECCOMP_FILTER=y`, `CONFIG_KALLSYMS_ALL=y`).
