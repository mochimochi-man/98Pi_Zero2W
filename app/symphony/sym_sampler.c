/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * sym_sampler.c - Symphony's sampler: up to SYM_VOICES recordings at once, each read at its own pitch with a
 * four-point (Catmull-Rom) interpolation, through a one-pole low-pass for its brightness, into its seat's bus.
 *
 * One voice is one recording: the dynamic is chosen at the note's start (by the caller), and what changes during the
 * note (pitch, level, brightness) is followed smoothly - a first-order glide on each, so that nothing ever steps.
 *
 * A voice taken for a new note while it still sounds is not cut: it is handed to a "ghost" that fades it out over
 * 3ms where it was, and the voice starts the new note at once. Handles carry the voice's generation, so that the
 * old note's handle no longer reaches the voice.
 *
 * Rendering allocates nothing and makes no system call. */
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "sym_bank.h"
#include "sym_sampler.h"

#define GLIDE_HZ_S	0.008f		/* time constants of the glides */
#define GLIDE_GAIN_S	0.010f
#define GLIDE_BRIGHT_S	0.020f
#define DARK_HZ		250.0f		/* the low-pass's corner at bright 0 (bright 1: open) */
#define STEAL_S		0.003f		/* a taken voice fades out over this */
#define LOOP_OFF_S	0.003f		/* note_off of a looped note without a release time */
#define END_LEVEL	0.001f		/* -60dB: a released voice ends here */
#define MAX_STEP	32.0f		/* samples of the recording per output sample, at most */
#define ANTI_DENORMAL	1e-20f

#define IDX_BITS	6		/* handle = generation << IDX_BITS | voice */
#define GEN_MASK	0xffffffu

typedef struct {
	const int16_t	*pcm;		/* the zone's first sample */
	int32_t		len, ls, le;	/* le 0: one-shot */
	int32_t		idx;		/* place in the recording: idx + frac */
	float		frac;
	float		scale;		/* the pitch ratio per hz: zone rate / root / output rate */
	float		zgain;		/* the zone's own gain, over full scale */
	float		step, step_t;	/* pitch ratio, current and target */
	float		amp, amp_t;	/* gain (with the zone's own), current and target */
	float		lc, lc_t;	/* low-pass coefficient (1 = open), current and target */
	float		lp;		/* low-pass state */
	float		att, att_inc;	/* attack ramp, 0..1 */
	float		rel, rel_mul;	/* release envelope and its factor per sample */
	float		fade, fade_dec;	/* ghosts: the fade-out (1 .. 0, shaped as a smoothstep) */
	int		seat;
	int		line;		/* the line it plays (sym_sampler_line), whose gain it takes and whose level it adds to */
	int		on;
	int		released;
	int		looped;		/* has come round its loop */
	uint32_t	gen;
} Voice;

static Voice s_voice[SYM_VOICES];
static Voice s_ghost[SYM_VOICES];
static float s_rate = 48000.0f;
static float s_a_hz, s_a_gain, s_a_bright;	/* glide coefficients per sample */
static float s_dark_log;			/* log of the low-pass coefficient at bright 0 */
static int s_line = SYM_LINES - 1;		/* the line the notes started now belong to */
static float s_any;				/* where in its loop the last SYM_FROM_ANY note started (0..1) */
static float s_line_gain[SYM_LINES];		/* each line's gain over its voices' own */
static float s_line_sq[SYM_LINES];		/* each line's output, squared and summed, since sym_sampler_line_rms */
static int s_line_frames;

_Static_assert(SYM_VOICES <= (1 << IDX_BITS), "voice index must fit the handle");

static float glide_coef(float tau)
{
	return 1.0f - expf(-1.0f / (tau * s_rate));
}

