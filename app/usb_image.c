/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * usb_image.c - Disk Image Reader Mode, the image side: the DOS volume INSIDE a PC-98 disk image, as a run of
 * 512-byte blocks the PC can mount (98TAB5's usb_image.cpp, the same rules).
 *
 * A hard disk image (.NHD): the 512-byte T98HDDIMAGE header with the geometry, then the raw disk; the PC-98
 * partition table at disk sector 1 (sixteen 32-byte entries in CHS, not an MBR); the FAT volume of the first
 * partition that holds one, shown on its own from block 0 (a "superfloppy"). Every candidate is checked - a FAT
 * BPB and the first FAT entry repeating the media byte - and when the table does not lead to one, every cylinder
 * boundary is tried.
 *
 * A floppy image (HDM, D88, NFD r0 / r1, FDI, the plain dumps): a table of where each sector sits in the file,
 * looked up by cylinder / head / sector.
 *
 * Either way the volume is shown in 512-byte blocks whatever its own sector size (a 2HD disk has 1024-byte
 * sectors, and PC-98 DOS formats hard disks with 1024-byte logical sectors, which Windows will not mount): the BPB
 * is rewritten to count in 512-byte units on the way out and put back on the way in, as are the FATs' first bytes
 * when they do not match the BPB's media byte (EPSON's DOS). The file keeps its own layout. */
#define _FILE_OFFSET_BITS 64
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include "usb_image.h"

#ifdef PAL_LOG
#include <stdarg.h>
static void ilog(const char *fmt, ...)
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
#define ilog(...)	((void)0)
#endif

static FILE *s_fp;
static int s_ro;			/* the file could only be opened for reading */
static uint64_t s_vol_off;		/* byte offset of the volume inside the file */
static uint32_t s_blk_size = 512;	/* the volume's logical sector size */
static uint32_t s_blk_count;		/* volume size in those sectors */
static char s_status[96] = "not opened";

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v); wr16(p + 2, v >> 16); }

static int read_at(uint64_t off, void *buf, size_t len)
{
	if (fseeko(s_fp, (off_t)off, SEEK_SET) != 0) {
		return 0;
	}
	return fread(buf, 1, len, s_fp) == len;
}

static int write_at(uint64_t off, const void *buf, size_t len)
{
	if (s_ro || fseeko(s_fp, (off_t)off, SEEK_SET) != 0) {
		return 0;
	}
	return fwrite(buf, 1, len, s_fp) == len;
}

/* ---- floppy images ---- */
/* only while opening: every sector the image holds, per track */
typedef struct {
	uint8_t c, h, r, n;
	uint16_t size;
	uint32_t off;
} FdSec;
#define FD_TRACKS	164
#define FD_MAXSEC	64
static FdSec *s_trk;			/* FD_TRACKS * FD_MAXSEC */
static uint8_t s_trk_n[FD_TRACKS];
static const uint8_t *s_raw;		/* the whole file, while it is parsed */
static uint32_t s_raw_len;

/* what stays after opening */
static int s_is_fd;			/* blocks go through the translation below (a floppy, or a hard disk volume that needs it) */
static uint32_t *s_fd_map;		/* logical sector -> file offset (a floppy); NULL: one run from s_vol_off */
#define FD_MISSING	0xffffffffu
static uint32_t s_fd_bps;		/* the disk's own sector size */
static uint32_t s_fd_secs;		/* logical sectors in the volume */

/* one byte the host sees differently from the file; each is swapped only while the byte holds the value expected,
 * so a byte the host has deliberately changed goes through as written */
typedef struct {
	uint32_t block;			/* 512-byte block */
	uint16_t idx;
	uint8_t orig, virt;
} FdPatch;
static FdPatch s_patch[64];
static int s_npatch;

static void fd_add(int t, uint8_t c, uint8_t h, uint8_t r, uint8_t n, uint32_t off, uint32_t size)
{
	FdSec *s;

	if (t < 0 || t >= FD_TRACKS || s_trk_n[t] >= FD_MAXSEC) {
		return;
	}
	if (size == 0 || size > 8192 || (uint64_t)off + size > s_raw_len) {
		return;
	}
	s = &s_trk[t * FD_MAXSEC + s_trk_n[t]++];
	s->c = c;
	s->h = h;
	s->r = r;
	s->n = n;
	s->size = (uint16_t)size;
	s->off = off;
}

