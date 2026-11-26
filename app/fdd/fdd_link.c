/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * fdd_link.c - FDD Link, the Pi's side. With the machine stopped, the USB port becomes one CDC ACM serial port
 * (VID 1D6B, PID 0104, bcdDevice 9801, "98Pi Zero2W FDD Link"; Windows binds its own usbser driver to it). The requests
 * of win/fddlink/98pi_fdd.h that come on it are run on the real drives through the drive manager (fdd_drive.c), one at
 * a time; 98pi_fddlink.exe on the PC passes them on from the named pipe \\.\pipe\98pi_fdd.
 *
 * A gadget already on the port (the development link) is taken off for the time and put back afterwards, as the
 * reader modes do. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include "fdd_drive.h"
#include "fdd_link.h"
#include "../../win/fddlink/98pi_fdd.h"
#include "pal.h"

#define GADGETS	"/sys/kernel/config/usb_gadget"
#define G	GADGETS "/fddlink"
#define FN	G "/functions/acm.fdd"

#define DATA_CAP	((size_t)FX_MAX_SECT * FX_SECT_MAX_LEN)
#define RAW_CAP		(1024u * 1024u)

/* ---- the requests ---- */

static uint8_t *s_req, *s_ans, *s_data, *s_raw;
static fdr_trackinfo_t s_ti;

static int io_full(int fd, void *buf, size_t n, int writing, volatile int *quit)
{
	uint8_t *p = (uint8_t *)buf;

	while (n) {
		ssize_t k;

		if (!writing) {
			struct pollfd pf = { fd, POLLIN, 0 };
			const int r = poll(&pf, 1, 200);

			if (quit && *quit) {
				return -1;
			}
			if (r == 0) {
				continue;
			}
			if (r < 0 && errno != EINTR) {
				return -1;
			}
			if (r < 0) {
				continue;
			}
			if (pf.revents & (POLLHUP | POLLERR) && !(pf.revents & POLLIN)) {
				return -1;
			}
		}
		k = writing ? write(fd, p, n) : read(fd, p, n);
		if (k < 0 && (errno == EINTR || errno == EAGAIN)) {
			if (quit && *quit) {
				return -1;
			}
			continue;
		}
		if (k <= 0) {
			return -1;
		}
		p += k;
		n -= (size_t)k;
	}
	return 0;
}

static uint8_t status_of(int r)
{
	switch (r) {
	case FDR_OK: return P98_OK;
	case FDR_NODRIVE: return P98_E_NODRIVE;
	case FDR_NODISK: return P98_E_NODISK;
	case FDR_PROTECT: return P98_E_PROTECT;
	default: return P98_E_IO;
	}
}

static size_t do_info(uint8_t *out)
{
	p98_info_t inf;
	int i;

	memset(&inf, 0, sizeof(inf));
	inf.version = P98_VERSION;
	inf.ndrives = (uint8_t)fdr_count();
	for (i = 0; i < inf.ndrives && i < 2; i++) {
		inf.drive[i].line = (uint8_t)(fdr_line_name(i)[2] - '0');
		inf.drive[i].disk_in = (int8_t)fdr_disk_in(i);
		inf.drive[i].write_protected = (uint8_t)fdr_protected(i);
		inf.drive[i].changes = fdr_changes(i);
	}
	memcpy(out, &inf, sizeof(inf));
	return sizeof(inf);
}

static size_t do_read(const p98_read_req_t *q, uint8_t *out, uint8_t *status)
{
	p98_track_t th;
	size_t raw_len = 0, off;
	int r, k;

	r = fdr_sync_read(q->drive, q->cyl, q->head, q->rpm ? FDR_RPM300 : FDR_RPM360, (q->flags & P98_READ_FRESH) != 0, &s_ti,
			  s_data, DATA_CAP, (q->flags & P98_READ_RAW) ? s_raw : NULL, RAW_CAP, &raw_len);
	*status = status_of(r);
	if (r != FDR_OK) {
		return 0;
	}
	memset(&th, 0, sizeof(th));
	th.nsec = (uint16_t)s_ti.nsec;
	th.rev_us = s_ti.rev_us;
	th.cell_ns = s_ti.cell_ns;
	th.raw_len = (uint32_t)raw_len;
	th.raw_hz = raw_len ? fdd_hw_pi.spi_hz : 0;
	memcpy(out, &th, sizeof(th));
	off = sizeof(th);
	for (k = 0; k < s_ti.nsec; k++) {
		const fx_sector_t *s = &s_ti.sec[k];
		p98_sector_t o;

		memset(&o, 0, sizeof(o));
		o.c = s->c;
		o.h = s->h;
		o.r = s->r;
		o.n = s->n;
		o.flags = (uint8_t)((s->id_ok ? P98_S_ID_OK : 0) | (s->data_ok ? P98_S_DATA_OK : 0) | (s->deleted ? P98_S_DELETED : 0) |
				    (s->fm ? P98_S_FM : 0) | (s->no_data ? P98_S_NO_DATA : 0));
		o.dam_gap = s->dam_gap;
		o.data_len = s->len;
		o.pos_us = s->pos_us;
		o.data_ns = s->data_ns;
		o.data_offset_ns = s->data_offset_ns;
		o.byte_ns = s->byte_ns;
		memcpy(out + off, &o, sizeof(o));
		off += sizeof(o);
	}
	for (k = 0; k < s_ti.nsec; k++) {
		memcpy(out + off, s_data + s_ti.sec[k].off, s_ti.sec[k].len);
		off += s_ti.sec[k].len;
	}
	memcpy(out + off, s_raw, raw_len);
	return off + raw_len;
}

