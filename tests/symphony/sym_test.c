/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * sym_test.c - unit tests of Symphony's bank, sampler and hall (app/symphony). Builds alone:
 *   gcc -std=gnu11 -O2 -Wall -Wextra -o sym_test tests/symphony/sym_test.c app/symphony/sym_bank.c \
 *       app/symphony/sym_sampler.c app/symphony/sym_hall.c -lm
 *   sym_test [SYMPHONY.BNK] [--wav out.wav]
 * Without a bank, a synthetic one (sines) is made in a temporary file. With one, the bank checks run on it too, and
 * the speed test and the WAV use it; the sampler's measurements always use the synthetic bank (they need sines). */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../../app/symphony/sym_bank.h"
#include "../../app/symphony/sym_sampler.h"
#include "../../app/symphony/sym_hall.h"

#define RATE		48000
#define SRC_RATE	44100
#define BLK		256
#define HALL_CLIP_PROBE	0.8f		/* the hall's soft clip knee */

static int s_fail;

#define CHECK(cond, ...) do { \
	if (cond) { \
		printf("  ok   "); \
	} else { \
		printf("  FAIL "); \
		s_fail++; \
	} \
	printf(__VA_ARGS__); \
	printf("\n"); \
} while (0)

/* ---- the synthetic bank ------------------------------------------------------------------------------------ */
#define SYN_AMP		0.5f
#define SYN_GAIN	(0.1f / (SYN_AMP / 1.41421356f))	/* -20dBFS RMS */
#define SYN_LS		4410
#define SYN_SPAN	(2205 * 4)		/* whole cycles of 220, 440 and 880 Hz at 44.1kHz */
#define SYN_PIZZ_LEN	22050

typedef struct {
	uint8_t *data;
	size_t size;
} Blob;

static void put_zone(SymBankZone *z, uint32_t off, uint32_t len, uint32_t ls, uint32_t le, float root, int dyn, int rr)
{
	memset(z, 0, sizeof(*z));
	z->offset = off;
	z->length = len;
	z->loop_start = ls;
	z->loop_end = le;
	z->rate = SRC_RATE;
	z->root_hz = root;
	z->gain = SYN_GAIN;
	z->dyn = (uint8_t)dyn;
	z->rr = (uint8_t)rr;
}

/* zones: 0 220 p, 1 440 p rr0, 2 440 p rr1, 3 440 f, 4 880 p (inst 0 sustain, looped); 5 660 pizz (inst 1, one-shot) */
static Blob make_bank(void)
{
	static const float roots[5] = {220, 440, 440, 440, 880};
	static const int dyns[5] = {0, 0, 0, 1, 0}, rrs[5] = {0, 0, 1, 0, 0};
	const uint32_t sus_len = SYN_LS + SYN_SPAN + 2000;
	const uint32_t n_inst = 2, n_zone = 6, pcm_samples = 5 * sus_len + SYN_PIZZ_LEN;
	const uint32_t pcm_off = (uint32_t)(sizeof(SymBankHeader) + n_inst * sizeof(SymBankInst) +
					    n_zone * sizeof(SymBankZone));
	Blob b;
	SymBankHeader *h;
	SymBankInst *in;
	SymBankZone *zn;
	int16_t *pcm;
	uint32_t i, k;

	b.size = pcm_off + (size_t)pcm_samples * 2;
	b.data = calloc(1, b.size);
	h = (SymBankHeader *)b.data;
	in = (SymBankInst *)(b.data + sizeof(*h));
	zn = (SymBankZone *)(in + n_inst);
	pcm = (int16_t *)(b.data + pcm_off);
	memcpy(h->magic, "98SYMBK1", 8);
	h->version = 1;
	h->n_inst = n_inst;
	h->n_zone = n_zone;
	h->pcm_offset = pcm_off;
	h->pcm_samples = pcm_samples;
	in[0] = (SymBankInst){0, 0, {0, 0}, 0, 5};
	in[1] = (SymBankInst){1, 2, {0, 0}, 5, 1};
	for (k = 0; k < 5; k++) {
		const uint32_t off = k * sus_len;

		put_zone(&zn[k], off, sus_len, SYN_LS, SYN_LS + SYN_SPAN, roots[k], dyns[k], rrs[k]);
		for (i = 0; i < sus_len; i++) {
			const float att = i < 441 ? (float)i / 441.0f : 1.0f;
			const double ph = 2.0 * M_PI * roots[k] * (double)i / SRC_RATE + (rrs[k] ? 1.0 : 0.0);

			pcm[off + i] = (int16_t)lrintf(32767.0f * SYN_AMP * att * (float)sin(ph));
		}
	}
	put_zone(&zn[5], 5 * sus_len, SYN_PIZZ_LEN, 0, 0, 660.0f, 0, 0);
	for (i = 0; i < SYN_PIZZ_LEN; i++) {
		const float t = (float)i / SRC_RATE;
		const float end = i > SYN_PIZZ_LEN - 441 ? (float)(SYN_PIZZ_LEN - i) / 441.0f : 1.0f;

		pcm[5 * sus_len + i] = (int16_t)lrintf(32767.0f * SYN_AMP * expf(-t / 0.15f) * end *
						       sinf(2.0f * (float)M_PI * 660.0f * t));
	}
	return b;
}

