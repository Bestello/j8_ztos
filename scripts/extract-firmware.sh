#!/usr/bin/env bash
# Extract proprietary SM-J810G firmware blobs from stock zip into out/firmware/.
# Never modifies resources/ and never commits blobs to git.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ZIP="${1:-${FW_ZIP:-}}"
if [ -z "$ZIP" ] || [ ! -f "$ZIP" ]; then
    echo "Usage: $0 /path/to/SM-J810G-stock-firmware.zip (or set FW_ZIP=...)" >&2
    exit 1
fi
CP_TAR="$(unzip -Z1 "$ZIP" | grep -m1 '^CP_.*\.tar\.md5$')"
BL_TAR="$(unzip -Z1 "$ZIP" | grep -m1 '^BL_.*\.tar\.md5$')"
AP_TAR="$(unzip -Z1 "$ZIP" | grep -m1 '^AP_.*\.tar\.md5$')"

TMP="$ROOT/out/fw-tmp"
FW="$ROOT/out/firmware/qcom/msm8953/samsung/j8y18lte"
FW_ROOT="$ROOT/out/firmware"
mkdir -p "$TMP" "$FW" "$FW_ROOT/wlan/prima"

# 1. CP tar -> modem.bin (adsp, mba, modem, qdsp6m)
if [ ! -f "$TMP/modem.bin" ]; then
    echo "Extracting modem.bin.lz4 from CP tar..."
    unzip -p "$ZIP" "$CP_TAR" | tar -xf - -C "$TMP" modem.bin.lz4
    lz4 -df "$TMP/modem.bin.lz4" "$TMP/modem.bin"
fi

echo "Extracting modem/ADSP blobs from modem.bin..."
rm -rf "$TMP/modem-fs"
7z x -y -o"$TMP/modem-fs" "$TMP/modem.bin" \
    "image/adsp.*" "image/mba.mbn" "image/modem.*" "image/qdsp6m.qdb" >/dev/null || true

for pat in 'adsp.*' 'mba.mbn' 'modem.*' 'qdsp6m.qdb'; do
    for f in "$TMP/modem-fs/image"/$pat; do
        [ -f "$f" ] && cp -f "$f" "$FW/"
    done
done

# 1b. BL tar -> NON-HLOS.bin (a506_zap, venus, wcnss)
if [ ! -f "$TMP/NON-HLOS.bin" ]; then
    echo "Extracting NON-HLOS.bin.lz4 from BL tar..."
    unzip -p "$ZIP" "$BL_TAR" | tar -xf - -C "$TMP" NON-HLOS.bin.lz4
    lz4 -df "$TMP/NON-HLOS.bin.lz4" "$TMP/NON-HLOS.bin"
fi

echo "Extracting GPU/Venus/WCNSS/QSEE TA blobs from NON-HLOS.bin..."
rm -rf "$TMP/nonhlos-fs"
7z x -y -o"$TMP/nonhlos-fs" "$TMP/NON-HLOS.bin" \
    "image/a506_zap.*" "image/venus.*" "image/wcnss.*" \
    "image/cmnlib64.*" "image/dualfp.*" "image/authhat.*" "image/skeymast.*" >/dev/null || true

for pat in 'a506_zap.*' 'venus.*' 'wcnss.*'; do
    for f in "$TMP/nonhlos-fs/image"/$pat; do
        [ -f "$f" ] && cp -f "$f" "$FW/"
    done
done
# qcom_qseecom_tee loads TrustZone apps directly from /usr/lib/firmware/.
for pat in 'cmnlib64.*' 'dualfp.*' 'authhat.*' 'skeymast.*'; do
    for f in "$TMP/nonhlos-fs/image"/$pat; do
        [ -f "$f" ] && cp -f "$f" "$FW_ROOT/"
    done
done

# 2. AP tar -> vendor.img.ext4.lz4 (a506_zap, a530_*, venus, wcnss, prima, Tfa9896.cnt)
if [ ! -f "$TMP/vendor.img" ]; then
    if [ ! -f "$TMP/vendor.img.raw" ]; then
        echo "Extracting vendor.img.ext4.lz4 from AP tar..."
        unzip -p "$ZIP" "$AP_TAR" | tar -xf - -C "$TMP" vendor.img.ext4.lz4
        lz4 -df "$TMP/vendor.img.ext4.lz4" "$TMP/vendor.img.raw"
    fi
    # Convert Android sparse image (magic 0xed26ff3a) to raw ext4 without extra deps
    python3 - "$TMP/vendor.img.raw" "$TMP/vendor.img" <<'PY'