static uint8_t do_write(const uint8_t *p, uint32_t len)
{
	p98_write_req_t q;

	if (len < sizeof(q)) {
		return P98_E_BADREQ;
	}
	memcpy(&q, p, sizeof(q));
	if (q.data_len != len - sizeof(q) || q.data_len > FX_SECT_MAX_LEN) {
		return P98_E_BADREQ;
	}
	return status_of(fdr_sync_write(q.drive, q.cyl, q.head, q.rpm ? FDR_RPM300 : FDR_RPM360, q.c, q.h, q.r, q.n, q.deleted,
					p + sizeof(q), q.data_len));
}

static uint8_t do_format(const uint8_t *p, uint32_t len)
{
	static fx_fmt_sector_t fs[FX_MAX_SECT];
	p98_format_req_t q;
	int k;

	if (len < sizeof(q)) {
		return P98_E_BADREQ;
	}
	memcpy(&q, p, sizeof(q));
	if (len != sizeof(q) + (size_t)q.nsect * sizeof(p98_chrn_t) || q.nsect > FX_MAX_SECT) {
		return P98_E_BADREQ;
	}
	for (k = 0; k < q.nsect; k++) {
		const p98_chrn_t *c = (const p98_chrn_t *)(p + sizeof(q)) + k;

		memset(&fs[k], 0, sizeof(fs[k]));
		fs[k].c = c->c;
		fs[k].h = c->h;
		fs[k].r = c->r;
		fs[k].n = c->n;
		fs[k].fill = q.fill;
	}
	return status_of(fdr_sync_format(q.drive, q.cyl, q.head, q.rpm ? FDR_RPM300 : FDR_RPM360, q.dd, q.fm, fs, q.nsect, q.gap3));
}

int fdd_link_serve(int fd, volatile int *quit)
{
	if (!s_req) {
		s_req = (uint8_t *)malloc(P98_MAX_PAYLOAD);
		s_ans = (uint8_t *)malloc(sizeof(p98_hdr_t) + P98_MAX_PAYLOAD);
		s_data = (uint8_t *)malloc(DATA_CAP);
		s_raw = (uint8_t *)malloc(RAW_CAP);
		if (!s_req || !s_ans || !s_data || !s_raw) {
			return 0;
		}
	}
	for (;;) {
		p98_hdr_t h, a;
		size_t alen = 0;
		uint8_t st = P98_OK;
		int end = 0;

		if (io_full(fd, &h, sizeof(h), 0, quit)) {
			return 0;
		}
		if (h.magic[0] != P98_MAGIC0 || h.magic[1] != P98_MAGIC1 || h.len > P98_MAX_PAYLOAD) {
			/* out of step: drop what is waiting and start again at the next request */
			tcflush(fd, TCIFLUSH);
			continue;
		}
		if (h.len && io_full(fd, s_req, h.len, 0, quit)) {
			return 0;
		}
		switch (h.cmd) {
		case P98_INFO:
			alen = do_info(s_ans + sizeof(a));
			break;
		case P98_READ_TRACK:
			if (h.len == sizeof(p98_read_req_t)) {
				p98_read_req_t q;

				memcpy(&q, s_req, sizeof(q));
				alen = do_read(&q, s_ans + sizeof(a), &st);
			}
			else {
				st = P98_E_BADREQ;
			}
			break;
		case P98_WRITE_SECTOR:
			st = do_write(s_req, h.len);
			break;
		case P98_FORMAT_TRACK:
			st = do_format(s_req, h.len);
			break;
		case P98_MOTOR_OFF:
			fdr_motor_off();
			break;
		case P98_END:
			fdr_wait_idle();
			end = 1;
			break;
		default:
			st = P98_E_BADREQ;
			break;
		}
		a.magic[0] = P98_MAGIC0;
		a.magic[1] = P98_MAGIC1;
		a.cmd = h.cmd;
		a.status = st;
		a.seq = h.seq;
		a.len = (uint32_t)alen;
		memcpy(s_ans, &a, sizeof(a));
		if (io_full(fd, s_ans, sizeof(a) + alen, 1, quit)) {
			return 0;
		}
		if (end) {
			return 1;
		}
	}
}

/* ---- the USB port ---- */

static char s_saved[64];
static int s_on, s_fd = -1;
static volatile int s_quit, s_ended;
static pthread_t s_thread;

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