static const char *write_tmp(const Blob *b)
{
	static char path[64];
	FILE *f;

	snprintf(path, sizeof(path), "/tmp/sym_test_%d.bnk", (int)getpid());
	f = fopen(path, "wb");
	if (f == NULL || fwrite(b->data, 1, b->size, f) != b->size) {
		perror(path);
		exit(2);
	}
	fclose(f);
	return path;
}

static int open_blob(const Blob *b)
{
	const char *p = write_tmp(b);
	const int r = sym_bank_open(p);

	unlink(p);
	return r;
}

/* the invariants a bank that opened must keep */
static int bank_sane(void)
{
	const int16_t *pcm = sym_bank_pcm();
	const SymBankZone *z;
	int i, n = 0;

	for (i = 0; (z = sym_bank_zone(i)) != NULL; i++) {
		if (z->length == 0 || (z->loop_end && (z->loop_start >= z->loop_end || z->loop_end > z->length))) {
			return 0;
		}
		n += pcm[z->offset] != 12345 ? 0 : 1;	/* reads the first and the last sample of every zone */
		n += pcm[z->offset + z->length - 1] != 12345 ? 0 : 1;
	}
	return n >= 0;
}

static void test_bank_synthetic(void)
{
	Blob b = make_bank(), c;
	SymBankHeader *h;
	SymBankInst *in;
	SymBankZone *zn;
	int i, opened = 0;

	printf("[bank: synthetic]\n");
	CHECK(open_blob(&b) == 0 && sym_bank_ready(), "opens");
	CHECK(sym_bank_has(0, 0) == 5 && sym_bank_has(1, 2) == 1 && sym_bank_has(0, 1) == 0 && sym_bank_has(7, 0) == 0,
	      "has: %d %d %d %d", sym_bank_has(0, 0), sym_bank_has(1, 2), sym_bank_has(0, 1), sym_bank_has(7, 0));
	CHECK(sym_bank_find(0, 0, 450, 0, 0) == 1 && sym_bank_find(0, 0, 450, 0, 1) == 2 &&
	      sym_bank_find(0, 0, 450, 0, 2) == 1 && sym_bank_find(0, 0, 450, 0, -1) == 2, "find: round robin at a root");
	CHECK(sym_bank_find(0, 0, 450, 1, 0) == 3 && sym_bank_find(0, 0, 450, 1, 5) == 3, "find: the dynamic");
	CHECK(sym_bank_find(0, 0, 100, 1, 0) == 3, "find: falls back within the dynamic it has (f only at 440)");
	CHECK(sym_bank_find(0, 0, 300, 0, 0) == 0 && sym_bank_find(0, 0, 320, 0, 0) == 1 &&
	      sym_bank_find(0, 0, 5000, 0, 0) == 4, "find: nearest root in log distance (300 -> 220, 320 -> 440)");
	CHECK(sym_bank_find(1, 2, 660, 1, 3) == 5, "find: the other dynamic when there is one only");
	CHECK(sym_bank_find(5, 0, 440, 0, 0) == -1 && sym_bank_find(0, 0, 0.0f, 0, 0) == -1 &&
	      sym_bank_find(0, 0, NAN, 0, 0) == -1, "find: -1 for none");
	CHECK(sym_bank_zone(6) == NULL && sym_bank_zone(-1) == NULL && sym_bank_zone(5) != NULL, "zone: range");
	sym_bank_close();

	/* damaged copies: each must be refused */
	c.size = b.size;
	c.data = malloc(b.size);
#define BROKEN(what, change) do { \
	memcpy(c.data, b.data, b.size); \
	h = (SymBankHeader *)c.data; \
	in = (SymBankInst *)(c.data + sizeof(*h)); \
	zn = (SymBankZone *)(in + h->n_inst); \
	(void)in; (void)zn; \
	change; \
	CHECK(open_blob(&c) != 0 && !sym_bank_ready(), "refused: %s", what); \
} while (0)
	BROKEN("magic", h->magic[0] = 'X');
	BROKEN("version", h->version = 2);
	BROKEN("zone past the PCM", zn[2].offset = h->pcm_samples - 100);
	BROKEN("zone offset huge", zn[0].offset = 0xfffffff0u);
	BROKEN("loop_end past the zone", zn[1].loop_end = zn[1].length + 1);
	BROKEN("loop_start >= loop_end", zn[1].loop_start = zn[1].loop_end);
	BROKEN("loop too short", zn[1].loop_start = zn[1].loop_end - 3);
	BROKEN("instrument's zones past the table", in[1].n_zone = 2);
	BROKEN("first_zone huge", in[0].first_zone = 0xffffffffu);
	BROKEN("n_zone huge", h->n_zone = 0x7fffffffu);
	BROKEN("tables over the PCM", h->pcm_offset = 40);
	BROKEN("odd pcm_offset", h->pcm_offset += 1);
	BROKEN("PCM past the file", h->pcm_samples += 1);
	BROKEN("root NaN", zn[0].root_hz = NAN);
	BROKEN("gain inf", zn[0].gain = INFINITY);
	BROKEN("rate 0", zn[0].rate = 0);
	BROKEN("dyn 7", zn[0].dyn = 7);
	{
		Blob t = b;

		t.size = sizeof(SymBankHeader) + 4;
		CHECK(open_blob(&t) != 0, "refused: truncated");
	}
	/* random damage to the header and tables: never a crash, and whatever opens keeps the invariants */
	srand(1);
	for (i = 0; i < 3000; i++) {
		const size_t span = ((SymBankHeader *)b.data)->pcm_offset;
		int k;

		memcpy(c.data, b.data, b.size);
		for (k = 0; k < 1 + i % 4; k++) {
			c.data[(size_t)rand() % span] = (uint8_t)rand();
		}
		if (open_blob(&c) == 0) {
			opened++;
			if (!bank_sane()) {
				s_fail++;
				printf("  FAIL fuzz %d opened insane\n", i);
			}
			sym_bank_close();
		}
	}
	CHECK(1, "fuzz: 3000 damaged headers/tables, %d still valid (opened), none crashed", opened);
	free(c.data);
	free(b.data);
}