void sym_sampler_init(float out_rate)
{
	s_rate = out_rate > 0.0f ? out_rate : 48000.0f;
	s_a_hz = glide_coef(GLIDE_HZ_S);
	s_a_gain = glide_coef(GLIDE_GAIN_S);
	s_a_bright = glide_coef(GLIDE_BRIGHT_S);
	s_dark_log = logf(1.0f - expf(-2.0f * (float)M_PI * DARK_HZ / s_rate));
	sym_sampler_reset();
}

void sym_sampler_reset(void)
{
	int i;

	for (i = 0; i < SYM_VOICES; i++) {
		s_voice[i].on = 0;
		s_ghost[i].on = 0;
	}
	s_any = 0.0f;
	for (i = 0; i < SYM_LINES; i++) {
		s_line_gain[i] = 1.0f;
		s_line_sq[i] = 0.0f;
	}
	s_line_frames = 0;
}

void sym_sampler_line(int line)
{
	s_line = (line >= 0 && line < SYM_LINES) ? line : SYM_LINES - 1;
}

void sym_sampler_line_gain(int line, float gain)
{
	if (line >= 0 && line < SYM_LINES && isfinite(gain) && gain >= 0.0f) {
		s_line_gain[line] = gain;
	}
}

void sym_sampler_line_rms(float rms[SYM_LINES])
{
	int i;

	for (i = 0; i < SYM_LINES; i++) {
		rms[i] = s_line_frames > 0 ? sqrtf(s_line_sq[i] / (float)s_line_frames) : 0.0f;
		s_line_sq[i] = 0.0f;
	}
	s_line_frames = 0;
}

static float clamp01(float x)
{
	return x > 1.0f ? 1.0f : (x > 0.0f ? x : 0.0f);	/* NaN goes to 0 */
}

static float bright_coef(float bright)
{
	return expf(s_dark_log * (1.0f - clamp01(bright)));
}

static float level(const Voice *v)
{
	return v->amp * v->att * v->rel;
}

static Voice *from_handle(int handle)
{
	Voice *v;

	if (handle < 0) {
		return NULL;
	}
	v = &s_voice[handle & ((1 << IDX_BITS) - 1)];
	if ((handle & ((1 << IDX_BITS) - 1)) >= SYM_VOICES || !v->on || v->gen != ((uint32_t)handle >> IDX_BITS)) {
		return NULL;
	}
	return v;
}

/* the voice for a new note: a free one, else the quietest released one, else the quietest */
static int take_voice(void)
{
	int i, best = -1, best_rel = 0;
	float best_l = 0.0f;

	for (i = 0; i < SYM_VOICES; i++) {
		if (!s_voice[i].on) {
			return i;
		}
	}
	for (i = 0; i < SYM_VOICES; i++) {
		const Voice *v = &s_voice[i];
		const float l = level(v);

		if (best < 0 || (v->released && !best_rel) || (v->released == best_rel && l < best_l)) {
			best = i;
			best_rel = v->released;
			best_l = l;
		}
	}
	return best;
}

/* hand a sounding voice to a ghost, which fades it out */
static void to_ghost(const Voice *v)
{
	int i, g = 0;

	for (i = 0; i < SYM_VOICES; i++) {
		if (!s_ghost[i].on) {
			g = i;
			break;
		}
		if (s_ghost[i].fade < s_ghost[g].fade) {
			g = i;		/* all busy: the one nearest its end */
		}
	}
	s_ghost[g] = *v;
	s_ghost[g].fade = 1.0f;
	s_ghost[g].fade_dec = 1.0f / (STEAL_S * s_rate);
}

