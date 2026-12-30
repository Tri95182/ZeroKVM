#!/bin/sh
# Get what test/run.py needs, on Ubuntu 24.04 (amd64), into $RIG and $RPIFW (about 700 MB).
# Run it again after a change to the source: it downloads only what is missing.
#
# Needs: sudo apt install qemu-system-arm qemu-system-x86 busybox-static device-tree-compiler \
#        gcc-aarch64-linux-gnu build-essential cpio xz-utils curl linux-headers-$KERNEL
#        bluez bluez-test-tools dbus-daemon, for the test called bluetooth
#        Python's Pillow, for test/sheet.py only
set -eu
cd "$(dirname "$0")/.."
SRC=$PWD
RIG=${RIG:-/tmp/rig}
RPIFW=${RPIFW:-/tmp/rpifw}
KERNEL=${KERNEL:-6.8.0-163-generic}
FIRMWARE=https://raw.githubusercontent.com/raspberrypi/firmware/${FIRMWARE_REF:-master}
LINUX=https://raw.githubusercontent.com/torvalds/linux/v6.8
BUSYBOX=http://ports.ubuntu.com/ubuntu-ports/pool/main/b/busybox/busybox-static_1.36.1-6ubuntu3.1_arm64.deb

get() { [ -s "$2" ] || { curl -fsSL --retry 3 "$1" -o "$2.part" && mv "$2.part" "$2"; }; }
mkdir -p "$RIG" "$RPIFW/mods"

# --- a Raspberry Pi: its own kernel, HDMI simulated by the vivid driver ------
get "$FIRMWARE/boot/kernel8.img" "$RPIFW/kernel8.img"
get "$FIRMWARE/boot/bcm2710-rpi-3-b.dtb" "$RPIFW/bcm2710-rpi-3-b.dtb"
[ -s "$RPIFW/Image" ] || gzip -dc "$RPIFW/kernel8.img" > "$RPIFW/Image"
release=$(grep -aom1 'Linux version 6[^ ]*' "$RPIFW/Image" | head -1 | cut -d' ' -f3)
get "$FIRMWARE/modules/$release/modules.dep" "$RPIFW/modules.dep"
pi_order="uinput cec mc videodev v4l2-async v4l2-fwnode v4l2-dv-timings videobuf2-common videobuf2-v4l2
	videobuf2-memops videobuf2-dma-contig videobuf2-vmalloc v4l2-tpg vivid"
for m in $pi_order; do
	[ -s "$RPIFW/mods/$m.ko" ] && continue
	path=$(sed -n "s|^\([^:]*/$m\.ko\.xz\):.*|\1|p" "$RPIFW/modules.dep")
	get "$FIRMWARE/modules/$release/$path" "$RPIFW/mods/$m.ko.xz"
	xz -d "$RPIFW/mods/$m.ko.xz"
done
# QEMU has no Bluetooth chip, and the kernel would give it the console's serial port.
dtc -q -I dtb -O dts "$RPIFW/bcm2710-rpi-3-b.dtb" |
	awk '/^[ \t]*bluetooth \{/ { skip = 1 } !skip { print } skip && /\};/ { skip = 0 }' |
	dtc -q -I dts -O dtb -o "$RIG/emu.dtb"
if [ ! -s "$RIG/busybox-arm64" ]; then
	get "$BUSYBOX" "$RIG/busybox-arm64.deb"
	mkdir -p "$RIG/bb" && dpkg-deb -x "$RIG/busybox-arm64.deb" "$RIG/bb"
	cp "$(find "$RIG/bb" -name busybox -type f | head -1)" "$RIG/busybox-arm64"
fi

# --- a PC whose USB device port is wired to its own USB host ------------------
if [ ! -s "$RIG/ub/x/boot/vmlinuz-$KERNEL" ]; then
	mkdir -p "$RIG/ub/x"
	(cd "$RIG/ub" && apt-get download "linux-image-unsigned-$KERNEL" "linux-modules-$KERNEL" "linux-modules-extra-$KERNEL"
	for d in *.deb; do dpkg-deb -x "$d" x; done)
fi
build_module() {	# path in the kernel's source; Ubuntu ships neither of the two
	name=$(basename "$1" .c)
	[ -s "$RIG/$name/$name.ko" ] && return
	mkdir -p "$RIG/$name"
	get "$LINUX/$1" "$RIG/$name/$name.c"
	# Linux's DisplayLink driver sends to endpoint 1, which is also what a CardputerZero has first.
	[ "$name" != dummy_hcd ] || sed -i 's/"ep2out-bulk"/"ep1out-bulk"/;t
		s/"ep1out-bulk"/"ep2out-bulk"/' "$RIG/$name/$name.c"
	echo "obj-m += $name.o" > "$RIG/$name/Makefile"
	make -s -C "/lib/modules/$KERNEL/build" M="$RIG/$name" modules
}
build_module drivers/usb/gadget/udc/dummy_hcd.c
build_module drivers/video/fbdev/vfb.c
pc_order="rc-core cec mc videobuf2-common videodev videobuf2-v4l2 videobuf2-memops videobuf2-vmalloc v4l2-dv-timings
	videobuf2-dma-contig v4l2-tpg vivid udc-core hid usbhid hid-generic dummy_hcd vfb udl
	uvc uvcvideo usbip-core vhci-hcd
	ecc ecdh_generic cmac af_alg algif_hash algif_skcipher bluetooth hci_vhci uhid"

