/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * arr_test.c - Symphony without the machine: a short piece written straight into the records the chips would write
 * (three FM lines, an SSG line, the noise; then a fast run in detached notes), played through the arranger, the sampler and the hall into a WAV file.
 *   arr_test SYMPHONY.BNK out.wav
 * Prints the level of every second and whether anything clipped. The score_tap_* the engine reads are here. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <score_tap.h>
#include "../../app/symphony/symphony.h"
#include "../../app/symphony/sym_bank.h"

#define RATE	48000
#define TICK_HZ	(22050.0 / 64.0)
#define BPM	104.0

typedef struct { float beat, len; int midi; float level; } Note;	/* midi 0: a rest */

/* a tune of our own: four bars, played three times (soft, growing, everyone) */
static const Note k_melody[] = {
	{ 0, 1.5f, 67, .7f }, { 1.5f, .5f, 69, .7f }, { 2, 1, 71, .7f }, { 3, 1, 74, .7f },
	{ 4, 2, 72, .7f }, { 6, 1, 69, .7f }, { 7, 1, 71, .7f },
	{ 8, 1.5f, 72, .7f }, { 9.5f, .5f, 74, .7f }, { 10, 1, 76, .7f }, { 11, 1, 79, .7f },
	{ 12, 3, 78, .7f }, { 15, .25f, 76, .7f }, { 15.25f, .25f, 74, .7f }, { 15.5f, .25f, 72, .7f }, { 15.75f, .25f, 71, .7f },
};
static const Note k_bass[] = {
	{ 0, 2, 43, .8f }, { 2, 2, 47, .8f }, { 4, 2, 45, .8f }, { 6, 2, 50, .8f },
	{ 8, 2, 48, .8f }, { 10, 2, 52, .8f }, { 12, 2, 50, .8f }, { 14, 2, 38, .8f },
};
static const Note k_inner[] = {
	{ 0, 4, 59, .5f }, { 4, 4, 60, .5f }, { 8, 4, 64, .5f }, { 12, 4, 62, .5f },
};
#define N(a)	(int)(sizeof(a) / sizeof(a[0]))
#define BARS	4
#define BEATS	(BARS * 4)

static UINT64 s_tick;			/* records handed out */
static UINT64 s_made;			/* records the "chips" have written so far */

static float s_release = 0.06f;		/* s: how long the chip's release takes after the key */

static float hz_of(int midi) { return 440.0f * powf(2.0f, (float)(midi - 69) / 12.0f); }

static void line(TapVoice *v, const Note *n, int count, float beat, float gain, int family, int octave, float gate, int serial_base)
{
	int i;

	memset(v, 0, sizeof(*v));
	v->family = (UINT8)family;
	v->bright = 128;
	for (i = count - 1; i >= 0; i--) {
		const float t = beat - n[i].beat;
		const float tail = s_release * (float)BPM / 60.0f;	/* the release, in beats, past the note's gate */

		if (t >= 0.0f && t < (n[i].len * gate + tail > n[i].len ? n[i].len * gate + tail : n[i].len)) {
			const int held = t < n[i].len * gate;
			/* the chip's envelope: up at once, a slow fall while held, gone 60 ms after the key */
			const float secs = t * 60.0f / (float)BPM, off = (t - n[i].len * gate) * 60.0f / (float)BPM;
			float e = held ? 1.0f - 0.15f * (secs > 1.0f ? 1.0f : secs) : 1.0f - off / s_release;

			if (e < 0.0f) e = 0.0f;
			v->hz = hz_of(n[i].midi + 12 * octave);
			v->level = (UINT16)(n[i].level * gain * e * TAP_LEVEL_MAX);
			v->key = (UINT8)held;
			v->serial = (UINT8)(serial_base + i + 1);
			return;
		}
	}
	v->serial = (UINT8)serial_base;
}

