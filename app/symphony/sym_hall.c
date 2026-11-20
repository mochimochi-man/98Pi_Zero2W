/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * sym_hall.c - Symphony's concert hall, heard from the middle of the stalls.
 *
 * Each seat on the stage: its direct sound panned (equal power), a little quieter and darker the further back it
 * sits; six early reflections (the side walls, the wall behind the stage, the ceiling, the rear wall, and the
 * ceiling by way of the stage wall - plain mirror images of the seat in a shoebox hall), each with its own time and
 * side; and a send into the reverberation, more from the back of the stage.
 *
 * The reverberation: a 20ms pre-delay, four allpasses to diffuse the input, then a feedback delay network of eight
 * lines (prime lengths, a Hadamard matrix, a one-pole low-pass in each line for the decay: longer in the lows than
 * in the highs). Left and right are taken from the lines with two orthogonal sign patterns, so they are uncorrelated.
 *
 * Last, a soft clip. Processing allocates nothing. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "sym_hall.h"

/* ---- tuning ------------------------------------------------------------------------------------------------- */
#define HALL_DEPTH_DB		-4.0f		/* direct sound at depth 1, against depth 0 */
#define HALL_HICUT_NEAR		18000.0f	/* the seats' high cut (one-pole corner), depth 0 .. 1 */
#define HALL_HICUT_FAR		7000.0f
#define HALL_ER_GAIN		0.70f		/* early reflections, against what 1/r and the walls give */
#define HALL_SEND_NEAR		0.75f		/* send into the reverberation, depth 0 .. 1 */
#define HALL_SEND_FAR		1.00f
#define HALL_REV_GAIN		0.375f		/* the reverberation's output */
#define HALL_PREDELAY_MS	20.0f
#define HALL_RT_LOW		2.15f		/* RT60 (s) at DC; the one-pole puts the mids at about 2.0 */
#define HALL_RT_HIGH		1.00f		/* RT60 (s) at HALL_RT_HIGH_HZ */
#define HALL_RT_HIGH_HZ		8000.0f
#define HALL_CLIP_KNEE		0.80f		/* the soft clip starts here; the output stays within +-1.0 */

/* the hall (metres): a shoebox, the wall behind the stage at y = 0, the listener in the middle of the stalls */
#define ROOM_HALF_W		13.0f
#define ROOM_LEN		36.0f
#define ROOM_H			14.0f
#define STAGE_HALF_W		8.0f		/* pan +-1 */
#define STAGE_FRONT		10.0f		/* y of depth 0 */
#define STAGE_BACK		2.0f		/* y of depth 1 */
#define SOURCE_Z		1.5f
#define LISTEN_Y		28.0f
#define LISTEN_Z		1.2f
#define SOUND_SPEED		343.0f
#define ER_MIN_MS		8.0f
#define ER_MAX_MS		80.0f

/* the seats, as seen from the stalls: pan (-1 left .. +1 right), depth (0 front .. 1 back) */
static const float k_seat[SYM_SEATS][2] = {
	{-0.55f, 0.15f},	/* 0 first violins */
	{-0.25f, 0.25f},	/* 1 second violins */
	{ 0.20f, 0.25f},	/* 2 violas */
	{ 0.50f, 0.20f},	/* 3 celli */
	{ 0.75f, 0.40f},	/* 4 double basses */
	{ 0.00f, 0.50f},	/* 5 woodwinds */
	{-0.35f, 0.65f},	/* 6 horns */
	{ 0.35f, 0.70f},	/* 7 trumpets, trombones, tuba */
	{-0.10f, 0.90f},	/* 8 percussion, timpani */
	{-0.70f, 0.45f},	/* 9 harp, mallets */
};

/* ---- ------------------------------------------------------------------------------------------------------- */
#define BLOCK		1024
#define N_TAP		6
#define N_AP		4
#define N_LINE		8
#define ANTI_DENORMAL	1e-20f

static const float k_ap_ms[N_AP] = {4.77f, 3.59f, 12.73f, 9.31f};	/* the diffusers (Dattorro's input chain) */
static const float k_ap_g[N_AP] = {0.75f, 0.75f, 0.625f, 0.625f};
static const float k_line_ms[N_LINE] = {31.3f, 36.7f, 41.9f, 47.3f, 53.1f, 59.9f, 67.3f, 77.9f};
static const float k_out_l[N_LINE] = {1, -1, 1, -1, 1, -1, 1, -1};	/* two orthogonal Hadamard rows */
static const float k_out_r[N_LINE] = {1, 1, -1, -1, 1, 1, -1, -1};
static const float k_in[N_LINE] = {1, 1, 1, 1, -1, -1, -1, -1};