# --- the two small systems ----------------------------------------------------
B=$RIG/build
rm -rf "$B"
mkdir -p "$B"
for arch in pi pc; do
	r=$B/$arch
	mkdir -p "$r/bin" "$r/dev" "$r/etc" "$r/home" "$r/mods" "$r/proc" "$r/run" "$r/sys" "$r/tmp"
	if [ $arch = pi ]; then
		cc=aarch64-linux-gnu-gcc order=$pi_order busybox=$RIG/busybox-arm64 tty=ttyAMA1
	else
		cc=gcc order=$pc_order busybox=/bin/busybox tty=ttyS0
		# For the test called phone, if "web/build.sh pc" made it.
		[ ! -s web/dist/zerokvm-web-pc ] || cp web/dist/zerokvm-web-pc "$r/bin/zerokvm-web"
		# For bluetooth, if "bt/build.sh pc" made it: BlueZ with two adapters that hear each other.
		if [ -s bt/dist/zerokvm-bt-pc ]; then
			cp bt/dist/zerokvm-bt-pc "$r/bin/zerokvm-bt"
			set -- /usr/libexec/bluetooth/bluetoothd /usr/bin/bluetoothctl /usr/bin/btvirt $(command -v btmon) $(command -v dbus-monitor) /usr/bin/dbus-daemon
			cp "$@" "$r/bin/"
			for f in $(ldd "$@" | grep -o '/[^ :]*\.so[^ :]*' | sort -u); do
				mkdir -p "$r$(dirname "$f")"
				cp -L "$f" "$r$f"
			done
			mkdir -p "$r/usr/share/dbus-1/system.d" "$r/run/dbus" "$r/var/lib/bluetooth"
			cp /usr/share/dbus-1/system.conf "$r/usr/share/dbus-1/"
			cp /usr/share/dbus-1/system.d/bluetooth.conf "$r/usr/share/dbus-1/system.d/" 2>/dev/null ||
				cp /etc/dbus-1/system.d/bluetooth.conf "$r/usr/share/dbus-1/system.d/"
			printf 'root:x:0:0::/home:/bin/sh\nmessagebus:x:100:100::/:/bin/sh\n' > "$r/etc/passwd"
			printf 'root:x:0:\nmessagebus:x:100:\nbluetooth:x:101:\n' > "$r/etc/group"
		fi
	fi
	cp "$busybox" "$r/bin/busybox"
	$cc -O2 -static -o "$r/bin/devtool" test/devtool.c
	[ $arch = pi ] || $cc -O2 -static -o "$r/bin/dongle" test/dongle.c
	jpeg=dist/jpeg-$($cc -dumpmachine)
	[ -s "$jpeg/libturbojpeg.a" ] || tools/turbojpeg.sh $cc "$jpeg"
	$cc -std=gnu11 -O3 -static -s -o "$r/bin/zerokvm" -I"$jpeg" src/*.c "$jpeg/libturbojpeg.a" -lm
	for m in $order; do
		echo "$m.ko" >> "$r/mods/order"
	done
	if [ $arch = pi ]; then
		for m in $order; do cp "$RPIFW/mods/$m.ko" "$r/mods/"; done
	else
		for m in $order libcomposite usb_f_hid usb_f_fs; do
			f=$RIG/$m/$m.ko
			[ -s "$f" ] || f=$(find "$RIG/ub/x/lib/modules" -name "$m.ko*" | head -1)
			case $f in
			*.zst) zstd -qdc "$f" > "$r/mods/$m.ko" ;;
			*) cp "$f" "$r/mods/$m.ko" ;;
			esac
		done
	fi
	sed "s/@TTY@/$tty/g" > "$r/init" <<'INIT'
#!/bin/busybox sh
/bin/busybox --install -s /bin
export PATH=/bin HOME=/home
mount -t proc p /proc; mount -t sysfs s /sys; mount -t devtmpfs d /dev
while read m; do
	case $m in
	vivid.ko) a="n_devs=1 num_inputs=1 input_types=0x3 num_outputs=0 node_types=0x1"; [ -e /mods/libcomposite.ko ] || a="$a allocators=1" ;;
	vfb.ko) a="vfb_enable=1 mode_option=320x170-16@60" ;;
	*) a= ;;
	esac
	insmod /mods/$m $a || echo "insmod $m failed"
done < /mods/order
if [ -e /mods/libcomposite.ko ]; then
	mount -t configfs c /sys/kernel/config
	insmod /mods/libcomposite.ko; insmod /mods/usb_f_hid.ko; insmod /mods/usb_f_fs.ko
	ifconfig lo 127.0.0.1; ifconfig eth0 10.0.2.15
fi
echo READY
exec setsid sh -c "exec sh </dev/@TTY@ >/dev/@TTY@ 2>&1"
INIT
	chmod 755 "$r/init"
done
pack() { (cd "$B/$1" && find . | cpio -o -H newc 2>/dev/null | gzip -1 > "$RIG/$2"); }
pack pi initrd.gz
pack pc initrd-x86.gz
echo "Ready: python3 $SRC/test/run.py"
