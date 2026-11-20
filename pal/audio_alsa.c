/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * audio_alsa.c - the sound, through ALSA to HDMI.
 *
 * The machine's sound is 22050 Hz; the output is 48000 Hz, the one rate every HDMI device takes (some, capture
 * devices among them, take 44100 Hz badly). The conversion is a polyphase filter: 22050 x 320 / 147 = 48000, a
 * windowed sinc that passes the machine's band and removes its images. The caller is the sound thread: a full
 * device makes it wait, never the machine. */
#include <compiler.h>
#include <alsa/asoundlib.h>
#include <math.h>
#include "pal.h"

#define DEV_RATE	48000
#define TAPS		48		/* per phase */

static snd_pcm_t *s_pcm;
static SINT16 *s_out;
static UINT s_out_frames;		/* room in s_out */
static UINT s_up, s_down;		/* device rate / machine rate = s_up / s_down */
static float *s_tab;			/* [s_up][TAPS]: phase p, tap k weighs the input k frames back */
static float s_hist[2 * TAPS][2];	/* the last TAPS input frames, twice over so that a run of them is contiguous */
static UINT s_hpos;			/* where the next input frame goes (0..TAPS-1) */
static UINT s_phase;			/* of the next output frame, in 1/s_up of an input frame */
#ifdef PAL_LOG
static FILE *s_dump;			/* PAL_AUDIO_DUMP=file: what goes to the device, for a look at it */
#endif

static UINT gcd(UINT a, UINT b)
{
	while (b) {
		const UINT t = a % b;

		a = b;
		b = t;
	}
	return a;
}

static double bessel_i0(double x)
{
	double sum = 1.0, term = 1.0;
	int k;

	for (k = 1; k < 40; k++) {
		term *= (x / (2.0 * k)) * (x / (2.0 * k));
		sum += term;
	}
	return sum;
}

/* the low-pass prototype at the rate machine x s_up, cut a little under the machine's Nyquist, in s_up phases */
static int make_filter(void)
{
	const int n = (int)s_up * TAPS;
	const double fc = 0.5 / (double)s_up * 0.91, beta = 7.5, centre = (n - 1) / 2.0, i0b = bessel_i0(beta);
	int i;

	s_tab = (float *)malloc(sizeof(float) * (size_t)n);
	if (s_tab == NULL) {
		return -1;
	}
	for (i = 0; i < n; i++) {
		const double t = i - centre, r = t / centre;
		const double sinc = (fabs(t) < 1e-9) ? 1.0 : sin(2.0 * M_PI * fc * t) / (2.0 * M_PI * fc * t);
		const double win = bessel_i0(beta * sqrt(1.0 - r * r)) / i0b;

		/* prototype tap i belongs to phase i % s_up and weighs the input i / s_up frames back */
		s_tab[(size_t)(i % (int)s_up) * TAPS + (size_t)(i / (int)s_up)] = (float)(2.0 * fc * (double)s_up * sinc * win);
	}
	return 0;
}

static inline SINT16 to16(float v)
{
	const long s = lrintf(v);

	return (SINT16)((s > 32767) ? 32767 : (s < -32768) ? -32768 : s);
}

/* frames in at the machine's rate, frames out at the device's; returns the number written to out */
static UINT convert(const SINT16 *lr, UINT frames, SINT16 *out)
{
	UINT i, n = 0;
	int k;

	for (i = 0; i < frames; i++) {
		const float *h;

		s_hist[s_hpos][0] = s_hist[s_hpos + TAPS][0] = (float)lr[2 * i];
		s_hist[s_hpos][1] = s_hist[s_hpos + TAPS][1] = (float)lr[2 * i + 1];
		h = &s_hist[s_hpos + TAPS][0];		/* h[-2k], h[-2k + 1]: the input k frames back */
		s_hpos = (s_hpos + 1) % TAPS;
		while (s_phase < s_up) {
			const float *t = s_tab + (size_t)s_phase * TAPS;
			float l = 0.0f, r = 0.0f;

			for (k = 0; k < TAPS; k++) {
				l += t[k] * h[-2 * k];
				r += t[k] * h[-2 * k + 1];
			}
			out[2 * n] = to16(l);
			out[2 * n + 1] = to16(r);
			n++;
			s_phase += s_down;
		}
		s_phase -= s_up;
	}
	return n;
}