static void test_bank_real(const char *path)
{
	static const char *const art_name[5] = {"sustain", "short", "pizz", "roll", "hit"};
	const SymBankZone *z;
	int i, id, art, bad = 0, loops = 0, shots = 0;
	double secs = 0;

	printf("[bank: %s]\n", path);
	CHECK(sym_bank_open(path) == 0, "opens");
	if (!sym_bank_ready()) {
		return;
	}
	sym_bank_preload();
	for (i = 0; (z = sym_bank_zone(i)) != NULL; i++) {
		secs += (double)z->length / z->rate;
		z->loop_end ? loops++ : shots++;
	}
	printf("  %d zones (%d looped, %d one-shot), %.0f s of sound\n", i, loops, shots, secs);
	for (id = 0; id < 32; id++) {
		for (art = 0; art < 5; art++) {
			const int n = sym_bank_has(id, art);
			float lo = 1e9f, hi = 0;
			int k;

			if (n == 0) {
				continue;
			}
			for (k = 0; k < 64; k++) {
				const int f = sym_bank_find(id, art, 27.5f * powf(2.0f, (float)k / 8.0f), k & 1, k);
				const SymBankZone *q = sym_bank_zone(f);

				if (q == NULL) {
					bad++;
					continue;
				}
				lo = fminf(lo, q->root_hz);
				hi = fmaxf(hi, q->root_hz);
			}
			printf("  inst %2d %-7s %3d zones, roots %.1f..%.1f Hz\n", id, art_name[art], n, lo, hi);
		}
	}
	CHECK(bad == 0, "find always returns a zone for an instrument that has one (%d misses)", bad);
	sym_bank_close();
}

/* ---- the sampler -------------------------------------------------------------------------------------------- */
static float s_bus_mem[SYM_SEATS][BLK];
static float *s_bus[SYM_SEATS];

static void bus_clear(int n)
{
	int s;

	for (s = 0; s < SYM_SEATS; s++) {
		s_bus[s] = s_bus_mem[s];
		memset(s_bus_mem[s], 0, sizeof(float) * n);
	}
}

/* renders n samples of the sampler and keeps seat `seat` in out */
static void capture(float *out, int n, int seat)
{
	int done = 0;

	while (done < n) {
		const int k = n - done > BLK ? BLK : n - done;

		bus_clear(k);
		sym_sampler_render(s_bus, k);
		if (out != NULL) {
			memcpy(out + done, s_bus[seat], sizeof(float) * k);
		}
		done += k;
	}
}

/* frequency from the rising zero crossings (linearly placed between samples) */
static double zc_freq(const float *x, int n)
{
	double first = -1, last = -1;
	int i, count = 0;

	for (i = 1; i < n; i++) {
		if (x[i - 1] < 0 && x[i] >= 0) {
			const double t = (i - 1) + x[i - 1] / (x[i - 1] - x[i]);

			if (first < 0) {
				first = t;
			} else {
				count++;
			}
			last = t;
		}
	}
	return count > 0 ? count * (double)RATE / (last - first) : 0;
}

static double rms(const float *x, int n)
{
	double e = 0;
	int i;

	for (i = 0; i < n; i++) {
		e += (double)x[i] * x[i];
	}
	return sqrt(e / n);
}

static double db(double x)
{
	return 20 * log10(x > 1e-30 ? x : 1e-30);
}

