#!/usr/bin/env bash
# Build out/rootfs.img for SM-J810G (j8y18lte) using Option B (--target gsi + device layer).
# Run INSIDE a rootful Arch Linux distrobox (ztos-arch-root) so resources/ztOS/ stays untouched.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEVSRC="$ROOT/devices/samsung-j8y18lte"
DEVROOT="$ROOT"
ZTOS_ORIG="${ZTOS_SRC:-$ROOT/resources/ztOS}"
ZTOS_MIRROR="$ROOT/out/ztos-src"
R="$ROOT/out/rootfs-tree"
IMG="$ROOT/out/rootfs.img"
SIZE_GB="${SIZE_GB:-8}"
USERNAME="${USERNAME:-ztos}"
PASSWORD="${PASSWORD:-ztos}"
TARGET_HOSTNAME="${TARGET_HOSTNAME:-j8y18lte}"
TIMEZONE="${TIMEZONE:-UTC}"
FRESH="${1:-}"

step() { echo "[5B] $*"; }
ch() { chroot "$R" /usr/bin/env -i PATH=/usr/local/sbin:/usr/local/bin:/usr/bin HOME=/root LANG=C.UTF-8 "$@"; }

if [ "$(id -u)" -ne 0 ]; then
	echo "Run inside rootful Arch distrobox as root:" >&2
	echo "  distrobox create --root -n ztos-arch-root -i docker.io/library/archlinux:latest -Y" >&2
	echo "  distrobox enter --root ztos-arch-root" >&2
	echo "  sudo bash $0" >&2
	exit 1
fi

for cmd in bsdtar mke2fs pacman python3 git unshare mkfs.fat mcopy mmd sfdisk; do
	command -v "$cmd" >/dev/null || { echo "Missing in Arch container: $cmd" >&2; exit 1; }
done

[ -f /proc/sys/fs/binfmt_misc/qemu-aarch64 ] || { echo "Missing qemu-aarch64 binfmt_misc handler" >&2; exit 1; }
[ -d "$DEVROOT/out/modules/lib/modules" ] || { echo "Missing out/modules/; run modules_install first" >&2; exit 1; }
[ -d "$DEVROOT/out/firmware" ] || { echo "Missing out/firmware/; run scripts/extract-firmware.sh first" >&2; exit 1; }

# Mirror resources/ztOS/ into out/ztos-src/ as real dirs (symlinks break `cp -a` inside chroot).
# Keeps resources/ztOS/ untouched while preserving out/ztos-src/build/ cache across reruns.
step "preparing mirror at $ZTOS_MIRROR"
mkdir -p "$ZTOS_MIRROR/build"
MIRROR_STALE=0
cmp -s "$ZTOS_ORIG/VERSION" "$ZTOS_MIRROR/VERSION" || MIRROR_STALE=1
for entry in "$ZTOS_ORIG"/* "$ZTOS_ORIG"/.[!.]*; do
	[ -e "$entry" ] || continue
	name="$(basename "$entry")"
	[ "$name" = "build" ] || [ "$name" = ".git" ] && continue
	if [ -L "$ZTOS_MIRROR/$name" ]; then
		rm -f "$ZTOS_MIRROR/$name"
	fi
	if [ "$MIRROR_STALE" = 1 ] || [ ! -e "$ZTOS_MIRROR/$name" ] || [ "$name" = "installer" ]; then
		rm -rf "$ZTOS_MIRROR/$name"
		if [ "$name" = "prebuilts" ]; then
			cp -al "$entry" "$ZTOS_MIRROR/$name"
		else
			cp -a "$entry" "$ZTOS_MIRROR/$name"
		fi
	fi
done

GSI_VER="$(awk 'NR==1{print $1}' "$ZTOS_ORIG/VERSION" | cut -d- -f1)"
GSITAR="$ZTOS_MIRROR/build/ztos/gsi/ztos-gsi-${GSI_VER}-aarch64.tar.zst"
if [ "$FRESH" = "--fresh" ] || [ ! -f "$GSITAR" ]; then
	step "building ztOS GSI tarball ($GSI_VER)"
	"$ZTOS_MIRROR/installer/ztos" build --target gsi ${FRESH:+$FRESH}
fi

step "unpacking GSI tarball into $R"
rm -rf "$R"
mkdir -p "$R"
bsdtar --zstd -xpf "$GSITAR" -C "$R"

cleanup() {
	umount -l "$R/tmp" "$R/proc" 2>/dev/null || true
	umount -l "$R/dev" 2>/dev/null || true
}
trap cleanup EXIT

mount --rbind /dev "$R/dev"
# Stop mount/unmount events under $R/dev from propagating back into the container's /dev/pts.
mount --make-rslave "$R/dev"
mount -t proc proc "$R/proc"
mount -t tmpfs tmpfs "$R/tmp"
rm -f "$R/etc/resolv.conf"
cp -L /etc/resolv.conf "$R/etc/resolv.conf"

# Keep kernel managed out-of-band (out/kernel/Image.gz-dtb + out/modules/).
sed -i 's/^#\?IgnorePkg *=.*/IgnorePkg   = linux-aarch64 linux-aarch64-headers/' "$R/etc/pacman.conf"

