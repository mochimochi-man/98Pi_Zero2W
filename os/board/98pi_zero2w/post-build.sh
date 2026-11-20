#!/bin/sh
# 98Pi Zero2W: the root file system lives in RAM; the SD card's one FAT partition is mounted at /sd by S10sd.
#   $1: the target directory; $2: "release" for the build that is handed out (98pi_zero2w_release_defconfig)
set -e
mkdir -p "${TARGET_DIR}/sd"
# no login prompt on the picture: the emulator owns it
sed -i '/^tty1::/d' "${TARGET_DIR}/etc/inittab"
if [ "$2" = "release" ]; then
	# no login anywhere: the consoles below are for development (root has no password)
	sed -i '/^ttyS0::/d; /^ttyGS0::/d; /^console::respawn:\/sbin\/getty/d' "${TARGET_DIR}/etc/inittab"
	exit 0
fi
grep -q '^ttyS0::' "${TARGET_DIR}/etc/inittab" || echo 'ttyS0::respawn:/sbin/getty -L ttyS0 115200 vt100 # development console' >> "${TARGET_DIR}/etc/inittab"
# development: a console on the USB serial port too
grep -q '^ttyGS0::' "${TARGET_DIR}/etc/inittab" || echo 'ttyGS0::respawn:/sbin/getty -L ttyGS0 115200 vt100 # development console (USB)' >> "${TARGET_DIR}/etc/inittab"