int sym_note_on(int zone, float hz, float gain, float bright, int seat, float attack_ms, int start_in_loop)
{
	const SymBankZone *z = sym_bank_zone(zone);
	const int16_t *pcm = sym_bank_pcm();
	Voice *v;
	uint32_t gen;
	int i;

	if (z == NULL || pcm == NULL || !(hz > 0.0f) || !isfinite(hz) || seat < 0 || seat >= SYM_SEATS) {
		return -1;
	}
	i = take_voice();
	v = &s_voice[i];
	if (v->on) {
		to_ghost(v);
	}
	gen = (v->gen + 1) & GEN_MASK;
	memset(v, 0, sizeof(*v));
	v->gen = gen;
	v->pcm = pcm + z->offset;
	v->len = (int32_t)z->length;
	v->ls = (int32_t)z->loop_start;
	v->le = (int32_t)z->loop_end;
	if (start_in_loop == SYM_FROM_LOOP) {
		v->idx = v->le > 0 ? v->ls : 0;
	}
	else if (start_in_loop == SYM_FROM_ANY) {
		/* each one further on by the golden ratio of the loop: never twice the same stretch of the recording */
		s_any += 0.6180340f;
		s_any -= floorf(s_any);
		v->idx = v->le > v->ls + 4 ? v->ls + (int32_t)(s_any * (float)(v->le - v->ls - 4)) : 0;
	}
	else if (start_in_loop == SYM_FROM_ONSET || start_in_loop == SYM_FROM_SPOKEN) {
		v->idx = sym_bank_start_at(zone, start_in_loop == SYM_FROM_SPOKEN);
		if (v->idx < 0 || v->idx + 4 >= v->len) v->idx = 0;
	}
	else {
		v->idx = 0;
	}
	v->scale = (float)z->rate / (z->root_hz * s_rate);
	v->step = v->step_t = fminf(hz * v->scale, MAX_STEP);
	v->zgain = z->gain * (1.0f / 32768.0f);
	v->amp = v->amp_t = (isfinite(gain) && gain > 0.0f ? gain : 0.0f) * v->zgain;
	v->lc = v->lc_t = bright_coef(bright);
	if (attack_ms > 0.0f && isfinite(attack_ms)) {
		v->att_inc = 1.0f / (attack_ms * 0.001f * s_rate);
	} else {
		v->att = 1.0f;
	}
	v->rel = 1.0f;
	v->rel_mul = 1.0f;
	v->fade = 1.0f;
	v->seat = seat;
	v->line = s_line;
	v->on = 1;
	return (int)((gen << IDX_BITS) | (uint32_t)i);
}

void sym_note_set(int handle, float hz, float gain, float bright)
{
	Voice *v = from_handle(handle);

	if (v == NULL) {
		return;
	}
	if (hz > 0.0f && isfinite(hz)) {
		v->step_t = fminf(hz * v->scale, MAX_STEP);
	}
	if (isfinite(gain)) {
		v->amp_t = (gain > 0.0f ? gain : 0.0f) * v->zgain;
	}
	if (isfinite(bright)) {
		v->lc_t = bright_coef(bright);
	}
}

void sym_note_off(int handle, float release_ms)
{
	Voice *v = from_handle(handle);

	if (v == NULL) {
		return;
	}
	if (!(release_ms > 0.0f) || !isfinite(release_ms)) {
		if (v->le == 0) {
			v->released = 1;	/* a one-shot rings to its end (or keeps a release it was given) */
			return;
		}
		release_ms = LOOP_OFF_S * 1000.0f;
	}
	v->released = 1;
	v->rel_mul = powf(END_LEVEL, 1.0f / (release_ms * 0.001f * s_rate));
}

int sym_note_alive(int handle)
{
	return from_handle(handle) != NULL;
}

/* a sample of the recording, in the order it is played: past a loop's end it is the loop's start again, and once the
 * loop has come round, before its start is its end */
static inline float at(const Voice *v, int32_t k, int looped)
{
	if (v->le > 0) {
		if (k >= v->le) {
			k -= v->le - v->ls;
		} else if (looped && k < v->ls) {
			k += v->le - v->ls;
		}
	} else if (k >= v->len) {
		return 0.0f;
	}
	return k < 0 ? 0.0f : (float)v->pcm[k];
}