static void make(TapFrame *f, UINT64 tick)
{
	const float beat_all = (float)((double)tick / TICK_HZ * BPM / 60.0);
	const int pass = (int)(beat_all / BEATS);		/* 0 soft, 1 growing, 2 everyone, 3 fast, 4 the last chord */
	const float beat = beat_all - (float)pass * BEATS;
	const float dyn = pass == 0 ? 0.35f : pass == 1 ? 0.6f : 1.0f;

	memset(f, 0, sizeof(*f));
	if (pass > 4) {
		return;
	}
	if (pass == 3) {				/* a run up and down the scale: semiquavers, then demisemiquavers */
		static const int scale[] = { 67, 69, 71, 72, 74, 76, 78, 79, 81, 79, 78, 76, 74, 72, 71, 69 };
		const float per = beat < 8.0f ? 0.25f : 0.125f;
		const int k = (int)(beat / per);
		const Note run = { (float)k * per, per, scale[k % 16], .8f };
		const Note bass = { (float)(int)beat, 1.0f, (int)beat & 1 ? 50 : 43, .8f };

		line(&f->v[0], &run, 1, beat, 1.0f, 0, 0, 0.8f, k & 63);			/* each note keyed off before the next */
		line(&f->v[1], &bass, 1, beat, 0.8f, 0, 0, 0.5f, (int)beat & 63);
		line(&f->v[3], &run, 1, beat, 0.6f, 0, -1, 0.8f, 0);			/* the SSG an octave below */
		f->v[3].serial = 0;
		return;
	}
	if (pass == 4) {				/* a held chord, then silence: the hall's tail. Under it brass strokes:
						 * a short key, a long release (the chip rings on) */
		static const Note c1[] = { { 0, 6, 79, .8f } }, c2[] = { { 0, 6, 43, .8f } }, c4[] = { { 0, 6, 71, .6f } };

		line(&f->v[0], c1, 1, beat, 1.0f, 0, 0, 1.0f, 200);
		line(&f->v[1], c2, 1, beat, 1.0f, 0, 0, 1.0f, 200);
		line(&f->v[3], c4, 1, beat, 1.0f, 0, 0, 1.0f, 0);
		{
			static const Note st[] = { { 0, 2, 67, .9f }, { 2, 2, 72, .9f } };

			s_release = 1.2f;
			line(&f->v[2], st, 2, beat, 1.0f, 1, 0, 0.06f, 220);
			s_release = 0.06f;
		}
		return;
	}
	line(&f->v[0], k_melody, N(k_melody), beat, dyn, 0, 0, 0.95f, pass * 40);			/* bowed */
	line(&f->v[1], k_bass, N(k_bass), beat, dyn, pass == 1 ? 3 : 0, 0, pass == 1 ? 0.2f : 0.9f, pass * 40);	/* the second time plucked */
	line(&f->v[2], k_inner, N(k_inner), beat, dyn, 1, 0, 0.98f, pass * 40);			/* brass */
	if (pass >= 1) {				/* an SSG line a sixth below the tune, in short notes the second time */
		line(&f->v[3], k_melody, N(k_melody), beat, dyn * 0.7f, 0, 0, pass == 1 ? 0.3f : 0.9f, 0);
		if (f->v[3].hz > 0.0f) f->v[3].hz *= powf(2.0f, -9.0f / 12.0f);
		f->v[3].serial = 0;
	}
	if (pass == 2) {				/* drums: the bass drum on one and three, the snare on two and four */
		const float b = fmodf(beat, 1.0f) * 60.0f / (float)BPM;
		const int which = (int)beat & 1;

		f->noise_period = (UINT8)(which ? 12 : 26);
		f->noise_level = (UINT16)(b < 0.12f ? (1.0f - b / 0.12f) * 0.9f * TAP_LEVEL_MAX : 0);
		if (beat >= 15.0f && pass == 2) {	/* and a long one into the last chord: a cymbal */
			const float c = (beat - 15.0f) * 60.0f / (float)BPM;

			f->noise_period = 4;
			f->noise_level = (UINT16)((1.0f - c / 0.6f) * 0.95f * TAP_LEVEL_MAX);
		}
	}
}

UINT score_tap_rate(void) { return 22050; }
void score_tap_skip(void) { s_tick = s_made; }

UINT score_tap_read(TapFrame *out, UINT max)
{
	UINT n = 0;

	while (n < max && s_tick < s_made) {
		make(&out[n++], s_tick++);
	}
	return n;
}

static void put32(FILE *f, UINT32 v) { fputc(v & 255, f); fputc((v >> 8) & 255, f); fputc((v >> 16) & 255, f); fputc(v >> 24, f); }

int main(int argc, char **argv)
{
	const double seconds = (4.0 * BEATS + 12.0) * 60.0 / BPM;
	const long total = (long)(seconds * RATE);
	static int16_t blk[2 * 960];
	long done = 0, clipped = 0;
	double sum = 0.0;
	int peak = 0, sec = 0;
	FILE *f;

	if (argc < 3) {
		fputs("arr_test SYMPHONY.BNK out.wav\n", stderr);
		return 2;
	}
	if (symphony_open(argv[1], RATE) != 0) {
		fprintf(stderr, "cannot open %s\n", argv[1]);
		return 1;
	}
	sym_bank_preload();			/* at once, as the machine has long done it by the time it plays */
	f = fopen(argv[2], "wb");
	if (f == NULL) {
		return 1;
	}
	fwrite("RIFF", 1, 4, f); put32(f, (UINT32)(36 + total * 4)); fwrite("WAVEfmt ", 1, 8, f); put32(f, 16);
	fputc(1, f); fputc(0, f); fputc(2, f); fputc(0, f); put32(f, RATE); put32(f, RATE * 4); fputc(4, f); fputc(0, f);
	fputc(16, f); fputc(0, f); fwrite("data", 1, 4, f); put32(f, (UINT32)(total * 4));
	symphony_reset();
	while (done < total) {
		const int n = (total - done) < 960 ? (int)(total - done) : 960;	/* 20 ms, as the output takes it */
		int i;

		s_made = (UINT64)((double)(done + n) / RATE * TICK_HZ);
		memset(blk, 0, sizeof(blk));
		symphony_render(blk, n, 100);
		for (i = 0; i < 2 * n; i++) {
			const int a = abs(blk[i]);

			if (a > peak) peak = a;
			if (a >= 32767) clipped++;
			sum += (double)blk[i] * blk[i];
		}
		fwrite(blk, 4, (size_t)n, f);
		done += n;
		if (done / RATE > sec) {
			printf("%2d s: rms %6.1f dB  peak %6.1f dB\n", sec, 10.0 * log10(sum / (2.0 * RATE) / (32768.0 * 32768.0) + 1e-12),
			       20.0 * log10(peak / 32768.0 + 1e-6));
			sec++;
			sum = 0.0;
			peak = 0;
		}
	}
	fclose(f);
	printf("clipped samples: %ld\n", clipped);
	return 0;
}