static const FdSec *fd_find(int t, int r, uint32_t size)
{
	int i;

	if (t < 0 || t >= FD_TRACKS) {
		return NULL;
	}
	for (i = 0; i < s_trk_n[t]; i++) {
		const FdSec *s = &s_trk[t * FD_MAXSEC + i];

		if (s->r == r && (size == 0 || s->size == size)) {
			return s;
		}
	}
	return NULL;
}

static void fd_load_nfd0(void)
{
	uint32_t ptr = rd32(s_raw + 0x110);
	int i, j;

	for (i = 0; i < 163; i++) {
		for (j = 0; j < 26; j++) {
			const uint32_t e = 0x120 + (uint32_t)(i * 26 + j) * 16;
			uint32_t size;

			if (e + 16 > s_raw_len || s_raw[e] == 0xff) {
				continue;
			}
			size = 128u << (s_raw[e + 3] & 7);
			fd_add(i, s_raw[e], s_raw[e + 1], s_raw[e + 2], s_raw[e + 3], ptr, size);
			ptr += size;
		}
	}
}

static int fd_load_nfd1(void)
{
	uint32_t ptr = rd32(s_raw + 0x110);
	int i;

	for (i = 0; i < 164; i++) {
		const uint32_t th = rd32(s_raw + 0x120 + i * 4);
		uint32_t nsec, ndiag, p, j;

		if (th == 0) {
			continue;
		}
		if ((uint64_t)th + 16 > s_raw_len) {
			return 0;
		}
		nsec = rd16(s_raw + th);
		ndiag = rd16(s_raw + th + 2);
		p = th + 16;
		for (j = 0; j < nsec && p + 16 <= s_raw_len; j++, p += 16) {
			const uint32_t size = 128u << (s_raw[p + 3] & 7);

			fd_add(i, s_raw[p], s_raw[p + 1], s_raw[p + 2], s_raw[p + 3], ptr, size);
			ptr += size * (1 + s_raw[p + 10]);
		}
		for (j = 0; j < ndiag && p + 16 <= s_raw_len; j++, p += 16) {
			ptr += rd32(s_raw + p + 10) * (1 + s_raw[p + 9]);
		}
	}
	return 1;
}

static void fd_load_d88(void)
{
	uint32_t end = rd32(s_raw + 0x1c), table_end = 0x20 + 164 * 4;
	int i;

	if (end < 0x2b0 || end > s_raw_len) {
		end = s_raw_len;
	}
	for (i = 0; i < 164; i++) {
		const uint32_t o = rd32(s_raw + 0x20 + i * 4);

		if (o != 0 && o < table_end) {
			table_end = o;
		}
	}
	for (i = 0; 0x20 + (uint32_t)i * 4 < table_end && i < 164; i++) {
		uint32_t p = rd32(s_raw + 0x20 + i * 4), nsec, j;

		if (p == 0 || p + 16 > end) {
			continue;
		}
		nsec = rd16(s_raw + p + 4);
		for (j = 0; j < nsec && p + 16 <= end; j++) {
			const uint32_t size = rd16(s_raw + p + 0x0e);

			fd_add(i, s_raw[p], s_raw[p + 1], s_raw[p + 2], s_raw[p + 3], p + 16, size);
			p += 16 + size;
		}
	}
}

/* a plain dump, cylinder by cylinder, head by head, from `base` */
static void fd_load_flat(uint32_t base, int cyls, int heads, int spt, uint32_t bps)
{
	const uint8_t n = (bps == 1024) ? 3 : (bps == 512) ? 2 : (bps == 256) ? 1 : 0;
	uint32_t off = base;
	int t, s;

	for (t = 0; t < cyls * heads; t++) {
		for (s = 1; s <= spt; s++, off += bps) {
			const int track = (heads == 2) ? t : t * 2;

			fd_add(track, (uint8_t)(t / heads), (uint8_t)(t % heads), (uint8_t)s, n, off, bps);
		}
	}
}

/* HDM and the other raw dumps carry no header, so the file size is the geometry. FDI has a 4096-byte header that
 * states it. */
