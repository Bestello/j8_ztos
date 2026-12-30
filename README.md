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

## Prebuilt Images (`0.2.3-BETA-1.3`)

Download from [SourceForge — `0.2.3-BETA-1.3`](https://sourceforge.net/projects/ztos-port-sm-j810g-j8y18lte/files/0.2.3-BETA-1.3/).

| File | Size | SHA-256 | Purpose |
|---|---:|---|---|
| `common/lk2nd-msm8953.img` | 365 KB | `b14058d7f9d176c6869d557025c27acbe53dc99e3f0b6455bccb36878e4b5479` | `lk2nd` bootloader → flash to `boot` |
| `common/rootfs.sparse.img` | 4.8 GiB (5.1 GB) | `f0570c6e079b968e361f520999d7442ba747e968db5cfe4485062b6c031d1fc2` | ztOS rootfs (Android sparse) → flash to `userdata` |
| `normal-boot/ztos-boot.img` | 32 MiB | `86a68a25f16b5c4a8559e66ddab0121991f2b0f2113f286b9ddfdd08d318b5fb` | Boot partition image (ext2) → flash to `cache` |
| `ramboot/Image.gz-dtb` | 12 MiB | `02f4b62fc5d3e17f365b29130674b36487237df83d0ff806428b29c626fba6b7` | Combined kernel+DTB (optional RAM-boot/dev use) |
| `ramboot/zt-full-boot.img` | 12 MiB | `8fb863c0bb7f3081d8bd5236ac03934d15ba4bdb5daf4e608267871b0ed228ca` | Fastboot RAM-boot only (`fastboot boot`, **never** flash to `boot`) |

> **Warnings:**
> - **Back up `efs`, `modemst1`, `modemst2`, `fsg`, `fsc`, `persist`, `persistent`, and `vendor` first.** Never write, erase, or format them.
> - Flashing `userdata` wipes existing Android data.
> - Tested on **`SM-J810G`** (`userdata = mmcblk0p46`, hardcoded in `ztos-boot.img`'s `extlinux.conf`). Other `SM-J810*` variants should verify their partition layout before flashing.
> - Never flash `ramboot/zt-full-boot.img` to `boot`, and never flash `common/rootfs.sparse.img` inside TWRP (it is Android sparse format for `fastboot`).
> - Do **not** run `fastboot reboot-bootloader` or `sudo reboot bootloader` — Samsung sends that to Odin/Download Mode instead of `lk2nd` fastboot.

## Flashing (Normal Boot)

`lk2nd` goes on `boot`, `ztos-boot.img` goes on `cache` (plain `ext2`, `LABEL=ztos-boot`), and `rootfs.sparse.img` goes on `userdata`.

### Linux

Prerequisites: `fastboot` (Android Platform Tools), `heimdall` (if not using TWRP), and `sha256sum`.

**1. Verify downloads**

Keep the `common/`, `normal-boot/`, and `ramboot/` folder layout and run:

```sh
sha256sum -c SHA256SUMS
```

*(If you skipped `ramboot/`, verify the 3 files individually with `sha256sum` against the table above.)*

**2. Install `lk2nd` to `boot` (choose one — skip if already on `lk2nd`)**

- **Heimdall (Download Mode — power off first, then hold `Vol Up` + `Vol Down` while plugging in USB):**
  ```sh
  heimdall flash --BOOT common/lk2nd-msm8953.img
  ```
  *(If your variant rejects `--BOOT`, check the exact partition name with `heimdall print-pit`.)*
- **TWRP:**
  1. Copy `common/lk2nd-msm8953.img` to the phone (MTP or `adb push common/lk2nd-msm8953.img /sdcard/`).
  2. In TWRP, tap **Install** → **Install Image** → select `lk2nd-msm8953.img` → pick **Boot** → swipe to flash.
  3. Reboot (hold `Vol Down` to enter `lk2nd` fastboot).
- **Already running `lk2nd`:**
  ```sh
  fastboot flash boot common/lk2nd-msm8953.img
  ```

**3. Boot into `lk2nd` fastboot and flash ztOS**

Hold **`Vol Down`** while powering on/rebooting to enter `lk2nd` fastboot, then run:

```sh
fastboot devices
fastboot flash cache normal-boot/ztos-boot.img
fastboot flash userdata common/rootfs.sparse.img
fastboot reboot
```

*(If `fastboot` gives a permissions error, retry with `sudo fastboot` or add Android udev rules.)*

### Windows

Prerequisites:
- Samsung USB Drivers (for Download Mode / Odin)
- [Android SDK Platform-Tools](https://developer.android.com/tools/releases/platform-tools) (`fastboot.exe`)
- [7-Zip](https://www.7-zip.org/) (if using Odin)
- Optional: Odin3 or Heimdall (with Zadig WinUSB driver if Heimdall cannot open the device in Download Mode)

**1. Verify downloads (PowerShell)**

```powershell
Get-FileHash .\common\lk2nd-msm8953.img -Algorithm SHA256
Get-FileHash .\common\rootfs.sparse.img -Algorithm SHA256
Get-FileHash .\normal-boot\ztos-boot.img -Algorithm SHA256
```

Compare each hash with the table above.

**2. Install `lk2nd` to `boot` (choose one — skip if already on `lk2nd`)**

- **Odin3 (Download Mode — power off first, then hold `Vol Up` + `Vol Down` while plugging in USB):**
  1. Copy `common\lk2nd-msm8953.img` and rename the copy to **`boot.img`**.
  2. Right-click `boot.img` → **7-Zip → Add to archive…** → set **Archive format** to **`tar`** (not `.zip` or `.7z`) → save as `lk2nd-j8.tar`.
  3. Open Odin3, load `lk2nd-j8.tar` in the **AP** slot, and click **Start**.
- **Heimdall (Download Mode):**
  ```powershell
  .\heimdall.exe flash --BOOT common\lk2nd-msm8953.img
  ```
  *(If Heimdall fails to open the device, use Zadig to replace the Samsung USB driver with `WinUSB` while in Download Mode. Run `.\heimdall.exe print-pit` if `--BOOT` is rejected.)*
- **TWRP:**
  1. Copy `common\lk2nd-msm8953.img` to internal storage (MTP or `adb.exe push common\lk2nd-msm8953.img /sdcard/`).
  2. In TWRP, tap **Install** → **Install Image** → select `lk2nd-msm8953.img` → pick **Boot** → swipe to flash.
  3. Reboot while holding `Vol Down` to enter `lk2nd`.

**3. Boot into `lk2nd` fastboot and flash ztOS**

Hold **`Vol Down`** while powering on/rebooting to enter `lk2nd` fastboot. If `fastboot.exe devices` shows nothing, open **Device Manager** and install the Google USB Driver (`Android Bootloader Interface`) for the unknown device.

```powershell
.\fastboot.exe devices
.\fastboot.exe flash cache normal-boot\ztos-boot.img
.\fastboot.exe flash userdata common\rootfs.sparse.img
.\fastboot.exe reboot
```

### First Boot & Runtime Notes

- **Grow the rootfs:** on first boot (via Terminal or `ssh ztos@172.16.42.1`, password `ztos`):
  ```sh
  findmnt -no SOURCE /          # expected: /dev/mmcblk0p46 on SM-J810G
  sudo resize2fs /dev/mmcblk0p46
  ```
- **USB networking:** comes up on `172.16.42.1` (`7000000.usb`, NCM + ACM).
- **Power button quirk (prebuilt image):** because the test unit has a broken physical power button, the prebuilt `ztos-boot.img` DTB maps **`Volume Down`** (`&pm8953_resin`) to **`KEY_POWER`** with `panic=10 oops=panic`. Every device flashing this image gets that mapping.
- **Auto-rotate:** `ztmetro` defaults `rotation_enabled = false`; add `rotation = on` to `~/.config/ztmetro/config` and run `pkill -HUP -x ztmetro`.
- **VoLTE / IMS:** not supported (`MPSS.TA.3.0.c7-00058-8953_GEN_PACK-1` exposes no QMI `IMSA`/`IMSS`/`IMSP` services).
- **Browsers / Mesa `26.3.3` on Adreno 506:** `glBlitFramebuffer` on `MSAA4+D24S8` FBOs hangs in `freedreno_gmem.c` `layout_gmem()` (`FD_MESA_DEBUG=nobin` still hangs). `layer.sh` scopes `FD_MESA_DEBUG=sysmem` to `superscan` and `angelfish` only so browsers load cleanly while keeping GMEM enabled elsewhere.
- **Updates:** `pacman -Syu` will overwrite the patched `/usr/local/bin/ztcamera` and `/usr/lib/libcamera/ipa/ipa_soft_simple.so` unless re-installed or held in `IgnorePkg`.

## Build from Source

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
