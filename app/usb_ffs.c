/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * usb_ffs.c - Disk Image Reader Mode, the USB side: a USB mass storage device (Bulk-Only Transport, SCSI commands)
 * written in user space through FunctionFS, with its blocks from usb_image.c.
 *
 *   start   the function's descriptors are written to ep0 (the endpoint files then appear); the gadget is bound to
 *           the controller by the caller after that
 *   ep0     class requests: Get Max LUN (one LUN: 0), Bulk-Only Mass Storage Reset
 *   ep1/2   bulk IN / OUT: a command block wrapper, its data, a status wrapper
 * The PC ejecting the disk (START STOP UNIT with LoEj) ends the mode. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <endian.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include "usb_image.h"
#include "usb_ffs.h"

#ifdef PAL_LOG
#include <stdarg.h>
static void flog(const char *fmt, ...)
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
#define flog(...)	((void)0)
#endif

#define MAXBUF	(64 * 1024)

static int s_ep0 = -1, s_in = -1, s_out = -1;
static pthread_t s_ep0_thread, s_io_thread;
static int s_threads;
static volatile int s_stop, s_ejected;
static char s_dir[96];

/* ---- descriptors (little-endian fields written as they are: the board is little-endian) ---- */
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the descriptors below are laid out for a little-endian machine"
#endif
struct ep_desc {
	__u8	bLength, bDescriptorType, bEndpointAddress, bmAttributes;
	__le16	wMaxPacketSize;
	__u8	bInterval;
} __attribute__((packed));

struct speed_descs {
	struct usb_interface_descriptor intf;
	struct ep_desc in, out;
} __attribute__((packed));

static const struct {
	struct usb_functionfs_descs_head_v2 header;
	__le32 fs_count, hs_count;
	struct speed_descs fs, hs;
} __attribute__((packed)) s_descs = {
	.header = {
		.magic = FUNCTIONFS_DESCRIPTORS_MAGIC_V2,
		.flags = FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC,
		.length = sizeof(s_descs),
	},
	.fs_count = 3,
	.hs_count = 3,
	.fs = {
		.intf = { .bLength = sizeof(struct usb_interface_descriptor), .bDescriptorType = USB_DT_INTERFACE,
			  .bNumEndpoints = 2, .bInterfaceClass = USB_CLASS_MASS_STORAGE, .bInterfaceSubClass = 0x06,
			  .bInterfaceProtocol = 0x50, .iInterface = 1 },
		.in = { 7, USB_DT_ENDPOINT, 1 | USB_DIR_IN, USB_ENDPOINT_XFER_BULK, 64, 0 },
		.out = { 7, USB_DT_ENDPOINT, 2 | USB_DIR_OUT, USB_ENDPOINT_XFER_BULK, 64, 0 },
	},
	.hs = {
		.intf = { .bLength = sizeof(struct usb_interface_descriptor), .bDescriptorType = USB_DT_INTERFACE,
			  .bNumEndpoints = 2, .bInterfaceClass = USB_CLASS_MASS_STORAGE, .bInterfaceSubClass = 0x06,
			  .bInterfaceProtocol = 0x50, .iInterface = 1 },
		.in = { 7, USB_DT_ENDPOINT, 1 | USB_DIR_IN, USB_ENDPOINT_XFER_BULK, 512, 0 },
		.out = { 7, USB_DT_ENDPOINT, 2 | USB_DIR_OUT, USB_ENDPOINT_XFER_BULK, 512, 0 },
	},
};

#define STR_INTERFACE	"Disk Image Reader"
static const struct {
	struct usb_functionfs_strings_head header;
	struct {
		__le16 code;
		const char str1[sizeof(STR_INTERFACE)];
	} __attribute__((packed)) lang0;
} __attribute__((packed)) s_strings = {
	.header = {
		.magic = FUNCTIONFS_STRINGS_MAGIC,
		.length = sizeof(s_strings),
		.str_count = 1,
		.lang_count = 1,
	},
	.lang0 = { 0x0409, STR_INTERFACE },
};

/* ---- the bulk endpoints ---- */
static int ep_read(void *buf, size_t len)
{
	size_t got = 0;

	while (got < len) {
		const ssize_t n = read(s_out, (uint8_t *)buf + got, len - got);

		if (n < 0) {
			if (errno == EINTR && !s_stop) continue;
			return -1;
		}
		if (n == 0) {
			break;
		}
		got += (size_t)n;
	}
	return (int)got;
}

