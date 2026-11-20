/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * audio_fx.c - the sound effects and the clock-drift resampler, between the machine's mixer and the output
 * (98TAB5 main/audio_codec.cpp, the same arithmetic). A ring frame is four samples: the FM mix L, R and the beep
 * L, R - the effects go on the one and not the other. */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "audio_fx.h"

// ---- sound effects ----------------------------------------------------------
// The FM chip's output reaches the speaker as hard as it left the chip: at a
// 22kHz mix its upper harmonics fold back as a gritty edge, and the SSG's
// square waves keep their corners. These are optional colourings, applied
// here on the way to the codec - on this core, so the emulator pays nothing:
//
//   0  Original     native FM
//   1  retired      old Warm settings normalize to Original
//   2  Hall         filtered native FM with stereo room ambience
//   3  Synthesizer  procedural instrument replacement with ambience
//   4  Orchestra    an orchestra's instruments in place of the chip's, in a concert hall
//   5  Symphony     the chips are silent; app/symphony plays their notes at the output's own rate
void fm_orchestra_enable(int on);
static volatile int s_fx = 0;
static int s_fx_rate = 22050;

typedef struct {
    float b0, b1, b2, a1, a2;
    float z1[2], z2[2];
} biquad;

static void bq_set(biquad *f, float b0, float b1, float b2, float a0, float a1, float a2) {
    f->b0 = b0 / a0; f->b1 = b1 / a0; f->b2 = b2 / a0; f->a1 = a1 / a0; f->a2 = a2 / a0;
    f->z1[0] = f->z1[1] = f->z2[0] = f->z2[1] = 0.0f;
}

// RBJ cookbook.
static void bq_lowpass(biquad *f, float fs, float fc, float q) {
    const float w = 2.0f * (float)M_PI * fc / fs, c = cosf(w), al = sinf(w) / (2.0f * q);
    bq_set(f, (1 - c) / 2, 1 - c, (1 - c) / 2, 1 + al, -2 * c, 1 - al);
}

static void bq_lowshelf(biquad *f, float fs, float fc, float db) {
    const float A = powf(10.0f, db / 40.0f), w = 2.0f * (float)M_PI * fc / fs;
    const float c = cosf(w), sn = sinf(w), al = sn / 2.0f * sqrtf(2.0f);
    const float sa = 2.0f * sqrtf(A) * al;
    bq_set(f, A * ((A + 1) - (A - 1) * c + sa), 2 * A * ((A - 1) - (A + 1) * c),
           A * ((A + 1) - (A - 1) * c - sa), (A + 1) + (A - 1) * c + sa,
           -2 * ((A - 1) + (A + 1) * c), (A + 1) + (A - 1) * c - sa);
}

static inline float bq_run(biquad *f, int ch, float x) {
    const float y = f->b0 * x + f->z1[ch];
    f->z1[ch] = f->b1 * x - f->a1 * y + f->z2[ch];
    f->z2[ch] = f->b2 * x - f->a2 * y;
    return y;
}

// Freeverb's structure (parallel damped combs, then series allpasses), four
// combs a side, delays halved for 22kHz from its 44.1kHz tuning.
#define FX_COMBS 4
#define FX_ALLPS 2
#define FX_SPREAD 23                    // samples between the two sides' tunings
#define FX_WIDE_LEN 331                 // 15ms at 22kHz: the pseudo-stereo delay
static const int k_comb_len[FX_COMBS] = {558, 594, 639, 678};
static const int k_allp_len[FX_ALLPS] = {278, 220};

typedef struct {
    float *buf;
    int    len, pos;
    float  store;
} fx_line;

static fx_line s_comb[2][FX_COMBS];
static fx_line s_allp[2][FX_ALLPS];

// Orchestra's own room: a concert hall, not the studio above. Freeverb's full
// eight combs a side, half as long again, behind a 20ms pre-delay: a tail of
// about two seconds, which is what makes separate players one orchestra.
#define HALL_COMBS 8
#define HALL_ALLPS 4
#define HALL_PRE   441
static const int k_hall_comb[HALL_COMBS] = {809, 877, 937, 1009, 1069, 1151, 1223, 1297};
static const int k_hall_allp[HALL_ALLPS] = {278, 220, 170, 112};
static fx_line s_hcomb[2][HALL_COMBS];
static fx_line s_hallp[2][HALL_ALLPS];
static fx_line s_hpre;
static biquad  s_lp, s_shelf;
static bool    s_fx_ready = false;
static float  *s_wide;                  // FX_WIDE_LEN samples of the mono signal
static int     s_wide_pos;

static inline float comb_run(fx_line *c, float x, float fb, float damp) {
    const float y = c->buf[c->pos];
    c->store = y * (1.0f - damp) + c->store * damp;
    c->buf[c->pos] = x + c->store * fb;
    if (++c->pos >= c->len) {
        c->pos = 0;
    }
    return y;
}