static int fd_load_raw(const char **fmt)
{
	static const struct { uint32_t size; int cyls, spt; uint32_t bps; } geo[] = {
		{ 1261568, 77,  8, 1024 },	/* 2HD 1.25MB (HDM) */
		{ 1474560, 80, 18,  512 },	/* 2HD 1.44MB */
		{ 1228800, 80, 15,  512 },	/* 2HC 1.2MB */
		{  737280, 80,  9,  512 },	/* 2DD 720KB */
		{  655360, 80,  8,  512 },	/* 2DD 640KB */
	};
	size_t i;

	if (s_raw_len > 32) {
		const uint32_t hs = rd32(s_raw + 8), size = rd32(s_raw + 12), ss = rd32(s_raw + 16);
		const uint32_t spt = rd32(s_raw + 20), heads = rd32(s_raw + 24), cyls = rd32(s_raw + 28);

		if (hs >= 32 && (uint64_t)hs + size == s_raw_len && (ss == 256 || ss == 512 || ss == 1024) &&
		    spt >= 1 && spt <= 26 && (heads == 1 || heads == 2) && cyls >= 1 && cyls <= 82 && spt * heads * cyls * ss == size) {
			*fmt = "FDI";
			fd_load_flat(hs, (int)cyls, (int)heads, (int)spt, ss);
			return 1;
		}
	}
	for (i = 0; i < sizeof(geo) / sizeof(geo[0]); i++) {
		if (s_raw_len == geo[i].size) {
			*fmt = (geo[i].size == 1261568) ? "HDM" : "raw";
			fd_load_flat(0, geo[i].cyls, 2, geo[i].spt, geo[i].bps);
			return 1;
		}
	}
	return 0;
}

typedef struct {
	uint32_t bps, spc, res, nfats, root, total, media, fsz, spt, heads;
	int guessed;
} FdBpb;

static int fd_bpb_from(const uint8_t *b, uint32_t secsize, FdBpb *v)
{
	v->bps = rd16(b + 11);
	v->spc = b[13];
	v->res = rd16(b + 14);
	v->nfats = b[16];
	v->root = rd16(b + 17);
	v->total = rd16(b + 19);
	v->media = b[21];
	v->fsz = rd16(b + 22);
	v->spt = rd16(b + 24);
	v->heads = rd16(b + 26);
	if (v->total == 0) {
		v->total = rd32(b + 32);
	}
	v->guessed = 0;
	if (v->bps != secsize || (v->bps != 256 && v->bps != 512 && v->bps != 1024)) return 0;
	if (v->spc == 0 || (v->spc & (v->spc - 1)) != 0 || v->res < 1 || v->nfats < 1 || v->nfats > 2) return 0;
	if (v->root == 0 || v->total == 0 || v->fsz == 0 || v->media < 0xf0) return 0;
	if (v->spt < 1 || v->spt > 26 || v->heads < 1 || v->heads > 2) return 0;
	return 1;
}

/* older disks have no BPB; their layout is fixed by the track format */
static int fd_bpb_guess(uint32_t secsize, FdBpb *v)
{
	static const uint32_t t[][6] = {
		/* bps, spt, spc, root, total, fatsz */
		{ 1024,  8, 1, 192, 1232, 2 },
		{  512, 18, 1, 224, 2880, 9 },
		{  512, 15, 1, 224, 2400, 7 },
		{  512,  9, 2, 112, 1440, 3 },
		{  512,  8, 2, 112, 1280, 2 },
	};
	int spt = 0, i;
	size_t k;

	for (i = 0; i < s_trk_n[2]; i++) {
		const FdSec *s = &s_trk[2 * FD_MAXSEC + i];

		if (s->size == secsize && s->r > spt) spt = s->r;
	}
	for (k = 0; k < sizeof(t) / sizeof(t[0]); k++) {
		const FdSec *f;

		if (t[k][0] != secsize || (int)t[k][1] != spt) continue;
		f = fd_find(0, 2, secsize);
		if (!f || s_raw[f->off] < 0xf0 || s_raw[f->off + 1] != 0xff) return 0;
		v->bps = t[k][0];
		v->spt = t[k][1];
		v->spc = t[k][2];
		v->root = t[k][3];
		v->total = t[k][4];
		v->fsz = t[k][5];
		v->res = 1;
		v->nfats = 2;
		v->heads = 2;
		v->media = s_raw[f->off];
		v->guessed = 1;
		return 1;
	}
	return 0;
}

