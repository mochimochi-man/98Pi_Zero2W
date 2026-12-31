/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * drive_sim.c - the drive manager (fdd_drive.c) on two simulated drives (fdd_hw_sim.c): the drives are found, every
 * track reads back as the image it was made from, written sectors land on the disk (checked by decoding the simulated
 * disk itself), a format makes the track it asked for, a write-protected disk is not written, an ejected disk is seen,
 * and the place of a sector write holds with the board's delay and jitter. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "fdd_drive.h"

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); s_fail++; } } while (0)

static const char *s_dir;

static uint8_t pattern(int c, int h, int r, size_t i)
{
	return (uint8_t)(c * 3 + h * 101 + r * 7 + i * 13 + (i >> 8));
}

static char *make_image(const char *name, int cyls, int spt, int ncode)
{
	static char path[3][512];
	static int n;
	char *p = path[n++ % 3];
	const size_t len = 128u << ncode;
	FILE *f;
	int c, h, r;
	size_t i;

	snprintf(p, 512, "%s/%s", s_dir, name);
	f = fopen(p, "wb");
	for (c = 0; c < cyls; c++) {
		for (h = 0; h < 2; h++) {
			for (r = 1; r <= spt; r++) {
				for (i = 0; i < len; i++) {
					fputc(pattern(c, h, r, i), f);
				}
			}
		}
	}
	fclose(f);
	return p;
}

/* the machine's way: ask until it is there */
static int get_track(int drv, int cyl, int head, int rot, fdr_trackinfo_t *t)
{
	int r, n = 0;

	while ((r = fdr_track(drv, cyl, head, rot, t)) == FDR_NOTREADY && n++ < 20000) {
		usleep(200);
	}
	return r;
}

static int find(const fdr_trackinfo_t *t, int r)
{
	int k;

	for (k = 0; k < t->nsec; k++) {
		if (t->sec[k].r == r) return k;
	}
	return -1;
}

static long file_cmp_sector(const char *path, int spt, int ncode, int c, int h, int r, const uint8_t *want)
{
	const size_t len = 128u << ncode;
	uint8_t *buf = malloc(len);
	FILE *f = fopen(path, "rb");
	long diff = -1;

	if (f && buf) {
		fseek(f, (long)(((size_t)(c * 2 + h) * (size_t)spt + (size_t)(r - 1)) * len), SEEK_SET);
		if (fread(buf, 1, len, f) == len) diff = memcmp(buf, want, len) != 0;
	}
	if (f) fclose(f);
	free(buf);
	return diff;
}

