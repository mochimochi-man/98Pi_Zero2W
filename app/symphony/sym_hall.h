/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * sym_hall.h - Symphony's concert hall (sym_hall.c): the seats on the stage, their early reflections and the hall's
 * reverberation, heard from the middle of the stalls. */
#ifndef SYM_HALL_H
#define SYM_HALL_H

#include "sym_sampler.h"

#ifdef __cplusplus
extern "C" {
#endif

void	sym_hall_init(float rate);		/* 48000; allocates the delay lines once */
void	sym_hall_reset(void);
/* the seats' mono buses in, interleaved stereo out (overwritten, not added). frames <= 1024 */
void	sym_hall_process(float *bus[SYM_SEATS], int frames, float *out_lr);

#ifdef __cplusplus
}
#endif

#endif
