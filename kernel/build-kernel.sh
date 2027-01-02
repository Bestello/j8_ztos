#!/usr/bin/env bash
# Build mainline msm8953-mainline Linux v7.1.3-r0 for SM-J810G (j8y18lte).
# Exports tag v7.1.3-r0 into out/linux-v7.1.3/ once — never modifies resources/.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SOURCES="$ROOT/out/sources"
LINUX_REPO="$SOURCES/linux"
BASE_CFG="$SOURCES/pmaports-config-postmarketos-qcom-msm8953.aarch64"
TAG="v7.1.3-r0"
SRC="$ROOT/out/linux-$TAG"
BUILD="$ROOT/out/kernel-build"
DIST="$ROOT/out/kernel"

MODE="${1:-all}"  # dtb | panel | touch | power | sensors | modules | all

"$ROOT/scripts/fetch-mainline-sources.sh"
mkdir -p "$ROOT/out" "$DIST"

if [ ! -f "$SRC/Makefile" ]; then
    echo "Exporting $TAG into $SRC ..."
    mkdir -p "$SRC"
    git -C "$LINUX_REPO" archive HEAD | tar -xf - -C "$SRC"
fi

# Overlay J8 AMS604RM01 panel driver & register in Kconfig/Makefile (idempotent)
cp "$ROOT/kernel/panel-samsung-s6e8aa5x01-ams604rm01.c" "$SRC/drivers/gpu/drm/panel/panel-samsung-s6e8aa5x01-ams604rm01.c"
if ! grep -q 'DRM_PANEL_SAMSUNG_S6E8AA5X01_AMS604RM01' "$SRC/drivers/gpu/drm/panel/Kconfig"; then
    cat >> "$SRC/drivers/gpu/drm/panel/Kconfig" <<'KCFG'

config DRM_PANEL_SAMSUNG_S6E8AA5X01_AMS604RM01
	tristate "Samsung AMS604RM01 panel with S6E8AA5X01 controller"
	depends on GPIOLIB && OF && REGULATOR
	depends on DRM_MIPI_DSI
	depends on BACKLIGHT_CLASS_DEVICE
	select VIDEOMODE_HELPERS
	help
	  Support for Samsung AMS604RM01 6.0" 720x1480 Super AMOLED panel
	  (Galaxy J8 / SM-J810G, j8y18lte).
KCFG
fi
if ! grep -q 'panel-samsung-s6e8aa5x01-ams604rm01.o' "$SRC/drivers/gpu/drm/panel/Makefile"; then
    sed -i '/panel-samsung-s6e8aa5x01-ams561ra01.o/a obj-$(CONFIG_DRM_PANEL_SAMSUNG_S6E8AA5X01_AMS604RM01) += panel-samsung-s6e8aa5x01-ams604rm01.o' \
        "$SRC/drivers/gpu/drm/panel/Makefile"
fi

# Overlay TFA9896 support in tfa989x codec driver (idempotent)
if ! grep -q 'TFA9896_REVISION' "$SRC/sound/soc/codecs/tfa989x.c"; then
    patch -d "$SRC" -p1 < "$ROOT/kernel/tfa9896.patch"
fi

# Set BIT(25) in MIC_CTRL for QUATERNARY_MI2S on SDM450 (0x02020002, matches downstream msm8952.c)
if ! grep -q 'MIC_CTRL_QUA_TLMM_DATA_EN' "$SRC/sound/soc/qcom/apq8016_sbc.c"; then
    patch -d "$SRC" -p1 < "$ROOT/kernel/apq8016-sbc-quat-mux.patch"
fi

# Overlay QSEECOM TEE driver + ELF64/cmnlib64/crypto-clock fixes (idempotent)
if ! grep -q 'CONFIG_TEE_QSEECOM' "$SRC/drivers/tee/Makefile"; then
    patch -d "$SRC" -p1 < "$ROOT/kernel/wrobelda-qseecom-tee.patch"
fi
if ! grep -q 'mdt_is_64bit' "$SRC/drivers/soc/qcom/mdt_loader.c"; then
    patch -d "$SRC" -p1 < "$ROOT/kernel/qseecom-elf64-cmnlib64-clk.patch"
fi

# Overlay J8 ET516 secure fingerprint control driver & register in drivers/misc (idempotent)
cp "$ROOT/kernel/et516-secure.c" "$SRC/drivers/misc/et516-secure.c"
if ! grep -q 'config ET516_SECURE' "$SRC/drivers/misc/Kconfig"; then
    sed -i '/^endmenu$/i \
config ET516_SECURE\
\ttristate "Egis ET516 secure fingerprint control driver (Galaxy J8)"\
\tdepends on OF && GPIOLIB\
\thelp\
\t  Power, reset, and DRDY IRQ control node (/dev/esfp0) for the Egis\
\t  ET516 sensor owned by Samsung dualfp TA over QSEECOM.\
' "$SRC/drivers/misc/Kconfig"
fi
if ! grep -q 'et516-secure.o' "$SRC/drivers/misc/Makefile"; then
    echo 'obj-$(CONFIG_ET516_SECURE)	+= et516-secure.o' >> "$SRC/drivers/misc/Makefile"
