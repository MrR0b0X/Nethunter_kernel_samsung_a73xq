# Aurora Kernel GKI — Samsung Galaxy A73 5G (`a73xq`)

<p align="center">
  <strong>Linux 6.12.81 GKI Kernel for Samsung Galaxy A73 5G (SM-A736B / Snapdragon 778G)</strong>
</p>

<p align="center">
  <img alt="Kernel" src="https://img.shields.io/badge/Kernel-Linux%206.12.81%20GKI-blue?style=flat-square">
  <img alt="Device" src="https://img.shields.io/badge/Device-Galaxy%20A73%205G%20(a73xq)-1428A0?style=flat-square">
  <img alt="SoC" src="https://img.shields.io/badge/SoC-Snapdragon%20778G%20(SM7325)-E31C23?style=flat-square">
  <img alt="SELinux" src="https://img.shields.io/badge/SELinux-Enforcing-success?style=flat-square">
  <img alt="License" src="https://img.shields.io/badge/License-GPL--2.0-orange?style=flat-square">
</p>

---

## Overview

**Aurora Kernel** brings a modern **Linux 6.12.81 GKI** kernel (Qualcomm `KERNEL.PLATFORM.5.0` / ACK `android16-6.12` + full SM7325 `yupik` Samsung board port) to the **Samsung Galaxy A73 5G (`SM-A736B`, `a73xq`)**, replacing the end-of-life 5.4 vendor kernel while keeping stock/UN1CA vendor userspace (cameras, audio, sensors, modem, display, fingerprint) working natively under **SELinux Enforcing**.

Packaged as a clean **direct prebuilt `.img` TWRP flashable ZIP** (`images/boot.img`, `images/vendor_boot.img`, `images/dtbo.img`) with a clean unrooted ramdisk (ready to flash as-is or patch with KernelSU).

---

## Key Features & Linux 6.12 Optimizations

- **Modern Linux 6.12.81 GKI** (`6.12.81-Aurora+`) built with Android LLVM Clang 20 (`+pgo +bolt +lto +mlgo`).
- **Memory & Multitasking:**
  - Full ARM64 **MGLRU** (`enabled=0x0003` + `min_ttl_ms=1000` anti-thrashing)
  - ARM64 **CONT-PTE 64 kB mTHP** (`madvise`)
  - Native **LZ4 zRAM** default (`+ zstd`, multi-comp, writeback)
  - Balanced VM & reclaim tuning (`swappiness=90`, `vfs_cache_pressure=80`, `watermark_scale_factor=70`, `compaction_proactiveness=15`, `dirty_expire_centisecs=300`)
- **CPU, Scheduler & Thermal Efficiency:**
  - Qualcomm **WALT** scheduler + pre-SELinux first-stage `ctl_table` cache keeping redundant WALT `input_boost_ms=0` locked with **zero** SELinux AVC denials
  - Deep sleep (`s2idle` + RPMh collapse) verified stable
- **Network Stack:**
  - **TCP BBR** congestion control + **`fq`** default qdisc (applied pre-SELinux via kernel bootarg) + **TCP Fast Open** (`TFO=3`)
- **Storage, GPU & Filesystems:**
  - UFS 2.2 queue tuning (`iostats=0`, `rq_affinity=2`; WriteBooster dynamically managed by UFS clock-scaling)
  - Adreno 642L (`msm_kgsl`) with `idle_timer=64 ms`
  - Native Linux 6.12 **`ntfs3.ko`** (USB OTG NTFS read/write)
- **Clean TWRP Direct-Image Packaging:**
  - Prebuilt `boot.img`, `vendor_boot.img`, and `dtbo.img` flashed cleanly via `dd` — no on-device repacking, no built-in root, ABL budget verified at build time.

---

## Hardware Status (`SM-A736B` / `a73xq`)

Tested live on **Samsung Galaxy A73 5G (`SM-A736B`)** running **UN1CA K4 (One UI 9 / Android 17)** with **SELinux Enforcing**:

| Subsystem | Status | Notes |
|---|---|---|
| Boot & Encrypted `/data` | Working | Clean ramdisk, SELinux Enforcing |
| Display & 120 Hz VRR | Working | All 4 A73 panel variants supported |
| Touch (Synaptics S3908) | Working | Full multi-touch + Samsung `ss_touch` |
| GPU (Adreno 642L / KGSL) | Working | Full scaling + `idle_timer=64` |
| Video Codec (Venus V4L2) | Working | HW encode/decode (`vpu20_1v`) |
| Audio (Speakers / Mic / USB-C / BT) | Working | Dual CS35L41 stereo + Bolero DMICs + USB-C ADSP offload |
| Voice & VoIP Calls | Working | SIM 1/2 + WhatsApp/VoIP (`QUAT_TDM_RX_0_Voice Mixer`) |
| Cameras (All 6 Sensors) | Working | 108 MP HM6, UW, Macro (with GC5035 OTP fix), Depth, Front, OIS, Flash |
| Cellular Modem (4G / 5G / RIL / IPA) | Working | Voice, SMS, mobile data, `a52_modem_guard` |
| Wi-Fi 6 & Bluetooth (WCN6750) | Working | `qcacld-3.0` + `bt_fm_slim` |
| Fingerprint (Goodix GW9558X) | Working | Optical under-display FOD |
| NFC (PN547) | Working | Full read/write & HCE |
| Sensors (SSC on ADSP) | Working | 32 sensors + Samsung factory sysfs |
| Battery & 25W PPS Fast Charging | Working | S2MU106 + SM5451 direct charger + USB-PD |
| Vibrator & microSD | Working | `dc_vibrator` + `sdhc_2` |
| Deep Sleep & Stability | Working | Clean `dmesg`, 0 kernel SELinux AVCs |

---

## Installation (TWRP)

> **Supported device:** **Samsung Galaxy A73 5G (`SM-A736B` / `a73xq`) only.** Do not flash on other models.

1. Back up your current `boot`, `vendor_boot`, and `dtbo` partitions in TWRP before flashing.
2. Flash `Aurora-Kernel-v1.x-a73xq-twrp.zip` directly in TWRP.
3. Reboot to system.
4. *(Optional)* If you want root, extract `images/boot.img` from the ZIP and patch it with KernelSU.

### Safety Notes

- Unlocked bootloader required (custom kernels trip Knox permanently).
- Never flash official firmware with a higher bootloader binary bit than your device currently has.
- Never flash EFS, persist, sec_efs, or modem calibration partitions from another device.

---

## Building

Builds are automated via GitHub Actions ([`.github/workflows/build-a73-phase1.yml`](.github/workflows/build-a73-phase1.yml)):

```bash
tools/fetch-sources.sh
bsp612/assemble.sh && bsp612/build.sh
# Build out-of-tree A73 drivers under drivers612/ & samsung612/
drivers612/realboot/twrp/mk-a73-phase1-zip.sh aurora-v1.2
```

No proprietary firmware is included in this repository; firmware is loaded at runtime from your device's `/vendor` partition.

---

## Credits & Acknowledgments

This project would not exist without the work of the upstream open-source community:

- **[@kusti420](https://github.com/kusti420) ([galaxy-a52s-kernel](https://github.com/kusti420/galaxy-a52s-kernel)):** Author of the upstream Qualcomm SM7325 Linux 6.12 BSP bring-up, forward-ported driver stack, and build/boot tooling that this A73 port is built directly upon.
- **[@OmarAlsme7an](https://github.com/OmarAlsme7an) (Nova-Kernel):** Galaxy A73 5G (`a73xq`) 5.4 reference kernel, drivers, panel/camera/audio definitions, and board device tree.
- **[@Frax3r](https://github.com/Frax3r) (MCK Kernel):** Direct prebuilt-image TWRP packaging structure and clean ramdisk reference.
- **[@salvogiangri](https://github.com/salvogiangri) (UN1CA):** One UI 9 ROM / vendor ecosystem and Samsung Galaxy A73 5G support.
- **Qualcomm / CodeLinaro** (`KERNEL.PLATFORM.5.0` BSP & techpacks), **Android Common Kernel** (`android16-6.12`), and **Samsung Open Source**.
- **[@eversonsouzz](https://github.com/eversonsouzz):** Galaxy A73 5G (`a73xq`) hardware port, audio/camera/modem fixes, and Aurora Kernel 6.12 tuning.

---

## License

Kernel patches, modules, drivers, and device trees are licensed under **GPL-2.0** (`GPL-2.0-only` / `GPL-2.0-or-later` as marked in each file). Third-party components retain their respective licenses (GPL-2.0, BSD-3-Clause, ISC).