/* the largest first and second differences, against those of a sine of amplitude a at f */
static void diffs(const float *x, int n, double a, double f, double *r1, double *r2)
{
	const double w = 2 * M_PI * f / RATE;
	double m1 = 0, m2 = 0;
	int i;

	for (i = 2; i < n; i++) {
		m1 = fmax(m1, fabs((double)x[i] - x[i - 1]));
		m2 = fmax(m2, fabs((double)x[i] - 2.0 * x[i - 1] + x[i - 2]));
	}
	*r1 = m1 / (a * w);
	*r2 = m2 / (a * w * w);
}

static void test_sampler(void)
{
	const int n = 3 * RATE;
	float *x = malloc(sizeof(float) * n), *y = malloc(sizeof(float) * RATE);
	const double amp = 0.1 * sqrt(2.0);	/* gain 1: -20dBFS RMS */
	double f, r1, r2, lv;
	int h, h2, i, z, old, quiet, loud[SYM_VOICES], zero;

	printf("[sampler]\n");
	sym_sampler_init(RATE);
	z = sym_bank_find(0, 0, 445, 0, 0);
	CHECK(sym_note_on(99, 440, 1, 1, 0, 0, 0) < 0 && sym_note_on(z, 440, 1, 1, SYM_SEATS, 0, 0) < 0 &&
	      sym_note_on(z, 0, 1, 1, 0, 0, 0) < 0, "note_on refuses a bad zone, seat or pitch");

	/* a steady note off the root: frequency, level, and the loop's seams (every 0.2 s) */
	h = sym_note_on(z, 445, 1, 1, 0, 0, 0);
	capture(x, n, 0);
	f = zc_freq(x + RATE / 2, n - RATE / 2);
	lv = db(rms(x + RATE / 2, n - RATE / 2));
	CHECK(fabs(1200 * log2(f / 445)) < 0.05, "445 Hz: measured %.4f Hz (%.4f cents)", f, 1200 * log2(f / 445));
	CHECK(fabs(lv + 20) < 0.1, "level: %.3f dBFS RMS (expected -20.0)", lv);
	diffs(x + 1000, n - 1000, amp, 445, &r1, &r2);
	CHECK(r1 < 1.01 && r2 < 1.05, "no click over 3 s (14 loop seams): max |d1| %.4f, |d2| %.4f of the sine's", r1, r2);

	/* glide to 890 Hz and half the gain: no step, and there in 100ms */
	sym_note_set(h, 890, 0.5f, 1);
	capture(x, RATE / 2, 0);
	diffs(x, RATE / 2, amp, 890, &r1, &r2);
	f = zc_freq(x + RATE / 10, RATE / 2 - RATE / 10);
	lv = db(rms(x + RATE / 10, RATE / 2 - RATE / 10));
	CHECK(fabs(1200 * log2(f / 890)) < 0.1 && fabs(lv + 26.02) < 0.1 && r1 < 1.01,
	      "glide 445 -> 890 Hz, gain 0.5: %.3f Hz, %.2f dB, max |d1| %.3f of a full 890 Hz sine", f, lv, r1);
	sym_note_set(h, 445, 1, 0.3f);
	capture(x, RATE / 2, 0);
	diffs(x, RATE / 2, amp, 890, &r1, &r2);
	lv = db(rms(x + RATE / 4, RATE / 4));
	CHECK(lv < -20.5 && lv > -26 && r1 < 1.01, "bright 0.3 darkens 445 Hz: %.2f dB, max |d1| %.3f", lv, r1);
	sym_note_set(h, 445, 1, 1);
	capture(x, RATE / 4, 0);

	/* release 100ms: smooth, -60dB at 100ms, then the voice ends and the seat is silent */
	sym_note_off(h, 100);
	capture(x, RATE / 2, 0);
	diffs(x, RATE / 2, amp, 445, &r1, &r2);
	lv = db(rms(x + RATE / 10 - 480, 480)) + 20;
	for (zero = 1, i = RATE / 10 + BLK; i < RATE / 2; i++) {
		zero &= x[i] == 0.0f;
	}
	CHECK(r1 < 1.01 && r2 < 1.05, "release: no click (|d1| %.4f, |d2| %.4f)", r1, r2);
	CHECK(lv < -50 && lv > -64, "release: %.1f dB at 90..100ms", lv);
	CHECK(!sym_note_alive(h) && sym_sampler_active() == 0 && zero, "release: the voice ends, the seat is silent");

	/* a looped note without a release time: a 3ms fade, not a cut */
	h = sym_note_on(z, 445, 1, 1, 0, 0, 0);
	capture(NULL, RATE / 4, 0);
	sym_note_off(h, 0);
	capture(x, RATE / 10, 0);
	diffs(x, RATE / 10, amp, 445, &r1, &r2);
	CHECK(!sym_note_alive(h) && r1 < 1.5, "note_off(0) of a looped note: ends in 3ms, |d1| %.3f", r1);

	/* legato: start inside the loop with a 20ms fade-in */
	h = sym_note_on(z, 445, 1, 1, 0, 20, 1);
	capture(x, RATE / 2, 0);
	diffs(x, RATE / 2, amp, 445, &r1, &r2);
	CHECK(r1 < 1.01 && r2 < 1.05 && fabs(db(rms(x + RATE / 4, RATE / 4)) + 20) < 0.1,
	      "start_in_loop + 20ms attack: |d1| %.4f, |d2| %.4f", r1, r2);
	sym_sampler_reset();
	CHECK(sym_sampler_active() == 0 && !sym_note_alive(h), "reset silences everything");

	/* a one-shot: rings past note_off(0), ends by itself */
	h = sym_note_on(sym_bank_find(1, 2, 660, 0, 0), 660, 1, 1, 9, 0, 0);
	sym_note_off(h, 0);
	capture(x, RATE / 5, 9);
	CHECK(sym_note_alive(h), "one-shot: still sounding 200ms after note_off(0)");
	capture(x, RATE / 2, 9);
	diffs(x, RATE / 2, amp * 1.41421356 * 0.3, 660, &r1, &r2);
	CHECK(!sym_note_alive(h) && sym_sampler_active() == 0, "one-shot: ends at its last sample (0.5 s)");
	h = sym_note_on(sym_bank_find(1, 2, 660, 0, 0), 660, 1, 1, 9, 0, 0);
	capture(NULL, RATE / 10, 9);
	sym_note_off(h, 30);
	capture(x, RATE / 10, 9);
	CHECK(!sym_note_alive(h), "one-shot: a release time given is followed");

	/* stealing: 48 voices; the 49th takes the quietest (fading it out on its own seat) */
	sym_sampler_reset();
	quiet = sym_note_on(z, 445, 0.5f, 1, 3, 0, 0);
	for (i = 1; i < SYM_VOICES; i++) {
		loud[i] = sym_note_on(sym_bank_find(0, 0, 300 + 5 * i, 0, i), 300 + 5 * i, 1, 1, 4, 0, 0);
	}
	CHECK(sym_sampler_active() == SYM_VOICES && quiet >= 0, "48 voices sounding");
	capture(NULL, RATE / 5, 3);
	capture(x, RATE / 10, 3);
	h = sym_note_on(z, 445, 1, 1, 5, 0, 0);
	capture(x + RATE / 10, RATE / 10, 3);
	diffs(x, RATE / 5, amp * 0.5, 445, &r1, &r2);
	for (zero = 1, i = RATE / 10 + 160; i < RATE / 5; i++) {
		zero &= x[i] == 0.0f;
	}
	CHECK(h >= 0 && sym_sampler_active() == SYM_VOICES && !sym_note_alive(quiet) && sym_note_alive(h),
	      "49th note: taken the quietest voice, its old handle is dead, 48 still sound");
	CHECK(r1 < 1.01 && r2 < 1.05 && zero, "the taken voice fades out in 3ms: |d1| %.4f, |d2| %.4f, silent after", r1, r2);
	for (i = 1; i < SYM_VOICES; i++) {
		if (!sym_note_alive(loud[i])) {
			break;
		}
	}
	CHECK(i == SYM_VOICES, "the louder voices are untouched");
	/* the old handle reaches nothing */
	capture(y, RATE / 10, 5);
	lv = rms(y, RATE / 10);
	sym_note_off(quiet, 1);
	sym_note_set(quiet, 100, 0, 0);
	capture(y, RATE / 10, 5);
	CHECK(sym_note_alive(h) && fabs(db(rms(y, RATE / 10)) - db(lv)) < 0.01, "set/off on the dead handle do nothing");
	/* released voices are taken first, even when louder */
	quiet = sym_note_on(z, 445, 0.01f, 1, 6, 0, 0);
	for (i = 1; i < SYM_VOICES && !sym_note_alive(loud[i]); i++) {
	}
	old = loud[i];
	sym_note_off(old, 5000);
	h2 = sym_note_on(z, 445, 1, 1, 6, 0, 0);
	CHECK(sym_note_alive(quiet) && !sym_note_alive(old) && sym_note_alive(h2),
	      "a releasing voice is taken before a quieter held one");
	sym_sampler_reset();
	free(x);
	free(y);
}