static void fd_patch(uint32_t voff, uint8_t orig, uint8_t virt)
{
	FdPatch *p;

	if (orig == virt || s_npatch >= (int)(sizeof(s_patch) / sizeof(s_patch[0]))) {
		return;
	}
	p = &s_patch[s_npatch++];
	p->block = voff / 512;
	p->idx = (uint16_t)(voff % 512);
	p->orig = orig;
	p->virt = virt;
}

/* what the host is shown of the boot sector `o` (its first 512 bytes) and of the first byte of each FAT (`fat0`, as
 * the file has them): the BPB counted in 512-byte sectors, and the FATs' media byte matching the BPB's. Fails if
 * the layout does not fit a BPB counted that way. */
static int vol_translate(const uint8_t *o, const FdBpb *v, const uint8_t *fat0)
{
	const uint32_t k = v->bps / 512;
	uint8_t w[512];
	uint32_t f;
	int i;

	if (v->spc * k > 128 || v->res * k > 0xffff || v->fsz * k > 0xffff || v->nfats > 4) {
		return 0;
	}
	memcpy(w, o, 512);
	if (v->guessed) {
		w[0] = 0xeb;
		w[1] = 0x3c;
		w[2] = 0x90;
		w[16] = (uint8_t)v->nfats;
		wr16(w + 17, v->root);
		w[21] = (uint8_t)v->media;
		wr16(w + 26, v->heads);
	}
	wr16(w + 11, 512);
	w[13] = (uint8_t)(v->spc * k);
	wr16(w + 14, v->res * k);
	wr16(w + 22, v->fsz * k);
	wr16(w + 24, v->spt * k);
	wr32(w + 28, 0);		/* shown as a volume on its own, from block 0 */
	if (v->total * k <= 0xffff) {
		wr16(w + 19, v->total * k);
		wr32(w + 32, 0);
	}
	else {
		wr16(w + 19, 0);
		wr32(w + 32, v->total * k);
	}
	w[510] = 0x55;
	w[511] = 0xaa;
	s_npatch = 0;
	for (i = 0; i < 512; i++) {
		fd_patch((uint32_t)i, o[i], w[i]);
	}
	for (f = 0; f < v->nfats; f++) {
		fd_patch((v->res + f * v->fsz) * v->bps, fat0[f], (uint8_t)v->media);
	}
	return 1;
}