/* adds the voice into out at the line's gain lg; clears v->on when it has ended. Returns what it added, squared */
static float render_voice(Voice *v, float *out, int frames, float lg)
{
	float sq = 0.0f;
	const int16_t *pcm = v->pcm;
	const int32_t lim = v->le > 0 ? v->le : v->len;
	const int32_t span = v->le - v->ls;
	const float a_hz = s_a_hz, a_gain = s_a_gain, a_bright = s_a_bright;
	const float step_t = v->step_t, amp_t = v->amp_t, lc_t = v->lc_t;
	const float att_inc = v->att_inc, rel_mul = v->rel_mul, fade_dec = v->fade_dec;
	int32_t idx = v->idx;
	int looped = v->looped;
	int32_t lo = looped ? v->ls + 1 : 1;	/* the fast path reads idx - 1 straight from the recording from here */
	float frac = v->frac, step = v->step, amp = v->amp, lc = v->lc, lp = v->lp;
	float att = v->att, rel = v->rel, fade = v->fade;
	int i, ended = 0;

	for (i = 0; i < frames; i++) {
		float s0, s1, s2, s3, x;

		if (idx >= lo && idx + 2 < lim) {
			const int16_t *p = pcm + idx;

			s0 = p[-1];
			s1 = p[0];
			s2 = p[1];
			s3 = p[2];
		} else {
			s0 = at(v, idx - 1, looped);
			s1 = at(v, idx, looped);
			s2 = at(v, idx + 1, looped);
			s3 = at(v, idx + 2, looped);
		}
		{	/* Catmull-Rom */
			const float b = 0.5f * (s2 - s0);
			const float c = s0 - 2.5f * s1 + 2.0f * s2 - 0.5f * s3;
			const float d = 0.5f * (s3 - s0) + 1.5f * (s1 - s2);

			x = ((d * frac + c) * frac + b) * frac + s1;
		}
		lp += lc * (x - lp) + ANTI_DENORMAL;
		{
			const float y = lp * amp * att * rel * (fade * fade * (3.0f - 2.0f * fade)) * lg;	/* smoothstep: no corner */

			out[i] += y;
			sq += y * y;
		}
		att = fminf(att + att_inc, 1.0f);
		rel *= rel_mul;
		fade = fmaxf(fade - fade_dec, 0.0f);
		step += (step_t - step) * a_hz;
		amp += (amp_t - amp) * a_gain;
		lc += (lc_t - lc) * a_bright;
		frac += step;
		{
			const int32_t n = (int32_t)frac;

			frac -= (float)n;
			idx += n;
		}
		if (idx >= lim) {
			if (v->le == 0) {
				ended = 1;
				break;
			}
			idx = v->ls + (idx - v->ls) % span;
			looped = 1;
			lo = v->ls + 1;
		}
	}
	v->idx = idx;
	v->frac = frac;
	v->step = step;
	v->amp = amp;
	v->lc = lc;
	v->lp = lp;
	v->att = att;
	v->rel = rel;
	v->fade = fade;
	v->looped = looped;
	if (ended || rel < END_LEVEL || fade <= 0.0f) {
		v->on = 0;
	}
	return sq;
}

void sym_sampler_render(float *bus[SYM_SEATS], int frames)
{
	int i;

	if (frames <= 0) {
		return;
	}
	for (i = 0; i < SYM_VOICES; i++) {
		Voice *v = &s_voice[i], *g = &s_ghost[i];

		if (v->on && bus[v->seat] != NULL) {
			s_line_sq[v->line] += render_voice(v, bus[v->seat], frames, s_line_gain[v->line]);
		}
		if (g->on && bus[g->seat] != NULL) {
			s_line_sq[g->line] += render_voice(g, bus[g->seat], frames, s_line_gain[g->line]);
		}
	}
	s_line_frames += frames;
}

int sym_sampler_active(void)
{
	int i, n = 0;

	for (i = 0; i < SYM_VOICES; i++) {
		n += s_voice[i].on;
	}
	return n;
}
