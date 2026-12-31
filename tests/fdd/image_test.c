/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * image_test.c - an HDM image of a real drive (fdd_image.c) on simulated drives: the file is the disk byte for byte,
 * no track read for it stays in the drives' cache, a 1.44 MB disk is refused, and a stop or a missing disk leaves no
 * file. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "fdd_drive.h"
#include "fdd_image.h"
#include "pal.h"

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); s_fail++; } } while (0)

static const char *s_dir;

static char *make_image(const char *name, int cyls, int spt, int ncode)
{
	static char path[2][512];
	static int n;
	char *p = path[n++ % 2];
	const size_t len = 128u << ncode;
	FILE *f;
	long i, all = (long)cyls * 2 * spt * (long)len;

	snprintf(p, 512, "%s/%s", s_dir, name);
	f = fopen(p, "wb");
	for (i = 0; i < all; i++) {
		fputc((int)((i * 2654435761u) >> 13) & 0xff, f);
	}
	fclose(f);
	return p;
}

static int run(int pdrv, const char *path, int cancel_at, fdd_image_t *st)
{
	if (!fdd_image_start(pdrv, path)) {
		return 0;
	}
	if (cancel_at == 0) {
		fdd_image_cancel();
	}
	do {
		usleep(20000);
		fdd_image_poll(st);
		if (cancel_at >= 0 && st->cyl >= cancel_at) {
			fdd_image_cancel();
		}
	} while (st->state == FDI_RUN);
	fdd_image_end();
	return 1;
}

static int same_file(const char *a, const char *b)
{
	FILE *f = fopen(a, "rb"), *g = fopen(b, "rb");
	int c, d, same = f && g;

	while (same) {
		c = fgetc(f);
		d = fgetc(g);
		same = c == d;
		if (c == EOF) break;
	}
	if (f) fclose(f);
	if (g) fclose(g);
	return same;
}

int main(int argc, char **argv)
{
	static fdr_trackinfo_t t;
	char out[512];
	const char *a, *b;
	fdd_image_t st;
	int c, h, cached = 0;

	s_dir = argc > 1 ? argv[1] : "/tmp";
	pal_set_root(s_dir);
	a = make_image("img_a.hdm", 77, 8, 3);		/* 1.25 MB */
	b = make_image("img_b.img", 80, 18, 2);		/* 1.44 MB */
	CHECK(fdd_hw_sim_insert(0, a, 0) == 0, "insert a");
	CHECK(fdd_hw_sim_insert(1, b, 0) == 0, "insert b");
	fdd_hw_sim_set_latency(60, 15);
	CHECK(fdr_start(&fdd_hw_sim) == 1, "start");
	fdr_wait_idle();
	CHECK(fdr_count() == 2, "%d drives", fdr_count());

	/* drive 1: the whole disk */
	snprintf(out, sizeof(out), "%s/OUT_A.HDM", s_dir);
	remove(out);
	CHECK(run(1, "/OUT_A.HDM", -1, &st), "start A");
	CHECK(st.state == FDI_DONE && st.cyl == 77 && st.bad == 0, "A: state %d, %d cylinders, %d bad", st.state, st.cyl, st.bad);
	CHECK(same_file(a, out), "A: the image is not the disk");
	printf("drive 1: state %d, %d cylinders, %d bad, same %d\n", st.state, st.cyl, st.bad, same_file(a, out));
	/* none of its tracks stayed: each is read again from the disk */
	for (c = 0; c < 77; c++) {
		for (h = 0; h < 2; h++) {
			if (fdr_track(0, c, h, FDR_RPM360, &t) != FDR_NOTREADY) cached++;
		}
	}
	fdr_wait_idle();
	CHECK(cached == 0, "%d tracks stayed in the cache", cached);
	printf("tracks kept in the cache after it: %d\n", cached);

	/* drive 2: a 1.44 MB disk is not an HDM */
	snprintf(out, sizeof(out), "%s/OUT_B.HDM", s_dir);
	remove(out);
	CHECK(run(2, "/OUT_B.HDM", -1, &st), "start B");
	CHECK(st.state == FDI_NOT_HDM && access(out, F_OK) != 0, "B: state %d, file %d", st.state, access(out, F_OK) == 0);
	printf("drive 2 (1.44 MB): state %d, file left %d\n", st.state, access(out, F_OK) == 0);

	/* stopped part way: no file */
	snprintf(out, sizeof(out), "%s/OUT_C.HDM", s_dir);
	remove(out);
	CHECK(run(1, "/OUT_C.HDM", 0, &st), "start C");
	CHECK(st.state == FDI_CANCELED && access(out, F_OK) != 0, "C: state %d, file %d", st.state, access(out, F_OK) == 0);
	printf("stopped: state %d at cylinder %d, file left %d\n", st.state, st.cyl, access(out, F_OK) == 0);

	/* no disk */
	fdd_hw_sim_eject(0);
	fdr_forget(0);
	snprintf(out, sizeof(out), "%s/OUT_D.HDM", s_dir);
	remove(out);
	CHECK(run(1, "/OUT_D.HDM", -1, &st), "start D");
	CHECK(st.state == FDI_NODISK && access(out, F_OK) != 0, "D: state %d, file %d", st.state, access(out, F_OK) == 0);
	printf("no disk: state %d, file left %d\n", st.state, access(out, F_OK) == 0);

	fdr_stop();
	printf(s_fail ? "image_test: %d FAILED\n" : "image_test: ok\n", s_fail);
	return s_fail != 0;
}
