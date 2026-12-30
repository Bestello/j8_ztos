# Samsung Galaxy J8 (2018) — ztOS Port (`SM-J810G` / `j8y18lte`)

Community port of **ztOS** (`0.2.3-BETA-1.3`) to the **Samsung Galaxy J8 (2018) / SM-J810G** (`j8y18lte`, Qualcomm SDM450, `Rev03` `board-id <8 3>`) running mainline **Linux `7.1.3-msm8953`**.

> **Boot method:** All testing is done on top of **`lk2nd-msm8953`** (chainloaded from Samsung `aboot`), **not** direct boot.
>
> **Safety:** Never write, erase, or format `efs`, `modemst1`, `modemst2`, `fsg`, `fsc`, `persist`, `persistent`, or `vendor`. Keep `rmtfs` strictly read-only (`-r`). Back up those partitions before flashing anything.

This repository contains only the J8 device layer, kernel DTS/patches, `lk2nd` DTS, camera patches, and build scripts — no upstream source trees, no extracted Samsung firmware blobs, and no compiled binaries.

## Status

| Area | Status | Notes |
|---|---|---|
| Boot (`lk2nd` + `extlinux`) | Working | `lk2nd` on `boot` (`mmcblk0p25`), kernel/DTB on `cache` (`mmcblk0p43`), rootfs on `userdata` (`mmcblk0p46`) |
| Display / Touch / GPU | Working | `AMS604RM01` 720×1480 60 Hz (LP11 soft sleep/wake), Zinitix `bt532`, Adreno 506 (`freedreno`) |
| Wi-Fi / Bluetooth | Working | `wcn3620` (`19.2 MHz XO`); RFCOMM + A2DP AAC verified |
| Audio (Speaker) | Working | `TFA9896` + `S16LE`; WirePlumber disables `alsa:compressed` (`comprC0`) |
| Headphones / Mic | Untested | 3.5 mm jack and internal mic not yet verified |
| Cameras (`ztCamera`) | Working | `s5k2p6sx` 16MP, `s5k3p8sp` 16MP, `sr556` 5MP via `libcamerasrc` + patches (`zc533` AF & flash sync pending) |
| Battery / Charging / Sleep | Partial | `SM5708` PMIC/charger/FG working; `j8-sleepd` `s2idle` works on battery (blocked while charging) |
| Sensors | Partial | `stk3013` ALS/prox & `lis2ds12` accel via `j8-sensord`; add `rotation = on` in `~/.config/ztmetro/config` |
| Modem / SIM | Partial | QMI via `rmtfs -r` + `j8-modem-bridge`; SIM registration works, data/SMS/2G-3G CS calls untested, **no VoLTE/IMS** |
| Flashlight / Vibration | Working | `white:torch` / `white:flash-1`, `gpio-vibrator` (`tlmm 132`) |
| Notification LED | N/A | No hardware RGB LED (front selfie flash only) |
| GPS / Waydroid | Untested | |

## Build

### 1. Fetch pinned mainline sources

```sh
scripts/fetch-mainline-sources.sh
```

Downloads Linux `v7.1.3-r0` (`7213855948c70fd165356526f1de1c3b6bf4d554`), `lk2nd` (`cf45aefd22d744b2bf9b39455afae697ce430063`), and the pinned `pmaports` base kernel config under `out/sources/` (SHA-256 verified).

### 2. Build `lk2nd` and kernel

Prerequisites: `git`, `curl`, `make`, LLVM/Clang (`aarch64`), `arm-none-eabi-gcc`, `fastboot`, `unzip`, `lz4`, `7z`, `python3`.

```sh
lk2nd/build-lk2nd.sh
kernel/build-kernel.sh
```

These scripts build locally under `out/` and do not flash a device.

### 3. Extract proprietary firmware from your own stock zip

```sh
scripts/extract-firmware.sh /path/to/SM-J810G-stock-firmware.zip
```

Extracts `modem`, `adsp`, `venus`, `wcnss`, `a506_zap`, `a530_*`, and `Tfa9896.cnt` into `out/firmware/`. Never commit extracted blobs.

### 4. Camera patches

- **`devices/samsung-j8y18lte/ztcamera-libcamera.patch`** — automatically applied and rebuilt into `/usr/local/bin/ztcamera` by `layer.sh`. Uses `gst-launch-1.0 libcamerasrc` directly because `pipewire-libcamera` hits a `libcamera 0.7.2` `pipeline_handler.cpp:398` assertion on `s5k3p8sp` `stop()` that crashes WirePlumber.
- **`devices/samsung-j8y18lte/libcamera-j8y18lte-helpers.patch`** — adds `CameraSensorHelper` gain/black-level mappings for `s5k2p6sx`, `s5k3p8sp`, and `sr556` (from `vendor/lib/libmmcamera_s5k2p6sx.so`). Apply to `libcamera v0.7.2`, build with `meson`/`ninja` (`-Dpipelines=simple -Dipas=simple`), and place the resulting `ipa_soft_simple.so` at `out/camera/ipa_soft_simple.so` before running `build-rootfs.sh`.

### 5. Build ztOS rootfs

Run inside a rootful Arch Linux container/distrobox with `qemu-aarch64` `binfmt_misc` enabled and a local checkout of `Zerone-Laboratories/ztOS`:

```sh
ZTOS_SRC=/path/to/ztOS sudo bash scripts/build-rootfs.sh
```

Outputs `out/rootfs.img` (`LABEL=ztos-j8y18lte`). It does not flash anything.

## Flashing & Runtime Notes

- Flash `lk2nd` to `boot` (`mmcblk0p25`), keep `extlinux` + `Image.gz-dtb` + `sdm450-samsung-j8y18lte.dtb` on `cache` (`mmcblk0p43`, ext2), and flash the sparse rootfs to `userdata` (`mmcblk0p46`).
- Grow the rootfs on first boot with `sudo resize2fs /dev/mmcblk0p46`.
- USB networking comes up on `172.16.42.1` (`7000000.usb`, NCM + ACM).
- **Power button quirk:** the test unit has a broken physical power button, so `Volume Down` (`&pm8953_resin`) is mapped to `KEY_POWER` with `panic=10 oops=panic`.
- **Auto-rotate:** `ztmetro` defaults `rotation_enabled = false`; add `rotation = on` to `~/.config/ztmetro/config` and run `pkill -HUP -x ztmetro`.
- **VoLTE / IMS:** not supported (`MPSS.TA.3.0.c7-00058-8953_GEN_PACK-1` exposes no QMI `IMSA`/`IMSS`/`IMSP` services).
- **Browsers / Mesa `26.3.3` on Adreno 506:** `glBlitFramebuffer` on `MSAA4+D24S8` FBOs hangs in `freedreno_gmem.c` `layout_gmem()` (`FD_MESA_DEBUG=nobin` still hangs). `layer.sh` scopes `FD_MESA_DEBUG=sysmem` to `superscan` and `angelfish` only so browsers load cleanly while keeping GMEM enabled elsewhere.
- **Updates:** `pacman -Syu` will overwrite the patched `/usr/local/bin/ztcamera` and `/usr/lib/libcamera/ipa/ipa_soft_simple.so` unless re-installed or held in `IgnorePkg`.
