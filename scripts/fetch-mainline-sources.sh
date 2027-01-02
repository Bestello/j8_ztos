#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SOURCES="$ROOT/out/sources"

KERNEL_URL="https://github.com/msm8953-mainline/linux.git"
KERNEL_TAG="v7.1.3-r0"
KERNEL_COMMIT="7213855948c70fd165356526f1de1c3b6bf4d554"

LK2ND_URL="https://github.com/msm8916-mainline/lk2nd.git"
LK2ND_COMMIT="cf45aefd22d744b2bf9b39455afae697ce430063"

QSEE_SUPP_URL="https://github.com/wrobelda/qsee-supplicant.git"
QSEE_SUPP_COMMIT="36e06680cf7f690fccbdcd07abc2a64c4bb061d8"

PMAPORTS_CONFIG_URL="https://gitlab.nura.eco/nura/pmaports/-/raw/82eac8fd85cd2842de7df57727a1c8c8b64b2afd/device/community/linux-postmarketos-qcom-msm8953/config-postmarketos-qcom-msm8953.aarch64"
PMAPORTS_CONFIG_SHA256="53b606e304ae8054618abd18effee0775d87d36326b91ae8ad1762f24396ffad"

fetch_repo() {
	local name="$1"
	local url="$2"
	local ref="$3"
	local commit="$4"
	local repo="$SOURCES/$name"
	local current=""
	local actual=""

	if [ -e "$repo" ] && [ ! -d "$repo/.git" ]; then
		echo "Refusing to use non-Git source directory: $repo" >&2
		exit 1
	fi

	mkdir -p "$repo"
	if [ ! -d "$repo/.git" ]; then
		git -C "$repo" init -q
		git -C "$repo" remote add origin "$url"
	elif [ "$(git -C "$repo" remote get-url origin)" != "$url" ]; then
		echo "Unexpected origin URL for $repo" >&2
		exit 1
	fi

	current="$(git -C "$repo" rev-parse HEAD 2>/dev/null || true)"
	if [ "$current" != "$commit" ]; then
		git -C "$repo" fetch --quiet --depth=1 --filter=blob:none --no-tags origin "$ref"
		git -C "$repo" checkout --quiet --detach "$commit"
	fi

	actual="$(git -C "$repo" rev-parse HEAD)"
	if [ "$actual" != "$commit" ]; then
		echo "Unexpected $name revision: $actual (expected $commit)" >&2
		exit 1
	fi
	echo "$name pinned at $actual"
}

mkdir -p "$SOURCES"
fetch_repo linux "$KERNEL_URL" "$KERNEL_TAG" "$KERNEL_COMMIT"
fetch_repo lk2nd "$LK2ND_URL" "$LK2ND_COMMIT" "$LK2ND_COMMIT"
fetch_repo qsee-supplicant "$QSEE_SUPP_URL" "$QSEE_SUPP_COMMIT" "$QSEE_SUPP_COMMIT"

CONFIG="$SOURCES/pmaports-config-postmarketos-qcom-msm8953.aarch64"
CONFIG_TMP="$CONFIG.tmp"
if [ ! -f "$CONFIG" ] || [ "$(sha256sum "$CONFIG" | cut -d' ' -f1)" != "$PMAPORTS_CONFIG_SHA256" ]; then
	curl -fsSL "$PMAPORTS_CONFIG_URL" -o "$CONFIG_TMP"
	actual="$(sha256sum "$CONFIG_TMP" | cut -d' ' -f1)"
	if [ "$actual" != "$PMAPORTS_CONFIG_SHA256" ]; then
		rm -f "$CONFIG_TMP"
		echo "Unexpected pmaports config checksum: $actual" >&2
		exit 1
	fi
	mv "$CONFIG_TMP" "$CONFIG"
fi
echo "pmaports base config verified at SHA-256 $PMAPORTS_CONFIG_SHA256"