/* ---- the hall ---------------------------------------------------------------------------------------------- */
#define HALL_S	8

/* RBJ band-pass, 0dB at the centre */
static void bandpass(const float *in, float *out, int n, double fc, double q)
{
	const double w = 2 * M_PI * fc / RATE, al = sin(w) / (2 * q), a0 = 1 + al;
	const double b0 = al / a0, b2 = -al / a0, a1 = -2 * cos(w) / a0, a2 = (1 - al) / a0;
	double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
	int i;

	for (i = 0; i < n; i++) {
		const double y = b0 * in[i] + b2 * x2 - a1 * y1 - a2 * y2;

		x2 = x1;
		x1 = in[i];
		y2 = y1;
		y1 = y;
		out[i] = (float)y;
	}
}

/* RT60 from the Schroeder curve of l and r after 80ms (the direct sound and the early reflections left out; T30) */
static double rt60(const float *l, const float *r, int n)
{
	l += RATE * 80 / 1000;
	r += RATE * 80 / 1000;
	n -= RATE * 80 / 1000;
	double *edc = malloc(sizeof(double) * n), acc = 0, t5 = -1, t35 = -1;
	int i;

	for (i = n - 1; i >= 0; i--) {
		acc += (double)l[i] * l[i] + (double)r[i] * r[i];
		edc[i] = acc;
	}
	for (i = 0; i < n; i++) {
		const double d = 10 * log10(edc[i] / edc[0] + 1e-300);

		if (t5 < 0 && d <= -5) {
			t5 = (double)i / RATE;
		}
		if (t35 < 0 && d <= -35) {
			t35 = (double)i / RATE;
			break;
		}
	}
	free(edc);
	return t35 > 0 ? 2 * (t35 - t5) : -1;
}