static void unbind_current(void)
{
	DIR *d = opendir(GADGETS);
	struct dirent *e;
	char path[192], v[64];

	s_saved[0] = '\0';
	if (!d) {
		return;
	}
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.' || !strcmp(e->d_name, "fddlink")) {
			continue;
		}
		snprintf(path, sizeof(path), GADGETS "/%.100s/UDC", e->d_name);
		if (get(path, v, sizeof(v)) && v[0]) {
			snprintf(s_saved, sizeof(s_saved), "%.63s", e->d_name);
			put(path, "\n");
		}
	}
	closedir(d);
}

static void remove_gadget(void)
{
	put(G "/UDC", "\n");
	unlink(G "/configs/c.1/acm.fdd");
	rmdir(FN);
	rmdir(G "/configs/c.1/strings/0x409");
	rmdir(G "/configs/c.1");
	rmdir(G "/strings/0x409");
	rmdir(G);
}

static int udc_name(char *out, size_t size)
{
	DIR *d = opendir("/sys/class/udc");
	struct dirent *e;

	out[0] = '\0';
	if (!d) {
		return 0;
	}
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] != '.') {
			snprintf(out, size, "%.63s", e->d_name);
			break;
		}
	}
	closedir(d);
	return out[0] != '\0';
}

static void *serve_thread(void *arg)
{
	(void)arg;
	if (fdd_link_serve(s_fd, &s_quit)) {
		s_ended = 1;
	}
	return NULL;
}

static void wake(int sig)
{
	(void)sig;
}

const char *fdd_link_start(void)
{
	char udc[64], port[16], tty[32];
	struct termios tio;
	struct sigaction sa;
	int i;

	if (!fdr_board() || !fdr_count()) {
		return "No floppy drive is connected.";
	}
	if (access(GADGETS, F_OK) != 0) {
		mount("none", "/sys/kernel/config", "configfs", 0, NULL);
	}
	if (access(GADGETS, F_OK) != 0 || !udc_name(udc, sizeof(udc))) {
		return "This system has no USB device support.";
	}
	unbind_current();
	remove_gadget();
	mkdir(G, 0755);
	if (!put(G "/idVendor", "0x1d6b") || !put(G "/idProduct", "0x0104") || !put(G "/bcdDevice", "0x9801") ||
	    !put(G "/bcdUSB", "0x0200")) {
		remove_gadget();
		return "The USB function cannot be set up.";
	}
	put(G "/bDeviceClass", "0xEF");
	put(G "/bDeviceSubClass", "0x02");
	put(G "/bDeviceProtocol", "0x01");
	mkdir(G "/strings/0x409", 0755);
	put(G "/strings/0x409/manufacturer", "98Pi Zero2W");
	put(G "/strings/0x409/product", "98Pi Zero2W FDD Link");
	put(G "/strings/0x409/serialnumber", "98PiFDD0001");
	mkdir(G "/configs/c.1", 0755);
	mkdir(G "/configs/c.1/strings/0x409", 0755);
	put(G "/configs/c.1/strings/0x409/configuration", "FDD Link");
	if (mkdir(FN, 0755) != 0 || symlink(FN, G "/configs/c.1/acm.fdd") != 0 || !get(FN "/port_num", port, sizeof(port)) ||
	    !put(G "/UDC", udc)) {
		remove_gadget();
		return "The USB function cannot be set up.";
	}
	snprintf(tty, sizeof(tty), "/dev/ttyGS%s", port);
	for (i = 0; i < 200 && (s_fd = open(tty, O_RDWR | O_NOCTTY)) < 0; i++) {
		usleep(10000);
	}
	if (s_fd < 0) {
		remove_gadget();
		return "The USB function cannot be set up.";
	}
	if (tcgetattr(s_fd, &tio) == 0) {
		cfmakeraw(&tio);
		tcsetattr(s_fd, TCSANOW, &tio);
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = wake;
	sigaction(SIGUSR2, &sa, NULL);
	s_quit = 0;
	s_ended = 0;
	if (pthread_create(&s_thread, NULL, serve_thread, NULL)) {
		close(s_fd);
		s_fd = -1;
		remove_gadget();
		return "Out of memory.";
	}
	s_on = 1;
	pal_log("fdd link: on %s\n", tty);
	return NULL;
}

int fdd_link_ended(void)
{
	return s_ended;
}

void fdd_link_stop(void)
{
	char path[192], udc[64];

	if (!s_on) {
		return;
	}
	s_quit = 1;
	pthread_kill(s_thread, SIGUSR2);
	pthread_join(s_thread, NULL);
	close(s_fd);
	s_fd = -1;
	fdr_wait_idle();
	remove_gadget();
	if (s_saved[0] && udc_name(udc, sizeof(udc))) {
		snprintf(path, sizeof(path), GADGETS "/%s/UDC", s_saved);
		put(path, udc);
	}
	s_on = 0;
}
