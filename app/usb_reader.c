/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * usb_reader.c - SD Card Reader Mode: the USB port shows the whole card to the PC as a USB disk (the kernel's mass
 * storage gadget on /dev/mmcblk0). The machine has been stopped and its images closed before; the card's partition
 * is unmounted for the time, so that only the PC writes to it.
 *
 * The port is the board's only USB port with data (dr_mode=otg). A gadget already on it (the development link) is
 * taken off for the time and put back afterwards. The mode ends when the PC ejects the disk (the gadget then lets go
 * of the card: the LUN's file goes empty) or when the user asks for it on the board. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include "pal.h"
#include "usb_reader.h"
#include "usb_image.h"
#include "usb_ffs.h"

#define GADGETS	"/sys/kernel/config/usb_gadget"
#define G	GADGETS "/reader"
#define LUN	G "/functions/mass_storage.0/lun.0"
#define CARD	"/dev/mmcblk0"
#define PART	"/dev/mmcblk0p1"
#define MOUNTP	"/sd"

/* the log of this file goes to a file of its own: the program's log starts afresh when it runs again afterwards */
#ifdef PAL_LOG
#include <stdarg.h>
static void rlog(const char *fmt, ...)
{
	FILE *f = fopen("/tmp/usb_reader.log", "a");
	va_list ap;

	if (f == NULL) {
		return;
	}
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fclose(f);
}
#else
#define rlog(...)	((void)0)
#endif

static char s_saved[64];		/* the gadget that was on the port, to be put back */
static char s_udc[64];
static int s_on;

static int put(const char *path, const char *v)
{
	const int fd = open(path, O_WRONLY | O_TRUNC);
	int ok;

	if (fd < 0) {
		return 0;
	}
	ok = write(fd, v, strlen(v)) == (ssize_t)strlen(v);
	close(fd);
	return ok;
}

static int get(const char *path, char *buf, size_t size)
{
	const int fd = open(path, O_RDONLY);
	ssize_t n;

	buf[0] = '\0';
	if (fd < 0) {
		return 0;
	}
	n = read(fd, buf, size - 1);
	close(fd);
	if (n < 0) {
		return 0;
	}
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' ')) {
		buf[--n] = '\0';
	}
	return 1;
}

/* the USB device controller's name (the only one) */
static int find_udc(void)
{
	DIR *d = opendir("/sys/class/udc");
	struct dirent *e;

	s_udc[0] = '\0';
	if (d == NULL) {
		return 0;
	}
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] != '.') {
			snprintf(s_udc, sizeof(s_udc), "%s", e->d_name);
			break;
		}
	}
	closedir(d);
	return s_udc[0] != '\0';
}

/* the gadget bound to the controller now, taken off */
static void unbind_current(void)
{
	DIR *d = opendir(GADGETS);
	struct dirent *e;
	char path[192], v[64];

	s_saved[0] = '\0';
	if (d == NULL) {
		return;
	}
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.' || !strcmp(e->d_name, "reader")) {
			continue;
		}
		snprintf(path, sizeof(path), GADGETS "/%s/UDC", e->d_name);
		if (get(path, v, sizeof(v)) && v[0]) {
			snprintf(s_saved, sizeof(s_saved), "%s", e->d_name);
			put(path, "\n");
		}
	}
	closedir(d);
}

static void remove_reader(void)
{
	put(G "/UDC", "\n");
	unlink(G "/configs/c.1/mass_storage.0");
	unlink(G "/configs/c.1/ffs.reader");
	umount("/dev/ffs-reader");
	rmdir(G "/functions/ffs.reader");
	rmdir(G "/configs/c.1/strings/0x409");
	rmdir(G "/configs/c.1");
	rmdir(G "/functions/mass_storage.0");
	rmdir(G "/strings/0x409");
	rmdir(G);
}

/* the gadget, with the function `fn` (its directory under functions/) and its name in the configuration */
static int make_gadget(const char *product, const char *serial, const char *fn)
{
	char path[192];

	if (mkdir(G, 0755) && errno != EEXIST) {
		return 0;
	}
	put(G "/idVendor", "0x1d6b");
	put(G "/idProduct", "0x0105");	/* not the development link's: Windows keeps what it learnt per product */
	put(G "/bcdUSB", "0x0200");
	mkdir(G "/strings/0x409", 0755);
	put(G "/strings/0x409/manufacturer", "98Pi Zero2W");
	put(G "/strings/0x409/product", product);
	put(G "/strings/0x409/serialnumber", serial);
	mkdir(G "/configs/c.1", 0755);
	mkdir(G "/configs/c.1/strings/0x409", 0755);
	put(G "/configs/c.1/strings/0x409/configuration", product);
	put(G "/configs/c.1/MaxPower", "250");
	snprintf(path, sizeof(path), G "/functions/%s", fn);
	if (mkdir(path, 0755) && errno != EEXIST) {
		return 0;
	}
	return 1;
}

static int link_and_bind(const char *fn)
{
	char from[192], to[192];

	snprintf(from, sizeof(from), G "/functions/%s", fn);
	snprintf(to, sizeof(to), G "/configs/c.1/%s", fn);
	if (symlink(from, to) && errno != EEXIST) {
		return 0;
	}
	return put(G "/UDC", s_udc);
}