typedef struct {
	float	c;			/* high cut coefficient */
	float	lp;
	float	dl, dr;			/* direct sound */
	float	send;
	int	tap[N_TAP];		/* delays (samples) */
	float	tl[N_TAP], tr[N_TAP];
	int	quiet;			/* samples of silence in a row */
} Seat;

typedef struct {
	float	*buf;
	int	len, pos;
	float	g;			/* allpass coefficient, or the line's gain at DC */
	float	a;			/* the line's low-pass pole */
	float	lp;
} Line;

static Seat s_seat[SYM_SEATS];
static float *s_mem;
static float *s_er;			/* SYM_SEATS lines of s_er_len */
static int s_er_len, s_er_w;
static float *s_pd;
static int s_pd_len, s_pd_mask, s_pd_w, s_pd_delay;
static Line s_ap[N_AP], s_line[N_LINE];
static float s_rate;
static float s_L[BLOCK], s_R[BLOCK], s_send[BLOCK];

static int is_prime(int n)
{
	int d;

	if (n < 2) {
		return 0;
	}
	for (d = 2; d * d <= n; d++) {
		if (n % d == 0) {
			return 0;
		}
	}
	return 1;
}

static int prime_near(float samples)
{
	int n = (int)lrintf(samples), k;

	for (k = 0;; k++) {
		if (is_prime(n + k)) {
			return n + k;
		}
		if (n - k > 2 && is_prime(n - k)) {
			return n - k;
		}
	}
}

static int pow2_at_least(int n)
{
	int p = 1;

	while (p < n) {
		p <<= 1;
	}
	return p;
}

static void pan_gains(float pan, float *l, float *r)
{
	const float t = (pan + 1.0f) * (float)M_PI * 0.25f;

	*l = cosf(t);
	*r = sinf(t);
}

static void seat_setup(int i)
{
	Seat *s = &s_seat[i];
	const float pan = k_seat[i][0], depth = k_seat[i][1];
	const float xs = pan * STAGE_HALF_W, ys = STAGE_FRONT + (STAGE_BACK - STAGE_FRONT) * depth, zs = SOURCE_Z;
	const float level = powf(10.0f, HALL_DEPTH_DB * depth / 20.0f);
	const float fc = HALL_HICUT_NEAR * powf(HALL_HICUT_FAR / HALL_HICUT_NEAR, depth);
	/* the image sources: x, y, z, and the walls' reflection */
	const float img[N_TAP][4] = {
		{-2.0f * ROOM_HALF_W - xs, ys, zs, 0.75f},			/* left wall */
		{ 2.0f * ROOM_HALF_W - xs, ys, zs, 0.75f},			/* right wall */
		{xs, -ys, zs, 0.80f},						/* the wall behind the stage */
		{xs, ys, 2.0f * ROOM_H - zs, 0.65f},				/* ceiling */
		{xs, 2.0f * ROOM_LEN - ys, zs, 0.50f},				/* rear wall */
		{xs, -ys, 2.0f * ROOM_H - zs, 0.80f * 0.65f},			/* stage wall, then ceiling */
	};
	const float dx = xs, dy = LISTEN_Y - ys, dz = zs - LISTEN_Z;
	const float r_dir = sqrtf(dx * dx + dy * dy + dz * dz);
	int t;

	s->c = 1.0f - expf(-2.0f * (float)M_PI * fc / s_rate);
	pan_gains(pan, &s->dl, &s->dr);
	s->dl *= level;
	s->dr *= level;
	s->send = HALL_SEND_NEAR + (HALL_SEND_FAR - HALL_SEND_NEAR) * depth;
	for (t = 0; t < N_TAP; t++) {
		const float x = img[t][0], y = LISTEN_Y - img[t][1], z = img[t][2] - LISTEN_Z;
		const float r = sqrtf(x * x + y * y + z * z), side = x / sqrtf(x * x + y * y);
		float ms = (r - r_dir) / SOUND_SPEED * 1000.0f, g = HALL_ER_GAIN * img[t][3] * r_dir / r * level;

		ms = fminf(fmaxf(ms, ER_MIN_MS), ER_MAX_MS);
		s->tap[t] = (int)lrintf(ms * 0.001f * s_rate);
		pan_gains(side, &s->tl[t], &s->tr[t]);
		s->tl[t] *= g;
		s->tr[t] *= g;
	}
}

