#!/usr/bin/env bash
# Build lk2nd-msm8953 with SM-J810G Rev03 (<338 0>, <8 3>) without touching resources/.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/out/sources/lk2nd"
WORK="$ROOT/out/lk2nd-src"
DTS_DIR="lk2nd/device/dts/msm8953"

"$ROOT/scripts/fetch-mainline-sources.sh"
rm -rf "$WORK"
mkdir -p "$ROOT/out"
cp -a "$SRC" "$WORK"

cp "$ROOT/lk2nd/sdm450-samsung-r03.dts" "$WORK/$DTS_DIR/sdm450-samsung-r03.dts"

# Register sdm450-samsung-r03.dtb in both ADTBS (appended) and QCDTBS.
python3 - "$WORK/$DTS_DIR/rules.mk" <<'PY'
import pathlib, sys
p = pathlib.Path(sys.argv[1])
txt = p.read_text()
target = "\t$(LOCAL_DIR)/sdm450-samsung-r04.dtb \\\n"
entry = "\t$(LOCAL_DIR)/sdm450-samsung-r03.dtb \\\n"
if entry not in txt:
    count = txt.count(target)
    if count != 2:
        raise SystemExit(f"expected 2 occurrences of r04.dtb in rules.mk, got {count}")
    txt = txt.replace(target, entry + target)
    p.write_text(txt)
PY

make -C "$WORK" -j"$(nproc)" TOOLCHAIN_PREFIX=arm-none-eabi- lk2nd-msm8953
cp "$WORK/build-lk2nd-msm8953/lk2nd.img" "$ROOT/out/lk2nd-msm8953.img"
ls -lh "$ROOT/out/lk2nd-msm8953.img"
echo "Built: $ROOT/out/lk2nd-msm8953.img (NOT flashed)"