static inline float allp_run(fx_line *a, float x) {
    const float b = a->buf[a->pos];
    a->buf[a->pos] = x + b * 0.5f;
    if (++a->pos >= a->len) {
        a->pos = 0;
    }
    return b - x;
}

static void line_clear(fx_line *c) {
    memset(c->buf, 0, sizeof(float) * c->len);
    c->pos = 0;
    c->store = 0.0f;
}

static bool line_alloc(fx_line *c, int len) {
    c->len = len;
    c->buf = (float *)malloc(sizeof(float) * (size_t)len);
    return c->buf != NULL;
}

void fx_reset(void) {
    const float fs = (float)s_fx_rate;
    bq_lowpass(&s_lp, fs, 6500.0f, 0.6f);
    bq_lowshelf(&s_shelf, fs, 180.0f, 5.0f);
    for (int ch = 0; ch < 2; ch++) {
        for (int k = 0; k < FX_COMBS; k++) {
            line_clear(&s_comb[ch][k]);
        }
        for (int k = 0; k < FX_ALLPS; k++) {
            line_clear(&s_allp[ch][k]);
        }
        for (int k = 0; k < HALL_COMBS; k++) {
            line_clear(&s_hcomb[ch][k]);
        }
        for (int k = 0; k < HALL_ALLPS; k++) {
            line_clear(&s_hallp[ch][k]);
        }
    }
    line_clear(&s_hpre);
    memset(s_wide, 0, sizeof(float) * FX_WIDE_LEN);
    s_wide_pos = 0;
}

bool fx_init(int rate) {
    s_fx_rate = rate;
    for (int ch = 0; ch < 2; ch++) {
        const int sp = ch ? FX_SPREAD : 0;   // the right side tuned a little apart from the left
        for (int k = 0; k < FX_COMBS; k++) {
            if (!line_alloc(&s_comb[ch][k], k_comb_len[k] + sp)) {
                return false;
            }
        }
        for (int k = 0; k < FX_ALLPS; k++) {
            if (!line_alloc(&s_allp[ch][k], k_allp_len[k] + sp)) {
                return false;
            }
        }
        for (int k = 0; k < HALL_COMBS; k++) {
            if (!line_alloc(&s_hcomb[ch][k], k_hall_comb[k] + sp)) {
                return false;
            }
        }
        for (int k = 0; k < HALL_ALLPS; k++) {
            if (!line_alloc(&s_hallp[ch][k], k_hall_allp[k] + sp)) {
                return false;
            }
        }
    }
    if (!line_alloc(&s_hpre, HALL_PRE)) {
        return false;
    }
    s_wide = (float *)malloc(sizeof(float) * FX_WIDE_LEN);
    if (!s_wide) {
        return false;
    }
    fx_reset();
    s_fx_ready = true;
    return true;
}

// A hard clip is a click every time a peak touches the top; the boost at the
// bottom and the reverb's tail make that common. Above 70% of full scale the
// curve bends over instead, smoothly, and never quite reaches it.
static inline int16_t fx_clip(float v) {
    float n = v * (1.0f / 32768.0f);
    const float a = fabsf(n);
    if (a > 0.7f) {
        const float e = a - 0.7f;
        n = copysignf(0.7f + 0.3f * e / (e + 0.3f), n);
    }
    return (int16_t)(n * 32767.0f);
}

