/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * audio_fx.h - the sound effects and the clock-drift resampler (audio_fx.c). */
#ifndef AUDIO_FX_H
#define AUDIO_FX_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 0 Original, 2 Hall, 3 Synthesizer, 4 Orchestra, 5 Symphony (1 is retired and reads as 0) */
void	audio_set_fx(int mode);
int	audio_get_fx(void);

bool	fx_init(int rate);
void	fx_reset(void);
/* in: ring frames (FM L, FM R, beep L, beep R); out: stereo frames */
void	fx_process(const int16_t *in, int16_t *out, int frames, int mode);
void	fx_mix_plain(const int16_t *in, int16_t *out, int frames);

/* the machine and the output run on different clocks: each block is read a fraction of a percent faster or slower
 * so that what waits in the output stays at the target */
typedef struct {
	float	phase;		/* where the next output frame falls, in input frames from the start of the block */
	float	fill_avg;	/* the queue's fill, smoothed, in frames */
	int16_t	last[2];	/* the previous block's last frame */
} resampler;
float	fx_rs_step(resampler *rs, float fill_frames, float target_frames);
int	fx_rs_run(resampler *rs, const int16_t *in, int frames, float step, int16_t *out);

#ifdef __cplusplus
}
#endif

#endif