static int open_fd(const char *path)
{
	struct stat st;
	uint8_t *raw = NULL;
	const char *fmt = "?", *dot;
	FdBpb v;
	const FdSec *boot;
	int ok = 0, d88_ext;
	uint32_t lba;

	memset(&v, 0, sizeof(v));
	if (stat(path, &st) != 0 || st.st_size < 0x2b0 || st.st_size > 4 * 1024 * 1024) {
		snprintf(s_status, sizeof(s_status), "Not a floppy image.");
		return 0;
	}
	s_raw_len = (uint32_t)st.st_size;
	raw = (uint8_t *)malloc(s_raw_len);
	s_trk = (FdSec *)calloc(FD_TRACKS * FD_MAXSEC, sizeof(FdSec));
	memset(s_trk_n, 0, sizeof(s_trk_n));
	if (!raw || !s_trk) {
		snprintf(s_status, sizeof(s_status), "Out of memory.");
		goto done;
	}
	if (!read_at(0, raw, s_raw_len)) {
		snprintf(s_status, sizeof(s_status), "The image cannot be read.");
		goto done;
	}
	s_raw = raw;
	dot = strrchr(path, '.');
	d88_ext = dot && (!strcasecmp(dot, ".d88") || !strcasecmp(dot, ".d98") || !strcasecmp(dot, ".88d"));
	if (!memcmp(raw, "T98FDDIMAGE.R0", 14)) {
		fmt = "NFD r0";
		fd_load_nfd0();
	}
	else if (!memcmp(raw, "T98FDDIMAGE.R1", 14)) {
		fmt = "NFD r1";
		if (!fd_load_nfd1()) {
			snprintf(s_status, sizeof(s_status), "The NFD track table is damaged.");
			goto done;
		}
	}
	else if (d88_ext || rd32(raw + 0x1c) == s_raw_len) {
		fmt = "D88";
		fd_load_d88();
	}
	else if (!fd_load_raw(&fmt)) {
		snprintf(s_status, sizeof(s_status), "Unknown floppy image format.");
		goto done;
	}

	boot = fd_find(0, 1, 0);
	if (!boot) {
		snprintf(s_status, sizeof(s_status), "%s: no boot sector.", fmt);
		goto done;
	}
	if (!fd_bpb_from(raw + boot->off, boot->size, &v) && !fd_bpb_guess(boot->size, &v)) {
		snprintf(s_status, sizeof(s_status), "%s: not a DOS disk.", fmt);
		goto done;
	}
	/* logical sector -> where it is in the file */
	s_fd_map = (uint32_t *)malloc(v.total * sizeof(uint32_t));
	if (!s_fd_map) {
		snprintf(s_status, sizeof(s_status), "Out of memory.");
		goto done;
	}
	for (lba = 0; lba < v.total; lba++) {
		const uint32_t t = lba / v.spt;
		const int track = (int)((t / v.heads) * 2 + t % v.heads);
		const FdSec *s = fd_find(track, (int)(lba % v.spt) + 1, v.bps);

		s_fd_map[lba] = s ? s->off : FD_MISSING;
	}
	{
		/* the FATs and the root directory must all be there; a file's data may sit on a track the disk never had
		 * formatted */
		const uint32_t sys = v.res + v.nfats * v.fsz + (v.root * 32 + v.bps - 1) / v.bps;
		uint32_t i;

		if (sys >= v.total) {
			snprintf(s_status, sizeof(s_status), "%s: the FAT layout is not valid.", fmt);
			goto done;
		}
		for (i = 0; i < sys; i++) {
			if (s_fd_map[i] == FD_MISSING) {
				snprintf(s_status, sizeof(s_status), "%s: FAT or directory sectors are missing.", fmt);
				goto done;
			}
		}
	}
	if (v.bps < 512) {
		snprintf(s_status, sizeof(s_status), "%s: %u-byte sectors are not supported.", fmt, (unsigned)v.bps);
		goto done;
	}
	{
		uint8_t fat0[4];
		uint32_t f;

		for (f = 0; f < v.nfats; f++) {
			const uint32_t voff = (v.res + f * v.fsz) * v.bps;

			fat0[f] = raw[s_fd_map[voff / v.bps] + voff % v.bps];
		}
		if (!vol_translate(raw + boot->off, &v, fat0)) {
			snprintf(s_status, sizeof(s_status), "%s: the layout cannot be shown in 512-byte sectors.", fmt);
			goto done;
		}
	}
	s_is_fd = 1;
	s_fd_bps = v.bps;
	s_fd_secs = v.total;
	s_vol_off = 0;
	s_blk_size = 512;
	/* One block more than the disk has. A device exactly the size of a standard floppy (1.44MB, 720KB, ...) is
	 * handed by Windows to its USB floppy driver, which asks for the flexible disk mode page and never mounts the
	 * volume; any other size is an ordinary disk. The extra block reads as zeros and refuses writes. */
	s_blk_count = v.total * (v.bps / 512) + 1;
	snprintf(s_status, sizeof(s_status), "%s, %u-byte sectors%s", fmt, (unsigned)v.bps, v.guessed ? ", no BPB" : "");
	ilog("usb image: %s: %u sectors of %u bytes, %d bytes adjusted\n", fmt, (unsigned)v.total, (unsigned)v.bps, s_npatch);
	ok = 1;
done:
	free(raw);
	free(s_trk);
	s_raw = NULL;
	s_trk = NULL;
	if (!ok) {
		free(s_fd_map);
		s_fd_map = NULL;
	}
	return ok;
}

/* where 512-byte block `b` is in the file, or BLK_MISSING: a floppy through its sector table, a hard disk volume
 * (s_fd_map NULL) one run from s_vol_off */