static double energy(const float *x, int a, int b)
{
	double e = 0;
	int i;

	for (i = a; i < b; i++) {
		e += (double)x[i] * x[i];
	}
	return e;
}

static void hall_impulse(int seat, float *l, float *r, int n)
{
	static float out[2 * 1024];
	int done = 0, i;

	sym_hall_reset();
	while (done < n) {
		const int k = n - done > 1024 ? 1024 : n - done;
		static float m[SYM_SEATS][1024];
		float *b[SYM_SEATS];

		for (i = 0; i < SYM_SEATS; i++) {
			memset(m[i], 0, sizeof(float) * k);
			b[i] = m[i];
		}
		if (done == 0) {
			m[seat][0] = 0.5f;
		}
		sym_hall_process(b, k, out);
		for (i = 0; i < k; i++) {
			l[done + i] = out[2 * i];
			r[done + i] = out[2 * i + 1];
		}
		done += k;
	}
}

static void test_hall(void)
{
	const int n = HALL_S * RATE;
	float *l = malloc(sizeof(float) * n), *r = malloc(sizeof(float) * n);
	float *bl = malloc(sizeof(float) * n), *br = malloc(sizeof(float) * n);
	static const int seats[3] = {0, 5, 8};
	int s, i, bad;

	printf("[hall]\n");
	sym_hall_init(RATE);
	for (s = 0; s < 3; s++) {
		const int d3 = RATE * 3 / 1000, d80 = RATE * 80 / 1000;
		double ed, ee, el, est, rt, rt_b[3];
		static const double bands[3] = {250, 1000, 8000};
		int b;

		hall_impulse(seats[s], l, r, n);
		for (bad = 0, i = 0; i < n; i++) {
			bad += !isfinite(l[i]) || !isfinite(r[i]) || fabsf(l[i]) > 1 || fabsf(r[i]) > 1;
		}
		CHECK(bad == 0, "seat %d: no NaN/inf, within +-1", seats[s]);
		rt = rt60(l, r, n);
		for (b = 0; b < 3; b++) {
			bandpass(l, bl, n, bands[b], 1.41);
			bandpass(r, br, n, bands[b], 1.41);
			rt_b[b] = rt60(bl, br, n);
		}
		bandpass(l, bl, n, 8000, 6);
		bandpass(r, br, n, 8000, 6);
		printf("       RT60 (after 80ms) broadband %.2f s; octaves 250 Hz %.2f, 1 kHz %.2f, 8 kHz %.2f (8 kHz Q6: %.2f)\n",
		       rt, rt_b[0], rt_b[1], rt_b[2], rt60(bl, br, n));
		CHECK(rt > 1.7 && rt < 2.4 && rt_b[1] > 1.7 && rt_b[1] < 2.3 && rt_b[2] > 0.7 && rt_b[2] < 1.4 &&
		      rt_b[0] > rt_b[1] * 0.97, "seat %d: RT60 in range", seats[s]);
		ed = energy(l, 0, d3) + energy(r, 0, d3);
		ee = energy(l, d3, d80) + energy(r, d3, d80);
		el = energy(l, d80, n) + energy(r, d80, n);
		/* the late part extrapolated back to where the reverberation starts (the pre-delay, ~20ms) */
		est = el * pow(10, 6.0 * (0.080 - 0.020) / rt);
		printf("       direct 0dB, 3..80ms %.1f dB, after 80ms %.1f dB, reverberation (est.) %.1f dB, C80 %.1f dB\n",
		       10 * log10(ee / ed), 10 * log10(el / ed), 10 * log10(est / ed), 10 * log10((ed + ee) / el));
		if (seats[s] == 5) {
			CHECK(10 * log10(est / ed) > -10.5 && 10 * log10(est / ed) < -7.5,
			      "seat 5 (mid stage): reverberation 8..10 dB under the direct");
		}
		{
			const double dl = energy(l, 0, d3), dr = energy(r, 0, d3);
			const double tl = energy(l, 0, n), tr = energy(r, 0, n);

			printf("       L/R: direct %.1f dB, all %.1f dB\n", 10 * log10(dl / dr), 10 * log10(tl / tr));
			if (seats[s] == 0) {
				CHECK(dl > dr * 4 && tl > tr, "seat 0 is on the left");
			} else if (seats[s] == 5) {
				CHECK(dl > dr * 0.97 && dl < dr * 1.03, "seat 5 is in the centre");
			} else {
				CHECK(dl > dr && dl < dr * 1.6, "seat 8 is just left of centre");
			}
		}
		{	/* left and right reverberation uncorrelated */
			double xy = 0, xx = 0, yy = 0;

			for (i = RATE / 5; i < n; i++) {
				xy += (double)l[i] * r[i];
				xx += (double)l[i] * l[i];
				yy += (double)r[i] * r[i];
			}
			printf("       L/R correlation of the tail: %.3f\n", xy / sqrt(xx * yy));
			CHECK(fabs(xy / sqrt(xx * yy)) < 0.2, "seat %d: the tail is decorrelated", seats[s]);
		}
	}
	/* silence afterwards: settles to (nearly) zero */
	{
		static float out[2 * 1024], m[SYM_SEATS][1024];
		float *b[SYM_SEATS], peak = 0;
		int k;

		hall_impulse(5, l, r, RATE);
		for (i = 0; i < SYM_SEATS; i++) {
			b[i] = m[i];
		}
		for (k = 0; k < 30 * RATE / 1024; k++) {
			sym_hall_process(b, 1024, out);
		}
		for (i = 0; i < 2048; i++) {
			peak = fmaxf(peak, fabsf(out[i]));
		}
		CHECK(peak < 1e-9f, "30 s of silence after an impulse: peak %.3g", peak);
	}
	/* soft clip */
	{
		static float out[2 * 1024], m[SYM_SEATS][1024];
		float *b[SYM_SEATS], peak = 0;

		sym_hall_reset();
		for (i = 0; i < SYM_SEATS; i++) {
			b[i] = m[i];
			for (s = 0; s < 1024; s++) {
				m[i][s] = (s & 64) ? 8.0f : -8.0f;
			}
		}
		sym_hall_process(b, 1024, out);
		for (i = 0; i < 2048; i++) {
			peak = fmaxf(peak, fabsf(out[i]));
		}
		CHECK(peak <= 1.0f && peak > 0.9f, "soft clip: a far too loud input peaks at %.4f", peak);
		sym_hall_reset();
	}
	free(l);
	free(r);
	free(bl);
	free(br);
}

