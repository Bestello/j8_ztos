# Samsung Galaxy J8 (SM-J810G, j8y18lte) device layer.
# Sourced inside the rootfs build namespace with $R (rootfs), $DEVSRC (this dir),
# $DEVROOT (j8_ztos repo root), step, and ch (chroot helper).

step "adding the Galaxy J8 (j8y18lte) device layer"

install -d "$R/vendor/ztos"
cp -a "$DEVSRC/vendor/ztos/." "$R/vendor/ztos/"

cp -a "$DEVSRC/overlay/." "$R/"
chown -R 0:0 "$R/vendor" "$R/etc/systemd" "$R/etc/NetworkManager" "$R/etc/wireplumber" \
	"$R/etc/ztoscoru" "$R/etc/skel" "$R/etc/sysctl.d" "$R/usr/local/sbin" "$R/usr/share/alsa/ucm2" "$R/etc/fstab" "$R/etc/ztos" "$R/etc/sudoers.d"
chmod 750 "$R/etc/sudoers.d"
chmod 755 "$R/usr/local/sbin/zboot-usb-gadget" "$R/usr/local/sbin/j8-modem-bridge" "$R/usr/local/sbin/j8-waked" "$R/usr/local/sbin/j8-sleepd" "$R/usr/local/sbin/j8-sensord"
chmod 644 "$R/etc/systemd/system/zboot-usb-gadget.service" \
	"$R/etc/systemd/system/j8-modem-bridge.service" \
	"$R/etc/systemd/system/j8-waked.service" \
	"$R/etc/systemd/system/j8-sleepd.service" \
	"$R/etc/systemd/system/j8-sensord.service" \
	"$R/etc/systemd/system/j8-fingerprintd.service" \
	"$R/etc/sysctl.d/90-j8-rcu-panic.conf" \
	"$R/etc/systemd/network/10-zboot-usb.network" \
	"$R/etc/NetworkManager/conf.d/10-zboot.conf" \
	"$R/etc/NetworkManager/conf.d/20-wifi-powersave.conf"

# Keep systemd-networkd scoped to usb0 (10-zboot-usb.network) so it never fights NetworkManager.
rm -f "$R/etc/systemd/network/20-wlan.network" \
	"$R/etc/systemd/network/en.network" \
	"$R/etc/systemd/network/eth.network"

# Disable S9 (starlte) SSP sensor-hub and Samsung IPC modem units; J8 uses direct IIO + QMI.
for unit in ztoscoresensorframework.service ztoscorenetworking-modem.service ztoscorenetworking.service; do
	rm -f "$R/etc/systemd/system/"*.wants/"$unit"
done

install -d "$R/etc/systemd/system/getty.target.wants"
ln -sf /usr/lib/systemd/system/serial-getty@.service \
	"$R/etc/systemd/system/getty.target.wants/serial-getty@ttyGS0.service"

if [ -d "$DEVROOT/out/firmware" ]; then
	install -d "$R/usr/lib/firmware"
	cp -a "$DEVROOT/out/firmware/." "$R/usr/lib/firmware/"
	# msm/adreno requests a530_* directly under qcom/, not the device subdir.
	for fw in a530_pm4.fw a530_pfp.fw a530_gpmu.fw2; do
		if [ -f "$R/usr/lib/firmware/qcom/msm8953/samsung/j8y18lte/$fw" ]; then
			ln -sf "msm8953/samsung/j8y18lte/$fw" "$R/usr/lib/firmware/qcom/$fw"
		fi
	done
	chown -R 0:0 "$R/usr/lib/firmware"
fi

