# Samsung Galaxy J8 ztOS port

This repository contains the J8 device-layer, kernel, and lk2nd changes. It
does not contain upstream source trees or proprietary firmware.

## Fetch pinned sources

Run:

```sh
scripts/fetch-mainline-sources.sh
```

This checks out Linux `v7.1.3-r0` at commit
`7213855948c70fd165356526f1de1c3b6bf4d554`, lk2nd at commit
`cf45aefd22d744b2bf9b39455afae697ce430063`, and downloads the pmaports base
kernel config from a pinned revision with a SHA-256 check. Sources and the
config are kept under the ignored `out/sources/` directory. The first run
downloads the source files for those revisions (without their full Git
histories); later runs reuse the cached checkouts.

## Build

The kernel build overlays the J8 DTS and panel driver and applies the patches
from `kernel/` to the pinned Linux source:

```sh
kernel/build-kernel.sh
```

Build lk2nd with the J8 Rev03 device tree:

```sh
lk2nd/build-lk2nd.sh
```

Build prerequisites include Git, curl, make, aarch64 LLVM/Clang, and the
`arm-none-eabi-` toolchain for lk2nd. These scripts build artifacts locally;
they do not flash a device.

## Firmware and root filesystem

Samsung firmware blobs are not included. They must be obtained from firmware
for the target device and extracted locally; do not commit extracted blobs.
The root-filesystem build also requires the ztOS source tree. Neither firmware
nor ztOS source is fetched by the mainline-source script.