static const char *prepare(void)
{
	mount("none", "/sys/kernel/config", "configfs", 0, NULL);
	if (access(GADGETS, F_OK) != 0) {
		return "This system has no USB device support.";
	}
	if (!find_udc()) {
		return "The USB port cannot work as a device.";
	}
	return NULL;
}

/* the development link (or whatever was on the port) back */
static void restore(void)
{
	char path[192];

	if (s_saved[0]) {
		snprintf(path, sizeof(path), GADGETS "/%s/UDC", s_saved);
		put(path, s_udc);
		s_saved[0] = '\0';
	}
}

/* ---- SD Card Reader Mode ---- */
const char *usb_reader_start(void)
{
	const char *why;

	rlog("usb reader: start (card)\n");
	if (s_on) {
		return NULL;
	}
	if ((why = prepare()) != NULL) {
		return why;
	}
	sync();
	if (umount(MOUNTP) != 0 && errno != EINVAL) {
		rlog("usb reader: umount %s: %s\n", MOUNTP, strerror(errno));
		return "The card is in use and cannot be handed over.";
	}
	remove_reader();				/* anything left of an earlier time */
	unbind_current();
	if (!make_gadget("98Pi Zero2W SD Card Reader", "98PiZ2WSD01", "mass_storage.0")) {
		goto fail;
	}
	put(LUN "/removable", "1");
	put(LUN "/ro", "0");
	put(LUN "/nofua", "0");
	if (!put(LUN "/file", CARD) || !link_and_bind("mass_storage.0")) {
		goto fail;
	}
	s_on = 1;
	rlog("usb reader: on (%s, %s put aside)\n", s_udc, s_saved[0] ? s_saved : "nothing");
	return NULL;
fail:
	rlog("usb reader: setting up the gadget failed: %s\n", strerror(errno));
	s_on = 1;
	usb_reader_stop();
	return "The USB disk could not be set up.";
}

int usb_reader_ejected(void)
{
	char v[96];

	return s_on && get(LUN "/file", v, sizeof(v)) && v[0] == '\0';
}

void usb_reader_stop(void)
{
	put(LUN "/file", "\n");
	remove_reader();
	restore();
	sync();
	if (mount(PART, MOUNTP, "vfat", MS_NOATIME, "utf8,codepage=932,flush") != 0 && errno != EBUSY) {
		rlog("usb reader: mount %s: %s\n", MOUNTP, strerror(errno));
	}
	s_on = 0;
	rlog("usb reader: off\n");
}

/* ---- Disk Image Reader Mode: the volume inside an image, through a function of our own (usb_ffs.c) ---- */
#define FFS_DIR	"/dev/ffs-reader"
static char s_img_path[320];
static int s_img_hd;

void usb_reader_image(const char *path, int hard_disk)
{
	snprintf(s_img_path, sizeof(s_img_path), "%s", path);
	s_img_hd = hard_disk;
}

const char *usb_reader_image_start(void)
{
	const char *why;

	rlog("usb reader: start (image %s)\n", s_img_path);
	if (s_on) {
		return NULL;
	}
	if ((why = prepare()) != NULL) {
		return why;
	}
	if (!usb_image_open(s_img_path, s_img_hd)) {
		return usb_image_status();
	}
	remove_reader();
	unbind_current();
	if (!make_gadget("98Pi Zero2W Disk Image Reader", "98PiZ2WIM01", "ffs.reader")) {
		goto fail;
	}
	mkdir(FFS_DIR, 0755);
	if (mount("reader", FFS_DIR, "functionfs", 0, NULL) != 0 && errno != EBUSY) {
		rlog("usb reader: functionfs: %s\n", strerror(errno));
		goto fail;
	}
	if ((why = usb_ffs_start(FFS_DIR)) != NULL) {
		s_on = 1;
		usb_reader_image_stop();
		return why;
	}
	if (!link_and_bind("ffs.reader")) {
		goto fail;
	}
	s_on = 1;
	rlog("usb reader: on (image, %s put aside)\n", s_saved[0] ? s_saved : "nothing");
	return NULL;
fail:
	rlog("usb reader: setting up the gadget failed: %s\n", strerror(errno));
	s_on = 1;
	usb_reader_image_stop();
	return "The USB disk could not be set up.";
}

int usb_reader_image_ejected(void)
{
	return s_on && usb_ffs_ejected();
}

void usb_reader_image_stop(void)
{
	put(G "/UDC", "\n");				/* off the controller first: the transfers waiting end */
	usb_ffs_stop();
	unlink(G "/configs/c.1/ffs.reader");
	umount(FFS_DIR);
	rmdir(G "/configs/c.1/strings/0x409");
	rmdir(G "/configs/c.1");
	rmdir(G "/functions/ffs.reader");
	rmdir(G "/strings/0x409");
	rmdir(G);
	usb_image_close();
	restore();
	sync();
	s_on = 0;
	rlog("usb reader: off\n");
}