// From ring frames (in) to stereo s16 frames (out): the effects on the FM mix,
// and the beep added after them untouched.
void fx_process(const int16_t *p, int16_t *o, int frames, int mode) {
    // Headroom for the shelf's boost and the reverb's tail; the codec's own
    // volume is where loudness belongs.
    const float pre = 0.6f;
    // The beep at the level the FM mix's direct sound comes out at, so the
    // two keep the balance they have with the effects off.
    const float dry = (mode >= 2) ? pre * 0.8f : pre;
    for (int i = 0; i < frames; i++) {
        float l = bq_run(&s_lp, 0, p[4 * i] * pre);
        float r = bq_run(&s_lp, 1, p[4 * i + 1] * pre);
        // Acoustic bass already has a strong fundamental. Keep Orchestra flat
        // below 180 Hz instead of inheriting the legacy 5 dB bass boost.
        if (mode != 4) {
            l = bq_run(&s_shelf, 0, l);
            r = bq_run(&s_shelf, 1, r);
        }
        if (mode == 4) {
            // The hall: the whole orchestra into one room, a moment late.
            const float in = s_hpre.buf[s_hpre.pos];
            s_hpre.buf[s_hpre.pos] = (l + r) * 0.015f;
            if (++s_hpre.pos >= s_hpre.len) {
                s_hpre.pos = 0;
            }
            float wl = 0.0f, wr = 0.0f;
            for (int k = 0; k < HALL_COMBS; k++) {
                wl += comb_run(&s_hcomb[0][k], in, 0.87f, 0.40f);
                wr += comb_run(&s_hcomb[1][k], in, 0.87f, 0.40f);
            }
            for (int k = 0; k < HALL_ALLPS; k++) {
                wl = allp_run(&s_hallp[0][k], wl);
                wr = allp_run(&s_hallp[1][k], wr);
            }
            l = l * 0.85f + wl * 0.85f + wr * 0.15f;
            r = r * 0.85f + wr * 0.85f + wl * 0.15f;
        } else if (mode >= 2) {
            const float in = (l + r) * 0.015f;
            float wl = 0.0f, wr = 0.0f;
            for (int k = 0; k < FX_COMBS; k++) {
                wl += comb_run(&s_comb[0][k], in, 0.83f, 0.35f);
                wr += comb_run(&s_comb[1][k], in, 0.83f, 0.35f);
            }
            for (int k = 0; k < FX_ALLPS; k++) {
                wl = allp_run(&s_allp[0][k], wl);
                wr = allp_run(&s_allp[1][k], wr);
            }
            // Pseudo-stereo (Lauridsen): the signal 15ms late, added to one
            // side and taken from the other. Each frequency leans left or
            // right by a different amount, so a mono chip opens out - and the
            // two sides still add back up to the original.
            const float m = (l + r) * 0.5f;
            const float d = s_wide[s_wide_pos];
            s_wide[s_wide_pos] = m;
            if (++s_wide_pos >= FX_WIDE_LEN) {
                s_wide_pos = 0;
            }
            // The reverb wider than freeverb's 1.0 as well: each side gets a
            // little of the other's tail, inverted.
            const float w1 = 1.25f, w2 = -0.25f;
            if (mode >= 3) {
                l = l * 0.8f + (wl * 0.9f + wr * 0.1f) * 1.5f;
                r = r * 0.8f + (wr * 0.9f + wl * 0.1f) * 1.5f;
            } else {
                l = l * 0.8f + d * 0.35f + (wl * w1 + wr * w2) * 1.3f;
                r = r * 0.8f - d * 0.35f + (wr * w1 + wl * w2) * 1.3f;
            }
        }
        o[2 * i] = fx_clip(l + p[4 * i + 2] * dry);
        o[2 * i + 1] = fx_clip(r + p[4 * i + 3] * dry);
    }
}

// Effects off: the FM mix and the beep added back together.
void fx_mix_plain(const int16_t *p, int16_t *o, int frames) {
    for (int i = 0; i < frames; i++) {
        for (int ch = 0; ch < 2; ch++) {
            const int v = p[4 * i + ch] + p[4 * i + 2 + ch];
            o[2 * i + ch] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
    }
}

void audio_set_fx(int mode) {
    s_fx = (mode >= 0 && mode <= 5 && mode != 1) ? mode : 0;
    fm_orchestra_enable(s_fx == 5 ? 3 : s_fx == 4 ? 2 : s_fx == 3 ? 1 : 0);
}

int audio_get_fx(void) {
    return s_fx;
}

// ---- clock drift -------------------------------------------------------------
// The emulator and the codec run on different clocks, so what is waiting in the ring drifts up or down. Correcting
// that by dropping or inserting whole frames is a small step in the wave each time - a crackle. Instead each block is
// resampled, a fraction of a percent faster or slower, which is smooth: the ring is held at RING_TARGET_MS and the
// codec's own buffer never runs dry.

// How fast to read the coming block: above 1 while the ring holds more than the target, below while it holds less.
float fx_rs_step(resampler *rs, float fill_frames, float target_frames) {
    rs->fill_avg += (fill_frames - rs->fill_avg) * (1.0f / 32.0f);
    const float step = 1.0f + (rs->fill_avg - target_frames) / target_frames * 0.002f;
    return step > 1.003f ? 1.003f : step < 0.997f ? 0.997f : step;
}

// Linear interpolation over [the previous block's last frame, this block]; returns the frames written to out.
int fx_rs_run(resampler *rs, const int16_t *in, int frames, float step, int16_t *out) {
    int n = 0;
    while (rs->phase < (float)frames) {
        const int i = (int)rs->phase;
        const float t = rs->phase - (float)i;
        const float l0 = i ? in[2 * (i - 1)] : rs->last[0], r0 = i ? in[2 * (i - 1) + 1] : rs->last[1];
        out[2 * n] = (int16_t)(l0 + (in[2 * i] - l0) * t);
        out[2 * n + 1] = (int16_t)(r0 + (in[2 * i + 1] - r0) * t);
        n++;
        rs->phase += step;
    }
    rs->phase -= (float)frames;
    rs->last[0] = in[2 * (frames - 1)];
    rs->last[1] = in[2 * (frames - 1) + 1];
    return n;
}

