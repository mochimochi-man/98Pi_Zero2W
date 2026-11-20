#!/bin/sh
# 98Pi Zero2W: collect what goes on the SD card (one FAT32 partition, files copied as they are) into images/sdcard/.
set -e
OUT="${BINARIES_DIR}/sdcard"
rm -rf "${OUT}"
mkdir -p "${OUT}/overlays" "${OUT}/98Pi_Zero2W"
cp "${BINARIES_DIR}"/rpi-firmware/bootcode.bin "${BINARIES_DIR}"/rpi-firmware/start.elf "${BINARIES_DIR}"/rpi-firmware/fixup.dat \
   "${BINARIES_DIR}"/rpi-firmware/config.txt "${BINARIES_DIR}"/rpi-firmware/cmdline.txt "${OUT}/"
cp "${BINARIES_DIR}"/rpi-firmware/overlays/* "${OUT}/overlays/"
cp "${BINARIES_DIR}"/bcm2710-rpi-zero-2-w.dtb "${BINARIES_DIR}"/Image "${BINARIES_DIR}"/rootfs.cpio.gz "${OUT}/"
du -sh "${OUT}"