static int ep_write(const void *buf, size_t len)
{
	size_t put = 0;

	while (put < len) {
		const ssize_t n = write(s_in, (const uint8_t *)buf + put, len - put);

		if (n < 0) {
			if (errno == EINTR && !s_stop) continue;
			return -1;
		}
		put += (size_t)n;
	}
	return 0;
}

/* a halt (stall) of an endpoint: FunctionFS halts an endpoint on a transfer in the wrong direction */
static void halt_in(void)
{
	uint8_t b;

	if (read(s_in, &b, 1) < 0) {
	}
}

static void halt_out(void)
{
	uint8_t b = 0;

	if (write(s_out, &b, 1) < 0) {
	}
}

/* ---- SCSI ---- */
static uint8_t s_sense_key, s_asc, s_ascq;

static void sense(uint8_t key, uint8_t asc, uint8_t ascq)
{
	s_sense_key = key;
	s_asc = asc;
	s_ascq = ascq;
}

static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

/* one command. `data` holds what goes to the host (IN) or comes from it (OUT); *len is the length the host asked
 * for and becomes what was moved. Returns the CSW status: 0 good, 1 failed (the sense says why) */
static int command(const uint8_t *cb, int to_host, uint8_t *buf, uint32_t *len)
{
	const uint32_t want = *len, blocks = usb_image_blocks();
	uint32_t n = 0;

	switch (cb[0]) {
	case 0x00:				/* TEST UNIT READY */
		break;
	case 0x03: {				/* REQUEST SENSE */
		uint8_t s[18];

		memset(s, 0, sizeof(s));
		s[0] = 0x70;
		s[2] = s_sense_key;
		s[7] = 10;
		s[12] = s_asc;
		s[13] = s_ascq;
		n = sizeof(s);
		memcpy(buf, s, n);
		sense(0, 0, 0);
		break;
	}
	case 0x12: {				/* INQUIRY */
		uint8_t q[36];

		memset(q, 0, sizeof(q));
		q[1] = 0x80;			/* removable */
		q[2] = 0x02;
		q[3] = 0x02;
		q[4] = 31;
		memcpy(q + 8, "98PiZ2W ", 8);
		memcpy(q + 16, "Disk Image      ", 16);
		memcpy(q + 32, "1.30", 4);
		n = sizeof(q);
		memcpy(buf, q, n);
		break;
	}
	case 0x1a:				/* MODE SENSE (6) */
		memset(buf, 0, 4);
		buf[0] = 3;
		buf[2] = usb_image_read_only() ? 0x80 : 0;
		n = 4;
		break;
	case 0x5a:				/* MODE SENSE (10) */
		memset(buf, 0, 8);
		buf[1] = 6;
		buf[3] = usb_image_read_only() ? 0x80 : 0;
		n = 8;
		break;
	case 0x1e:				/* PREVENT ALLOW MEDIUM REMOVAL */
	case 0x2f:				/* VERIFY (10) */
		break;
	case 0x35:				/* SYNCHRONIZE CACHE (10) */
		usb_image_flush();
		break;
	case 0x1b:				/* START STOP UNIT */
		if ((cb[4] & 2) && !(cb[4] & 1)) {	/* eject: the end of the mode */
			usb_image_flush();
			s_ejected = 1;
			flog("usb ffs: the host ejected the disk\n");
		}
		break;
	case 0x23:				/* READ FORMAT CAPACITIES */
		memset(buf, 0, 12);
		buf[3] = 8;
		put32(buf + 4, blocks);
		buf[8] = 0x02;			/* formatted media */
		buf[10] = 0x02;			/* 512 */
		n = 12;
		break;
	case 0x25:				/* READ CAPACITY (10) */
		put32(buf, blocks - 1);
		put32(buf + 4, 512);
		n = 8;
		break;
	case 0x28:				/* READ (10) */
	case 0x2a: {				/* WRITE (10) */
		const uint32_t lba = be32(cb + 2), count = be16(cb + 7);

		if ((uint64_t)lba + count > blocks) {
			sense(0x05, 0x21, 0x00);	/* logical block address out of range */
			*len = 0;
			return 1;
		}
		/* the data was moved by the caller in pieces (see io_thread); here only what it came to */
		n = count * 512;
		break;
	}
	default:
		sense(0x05, 0x20, 0x00);	/* invalid command operation code */
		*len = 0;
		return 1;
	}
	(void)to_host;
	*len = (n < want) ? n : want;
	return 0;
}