/* ---- speed ------------------------------------------------------------------------------------------------- */
static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

/* a looped zone for voice i (any instrument), or -1 */
static int looped_zone(int i)
{
	const SymBankZone *z;
	int k, seen = 0;

	for (k = 0; (z = sym_bank_zone(k)) != NULL; k++) {
		if (z->loop_end) {
			if (seen++ == i) {
				return k;
			}
		}
	}
	return seen > 0 ? looped_zone(i % seen) : -1;
}

static void test_speed(void)
{
	static float out[2 * BLK];
	const int blocks = 10 * RATE / BLK;
	double t0, t1, t2;
	int i, b;

	printf("[speed]\n");
	sym_sampler_init(RATE);
	sym_hall_init(RATE);
	for (i = 0; i < SYM_VOICES; i++) {
		const int z = looped_zone(i * 37);
		const SymBankZone *q = sym_bank_zone(z);

		sym_note_on(z, q->root_hz * powf(2.0f, (float)(i % 7 - 3) / 12.0f), 0.05f, 0.4f + 0.01f * i, i % SYM_SEATS,
			    0, 0);
	}
	CHECK(sym_sampler_active() == SYM_VOICES, "48 voices");
	t0 = now();
	for (b = 0; b < blocks; b++) {
		bus_clear(BLK);
		sym_sampler_render(s_bus, BLK);
	}
	t1 = now();
	for (b = 0; b < blocks; b++) {
		bus_clear(BLK);
		sym_sampler_render(s_bus, BLK);
		sym_hall_process(s_bus, BLK, out);
	}
	t2 = now();
	printf("       10 s of 48 voices: sampler %.3f s (%.1f%% of real time), sampler + hall %.3f s (%.1f%%)\n",
	       t1 - t0, (t1 - t0) * 10, t2 - t1, (t2 - t1) * 10);
	CHECK(sym_sampler_active() == SYM_VOICES, "still 48 voices (looped)");
	sym_sampler_reset();
}

/* ---- WAV ---------------------------------------------------------------------------------------------------- */
static int seat_of(int id)
{
	static const int map[23] = {0, 2, 3, 4, 5, 5, 5, 5, 5, 6, 7, 7, 7, 9, 9, 9, 8, 8, 8, 8, 8, 8, 8};

	return id >= 0 && id < 23 ? map[id] : 5;
}

