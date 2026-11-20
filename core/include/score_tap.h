/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * score_tap.h - what the sound chips are playing, written down as they render: the notes, not the sound. The host's
 * Symphony reads it and has an orchestra play them (SYMPHONY_DESIGN.md). Nothing here changes a chip. */
#ifndef SCORE_TAP_H
#define SCORE_TAP_H

#include <compiler.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TAP_FRAMES	64		/* output frames to a record: 2.9 ms at 22.05 kHz */
#define TAP_VOICES	6		/* 0..2 the FM channels, 3..5 the SSG's tone channels */
#define TAP_LEVEL_MAX	8191

typedef struct {
	float	hz;			/* the note sounding (FM: the channel's fundamental); 0 none */
	UINT16	level;			/* 0..TAP_LEVEL_MAX, linear: how loud the chip plays it now */
	UINT8	key;			/* FM: a carrier is keyed on. SSG: the level is not zero */
	UINT8	serial;			/* FM: goes up with every key-on. SSG: always 0 */
	UINT8	family;			/* ORCH_BOWED, ORCH_BRASS, ORCH_REED, ORCH_PLUCKED (chips.h) */
	UINT8	bright;			/* FM: 0..255, how hard the patch is modulated. SSG: 128 */
} TapVoice;

typedef struct {
	TapVoice v[TAP_VOICES];
	UINT16	noise_level;		/* 0..TAP_LEVEL_MAX: the loudest SSG channel with the noise on */
	UINT8	noise_period;		/* 0..31 */
	UINT8	pad;
} TapFrame;

/* the host reads the records in order; up to max of them, 0 when there are no new ones. A record the chips did not
 * write (Symphony was off) comes out silent */
UINT	score_tap_read(TapFrame *out, UINT max);
void	score_tap_skip(void);		/* forget what has not been read */
UINT	score_tap_rate(void);		/* the chips' output rate (frames a second): TAP_FRAMES of them to a record */

#ifdef __cplusplus
}
#endif

#endif