import pathlib, struct, sys
src, dst = sys.argv[1], sys.argv[2]
with open(src, "rb") as f:
    magic = struct.unpack("<I", f.read(4))[0]
    if magic != 0xed26ff3a:
        f.close()
        pathlib.Path(src).rename(dst)
        print("vendor.img already raw ext4")
        raise SystemExit(0)
    maj, min_, fhdr_sz, chdr_sz, blk_sz, total_blks, total_chunks, _ = struct.unpack("<4H4I", f.read(24))
    f.seek(fhdr_sz)
    with open(dst, "wb") as out:
        for _ in range(total_chunks):
            ctype, _, csz, tsz = struct.unpack("<2H2I", f.read(12))
            if chdr_sz > 12:
                f.seek(chdr_sz - 12, 1)
            if ctype == 0xCAC1:      # RAW
                out.write(f.read(csz * blk_sz))
            elif ctype == 0xCAC2:    # FILL
                pat = f.read(4)
                out.write(pat * ((csz * blk_sz) // 4))
            elif ctype == 0xCAC3:    # DONT_CARE
                out.seek(csz * blk_sz, 1)
            elif ctype == 0xCAC4:    # CRC32
                f.read(4)
            else:
                raise SystemExit(f"unknown sparse chunk type 0x{ctype:x}")
        out.truncate(total_blks * blk_sz)
pathlib.Path(src).unlink(missing_ok=True)
print("Converted sparse vendor.img -> raw ext4")
PY
fi

echo "Extracting GPU/Venus/WCNSS/TFA9896 blobs from vendor.img..."
rm -rf "$TMP/vendor-fs"
mkdir -p "$TMP/vendor-fs"
7z x -y -o"$TMP/vendor-fs" "$TMP/vendor.img" \
    "firmware/a506_zap.*" "firmware/a530_*" "firmware/venus.*" "firmware/wcnss.*" \
    "firmware/Tfa9896.cnt" "firmware/wlan/prima/*" >/dev/null 2>&1 || true

# Fallback via debugfs if firmware/ path layout differs inside Samsung vendor.img
if ! ls "$FW/a506_zap."* >/dev/null 2>&1; then
    echo "Checking vendor.img root layout via debugfs..."
    debugfs -R "ls -l /" "$TMP/vendor.img" | head -n 20
fi

for pat in 'a506_zap.*' 'a530_*' 'venus.*' 'wcnss.*'; do
    for f in "$TMP/vendor-fs/firmware"/$pat; do
        [ -f "$f" ] && cp -f "$f" "$FW/"
    done
done
[ -f "$TMP/vendor-fs/firmware/Tfa9896.cnt" ] && cp -f "$TMP/vendor-fs/firmware/Tfa9896.cnt" "$FW_ROOT/"
if [ -d "$TMP/vendor-fs/firmware/wlan/prima" ]; then
    cp -f "$TMP/vendor-fs/firmware/wlan/prima/"* "$FW_ROOT/wlan/prima/"
fi
[ -f "$FW_ROOT/wlan/prima/WCNSS_qcom_wlan_nv.bin" ] && cp -f "$FW_ROOT/wlan/prima/WCNSS_qcom_wlan_nv.bin" "$FW/"

echo "=== Extracted firmware summary ==="
echo "Device dir ($FW): $(ls -1 "$FW" | wc -l) files"
ls -1 "$FW" | grep -E 'a506|a530|adsp|mba|modem|venus|wcnss|WCNSS|qdsp' | tr '\n' ' '; echo
ls -1 "$FW_ROOT" | grep -E '^(cmnlib64|dualfp|authhat|skeymast)\.' | tr '\n' ' '; echo
ls -lh "$FW_ROOT/wlan/prima/" 2>/dev/null || true
ls -lh "$FW_ROOT/Tfa9896.cnt" 2>/dev/null || true