static void put16(FILE *f, unsigned v)
{
	fputc(v & 255, f);
	fputc((v >> 8) & 255, f);
}

static void put32(FILE *f, unsigned v)
{
	put16(f, v & 0xffff);
	put16(f, v >> 16);
}

static void write_wav(const char *path)
{
	static const int scale[8] = {0, 2, 4, 5, 7, 9, 11, 12};
	static float out[2 * BLK];
	FILE *f = fopen(path, "wb");
	unsigned frames = 0;
	int id, art, k, clipped = 0, bad = 0;

	if (f == NULL) {
		perror(path);
		s_fail++;
		return;
	}
	printf("[wav: %s]\n", path);
	fwrite("RIFF\0\0\0\0WAVEfmt ", 1, 16, f);
	put32(f, 16);
	put16(f, 1);
	put16(f, 2);
	put32(f, RATE);
	put32(f, RATE * 4);
	put16(f, 4);
	put16(f, 16);
	fwrite("data\0\0\0\0", 1, 8, f);
	sym_sampler_init(RATE);
	sym_hall_init(RATE);
	for (id = 0; id < 32; id++) {
		for (art = 0; art < 5; art++) {
			float lo = 1e9f, hi = 0;
			int base, z;

			if (sym_bank_has(id, art) == 0) {
				continue;
			}
			for (z = 0; z < 96; z++) {
				const SymBankZone *q = sym_bank_zone(sym_bank_find(id, art, 27.5f * powf(2, z / 8.0f), 1, 0));

				lo = fminf(lo, q->root_hz);
				hi = fmaxf(hi, q->root_hz);
			}
			/* a major scale from the middle of its range */
			base = (int)lrintf(12 * log2f(sqrtf(lo * hi) / 440.0f)) - 6;
			if (440.0f * powf(2, (base + 12) / 12.0f) > hi * 1.06f) {
				base = (int)lrintf(12 * log2f(hi / 440.0f)) - 12;
			}
			if (440.0f * powf(2, base / 12.0f) < lo / 1.06f) {
				base = (int)lrintf(12 * log2f(lo / 440.0f));
			}
			for (k = 0; k < 8; k++) {
				const float hz = 440.0f * powf(2, (base + scale[k]) / 12.0f);
				const int zone = sym_bank_find(id, art, hz, k & 1, k);
				const int h = sym_note_on(zone, hz, 0.7f, 1, seat_of(id), 0, 0);
				int b, i;

				for (b = 0; b < RATE * 45 / 100 / BLK; b++) {
					if (b == RATE * 38 / 100 / BLK) {
						sym_note_off(h, 250);
					}
					bus_clear(BLK);
					sym_sampler_render(s_bus, BLK);
					sym_hall_process(s_bus, BLK, out);
					for (i = 0; i < 2 * BLK; i++) {
						bad += !isfinite(out[i]);
						clipped += fabsf(out[i]) > HALL_CLIP_PROBE;
						put16(f, (unsigned)(int16_t)lrintf(fmaxf(-1, fminf(1, out[i])) * 32767));
					}
					frames += BLK;
				}
			}
		}
	}
	for (k = 0; k < 3 * RATE / BLK; k++) {
		int i;

		bus_clear(BLK);
		sym_sampler_render(s_bus, BLK);
		sym_hall_process(s_bus, BLK, out);
		for (i = 0; i < 2 * BLK; i++) {
			put16(f, (unsigned)(int16_t)lrintf(out[i] * 32767));
		}
		frames += BLK;
	}
	fseek(f, 4, SEEK_SET);
	put32(f, 36 + frames * 4);
	fseek(f, 40, SEEK_SET);
	put32(f, frames * 4);
	fclose(f);
	printf("       %.1f s written, %d samples past the soft clip's knee\n", (double)frames / RATE, clipped);
	CHECK(bad == 0, "no NaN/inf in the WAV");
}

int main(int argc, char **argv)
{
	const char *bank = NULL, *wav = NULL;
	Blob syn;
	int i;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--wav") == 0 && i + 1 < argc) {
			wav = argv[++i];
		} else {
			bank = argv[i];
		}
	}
	test_bank_synthetic();
	if (bank != NULL) {
		test_bank_real(bank);
	}
	syn = make_bank();
	if (open_blob(&syn) != 0) {
		printf("cannot open the synthetic bank\n");
		return 2;
	}
	test_sampler();
	test_hall();
	if (bank != NULL) {
		sym_bank_close();
		if (sym_bank_open(bank) != 0) {
			printf("cannot open %s\n", bank);
			return 2;
		}
	}
	test_speed();
	if (wav != NULL) {
		write_wav(wav);
	}
	sym_bank_close();
	free(syn.data);
	printf(s_fail ? "%d FAILED\n" : "all passed\n", s_fail);
	return s_fail != 0;
}