/* the line's low-pass, g * (1 - a) / (1 - a z^-1): its gain at DC and at HALL_RT_HIGH_HZ give the two RT60s */
static void line_setup(Line *l)
{
	const float g0 = powf(10.0f, -3.0f * (float)l->len / (HALL_RT_LOW * s_rate));
	const float gh = powf(10.0f, -3.0f * (float)l->len / (HALL_RT_HIGH * s_rate));
	const double r = gh / g0, c = cos(2.0 * M_PI * HALL_RT_HIGH_HZ / s_rate);
	const double A = 1.0 - r * r, B = 1.0 - r * r * c;

	l->g = g0;
	l->a = A > 1e-9 ? (float)((B - sqrt(B * B - A * A)) / A) : 0.0f;
}

void sym_hall_init(float rate)
{
	size_t total;
	float *p;
	int i;

	s_rate = rate > 0.0f ? rate : 48000.0f;
	s_er_len = pow2_at_least((int)(ER_MAX_MS * 0.001f * s_rate) + BLOCK + 1);
	s_pd_delay = (int)lrintf(HALL_PREDELAY_MS * 0.001f * s_rate);
	s_pd_len = pow2_at_least(s_pd_delay + BLOCK + 1);
	s_pd_mask = s_pd_len - 1;
	total = (size_t)SYM_SEATS * s_er_len + s_pd_len;
	for (i = 0; i < N_AP; i++) {
		s_ap[i].len = prime_near(k_ap_ms[i] * 0.001f * s_rate);
		s_ap[i].g = k_ap_g[i];
		total += s_ap[i].len;
	}
	for (i = 0; i < N_LINE; i++) {
		s_line[i].len = prime_near(k_line_ms[i] * 0.001f * s_rate);
		line_setup(&s_line[i]);
		total += s_line[i].len;
	}
	free(s_mem);
	s_mem = calloc(total, sizeof(float));
	if (s_mem == NULL) {
		return;
	}
	p = s_mem;
	s_er = p;
	p += (size_t)SYM_SEATS * s_er_len;
	s_pd = p;
	p += s_pd_len;
	for (i = 0; i < N_AP; i++) {
		s_ap[i].buf = p;
		p += s_ap[i].len;
	}
	for (i = 0; i < N_LINE; i++) {
		s_line[i].buf = p;
		p += s_line[i].len;
	}
	for (i = 0; i < SYM_SEATS; i++) {
		seat_setup(i);
	}
	sym_hall_reset();
}

void sym_hall_reset(void)
{
	size_t total = 0;
	int i;

	if (s_mem == NULL) {
		return;
	}
	total = (size_t)SYM_SEATS * s_er_len + s_pd_len;
	for (i = 0; i < N_AP; i++) {
		total += s_ap[i].len;
		s_ap[i].pos = 0;
	}
	for (i = 0; i < N_LINE; i++) {
		total += s_line[i].len;
		s_line[i].pos = 0;
		s_line[i].lp = 0.0f;
	}
	memset(s_mem, 0, total * sizeof(float));
	for (i = 0; i < SYM_SEATS; i++) {
		s_seat[i].lp = 0.0f;
		s_seat[i].quiet = s_er_len + 1;
	}
	s_er_w = 0;
	s_pd_w = 0;
}

static float soft_clip(float x)
{
	const float a = fabsf(x);

	if (a <= HALL_CLIP_KNEE) {
		return x;
	}
	return copysignf(HALL_CLIP_KNEE + (1.0f - HALL_CLIP_KNEE) * tanhf((a - HALL_CLIP_KNEE) / (1.0f - HALL_CLIP_KNEE)), x);
}