# Kernel modules staged into out/modules/ by scripts/build-rootfs.sh.
if [ -d "$DEVROOT/out/modules/lib/modules" ]; then
	install -d "$R/usr/lib/modules"
	cp -a "$DEVROOT/out/modules/lib/modules/." "$R/usr/lib/modules/"
	chown -R 0:0 "$R/usr/lib/modules"
	for moddir in "$R"/usr/lib/modules/*; do
		[ -d "$moddir" ] || continue
		ch depmod -a "$(basename "$moddir")" > /dev/null 2>&1 || true
	done
fi

# Apply the J8 libcamerasrc patch to /usr/src/ztmetro and rebuild ztcamera.
if [ -f "$DEVSRC/ztcamera-libcamera.patch" ] && [ -f "$R/usr/src/ztmetro/camera/ztcamera.c" ]; then
	if ! grep -q "SRC_PIPE" "$R/usr/src/ztmetro/camera/ztcamera.c"; then
		step "patching and rebuilding ztcamera for libcamerasrc"
		cp "$DEVSRC/ztcamera-libcamera.patch" "$R/tmp/ztcamera-libcamera.patch"
		ch sh -c 'set -e; cd /usr/src/ztmetro && patch -p1 < /tmp/ztcamera-libcamera.patch && make camera/ztcamera && install -m 0755 camera/ztcamera /usr/local/bin/ztcamera && rm -f camera/ztcamera'
		rm -f "$R/tmp/ztcamera-libcamera.patch"
	fi
fi

# Apply J8 fingerprint unlock + Settings > fingerprint patch to /usr/src/ztmetro and rebuild.
if [ -f "$DEVSRC/ztmetro-fp-unlock.patch" ] && [ -f "$R/usr/src/ztmetro/ztmetro.c" ]; then
	if [ ! -f "$R/usr/src/ztmetro/settings/fingerprintpage.h" ]; then
		step "patching and rebuilding ztmetro and ztsettings for fingerprint"
		cp "$DEVSRC/ztmetro-fp-unlock.patch" "$R/tmp/ztmetro-fp-unlock.patch"
		ch sh -c 'set -e; cd /usr/src/ztmetro && patch -p1 < /tmp/ztmetro-fp-unlock.patch && make ztmetro settings/ztsettings && install -m 0755 ztmetro /usr/local/bin/ztmetro && install -m 0755 settings/ztsettings /usr/local/bin/ztsettings && rm -f ztmetro settings/ztsettings'
		rm -f "$R/tmp/ztmetro-fp-unlock.patch"
	fi
fi

# Build and install qsee-supplicant, qsee-app-loader, and j8-fingerprintd.
if [ -f "$DEVSRC/j8-fingerprintd.c" ]; then
	step "building j8-fingerprintd"
	cp "$DEVSRC/j8-fingerprintd.c" "$R/tmp/j8-fingerprintd.c"
	ch sh -c 'set -e; gcc -O2 -Wall -Wextra -o /usr/local/sbin/j8-fingerprintd /tmp/j8-fingerprintd.c && chmod 0755 /usr/local/sbin/j8-fingerprintd'
	rm -f "$R/tmp/j8-fingerprintd.c"
fi
if [ -d "$DEVROOT/out/sources/qsee-supplicant" ]; then
	step "building qsee-supplicant and qsee-app-loader"
	rm -rf "$R/tmp/qsee-supplicant"
	cp -a "$DEVROOT/out/sources/qsee-supplicant" "$R/tmp/qsee-supplicant"
	ch sh -c 'set -e; make -C /tmp/qsee-supplicant qsee-supplicant qsee-app-loader && install -m 0755 /tmp/qsee-supplicant/qsee-supplicant /tmp/qsee-supplicant/qsee-app-loader /usr/local/sbin/'
	rm -rf "$R/tmp/qsee-supplicant"
else
	echo "NOTE: out/sources/qsee-supplicant missing — run scripts/fetch-mainline-sources.sh before building rootfs for fingerprint support" >&2
fi

# Install locally built patched ipa_soft_simple.so (from libcamera-j8y18lte-helpers.patch).
# Rebuild against Arch libcamera (v0.7.2): apply libcamera-j8y18lte-helpers.patch,
# build with meson/ninja (-Dpipelines=simple -Dipas=simple), and copy ipa_soft_simple.so to out/camera/.
if [ -f "$DEVROOT/out/camera/ipa_soft_simple.so" ] && [ -d "$R/usr/lib/libcamera/ipa" ]; then
	step "installing patched libcamera ipa_soft_simple.so"
	if [ -f "$R/usr/lib/libcamera/ipa/ipa_soft_simple.so" ] && [ ! -f "$R/usr/lib/libcamera/ipa/ipa_soft_simple.so.orig" ]; then
		cp -a "$R/usr/lib/libcamera/ipa/ipa_soft_simple.so" "$R/usr/lib/libcamera/ipa/ipa_soft_simple.so.orig"
	fi
	install -m 0755 "$DEVROOT/out/camera/ipa_soft_simple.so" "$R/usr/lib/libcamera/ipa/ipa_soft_simple.so"
	chown 0:0 "$R/usr/lib/libcamera/ipa/ipa_soft_simple.so"
else
	echo "NOTE: out/camera/ipa_soft_simple.so missing — cameras will be underexposed until built with devices/samsung-j8y18lte/libcamera-j8y18lte-helpers.patch" >&2
fi

# Work around Mesa 26.3.3 Adreno 506 infinite loop in freedreno GMEM layout (MSAA4+D24S8 glBlitFramebuffer).
# Scoped to browsers only so ztmetro, ztcamera, and 3D apps keep full GMEM speed (~2x faster).
if [ -f "$R/usr/local/share/applications/superscan.desktop" ]; then
	sed -i 's|^Exec=superscan$|Exec=env FD_MESA_DEBUG=sysmem superscan|' "$R/usr/local/share/applications/superscan.desktop"
fi
install -Dm755 /dev/stdin "$R/usr/local/bin/angelfish" <<'WRAP'
#!/bin/sh
exec env FD_MESA_DEBUG=sysmem /usr/bin/angelfish "$@"
WRAP

DEVICE_UNITS="zboot-usb-gadget systemd-networkd systemd-timesyncd bluetooth rmtfs ModemManager j8-modem-bridge j8-waked j8-sleepd j8-sensord j8-fingerprintd"