/* READ (10) / WRITE (10): the blocks through a buffer, piece by piece */
static int transfer(const uint8_t *cb, uint8_t *buf, uint32_t want, uint32_t *moved)
{
	const int write_ = cb[0] == 0x2a;
	uint32_t lba = be32(cb + 2), left = (uint32_t)be16(cb + 7) * 512, ok = 1;

	*moved = 0;
	if (left > want) {
		left = want;
	}
	while (left) {
		const uint32_t piece = (left > MAXBUF) ? MAXBUF : left;

		if (write_) {
			if (ep_read(buf, piece) != (int)piece) {
				return 0;
			}
			if (ok && (usb_image_read_only() || !usb_image_write(lba, buf, piece))) {
				ok = 0;
				sense(usb_image_read_only() ? 0x07 : 0x03, usb_image_read_only() ? 0x27 : 0x0c, 0x00);
			}
		}
		else {
			if (!usb_image_read(lba, buf, piece)) {
				memset(buf, 0, piece);
				ok = 0;
				sense(0x03, 0x11, 0x00);	/* unrecovered read error */
			}
			if (ep_write(buf, piece) != 0) {
				return 0;
			}
		}
		lba += piece / 512;
		left -= piece;
		*moved += piece;
	}
	return ok ? 1 : 2;
}

static void *io_thread(void *arg)
{
	uint8_t *buf = (uint8_t *)malloc(MAXBUF);

	(void)arg;
	while (buf && !s_stop) {
		uint8_t cbw[31], csw[13];
		uint32_t tag, want, moved = 0;
		int to_host, status;

		if (ep_read(cbw, sizeof(cbw)) != (int)sizeof(cbw)) {
			if (s_stop) break;
			usleep(10000);
			continue;
		}
		if (cbw[0] != 'U' || cbw[1] != 'S' || cbw[2] != 'B' || cbw[3] != 'C') {
			continue;			/* not a command block: wait for the host's reset */
		}
		tag = (uint32_t)cbw[4] | ((uint32_t)cbw[5] << 8) | ((uint32_t)cbw[6] << 16) | ((uint32_t)cbw[7] << 24);
		want = (uint32_t)cbw[8] | ((uint32_t)cbw[9] << 8) | ((uint32_t)cbw[10] << 16) | ((uint32_t)cbw[11] << 24);
		to_host = (cbw[12] & 0x80) != 0;
		if (cbw[15] == 0x28 || cbw[15] == 0x2a) {
			uint32_t len = want;

			status = command(cbw + 15, to_host, buf, &len);
			if (status == 0) {
				const int r = transfer(cbw + 15, buf, want, &moved);

				if (r == 0) {
					continue;
				}
				status = (r == 2);
			}
		}
		else {
			uint32_t len = want;

			status = command(cbw + 15, to_host, buf, &len);
			moved = len;
			if (want && to_host && len) {
				ep_write(buf, len);
			}
		}
		/* the host asked for more than was moved: the rest of its data phase is cut short by a halt */
		if (want > moved) {
			if (to_host) {
				if (moved == 0 || (moved % 512) == 0) {
					halt_in();
				}
			}
			else {
				halt_out();
			}
		}
		memcpy(csw, "USBS", 4);
		memcpy(csw + 4, cbw + 4, 4);
		{
			const uint32_t residue = want - moved;

			csw[8] = (uint8_t)residue;
			csw[9] = (uint8_t)(residue >> 8);
			csw[10] = (uint8_t)(residue >> 16);
			csw[11] = (uint8_t)(residue >> 24);
		}
		csw[12] = (uint8_t)status;
		(void)tag;
		if (ep_write(csw, sizeof(csw)) != 0 && s_stop) {
			break;
		}
	}
	free(buf);
	return NULL;
}

