/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * symphony.c - see symphony.h.
 *
 * Time: the chips write a record every TAP_FRAMES of their frames; that much time at the output's rate is `s_per`
 * frames (139.3 at 48 kHz). The records wait in a queue, and one is played when SYM_LOOKAHEAD more stand behind it,
 * so the arranger sees that far ahead and the orchestra sounds that much later than the chips would have. The
 * machine and the output run on different clocks: the queue's length drifts, and is brought back by playing a record
 * without its time (too long) or its time without a record (too short). */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <score_tap.h>
#include "symphony.h"
#include "sym_arranger.h"
#include "sym_bank.h"
#include "sym_hall.h"
#include "sym_sampler.h"

#define QUEUE		128
#define CHUNK		256			/* frames rendered at a time */
#define MASTER		1.2f			/* the orchestra's level against the chips' */

static TapFrame s_q[QUEUE + SYM_LOOKAHEAD + 1];	/* the records waiting, the oldest first (kept in a row for the arranger) */
static int s_qn;
static float s_per;				/* output frames to a record */
static float s_left;				/* output frames of the present record still to render */
static int s_ready, s_rate = 48000;
static pthread_t s_preload;
static int s_preloading;			/* s_preload is to be joined */
static float s_bus_mem[SYM_SEATS][CHUNK];
static float s_out[2 * CHUNK];
static FILE *s_dump;				/* debugging (PC98_SYM_DUMP=file): the records as they come, to be played again */

static void *preload(void *arg)
{
	(void)arg;
	sym_bank_preload();
	return NULL;
}

int symphony_open(const char *path, int out_rate)
{
	if (s_ready) {
		return 0;
	}
	if (sym_bank_open(path) != 0) {
		return -1;
	}
	s_rate = out_rate > 0 ? out_rate : 48000;
	sym_sampler_init((float)s_rate);
	sym_hall_init((float)s_rate);
	s_preloading = pthread_create(&s_preload, NULL, preload, NULL) == 0;
	s_ready = 1;
	if (getenv("PC98_SYM_DUMP") != NULL) {
		s_dump = fopen(getenv("PC98_SYM_DUMP"), "wb");
	}
	symphony_reset();
	return 0;
}

int symphony_available(void)
{
	return s_ready;
}

void symphony_close(void)
{
	if (s_preloading) {				/* it reads the recordings: they stay until it is done */
		pthread_join(s_preload, NULL);
		s_preloading = 0;
	}
	if (s_dump) {
		fclose(s_dump);
		s_dump = NULL;
	}
	s_ready = 0;
	sym_bank_close();
}

void symphony_reset(void)
{
	if (!s_ready) {
		return;
	}
	s_per = (float)s_rate * (float)TAP_FRAMES / (float)score_tap_rate();
	s_qn = 0;
	s_left = 0.0f;
	score_tap_skip();
	sym_arranger_reset();
	sym_sampler_reset();
	sym_hall_reset();
}

/* the next record's time begins */
static void next_record(void)
{
	static int starved;			/* records of time in a row with nothing new from the chips */
	int got = 0;

	if (s_qn < QUEUE) {
		got = (int)score_tap_read(&s_q[s_qn], (UINT)(QUEUE - s_qn));
		if (s_dump != NULL && got > 0) {
			fwrite(&s_q[s_qn], sizeof(TapFrame), (size_t)got, s_dump);
			fflush(s_dump);
		}
		s_qn += got;
	}
	starved = got ? 0 : starved + 1;
	if (starved > 40) {
		/* the machine stands still (the settings window): what waits is dropped and what sounds is let go */
		if (s_dump != NULL && starved == 41) {
			TapFrame mark;			/* where the machine stood still: pad 1 */

			memset(&mark, 0, sizeof(mark));
			mark.pad = 1;
			fwrite(&mark, sizeof(mark), 1, s_dump);
			fflush(s_dump);
		}
		s_qn = 0;
		sym_arranger_idle();
	}
	else if (s_qn > SYM_LOOKAHEAD) {
		int played = 0;

		/* far too many waiting (the output stood still): the oldest are played without their time */
		do {
			sym_arranger_tick(&s_q[played], &s_q[played + 1]);
			played++;
		} while (s_qn - played > SYM_LOOKAHEAD + 24);
		s_qn -= played;
		memmove(s_q, s_q + played, (size_t)s_qn * sizeof(TapFrame));
	}
	else if (s_qn == 0) {
		sym_arranger_idle();		/* nothing comes from the chips: the machine stands still */
	}
	/* else: fewer than the arranger needs to see ahead. Time passes, the queue fills */
	s_left += s_per;
}

void symphony_render(int16_t *out_lr, int frames, int volume)
{
	const float gain = MASTER * 32767.0f * (float)volume / 100.0f;
	float *bus[SYM_SEATS];
	int i;

	if (!s_ready) {
		return;
	}
	for (i = 0; i < SYM_SEATS; i++) {
		bus[i] = s_bus_mem[i];
	}
	while (frames > 0) {
		int n;

		if (s_left < 1.0f) {
			next_record();
		}
		n = (int)s_left;
		if (n > frames) n = frames;
		if (n > CHUNK) n = CHUNK;
		if (n < 1) n = 1;
		for (i = 0; i < SYM_SEATS; i++) {
			memset(s_bus_mem[i], 0, (size_t)n * sizeof(float));
		}
		sym_sampler_render(bus, n);
		sym_hall_process(bus, n, s_out);
		for (i = 0; i < 2 * n; i++) {
			const float v = (float)out_lr[i] + s_out[i] * gain;

			out_lr[i] = (int16_t)(v > 32767.0f ? 32767.0f : v < -32768.0f ? -32768.0f : v);
		}
		out_lr += 2 * n;
		frames -= n;
		s_left -= (float)n;
	}
}
