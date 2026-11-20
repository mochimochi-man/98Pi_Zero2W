/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * sym_sampler.h - Symphony's sampler (sym_sampler.c): the bank's recordings played at any pitch, into the seats'
 * mono buses. */
#ifndef SYM_SAMPLER_H
#define SYM_SAMPLER_H

#ifdef __cplusplus
extern "C" {
#endif

#define SYM_SEATS	10
#define SYM_VOICES	48

void	sym_sampler_init(float out_rate);	/* 48000 */
void	sym_sampler_reset(void);		/* all voices silent at once */
/* start a note: returns a handle (>= 0), or -1. gain: linear, 1.0 = the zone at its calibrated level (zone->gain is
 * applied inside); bright: 0..1 (1 = as recorded, lower = a one-pole low-pass, darker); seat: 0..SYM_SEATS-1;
 * attack_ms: fade-in (0 = the recording's own attack from its first sample; > 0 also for notes started inside the
 * loop: see start_in_loop). start_in_loop: where in the recording the note starts (SYM_FROM_*) */
enum { SYM_FROM_FIRST, SYM_FROM_LOOP, SYM_FROM_ONSET, SYM_FROM_SPOKEN, SYM_FROM_ANY };	/* its first sample, its loop,
									 * where it starts to sound, where it has spoken (sym_bank_start_at),
									 * somewhere in its loop (another place each time) */
int	sym_note_on(int zone, float hz, float gain, float bright, int seat, float attack_ms, int start_in_loop);
void	sym_note_set(int handle, float hz, float gain, float bright);	/* new targets; glided, never stepped */
void	sym_note_off(int handle, float release_ms);
int	sym_note_alive(int handle);
/* render `frames` frames, adding into bus[seat][0..frames-1] (mono per seat) */
void	sym_sampler_render(float *bus[SYM_SEATS], int frames);
int	sym_sampler_active(void);		/* voices sounding */
/* lines: the notes started after sym_sampler_line(n) belong to line n (0..SYM_LINES-1; the last one is everything
 * else). A line's voices are played at its gain (sym_sampler_line_gain, 1 at reset), and what they have put out is
 * measured: sym_sampler_line_rms gives each line's RMS over the frames rendered since it was last called */
#define SYM_LINES	8
void	sym_sampler_line(int line);
void	sym_sampler_line_gain(int line, float gain);
void	sym_sampler_line_rms(float rms[SYM_LINES]);

#ifdef __cplusplus
}
#endif

#endif
