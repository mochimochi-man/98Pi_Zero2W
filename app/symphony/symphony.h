/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * symphony.h - Symphony: an orchestra plays what the sound chips play (SYMPHONY_DESIGN.md). The chips write the notes
 * down (core/sound/score_tap.c); this reads them, arranges them for the players and renders the hall at the output's
 * own rate, to be added to what the machine's mixer sends out. */
#ifndef SYMPHONY_H
#define SYMPHONY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the recordings: <path> is SYMPHONY.BNK. 0 = they are there (they are read in on a thread of their own) */
int	symphony_open(const char *path, int out_rate);
int	symphony_available(void);
/* the recordings let go of (the card can then be unmounted); only with nothing rendering */
void	symphony_close(void);
void	symphony_reset(void);			/* silence, and what the chips wrote so far forgotten */
/* `frames` stereo frames at the output rate, added to out_lr (saturating). volume: percent */
void	symphony_render(int16_t *out_lr, int frames, int volume);

#ifdef __cplusplus
}
#endif

#endif