fi

# Overlay J8 DTS & register in qcom/Makefile (idempotent)
cp "$ROOT/kernel/sdm450-samsung-j8y18lte.dts" "$SRC/arch/arm64/boot/dts/qcom/sdm450-samsung-j8y18lte.dts"
if ! grep -q 'sdm450-samsung-j8y18lte.dtb' "$SRC/arch/arm64/boot/dts/qcom/Makefile"; then
    sed -i '/sdm450-samsung-a6plte-r4.dtb/a dtb-$(CONFIG_ARCH_QCOM)\t+= sdm450-samsung-j8y18lte.dtb' \
        "$SRC/arch/arm64/boot/dts/qcom/Makefile"
fi

mkdir -p "$BUILD"
cp "$BASE_CFG" "$BUILD/.config"
KCONFIG_CONFIG="$BUILD/.config" "$SRC/scripts/kconfig/merge_config.sh" -m -O "$BUILD" "$BUILD/.config" "$ROOT/kernel/j8y18lte.config"
make -C "$SRC" O="$BUILD" ARCH=arm64 LLVM=1 olddefconfig

# Compile DTB first (fast fail on DTS syntax/phandle bugs)
make -C "$SRC" O="$BUILD" -j"$(nproc)" ARCH=arm64 LLVM=1 qcom/sdm450-samsung-j8y18lte.dtb
cp "$BUILD/arch/arm64/boot/dts/qcom/sdm450-samsung-j8y18lte.dtb" "$DIST/"
echo "DTB OK: $DIST/sdm450-samsung-j8y18lte.dtb"

if [ "$MODE" = "dtb" ]; then
    exit 0
fi

if [ "$MODE" = "panel" ]; then
    # Compile-check the panel object cleanly (full modpost runs with `modules` in Stage 2D).
    make -C "$SRC" O="$BUILD" -j"$(nproc)" ARCH=arm64 LLVM=1 \
        drivers/gpu/drm/panel/panel-samsung-s6e8aa5x01-ams604rm01.o
    ls -lh "$BUILD/drivers/gpu/drm/panel/panel-samsung-s6e8aa5x01-ams604rm01.o"
    echo "Panel object OK (NOT flashed)"
    exit 0
fi

if [ "$MODE" = "touch" ]; then
    make -C "$SRC" O="$BUILD" -j"$(nproc)" ARCH=arm64 LLVM=1 \
        drivers/input/touchscreen/zinitix.o
    ls -lh "$BUILD/drivers/input/touchscreen/zinitix.o"
    echo "Touch object OK (NOT flashed)"
    exit 0
fi

if [ "$MODE" = "power" ]; then
    make -C "$SRC" O="$BUILD" -j"$(nproc)" ARCH=arm64 LLVM=1 \
        drivers/power/supply/sm5708-power.o
    ls -lh "$BUILD/drivers/power/supply/sm5708-power.o"
    echo "SM5708 power object OK (NOT flashed)"
    exit 0
fi

if [ "$MODE" = "sensors" ]; then
    make -C "$SRC" O="$BUILD" -j"$(nproc)" ARCH=arm64 LLVM=1 \
        drivers/input/misc/gpio-vibra.o \
        drivers/iio/light/stk3310.o \
        drivers/iio/accel/st_accel_i2c.o
    ls -lh "$BUILD/drivers/input/misc/gpio-vibra.o" \
           "$BUILD/drivers/iio/light/stk3310.o" \
           "$BUILD/drivers/iio/accel/st_accel_i2c.o"
    echo "Stage 4B sensor/vibrator objects OK (NOT flashed)"
    exit 0
fi

if [ "$MODE" = "modules" ]; then
    make -C "$SRC" O="$BUILD" -j"$(nproc)" ARCH=arm64 LLVM=1 modules
    ls -lh "$BUILD/drivers/gpu/drm/panel/panel-samsung-s6e8aa5x01-ams604rm01.ko" \
           "$BUILD/drivers/input/touchscreen/zinitix.ko"
    echo "All modules + modpost OK (NOT flashed)"
    exit 0
fi

# Verify ztOS hard Kconfig contract
for sym in CGROUPS MEMCG CPUSETS NAMESPACES PSI; do
    if ! grep -q "^CONFIG_${sym}=y$" "$BUILD/.config"; then
        echo "FAIL: missing hard ztOS Kconfig CONFIG_${sym}=y" >&2
        exit 1
    fi
done

make -C "$SRC" O="$BUILD" -j"$(nproc)" ARCH=arm64 LLVM=1 Image.gz
cat "$BUILD/arch/arm64/boot/Image.gz" "$DIST/sdm450-samsung-j8y18lte.dtb" > "$DIST/Image.gz-dtb"
ls -lh "$DIST/"
echo "Stage 2A kernel OK: $DIST/Image.gz-dtb (NOT flashed)"