#define BLK_MISSING	UINT64_MAX
static uint64_t fd_block_off(uint32_t b)
{
	const uint64_t voff = (uint64_t)b * 512;
	const uint32_t sec = (uint32_t)(voff / s_fd_bps);

	if (sec >= s_fd_secs) {
		return BLK_MISSING;
	}
	if (!s_fd_map) {
		return s_vol_off + voff;
	}
	if (s_fd_map[sec] == FD_MISSING) {
		return BLK_MISSING;
	}
	return s_fd_map[sec] + (uint32_t)(voff % s_fd_bps);
}

static int fd_patched(uint32_t lba, uint32_t bytes)
{
	int i;

	for (i = 0; i < s_npatch; i++) {
		if (s_patch[i].block >= lba && (uint64_t)(s_patch[i].block - lba) * 512 < bytes) {
			return 1;
		}
	}
	return 0;
}

static int fd_read(uint32_t lba, uint8_t *buf, uint32_t bytes)
{
	/* a hard disk volume is read in one go */
	const int whole = !s_fd_map && fd_block_off(lba + (bytes - 1) / 512) != BLK_MISSING;
	uint32_t done;
	int i;

	if (whole && !read_at(s_vol_off + (uint64_t)lba * 512, buf, bytes)) {
		return 0;
	}
	for (done = 0; done < bytes; done += 512) {
		const uint32_t b = lba + done / 512, n = (bytes - done < 512) ? bytes - done : 512;

		if (!whole) {
			const uint64_t off = fd_block_off(b);

			if (off == BLK_MISSING) {
				memset(buf + done, 0, n);		/* a track the disk never had formatted */
			}
			else if (!read_at(off, buf + done, n)) {
				return 0;
			}
		}
		for (i = 0; i < s_npatch; i++) {
			const FdPatch *p = &s_patch[i];

			if (p->block == b && p->idx < n && buf[done + p->idx] == p->orig) {
				buf[done + p->idx] = p->virt;
			}
		}
	}
	return 1;
}

static int fd_write(uint32_t lba, const uint8_t *buf, uint32_t bytes)
{
	uint8_t tmp[512];
	uint32_t done;
	int i;

	if (!s_fd_map && !fd_patched(lba, bytes) && fd_block_off(lba + (bytes - 1) / 512) != BLK_MISSING) {
		return write_at(s_vol_off + (uint64_t)lba * 512, buf, bytes);
	}
	for (done = 0; done < bytes; done += 512) {
		const uint32_t b = lba + done / 512, n = (bytes - done < 512) ? bytes - done : 512;
		const uint64_t off = fd_block_off(b);

		if (off == BLK_MISSING) {
			return 0;
		}
		memcpy(tmp, buf + done, n);
		for (i = 0; i < s_npatch; i++) {
			const FdPatch *p = &s_patch[i];

			if (p->block == b && p->idx < n && tmp[p->idx] == p->virt) {
				tmp[p->idx] = p->orig;
			}
		}
		if (!write_at(off, tmp, n)) {
			return 0;
		}
	}
	return 1;
}

/* ---- hard disk images ---- */
/* is this a FAT boot sector? (not the 0x55AA at its end: a PC/AT convention PC-98 DOS does not keep) */
static int bpb_looks_sane(const uint8_t *sec, uint32_t *out_bps, uint32_t *out_total)
{
	const uint32_t bps = rd16(sec + 11);
	const uint8_t spc = sec[13];
	uint32_t total;

	if (bps != 512 && bps != 1024 && bps != 2048 && bps != 4096) return 0;
	if (spc == 0 || (spc & (spc - 1)) != 0 || spc > 128) return 0;
	if (rd16(sec + 14) == 0) return 0;			/* reserved sectors: never zero on FAT */
	if (sec[16] == 0 || sec[16] > 4) return 0;		/* number of FATs */
	if (sec[21] < 0xf0) return 0;				/* media descriptor */
	total = rd16(sec + 19);
	if (total == 0) {
		total = rd32(sec + 32);
	}
	if (total == 0) return 0;
	*out_bps = bps;
	*out_total = total;
	return 1;
}

/* one candidate volume start (byte offset in the file): a BPB, and the first FAT entry repeating the media byte
 * followed by FF FF - which a run of bytes merely looking like a BPB will not also have */
