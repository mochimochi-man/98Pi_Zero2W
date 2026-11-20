/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * score_tap.c - see score_tap.h. The FM half and the SSG half are rendered one after the other for the same frames,
 * so each counts its own frames and writes its own part of the record the count falls in; the reader takes a record
 * when both have passed it. All of it runs where the chips are rendered (one thread), so nothing is locked. The
 * state is the host's, not the machine's: it is not in the state file. */
#include <compiler.h>
#include <score_tap.h>
#include <string.h>
#include "chips.h"

#define RING	1024			/* records kept: about 3 s */

static TapFrame s_ring[RING];
static UINT32 s_stamp[2][RING];		/* the record number + 1 each half last wrote there (0: never) */
static UINT64 s_pos[2];			/* frames each half has rendered */
static UINT64 s_read;			/* the next record the host reads */
static UINT s_rate = 22050;
static SINT32 s_ssg_full = 1;		/* the SSG's amplitude at level 15 (Q8), for the level's scale */

void score_tap_open(UINT rate)
{
	s_rate = rate ? rate : 22050;
}

UINT score_tap_rate(void)
{
	return s_rate;
}

void score_tap_ssg_scale(SINT32 amp8_full)
{
	s_ssg_full = amp8_full > 0 ? amp8_full : 1;
}

/* the frames a half renders without writing (Symphony off, or the chip silent as a block) */
void score_tap_advance(int half, UINT frames)
{
	s_pos[half] += frames;
}

/* one frame of a half: the record to write when the frame opens one, else NULL */
static TapFrame *frame(int half)
{
	const UINT64 pos = s_pos[half]++;

	if (pos % TAP_FRAMES) {
		return NULL;
	}
	s_stamp[half][(pos / TAP_FRAMES) % RING] = (UINT32)(pos / TAP_FRAMES) + 1;
	return &s_ring[(pos / TAP_FRAMES) % RING];
}

/* FM increment per Hz: 2^20 / (3993600 / 72) */
#define INC_PER_HZ	18.9047f
#define HALF_MUL(o)	((o)->mul ? 2u * (o)->mul : 1u)

void score_tap_fm(const FmChip *f)
{
	TapFrame *t = frame(0);
	UINT c, i;

	if (t == NULL) {
		return;
	}
	for (c = 0; c < 3; c++) {
		const FmCh *ch = &f->ch[c];
		const UINT mask = orchestra_carriers(ch->alg);
		TapVoice *v = &t->v[c];
		UINT common = 0, serial = 0, key = 0, mod = 0;
		SINT32 level = 0;
		const FmOp *lead = NULL;

		/* the note an FM voice sounds is the fundamental times the common factor of the operators' multipliers
		 * (in halves, so that MUL 0, x0.5, fits): a MUL 3 carrier is a timbre, not a twelfth above */
		for (i = 0; i < 4; i++) {
			UINT a = HALF_MUL(&ch->op[i]), b = common;

			while (b) {
				const UINT r = a % b;

				a = b;
				b = r;
			}
			common = a;
		}
		for (i = 0; i < 4; i++) {
			const FmOp *o = &ch->op[i];

			if (mask & (1u << i)) {
				const SINT32 l = orchestra_level(o);

				if (l > level || lead == NULL) {
					level = l;
					lead = o;
				}
				key |= o->key;
				serial += f->orchestra_key_serial[c][i];
			}
			else if (o->tl < 127) {
				const UINT depth = (127u - o->tl) * (o->mul ? o->mul : 1u);

				if (depth > mod) {
					mod = depth;
				}
			}
		}
		mod = mod / 2 + ch->fb * 12u;
		v->hz = (lead && lead->inc) ? (float)((UINT64)lead->inc * common / HALF_MUL(lead)) / INC_PER_HZ : 0.0f;
		v->level = (UINT16)(level > TAP_LEVEL_MAX ? TAP_LEVEL_MAX : level);
		v->key = (UINT8)!!key;
		v->serial = (UINT8)serial;
		v->family = (UINT8)orchestra_family(ch);
		v->bright = (UINT8)(mod > 255 ? 255 : mod);
	}
}

/* amp[c]: the channel's amplitude now (Q8, as the SSG's level table has it; the envelope's when it follows that) */
void score_tap_ssg(const SsgChip *s, const SINT32 amp[3])
{
	TapFrame *t = frame(1);
	const UINT mix = s->reg[7];
	UINT c, noise = 0;

	if (t == NULL) {
		return;
	}
	for (c = 0; c < 3; c++) {
		const int tone_on = !(mix & (1u << c)), noise_on = !(mix & (8u << c));
		const UINT period = (s->reg[2 * c] | (s->reg[2 * c + 1] << 8)) & 0xfff;
		const SINT64 scaled = (SINT64)amp[c] * TAP_LEVEL_MAX / s_ssg_full;
		const UINT level = (UINT)(scaled > TAP_LEVEL_MAX ? TAP_LEVEL_MAX : scaled < 0 ? 0 : scaled);
		TapVoice *v = &t->v[3 + c];

		/* a tone with the noise on it is a drum or an effect: the noise's side takes it */
		v->level = (UINT16)((tone_on && !noise_on && period > 1) ? level : 0);
		v->hz = v->level ? 124800.0f / (float)period : 0.0f;	/* f = 124800 / TP */
		v->key = (UINT8)(v->level != 0);
		v->serial = 0;
		v->family = (UINT8)((s->reg[8 + c] & 0x10) ? ORCH_PLUCKED : ORCH_BOWED);	/* the hardware envelope: a pluck */
		v->bright = 128;
		if (noise_on && level > noise) {
			noise = level;
		}
	}
	t->noise_level = (UINT16)noise;
	t->noise_period = (UINT8)(s->reg[6] & 31);
	t->pad = 0;
}

UINT score_tap_read(TapFrame *out, UINT max)
{
	const UINT64 a = (s_pos[0] + TAP_FRAMES - 1) / TAP_FRAMES, b = (s_pos[1] + TAP_FRAMES - 1) / TAP_FRAMES;
	const UINT64 avail = a < b ? a : b;
	UINT n = 0;

	if (avail > s_read + (RING - 1)) {
		s_read = avail - (RING - 1);		/* the host fell behind: the oldest are gone */
	}
	while (n < max && s_read < avail) {
		const UINT i = (UINT)(s_read % RING);
		const UINT32 want = (UINT32)s_read + 1;

		out[n] = s_ring[i];
		if (s_stamp[0][i] != want) {
			memset(&out[n].v[0], 0, 3 * sizeof(TapVoice));
		}
		if (s_stamp[1][i] != want) {
			memset(&out[n].v[3], 0, 3 * sizeof(TapVoice));
			out[n].noise_level = 0;
		}
		n++;
		s_read++;
	}
	return n;
}

void score_tap_skip(void)
{
	const UINT64 a = (s_pos[0] + TAP_FRAMES - 1) / TAP_FRAMES, b = (s_pos[1] + TAP_FRAMES - 1) / TAP_FRAMES;

	s_read = a < b ? a : b;
}
