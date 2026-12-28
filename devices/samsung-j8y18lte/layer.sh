# Samsung Galaxy J8 (SM-J810G, j8y18lte) device layer.
# Sourced inside the rootfs build namespace with $R (rootfs), $DEVSRC (this dir),
# $DEVROOT (j8_ztos repo root), step, and ch (chroot helper).

step "adding the Galaxy J8 (j8y18lte) device layer"

install -d "$R/vendor/ztos"
cp -a "$DEVSRC/vendor/ztos/." "$R/vendor/ztos/"

cp -a "$DEVSRC/overlay/." "$R/"
chown -R 0:0 "$R/vendor" "$R/etc/systemd" "$R/etc/NetworkManager" \
	"$R/usr/local/sbin" "$R/usr/share/alsa/ucm2" "$R/etc/fstab" "$R/etc/ztos" "$R/etc/sudoers.d"
chmod 750 "$R/etc/sudoers.d"
chmod 755 "$R/usr/local/sbin/zboot-usb-gadget" "$R/usr/local/sbin/j8-modem-bridge" "$R/usr/local/sbin/j8-waked" "$R/usr/local/sbin/j8-sleepd"
chmod 644 "$R/etc/systemd/system/zboot-usb-gadget.service" \
	"$R/etc/systemd/system/j8-modem-bridge.service" \
	"$R/etc/systemd/system/j8-waked.service" \
	"$R/etc/systemd/system/j8-sleepd.service" \
	"$R/etc/systemd/network/10-zboot-usb.network" \
	"$R/etc/NetworkManager/conf.d/10-zboot.conf"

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

DEVICE_UNITS="zboot-usb-gadget systemd-networkd bluetooth rmtfs ModemManager j8-modem-bridge j8-waked j8-sleepd"