static int try_volume(uint64_t off, const char *what)
{
	uint8_t sec[512], fat[512];
	uint32_t bps = 0, total = 0, reserved;

	if (!read_at(off, sec, sizeof(sec)) || !bpb_looks_sane(sec, &bps, &total)) {
		return 0;
	}
	reserved = rd16(sec + 14);
	if (!read_at(off + (uint64_t)reserved * bps, fat, sizeof(fat))) {
		return 0;
	}
	if (fat[0] < 0xf0 || fat[1] != 0xff || fat[2] != 0xff) {
		ilog("usb image: %s: a BPB (%u-byte sectors, %u reserved) but the first FAT entry is %02x %02x %02x\n", what,
		     (unsigned)bps, (unsigned)reserved, fat[0], fat[1], fat[2]);
		return 0;
	}
	s_vol_off = off;
	s_blk_size = bps;
	s_blk_count = total;
	ilog("usb image: %s -> FAT volume, %u sectors of %u bytes\n", what, (unsigned)total, (unsigned)bps);
	return 1;
}

/* a hard disk volume shown the way a floppy is, when it needs to be: 1024-byte logical sectors, or FATs whose
 * media byte differs from the BPB's. FAT32 has no 16-bit FAT size and is left as it is. */
static void nhd_translate(void)
{
	uint8_t sec[512], fat0[4];
	FdBpb v;
	int mismatch = 0;
	uint32_t f;

	if (!read_at(s_vol_off, sec, sizeof(sec))) {
		return;
	}
	memset(&v, 0, sizeof(v));
	v.bps = s_blk_size;
	v.spc = sec[13];
	v.res = rd16(sec + 14);
	v.nfats = sec[16];
	v.root = rd16(sec + 17);
	v.media = sec[21];
	v.fsz = rd16(sec + 22);
	v.spt = rd16(sec + 24);
	v.heads = rd16(sec + 26);
	v.total = s_blk_count;
	if (v.fsz == 0 || v.nfats == 0 || v.nfats > 4) {
		return;
	}
	for (f = 0; f < v.nfats; f++) {
		if (!read_at(s_vol_off + (uint64_t)(v.res + f * v.fsz) * v.bps, &fat0[f], 1)) {
			return;
		}
		mismatch |= (fat0[f] != v.media);
	}
	if (v.bps == 512 && !mismatch) {
		return;
	}
	if (!vol_translate(sec, &v, fat0)) {
		s_npatch = 0;
		ilog("usb image: the layout cannot be shown in 512-byte sectors; left at %u\n", (unsigned)v.bps);
		return;
	}
	s_is_fd = 1;
	s_fd_map = NULL;
	s_fd_bps = v.bps;
	s_fd_secs = v.total;
	s_blk_size = 512;
	s_blk_count = v.total * (v.bps / 512);
}