int main(int argc, char **argv)
{
	static fdr_trackinfo_t t;
	static uint8_t buf[16384], nw[3][1024];
	char saved[512];
	const char *a, *b;
	int c, h, k, bad = 0, i;

	s_dir = argc > 1 ? argv[1] : "/tmp";
	a = make_image("sim_a.hdm", 77, 8, 3);		/* 1.25 MB, 360 rpm */
	b = make_image("sim_b.img", 80, 18, 2);		/* 1.44 MB, 300 rpm */
	CHECK(fdd_hw_sim_insert(0, a, 0) == 0, "insert a");
	CHECK(fdd_hw_sim_insert(1, b, 0) == 0, "insert b");
	fdd_hw_sim_set_latency(60, 15);

	CHECK(fdr_start(&fdd_hw_sim) == 1, "start");
	fdr_wait_idle();
	CHECK(fdr_count() == 2, "%d drives found", fdr_count());
	printf("drives: %d (%s, %s)\n", fdr_count(), fdr_line_name(0), fdr_line_name(1));

	/* every track of drive 1 at 360 rpm */
	for (c = 0; c < 77; c++) {
		for (h = 0; h < 2; h++) {
			int r = get_track(0, c, h, FDR_RPM360, &t);

			CHECK(r == FDR_OK && t.nsec == 8, "A C%d H%d: r %d, %d sectors", c, h, r, t.nsec);
			for (k = 0; r == FDR_OK && k < t.nsec; k++) {
				const fx_sector_t *s = &t.sec[k];
				size_t j;

				fdr_sector_data(0, c, h, k, buf, sizeof(buf));
				for (j = 0; j < 1024 && s->data_ok; j++) {
					if (buf[j] != pattern(c, h, s->r, j)) break;
				}
				if (!s->data_ok || j < 1024 || s->c != c || s->h != h) bad++;
			}
		}
	}
	CHECK(bad == 0, "A: %d sectors wrong", bad);
	printf("drive 1: 154 tracks read, %d sectors wrong\n", bad);

	/* drive 2, 1.44 MB at 300 rpm, a few tracks */
	bad = 0;
	for (c = 0; c < 80; c += 13) {
		int r = get_track(1, c, 1, FDR_RPM300, &t);

		CHECK(r == FDR_OK && t.nsec == 18, "B C%d: r %d, %d sectors", c, r, t.nsec);
		for (k = 0; k < t.nsec; k++) bad += !t.sec[k].data_ok;
	}
	CHECK(bad == 0, "B: %d bad sectors", bad);

	/* three sector writes on one track, then the disk itself is decoded */
	get_track(0, 5, 1, FDR_RPM360, &t);
	for (i = 0; i < 3; i++) {
		const int r = (i == 0) ? 1 : (i == 1) ? 5 : 8;

		for (k = 0; k < 1024; k++) nw[i][k] = (uint8_t)(0xa5 ^ k ^ (r << 4));
		CHECK(fdr_write_sector(0, 5, 1, find(&t, r), nw[i], 1024, 0) == FDR_OK, "write R%d", r);
	}
	fdr_track(0, 5, 1, FDR_RPM360, &t);
	fdr_sector_data(0, 5, 1, find(&t, 5), buf, sizeof(buf));
	CHECK(!memcmp(buf, nw[1], 1024), "the cache does not show the write at once");
	fdr_wait_idle();
	snprintf(saved, sizeof(saved), "%s/sim_a_saved.hdm", s_dir);
	CHECK(fdd_hw_sim_save(0, saved) == 0, "save: bad sectors on the disk");
	CHECK(file_cmp_sector(saved, 8, 3, 5, 1, 1, nw[0]) == 0, "R1 not on the disk");
	CHECK(file_cmp_sector(saved, 8, 3, 5, 1, 5, nw[1]) == 0, "R5 not on the disk");
	CHECK(file_cmp_sector(saved, 8, 3, 5, 1, 8, nw[2]) == 0, "R8 not on the disk");
	{
		uint8_t ref[1024];

		for (k = 0; k < 1024; k++) ref[k] = pattern(5, 1, 3, (size_t)k);
		CHECK(file_cmp_sector(saved, 8, 3, 5, 1, 3, ref) == 0, "R3 (not written) changed");
		for (k = 0; k < 1024; k++) ref[k] = pattern(5, 0, 1, (size_t)k);
		CHECK(file_cmp_sector(saved, 8, 3, 5, 0, 1, ref) == 0, "the other side changed");
	}
	printf("drive 1: 3 sectors written on C5 H1 and found on the disk\n");

	/* the same sector twice before it reaches the disk (DOS writes a FAT sector, then again): the disk gets the second */
	get_track(0, 6, 0, FDR_RPM360, &t);
	for (k = 0; k < 1024; k++) buf[k] = (uint8_t)(k * 3 + 1);
	CHECK(fdr_write_sector(0, 6, 0, find(&t, 2), buf, 1024, 0) == FDR_OK, "C6 R2 first write");
	CHECK(fdr_write_sector(0, 6, 0, find(&t, 2), nw[2], 1024, 0) == FDR_OK, "C6 R2 second write");
	fdr_wait_idle();
	CHECK(fdd_hw_sim_save(0, saved) == 0, "save after the double write");
	CHECK(file_cmp_sector(saved, 8, 3, 6, 0, 2, nw[2]) == 0, "C6 R2: not the second write on the disk");

	/* a deleted-data write */
	get_track(0, 20, 0, FDR_RPM360, &t);
	CHECK(fdr_write_sector(0, 20, 0, find(&t, 4), nw[0], 1024, 1) == FDR_OK, "deleted write");
	fdr_wait_idle();
	fdr_forget(0);
	get_track(0, 20, 0, FDR_RPM360, &t);
	k = find(&t, 4);
	CHECK(k >= 0 && t.sec[k].deleted && t.sec[k].data_ok, "deleted mark not read back");

	/* with a larger delay and jitter (the same for reads and writes, as on the board) */
	fdd_hw_sim_set_latency(150, 60);
	fdr_forget(0);
	get_track(0, 40, 0, FDR_RPM360, &t);
	for (i = 1; i <= 8; i++) {
		for (k = 0; k < 1024; k++) buf[k] = (uint8_t)(i * 31 + k);
		CHECK(fdr_write_sector(0, 40, 0, find(&t, i), buf, 1024, 0) == FDR_OK, "write C40 R%d", i);
	}
	fdr_wait_idle();
	fdd_hw_sim_save(0, saved);
	for (i = 1; i <= 8; i++) {
		for (k = 0; k < 1024; k++) buf[k] = (uint8_t)(i * 31 + k);
		CHECK(file_cmp_sector(saved, 8, 3, 40, 0, i, buf) == 0, "C40 R%d with jitter", i);
	}
	fdd_hw_sim_set_latency(60, 15);

	/* format a track: 8 x 1024 filled with E5 */
	{
		fx_fmt_sector_t f[8];

		for (i = 0; i < 8; i++) {
			memset(&f[i], 0, sizeof(f[i]));
			f[i].c = 10;
			f[i].h = 0;
			f[i].r = (uint8_t)(i + 1);
			f[i].n = 3;
			f[i].fill = 0xe5;
		}
		CHECK(fdr_format(0, 10, 0, FDR_RPM360, 0, 0, f, 8, 0) == FDR_OK, "format");
		CHECK(get_track(0, 10, 0, FDR_RPM360, &t) == FDR_OK && t.nsec == 8, "formatted track: %d sectors", t.nsec);
		for (k = 0, bad = 0; k < t.nsec; k++) {
			fdr_sector_data(0, 10, 0, k, buf, sizeof(buf));
			bad += !t.sec[k].data_ok || buf[0] != 0xe5 || buf[1023] != 0xe5;
		}
		CHECK(bad == 0, "formatted track: %d bad", bad);
	}

	/* the PC link's read: fresh from the disk, with the raw capture */
	{
		static uint8_t data[64 * 1024], raw[600 * 1024];
		size_t rl = 0;

		CHECK(fdr_sync_read(0, 0, 0, FDR_RPM360, 1, &t, data, sizeof(data), raw, sizeof(raw), &rl) == FDR_OK, "sync read");
		CHECK(t.nsec == 8 && rl > 150000, "sync read: %d sectors, raw %zu", t.nsec, rl);
		CHECK(fdr_sync_write(0, 0, 0, FDR_RPM360, 0, 0, 2, 3, 0, nw[2], 1024) == FDR_OK, "sync write");
		fdd_hw_sim_save(0, saved);
		CHECK(file_cmp_sector(saved, 8, 3, 0, 0, 2, nw[2]) == 0, "sync write not on the disk");
	}

	/* write protect */
	fdr_wait_idle();
	fdd_hw_sim_insert(1, b, 1);
	fdr_forget(1);
	CHECK(get_track(1, 3, 0, FDR_RPM300, &t) == FDR_OK, "B read after re-insert");
	CHECK(fdr_protected(1), "write protect not seen");
	CHECK(fdr_write_sector(1, 3, 0, 0, buf, 512, 0) == FDR_PROTECT, "a protected disk took a write");

	/* eject: pin 34 goes inactive, the drive manager sees the change, and the next read finds no disk */
	{
		const uint32_t ch = fdr_changes(0);
		int n = 0;

		fdr_wait_idle();
		fdd_hw_sim_eject(0);
		while (fdr_changes(0) == ch && n++ < 200) usleep(10000);
		CHECK(fdr_changes(0) != ch, "eject not seen");
		CHECK(get_track(0, 0, 0, FDR_RPM360, &t) == FDR_NODISK, "read with no disk: not NODISK");
	}
	fdr_stop();
	printf(s_fail ? "drive_sim: %d FAILED\n" : "drive_sim: all passed\n", s_fail);
	return s_fail ? 1 : 0;
}