/* the seats into s_L, s_R (direct and early reflections) and s_send */
static void seats(float *bus[SYM_SEATS], int n)
{
	const int mask = s_er_len - 1, w = s_er_w;
	int i, k, t;

	memset(s_L, 0, sizeof(float) * n);
	memset(s_R, 0, sizeof(float) * n);
	memset(s_send, 0, sizeof(float) * n);
	for (k = 0; k < SYM_SEATS; k++) {
		Seat *s = &s_seat[k];
		const float *in = bus[k];
		float *er = s_er + (size_t)k * s_er_len;
		const float c = s->c, dl = s->dl, dr = s->dr, sg = s->send;
		float lp = s->lp;
		int sound = 0;

		if (in != NULL) {
			for (i = 0; i < n; i++) {
				if (in[i] != 0.0f) {
					sound = 1;
					break;
				}
			}
		}
		if (!sound) {
			/* silent for longer than its line: the line holds nothing, and nothing needs doing */
			if (s->quiet > s_er_len) {
				s->lp = 0.0f;
				continue;
			}
			s->quiet += n;
		} else {
			s->quiet = 0;
		}
		for (i = 0; i < n; i++) {
			const float x = in != NULL ? in[i] : 0.0f;

			lp += c * (x - lp) + ANTI_DENORMAL;
			er[(w + i) & mask] = lp;
			s_L[i] += lp * dl;
			s_R[i] += lp * dr;
			s_send[i] += lp * sg;
		}
		s->lp = lp;
		for (t = 0; t < N_TAP; t++) {
			const int d = s->tap[t];
			const float gl = s->tl[t], gr = s->tr[t];

			for (i = 0; i < n; i++) {
				const float v = er[(w + i - d) & mask];

				s_L[i] += v * gl;
				s_R[i] += v * gr;
			}
		}
	}
	s_er_w = (w + n) & mask;
}

static inline float allpass(Line *l, float x)
{
	const float bo = l->buf[l->pos];
	const float v = x - l->g * bo;

	l->buf[l->pos] = v;
	if (++l->pos == l->len) {
		l->pos = 0;
	}
	return bo + l->g * v;
}

/* the reverberation, added into s_L and s_R */
static void reverb(int n)
{
	const float norm = 0.35355339f;		/* 1 / sqrt(8): the Hadamard matrix, orthonormal */
	int i, k;

	for (i = 0; i < n; i++) {
		float x, o[N_LINE], f[N_LINE], l = 0.0f, r = 0.0f;

		s_pd[s_pd_w] = s_send[i] + ANTI_DENORMAL;
		x = s_pd[(s_pd_w - s_pd_delay) & s_pd_mask];
		s_pd_w = (s_pd_w + 1) & s_pd_mask;
		for (k = 0; k < N_AP; k++) {
			x = allpass(&s_ap[k], x);
		}
		for (k = 0; k < N_LINE; k++) {
			Line *ln = &s_line[k];

			o[k] = ln->buf[ln->pos];
			ln->lp = ln->g * (1.0f - ln->a) * o[k] + ln->a * ln->lp;
			f[k] = ln->lp;
			l += o[k] * k_out_l[k];
			r += o[k] * k_out_r[k];
		}
		/* Hadamard (fast Walsh-Hadamard transform) */
		for (k = 0; k < N_LINE; k += 2) {
			const float a = f[k], b = f[k + 1];

			f[k] = a + b;
			f[k + 1] = a - b;
		}
		for (k = 0; k < N_LINE; k += 4) {
			const float a0 = f[k], a1 = f[k + 1], b0 = f[k + 2], b1 = f[k + 3];

			f[k] = a0 + b0;
			f[k + 1] = a1 + b1;
			f[k + 2] = a0 - b0;
			f[k + 3] = a1 - b1;
		}
		for (k = 0; k < 4; k++) {
			const float a = f[k], b = f[k + 4];

			f[k] = a + b;
			f[k + 4] = a - b;
		}
		for (k = 0; k < N_LINE; k++) {
			Line *ln = &s_line[k];

			ln->buf[ln->pos] = f[k] * norm + x * k_in[k] * norm;
			if (++ln->pos == ln->len) {
				ln->pos = 0;
			}
		}
		s_L[i] += l * norm * HALL_REV_GAIN;
		s_R[i] += r * norm * HALL_REV_GAIN;
	}
}

void sym_hall_process(float *bus[SYM_SEATS], int frames, float *out_lr)
{
	int done = 0, i;

	while (done < frames) {
		const int n = frames - done > BLOCK ? BLOCK : frames - done;
		float *sub[SYM_SEATS];
		float *out = out_lr + 2 * (size_t)done;

		if (s_mem == NULL) {
			memset(out, 0, sizeof(float) * 2 * n);
			done += n;
			continue;
		}
		for (i = 0; i < SYM_SEATS; i++) {
			sub[i] = bus[i] != NULL ? bus[i] + done : NULL;
		}
		seats(sub, n);
		reverb(n);
		for (i = 0; i < n; i++) {
			out[2 * i] = soft_clip(s_L[i]);
			out[2 * i + 1] = soft_clip(s_R[i]);
		}
		done += n;
	}
}