static int open_hd(void)
{
	uint8_t hdr[512], ptbl[512];
	uint32_t headersize, cylinders, per_cyl, c;
	uint16_t surfaces, sectors, secsize;
	int i;

	if (!read_at(0, hdr, sizeof(hdr)) || memcmp(hdr, "T98HDDIMAGE.R0", 14) != 0) {
		snprintf(s_status, sizeof(s_status), "Not an NHD hard disk image.");
		return 0;
	}
	headersize = rd32(hdr + 272);
	cylinders = rd32(hdr + 276);
	surfaces = rd16(hdr + 280);
	sectors = rd16(hdr + 282);
	secsize = rd16(hdr + 284);
	ilog("usb image: NHD header %u, C/H/S %u/%u/%u, %u-byte sectors\n", (unsigned)headersize, (unsigned)cylinders,
	     (unsigned)surfaces, (unsigned)sectors, (unsigned)secsize);
	if (!headersize || !cylinders || !surfaces || !sectors || !secsize) {
		snprintf(s_status, sizeof(s_status), "The NHD header is not usable.");
		return 0;
	}
	/* the PC-98 partition table, at disk sector 1. An entry: 0 mid, 1 sid, 4 ipl sector, 5 ipl head, 6-7 ipl
	 * cylinder, 8 sector, 9 head, 10-11 cylinder, 12 end sector, 13 end head, 14-15 end cylinder, 16-31 name */
	memset(ptbl, 0, sizeof(ptbl));
	if (read_at((uint64_t)headersize + secsize, ptbl, sizeof(ptbl))) {
		for (i = 0; i < 16; i++) {
			const uint8_t *e = ptbl + i * 32;
			const uint8_t sid = e[1], s_sct = e[8], s_hd = e[9];
			const uint16_t s_cyl = rd16(e + 10), e_cyl = rd16(e + 14);
			uint64_t lba;
			char what[48];

			if (sid == 0 && s_cyl == 0 && e_cyl == 0) {
				continue;
			}
			if (s_cyl >= cylinders || s_hd >= surfaces || s_sct >= sectors) {
				continue;
			}
			lba = ((uint64_t)s_cyl * surfaces + s_hd) * sectors + s_sct;
			snprintf(what, sizeof(what), "partition %d", i);
			if (try_volume((uint64_t)headersize + lba * secsize, what)) {
				snprintf(s_status, sizeof(s_status), "Partition %d, %u-byte sectors", i, (unsigned)s_blk_size);
				goto found;
			}
		}
	}
	/* a bare volume with no partition table */
	if (try_volume(headersize, "sector 0")) {
		snprintf(s_status, sizeof(s_status), "No partitions, %u-byte sectors", (unsigned)s_blk_size);
		goto found;
	}
	/* the table did not lead to a volume: a DOS partition starts on a cylinder boundary, and there are only so
	 * many of those */
	per_cyl = (uint32_t)surfaces * sectors;
	for (c = 0; c < cylinders; c++) {
		if (try_volume((uint64_t)headersize + (uint64_t)c * per_cyl * secsize, "a cylinder boundary")) {
			snprintf(s_status, sizeof(s_status), "Cylinder %u, %u-byte sectors", (unsigned)c, (unsigned)s_blk_size);
			goto found;
		}
	}
	snprintf(s_status, sizeof(s_status), "There is no DOS volume in the image.");
	return 0;
found:
	nhd_translate();
	return 1;
}

int usb_image_open(const char *path, int hard_disk)
{
	usb_image_close();
	s_fp = fopen(path, "r+b");
	s_ro = 0;
	if (s_fp == NULL) {
		s_fp = fopen(path, "rb");		/* read-only is still worth having */
		s_ro = 1;
	}
	if (s_fp == NULL) {
		snprintf(s_status, sizeof(s_status), "The image cannot be opened.");
		return 0;
	}
	ilog("usb image: opened %s%s\n", path, s_ro ? " (read only)" : "");
	if (hard_disk ? open_hd() : open_fd(path)) {
		return 1;
	}
	ilog("usb image: %s\n", s_status);
	usb_image_close();
	return 0;
}

void usb_image_close(void)
{
	if (s_fp) {
		fflush(s_fp);
		fsync(fileno(s_fp));
		fclose(s_fp);
		s_fp = NULL;
	}
	free(s_fd_map);
	s_fd_map = NULL;
	s_is_fd = 0;
	s_npatch = 0;
	s_vol_off = 0;
	s_blk_size = 512;
	s_blk_count = 0;
}

const char *usb_image_status(void) { return s_status; }
uint32_t usb_image_blocks(void) { return s_blk_count; }
uint32_t usb_image_block_size(void) { return s_blk_size; }
int usb_image_read_only(void) { return s_ro; }

int usb_image_read(uint32_t lba, void *buf, uint32_t bytes)
{
	if (s_fp == NULL) {
		return 0;
	}
	if (s_is_fd) {
		return fd_read(lba, (uint8_t *)buf, bytes);
	}
	return read_at(s_vol_off + (uint64_t)lba * s_blk_size, buf, bytes);
}

int usb_image_write(uint32_t lba, const void *buf, uint32_t bytes)
{
	if (s_fp == NULL) {
		return 0;
	}
	if (s_is_fd) {
		return fd_write(lba, (const uint8_t *)buf, bytes);
	}
	return write_at(s_vol_off + (uint64_t)lba * s_blk_size, buf, bytes);
}

void usb_image_flush(void)
{
	if (s_fp) {
		fflush(s_fp);
		fsync(fileno(s_fp));
	}
}