int pal_audio_open(UINT rate, UINT block_frames)
{
	static const char *const names[] = { "default", "hdmi:CARD=vc4hdmi,DEV=0", "plughw:0,0" };
	const UINT g = gcd(DEV_RATE, rate);
	int i, err = -1;

	s_up = DEV_RATE / g;
	s_down = rate / g;
	for (i = 0; i < NELEMENTS(names) && err < 0; i++) {
		err = snd_pcm_open(&s_pcm, names[i], SND_PCM_STREAM_PLAYBACK, 0);
		if (err < 0) {
			continue;
		}
		/* 120 ms of device buffer, of which the caller keeps about a third filled (pal_audio_queued) */
		err = snd_pcm_set_params(s_pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, DEV_RATE, 0, 120000);
		if (err < 0) {
			snd_pcm_close(s_pcm);
			s_pcm = NULL;
		}
		else {
			pal_log("audio: %s, %u Hz (machine %u Hz x %u / %u)\n", names[i], (UINT)DEV_RATE, rate, s_up, s_down);
		}
	}
	if (err < 0) {
		pal_log("audio: no device (%s)\n", snd_strerror(err));
		return -1;
	}
#ifdef PAL_LOG
	if (getenv("PAL_AUDIO_DUMP")) {
		s_dump = fopen(getenv("PAL_AUDIO_DUMP"), "wb");
	}
#endif
	s_out_frames = (UINT)((UINT64)block_frames * s_up / s_down) + 8;
	s_out = (SINT16 *)malloc(sizeof(SINT16) * 2 * s_out_frames);
	memset(s_hist, 0, sizeof(s_hist));
	s_hpos = 0;
	s_phase = 0;
	if (s_out == NULL || make_filter()) {
		pal_audio_close();
		return -1;
	}
	return 0;
}

void pal_audio_close(void)
{
	if (s_pcm) {
		snd_pcm_drop(s_pcm);
		snd_pcm_close(s_pcm);
		s_pcm = NULL;
	}
	free(s_out);
	s_out = NULL;
	free(s_tab);
	s_tab = NULL;
}

/* frames (at the machine's rate) written and not played yet; 0 when the device has run dry */
UINT pal_audio_queued(void)
{
	snd_pcm_sframes_t d = 0;

	if (s_pcm == NULL || snd_pcm_state(s_pcm) != SND_PCM_STATE_RUNNING || snd_pcm_delay(s_pcm, &d) < 0 || d < 0) {
		return 0;
	}
	return (UINT)((UINT64)d * s_down / s_up);
}

static void write_all(const SINT16 *lr, UINT frames)
{
	UINT done = 0;

	while (done < frames) {
		const snd_pcm_sframes_t n = snd_pcm_writei(s_pcm, lr + 2 * done, frames - done);

		if (n < 0) {
			if (snd_pcm_recover(s_pcm, (int)n, 1) < 0) {
				return;
			}
			continue;
		}
		done += (UINT)n;
	}
}

/* silence: the cushion before the sound starts, and again after the device ran dry */
void pal_audio_prime(UINT frames)
{
	SINT16 zero[2 * 256];

	if (s_pcm == NULL) {
		return;
	}
	memset(zero, 0, sizeof(zero));
	frames = (UINT)((UINT64)frames * s_up / s_down);
	while (frames) {
		const UINT n = (frames > 256) ? 256 : frames;

		write_all(zero, n);
		frames -= n;
	}
}

static void (*s_mix)(SINT16 *lr, UINT frames);

UINT pal_audio_rate(void)
{
	return DEV_RATE;
}

void pal_audio_set_mix(void (*fn)(SINT16 *lr, UINT frames))
{
	s_mix = fn;
}

void pal_audio_write(const SINT16 *lr, UINT frames)
{
	UINT n;

	if (s_pcm == NULL || (UINT)((UINT64)frames * s_up / s_down) + 8 > s_out_frames) {
		return;
	}
	n = convert(lr, frames, s_out);
	if (s_mix) {
		s_mix(s_out, n);
	}
#ifdef PAL_LOG
	if (s_dump) {
		fwrite(s_out, sizeof(SINT16) * 2, n, s_dump);
		fflush(s_dump);
	}
#endif
	write_all(s_out, n);
}