PKGS="$(grep -vE '^\s*(#|$)' "$DEVSRC/packages.txt" | tr '\n' ' ')"
if [ -n "$PKGS" ]; then
	step "installing J8 packages: $PKGS"
	# CheckSpace fails in a non-mountpoint chroot without /proc/mounts matching /.
	sed -i 's/^CheckSpace$/#CheckSpace/' "$R/etc/pacman.conf"
	ch pacman --disable-sandbox --noconfirm -S --needed $PKGS
	sed -i 's/^#CheckSpace$/CheckSpace/' "$R/etc/pacman.conf"
fi

DEVICE_UNITS=""
# shellcheck source=/dev/null
. "$DEVSRC/layer.sh"

step "creating user account ($USERNAME) and configuring locale/units"
if [ "$USERNAME" != alarm ] && ch id alarm >/dev/null 2>&1; then
	ch userdel -r alarm >/dev/null 2>&1 || ch userdel alarm
fi
if ! ch id "$USERNAME" >/dev/null 2>&1; then
	ch useradd -m -u 1000 -G wheel,video,audio,input -s /bin/bash "$USERNAME"
fi
printf '%s:%s\n' "$USERNAME" "$PASSWORD" | ch chpasswd
ch passwd -l root >/dev/null
install -Dm440 /dev/stdin "$R/etc/sudoers.d/10-wheel" <<'SUDO'
%wheel ALL=(ALL:ALL) ALL
SUDO
install -Dm644 /dev/stdin "$R/etc/ztos/user.conf" <<USERCONF
ZTOS_USER=$USERNAME
ZTOS_UID=$(ch id -u "$USERNAME")
ZTOS_GID=$(ch id -g "$USERNAME")
ZTOS_HOME=$(ch getent passwd "$USERNAME" | cut -d: -f6)
USERCONF
ch /usr/local/sbin/ztos-user-dropins >/dev/null

echo "$TARGET_HOSTNAME" > "$R/etc/hostname"
ln -sf "/usr/share/zoneinfo/$TIMEZONE" "$R/etc/localtime"
for u in $DEVICE_UNITS; do
	ch systemctl enable "$u" >/dev/null 2>&1 || echo "(no unit $u)"
done

step "checking ztOSIAL contract inside rootfs"
ch ztos-ial check

cleanup
trap - EXIT
rm -f "$R/etc/resolv.conf"
ln -sf /run/systemd/resolve/stub-resolv.conf "$R/etc/resolv.conf"
rm -rf "$R/tmp/"* "$R/var/log/pacman.log" "$R/var/cache/pacman/pkg/"*

step "writing ext4 image ($SIZE_GB GB sparse, LABEL=ztos-j8y18lte) -> $IMG"
rm -f "$IMG"
mke2fs -q -t ext4 -L ztos-j8y18lte -m 1 -O ^orphan_file -d "$R" "$IMG" "${SIZE_GB}G"
ls -lh "$IMG"
echo "Stage 5B OK: $IMG (NOT flashed)"
