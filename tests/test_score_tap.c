/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * test_score_tap.c - the notes the chips write down for Symphony (core/sound/score_tap.c): the pitch written is the
 * pitch the chip plays, the chip is silent while it writes, and it is left in the state it reaches when it sounds. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sound.h>
#include <score_tap.h>
#include "chips.h"

#define RATE	22050

/* a plain patch on channel ch: all four operators carriers (algorithm 7), at once on, multiplier mul */
static void patch(FmChip *f, int ch, int mul, int fnum, int block)
{
	static const int slot[4] = { 0, 4, 8, 12 };
	int s;

	fm_write(f, 0xb0 + ch, 7);
	for (s = 0; s < 4; s++) {
		fm_write(f, 0x30 + slot[s] + ch, mul);
		fm_write(f, 0x40 + slot[s] + ch, s ? 127 : 0);	/* one operator sounds: a sine */
		fm_write(f, 0x50 + slot[s] + ch, 31);
		fm_write(f, 0x60 + slot[s] + ch, 0);
		fm_write(f, 0x70 + slot[s] + ch, 0);
		fm_write(f, 0x80 + slot[s] + ch, 0x0f);
	}
	fm_write(f, 0xa4 + ch, (block << 3) | (fnum >> 8));
	fm_write(f, 0xa0 + ch, fnum & 255);
}

/* the pitch of what was rendered, from its upward zero crossings */
static double pitch(const SINT32 *lr, int frames)
{
	double first = -1, last = -1;
	int n = 0, i;

	for (i = 1; i < frames; i++) {
		const SINT32 a = lr[2 * (i - 1)], b = lr[2 * i];

		if (a < 0 && b >= 0) {
			const double at = (i - 1) + (double)-a / (double)(b - a);

			if (first < 0) first = at;
			last = at;
			n++;
		}
	}
	return n > 1 ? (n - 1) * (double)RATE / (last - first) : 0.0;
}

int main(void)
{
	static SINT32 lr[2 * RATE];
	static TapFrame tap[512];
	FmChip a, b;
	SsgChip s;
	double played;
	UINT n, i;
	int mul;

	fm_open(RATE);
	ssg_open(RATE);
	fm_set_volume(70);
	ssg_set_volume(70);

	for (mul = 1; mul <= 3; mul++) {
		/* as the chip sounds */
		fm_orchestra_enable(0);
		fm_reset(&a);
		patch(&a, 0, mul, 1040, 4);			/* about A4 at multiplier 1 */
		fm_key(&a, 0xf0);
		memset(lr, 0, sizeof(lr));
		fm_render(&a, lr, RATE);
		ssg_reset(&s);
		{
			static SINT32 none[2 * RATE];
			ssg_render(&s, none, RATE);		/* the other half renders the same frames, as in the mixer */
		}
		played = pitch(lr + 2 * 2000, RATE - 2000);

		/* as it writes the notes down */
		fm_orchestra_enable(3);
		score_tap_skip();
		fm_reset(&b);
		patch(&b, 0, mul, 1040, 4);
		fm_key(&b, 0xf0);
		memset(lr, 0, sizeof(lr));
		fm_render(&b, lr, RATE);
		ssg_reset(&s);
		{
			static SINT32 none[2 * RATE];
			ssg_render(&s, none, RATE);
		}
		for (i = 0; i < 2 * RATE; i++) {
			assert(lr[i] == 0);			/* silent */
		}
		assert(!memcmp(a.ch, b.ch, sizeof(a.ch)) && a.egcount == b.egcount);	/* and in the same state */
		n = score_tap_read(tap, 512);
		assert(n >= RATE / TAP_FRAMES && n <= RATE / TAP_FRAMES + 1);
		printf("FM x%d: plays %.2f Hz, written %.2f Hz, level %u, key %u, %u records\n", mul, played, tap[n / 2].v[0].hz,
		       tap[n / 2].v[0].level, tap[n / 2].v[0].key, n);
		assert(played > 100.0 && fabs(tap[n / 2].v[0].hz / played - 1.0) < 0.005);
		assert(tap[n / 2].v[0].key && tap[n / 2].v[0].level > TAP_LEVEL_MAX / 2);
		assert(tap[n / 2].v[1].level == 0 && tap[n / 2].v[3].level == 0 && tap[n / 2].noise_level == 0);
	}

	/* the SSG: a tone, then the noise */
	fm_reset(&b);
	ssg_reset(&s);
	ssg_write(&s, 0, 284 & 255);
	ssg_write(&s, 1, 284 >> 8);
	ssg_write(&s, 8, 15);
	ssg_write(&s, 7, 0x3e);
	score_tap_skip();
	memset(lr, 0, sizeof(lr));
	fm_render(&b, lr, RATE);
	ssg_render(&s, lr, RATE);
	n = score_tap_read(tap, 512);
	printf("SSG tone: written %.2f Hz (124800 / 284 = %.2f), level %u\n", tap[n / 2].v[3].hz, 124800.0 / 284.0, tap[n / 2].v[3].level);
	assert(fabs(tap[n / 2].v[3].hz - 124800.0 / 284.0) < 0.01 && tap[n / 2].v[3].level == TAP_LEVEL_MAX && tap[n / 2].noise_level == 0);
	ssg_write(&s, 7, 0x37);
	ssg_write(&s, 6, 9);
	fm_render(&b, lr, RATE);
	ssg_render(&s, lr, RATE);
	n = score_tap_read(tap, 512);
	printf("SSG noise: level %u, period %u, tone level %u\n", tap[n / 2].noise_level, tap[n / 2].noise_period, tap[n / 2].v[3].level);
	assert(tap[n / 2].noise_level == TAP_LEVEL_MAX && tap[n / 2].noise_period == 9 && tap[n / 2].v[3].level == 0);

	/* with Symphony off nothing is written: the records read as silence */
	fm_orchestra_enable(0);
	fm_render(&b, lr, RATE);
	ssg_render(&s, lr, RATE);
	n = score_tap_read(tap, 512);
	assert(n > 0 && tap[n / 2].v[3].level == 0 && tap[n / 2].noise_level == 0);
	puts("PASS: the notes written are the notes played; the chips are silent and unchanged while they write");
	return 0;
}
