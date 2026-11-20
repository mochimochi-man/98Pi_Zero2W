/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * tap_replay.c - Symphony without the machine, on what a game really played: the records written on the board with
 * PC98_SYM_DUMP=file (symphony.c), played again through the arranger, the sampler and the hall into a WAV file.
 *   tap_replay SYMPHONY.BNK records.bin out.wav [from_s [reset_s]]
 * from_s: begin that far in (as if Symphony were chosen there); reset_s: start again there (as when it is chosen
 * again in the window). A record whose pad is 1 marks where the machine stood still: Symphony is given nothing for
 * a second there. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <score_tap.h>
#include "../../app/symphony/symphony.h"
#include "../../app/symphony/sym_bank.h"

#define RATE	48000

static TapFrame *s_rec;
static long s_n, s_at;			/* records, the next to hand out */
static double s_made;			/* records the "chips" have written by now (fractional) */
static long s_still;			/* output frames still to give nothing for */

UINT score_tap_rate(void) { return 22050; }
void score_tap_skip(void) { if (s_at < (long)s_made) s_at = (long)s_made; }

UINT score_tap_read(TapFrame *out, UINT max)
{
	UINT n = 0;

	while (n < max && s_at < s_n && s_at < (long)s_made && s_still <= 0) {
		if (s_rec[s_at].pad == 1) {
			s_at++;
			s_still = RATE;		/* a second of nothing */
			break;
		}
		out[n++] = s_rec[s_at++];
	}
	return n;
}

static void put32(FILE *f, UINT32 v) { fputc(v & 255, f); fputc((v >> 8) & 255, f); fputc((v >> 16) & 255, f); fputc(v >> 24, f); }

int main(int argc, char **argv)
{
	static int16_t blk[2 * 960];
	const double per = 22050.0 / 64.0 / RATE;	/* records per output frame */
	double from = argc > 4 ? atof(argv[4]) : 0.0, reset_at = argc > 5 ? atof(argv[5]) : -1.0;
	long total, done = 0;
	FILE *f;

	if (argc < 4) {
		fputs("tap_replay SYMPHONY.BNK records.bin out.wav [from_s [reset_s]]\n", stderr);
		return 2;
	}
	f = fopen(argv[2], "rb");
	if (f == NULL) return 1;
	fseek(f, 0, SEEK_END);
	s_n = ftell(f) / (long)sizeof(TapFrame);
	fseek(f, 0, SEEK_SET);
	s_rec = (TapFrame *)malloc((size_t)s_n * sizeof(TapFrame));
	if (s_rec == NULL || fread(s_rec, sizeof(TapFrame), (size_t)s_n, f) != (size_t)s_n) return 1;
	fclose(f);
	if (symphony_open(argv[1], RATE) != 0) {
		fprintf(stderr, "cannot open %s\n", argv[1]);
		return 1;
	}
	sym_bank_preload();
	s_made = s_at = (long)(from * 22050.0 / 64.0);
	symphony_reset();
	total = (long)((double)(s_n - s_at) / per) + 3 * RATE;
	f = fopen(argv[3], "wb");
	if (f == NULL) return 1;
	fwrite("RIFF", 1, 4, f); put32(f, (UINT32)(36 + total * 4)); fwrite("WAVEfmt ", 1, 8, f); put32(f, 16);
	fputc(1, f); fputc(0, f); fputc(2, f); fputc(0, f); put32(f, RATE); put32(f, RATE * 4); fputc(4, f); fputc(0, f);
	fputc(16, f); fputc(0, f); fwrite("data", 1, 4, f); put32(f, (UINT32)(total * 4));
	while (done < total) {
		const int n = (total - done) < 960 ? (int)(total - done) : 960;

		if (reset_at >= 0.0 && (double)s_at * 64.0 / 22050.0 >= reset_at) {
			reset_at = -1.0;
			symphony_reset();
		}
		if (s_still > 0) {
			s_still -= n;
		}
		else {
			s_made += per * n;
		}
		memset(blk, 0, sizeof(blk));
		symphony_render(blk, n, 100);
		fwrite(blk, 4, (size_t)n, f);
		done += n;
	}
	fclose(f);
	return 0;
}