/* ---- ep0: the function's events and the class requests ---- */
static void *ep0_thread(void *arg)
{
	(void)arg;
	while (!s_stop) {
		struct usb_functionfs_event ev;
		const ssize_t n = read(s_ep0, &ev, sizeof(ev));

		if (n < 0) {
			if (errno == EINTR) continue;
			break;
		}
		if (n != sizeof(ev)) {
			continue;
		}
		switch (ev.type) {
		case FUNCTIONFS_ENABLE:
			flog("usb ffs: enabled\n");
			break;
		case FUNCTIONFS_DISABLE:
			flog("usb ffs: disabled\n");
			break;
		case FUNCTIONFS_SETUP: {
			const struct usb_ctrlrequest *r = &ev.u.setup;

			if ((r->bRequestType & USB_TYPE_MASK) == USB_TYPE_CLASS && r->bRequest == 0xfe) {
				const uint8_t lun = 0;		/* Get Max LUN: one */

				if (write(s_ep0, &lun, 1) < 0) {
				}
			}
			else if ((r->bRequestType & USB_TYPE_MASK) == USB_TYPE_CLASS && r->bRequest == 0xff) {
				if (read(s_ep0, NULL, 0) < 0) {	/* Bulk-Only Mass Storage Reset: acknowledged */
				}
			}
			else if (r->bRequestType & USB_DIR_IN) {
				if (read(s_ep0, NULL, 0) < 0) {	/* not ours: stalled */
				}
			}
			else {
				if (write(s_ep0, NULL, 0) < 0) {
				}
			}
			break;
		}
		default:
			break;
		}
	}
	return NULL;
}

/* ---- ---- */
/* the threads are woken out of a transfer by this signal (a close from another thread does not end a read) */
static void on_wake(int sig)
{
	(void)sig;
}

const char *usb_ffs_start(const char *dir)
{
	char path[128];
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_wake;			/* no SA_RESTART: the read returns EINTR */
	sigaction(SIGUSR2, &sa, NULL);

	snprintf(s_dir, sizeof(s_dir), "%s", dir);
	s_stop = 0;
	s_ejected = 0;
	sense(0, 0, 0);
	snprintf(path, sizeof(path), "%s/ep0", dir);
	s_ep0 = open(path, O_RDWR);
	if (s_ep0 < 0) {
		flog("usb ffs: %s: %s\n", path, strerror(errno));
		return "The USB function cannot be set up.";
	}
	if (write(s_ep0, &s_descs, sizeof(s_descs)) != (ssize_t)sizeof(s_descs) ||
	    write(s_ep0, &s_strings, sizeof(s_strings)) != (ssize_t)sizeof(s_strings)) {
		flog("usb ffs: descriptors: %s\n", strerror(errno));
		usb_ffs_stop();
		return "The USB function cannot be set up.";
	}
	snprintf(path, sizeof(path), "%s/ep1", dir);
	s_in = open(path, O_RDWR);
	snprintf(path, sizeof(path), "%s/ep2", dir);
	s_out = open(path, O_RDWR);
	if (s_in < 0 || s_out < 0) {
		flog("usb ffs: endpoints: %s\n", strerror(errno));
		usb_ffs_stop();
		return "The USB function cannot be set up.";
	}
	if (pthread_create(&s_ep0_thread, NULL, ep0_thread, NULL) == 0) {
		s_threads |= 1;
	}
	if (pthread_create(&s_io_thread, NULL, io_thread, NULL) == 0) {
		s_threads |= 2;
	}
	flog("usb ffs: ready, %u blocks\n", (unsigned)usb_image_blocks());
	return NULL;
}

int usb_ffs_ejected(void)
{
	return s_ejected;
}

/* after the gadget has been taken off the controller: the transfers waiting on the endpoints end with an error */
void usb_ffs_stop(void)
{
	int i;

	s_stop = 1;
	for (i = 0; i < 50 && s_threads; i++) {	/* until both have seen it (a signal may land before the read starts) */
		if (s_threads & 2) pthread_kill(s_io_thread, SIGUSR2);
		if (s_threads & 1) pthread_kill(s_ep0_thread, SIGUSR2);
		usleep(20000);
		if ((s_threads & 2) && pthread_tryjoin_np(s_io_thread, NULL) == 0) s_threads &= ~2;
		if ((s_threads & 1) && pthread_tryjoin_np(s_ep0_thread, NULL) == 0) s_threads &= ~1;
	}
	if (s_in >= 0) {
		close(s_in);
		s_in = -1;
	}
	if (s_out >= 0) {
		close(s_out);
		s_out = -1;
	}
	if (s_threads & 2) {
		pthread_join(s_io_thread, NULL);
	}
	if (s_ep0 >= 0) {
		close(s_ep0);
		s_ep0 = -1;
	}
	if (s_threads & 1) {
		pthread_join(s_ep0_thread, NULL);
	}
	s_threads = 0;
	usb_image_flush();
}
