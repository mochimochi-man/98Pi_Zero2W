/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * sym_arranger.c - see sym_arranger.h and SYMPHONY_DESIGN.md chapter 8.
 *
 * The chips give six lines (three FM, three SSG) and a noise. For every note of a line the arranger decides, as an
 * orchestrator would, whether the line is the bass, who plays it (by the kind of patch and
 * the register, and the player keeps the line while it stays in his compass), how (bowed and held, off the string,
 * plucked) and who joins in when the whole thing is loud. It works one record (2.9 ms) at a time and sees 61 ms past
 * the present, which is how it knows a short note from a long one before it has to start it. */
#include <math.h>
#include <string.h>
#include "sym_arranger.h"
#include "sym_bank.h"
#include "sym_sampler.h"

enum { FAM_BOWED, FAM_BRASS, FAM_REED, FAM_PLUCKED };	/* the chips' ORCH_* */
enum { ROLE_PART, ROLE_BASS };
enum { SEAT_VIOLINS1, SEAT_VIOLINS2, SEAT_VIOLAS, SEAT_CELLI, SEAT_BASSES, SEAT_WOODWINDS, SEAT_HORNS, SEAT_BRASS,
       SEAT_PERCUSSION, SEAT_HARP };

#define TICK_S		(64.0f / 22050.0f)
#define THR		40		/* a level below this is silence (-46 dB) */
#define LAYERS		4		/* the line's player, two who join it, and the strings' second desk */
#define DESK		3		/* the layer of the second desk */
#define PEAK_AHEAD	10		/* records searched for a note's level as it starts */
#define JUMP_SEMIS	0.75f		/* a step in pitch from one record to the next that is a new note, not a slide */
#define SHORT_S		0.18f		/* a line whose notes last less than this plays off the string */
#define QUICK_S		0.45f		/* a line whose notes last less than this speaks at once (a short fade, no swell) */
#define LATE_SUSTAIN	28		/* records (81 ms) after which a note taken for short and still held is bowed: while the
				 * short recording is still at its stroke (its peak is 100-140 ms in) */
#define LATE_ATTACK_MS	20.0f		/* the held note comes in over this... */
#define LATE_HANDOVER_MS 80.0f		/* ...as the short one goes over this */
#define MEMO_NOTES	6		/* notes in a row that are known again as a passage played before */
#define MEMO_SIZE	4096		/* passages remembered (a power of two) */
#define RUN_MAX		256		/* a line's notes remembered while it has wanted another player (memo_settle) */
#define SHOT_CUT_MS	50.0f		/* a short note stops over this as the line's next note starts */
#define NEXT_NOTE_MS	50.0f		/* a held note stops over this as the line's next (not slurred) note starts */
#define ACCENT_DB	-6.0f		/* the stroke over a held note's start, against the note */

/* The balance of the lines is the chip's: each line comes out as loud against the others as the chip plays it, by
 * measure, not by rule. What the orchestra puts out for a line (all its players, doubled or not, whatever their
 * recordings' levels) is measured, and the line's gain follows until it is FOLLOW_DB under the chip's level for it.
 * Who plays a line, and what it is, never moves it in the balance (a line taken for the tune by mistake is not lifted
 * over the tune) */
#define FOLLOW_DB	-17.0f		/* a line's RMS against the chip's amplitude for it */
#define FOLLOW_UP_S	0.15f		/* time constants of the following, up and down */
#define FOLLOW_DOWN_S	0.08f
#define FOLLOW_MEAS_S	0.03f		/* the levels compared are smoothed over this */
#define FOLLOW_SKIP_S	0.06f		/* not followed in a note's first moments (its attack) */
#define FOLLOW_MIN_DB	-18.0f		/* the line's gain stays within these */
#define FOLLOW_MAX_DB	6.0f
#define LINE_OTHER	(SYM_LINES - 1)	/* the drums: not a line */

/* the players: compass (Hz, as the instrument sounds), seat, level against the others (dB), how long a note takes
 * to stop after it is let go (ms) */
static const struct {
	float	lo, hi;
	UINT8	seat;
	float	db, release_ms;
} k_inst[I_COUNT] = {
	[I_VIOLINS] = { 196.0f, 3136.0f, SEAT_VIOLINS1, 0.0f, 170.0f },
	[I_VIOLAS] = { 131.0f, 1175.0f, SEAT_VIOLAS, 0.0f, 170.0f },
	[I_CELLI] = { 65.0f, 784.0f, SEAT_CELLI, 0.0f, 180.0f },
	[I_BASSES] = { 41.0f, 262.0f, SEAT_BASSES, 0.0f, 200.0f },
	[I_FLUTE] = { 262.0f, 2093.0f, SEAT_WOODWINDS, -2.0f, 90.0f },
	[I_PICCOLO] = { 587.0f, 3951.0f, SEAT_WOODWINDS, -5.0f, 80.0f },
	[I_OBOE] = { 233.0f, 1568.0f, SEAT_WOODWINDS, -3.0f, 80.0f },
	[I_CLARINET] = { 147.0f, 1568.0f, SEAT_WOODWINDS, -3.0f, 90.0f },
	[I_BASSOON] = { 58.0f, 587.0f, SEAT_WOODWINDS, -2.0f, 100.0f },
	[I_HORN] = { 87.0f, 698.0f, SEAT_HORNS, -2.0f, 120.0f },
	[I_TRUMPET] = { 165.0f, 1047.0f, SEAT_BRASS, -1.0f, 100.0f },
	[I_TROMBONE] = { 82.0f, 523.0f, SEAT_BRASS, -3.0f, 110.0f },
	[I_TUBA] = { 44.0f, 262.0f, SEAT_BRASS, -3.0f, 130.0f },
	[I_HARP] = { 33.0f, 2794.0f, SEAT_HARP, 2.0f, 400.0f },
	[I_GLOCK] = { 784.0f, 4186.0f, SEAT_HARP, -6.0f, 600.0f },
	[I_XYLO] = { 349.0f, 2794.0f, SEAT_HARP, -4.0f, 200.0f },
	[I_TIMPANI] = { 73.0f, 196.0f, SEAT_PERCUSSION, 2.0f, 500.0f },
	[I_SNARE] = { 0.0f, 0.0f, SEAT_PERCUSSION, -5.0f, 200.0f },
	[I_BASSDRUM] = { 0.0f, 0.0f, SEAT_PERCUSSION, 0.0f, 400.0f },
	[I_CLASH] = { 0.0f, 0.0f, SEAT_PERCUSSION, -6.0f, 900.0f },
	[I_SUSP] = { 0.0f, 0.0f, SEAT_PERCUSSION, -8.0f, 900.0f },
	[I_GONG] = { 0.0f, 0.0f, SEAT_PERCUSSION, -6.0f, 1500.0f },
	[I_TRIANGLE] = { 0.0f, 0.0f, SEAT_PERCUSSION, -10.0f, 600.0f },
};

typedef struct {
	int	handle;			/* the sampler's note; -1 none */
	float	ratio;			/* its pitch against the line's (an octave above, below, or folded into a compass) */
	float	gain;			/* its level before the line's dynamics */
	int	inst;			/* its player */
} Layer;

typedef struct {
	/* the line as the records before this one had it */
	UINT8	prev_serial, prev_key, was_snd;
	UINT16	prev_level;
	float	prev_hz;
	/* the note sounding */
	int	active;			/* a note of this line is held and followed */
	int	sustain;		/* its players hold it (0: it was started off the string and rings by itself) */
	int	shot;			/* a short note rings in layer[]: the line's next note stops it */
	int	accent;			/* the stroke laid over a held note's start (a short recording); -1 none */
	int	inst, role, family;
	int	seat;
	float	note_hz;		/* its pitch as it started */
	float	pitch;			/* the pitch it is played at: log2 Hz, the chip's without its vibrato (follow_pitch) */
	float	peak;			/* the loudest the chip has played it (0..1) */
	UINT32	onset;			/* the record it started at */
	int	quiet;			/* records in a row the chip has been silent under it */
	Layer	layer[LAYERS];
	/* the line over the last seconds */
	float	reg;			/* its register: log2 Hz, smoothed */
	float	low;			/* its lowest notes lately: log2 Hz (down at once, back up slowly) */
	float	act;			/* how much of the time it sounds (0..1, smoothed) */
	float	dur;			/* how long its notes last (s, smoothed; 0 not known) */
	UINT32	last_off;		/* the record its last note ended at */
	UINT32	since;			/* the record it began to play at after a silence */
	int	phrase_inst, phrase_role, phrase_family;	/* who has been playing it (-1 nobody) */
	int	phrase_pick;		/* who its register gave it (phrase_inst unless it gave way to another line) */
	int	yielded;		/* it gives way to a line it doubles (doubled()) */
	int	guess;			/* phrase_inst was chosen before the line's part was known: kept only until it is */
	float	unhappy;		/* s: how long, net, the line has wanted another player than its own */
	UINT32	last_on;		/* the record its last note started at */
	UINT32	hist[MEMO_NOTES];	/* its last notes: pitch and the time from the note before (memo_key) */
	UINT32	run[RUN_MAX];		/* the passages it has remembered while it has wanted another player (memo_settle) */
	int8_t	run_want[RUN_MAX];	/* the player it wanted for each */
	int	run_n;
	int	replay, replay_pick;	/* it plays a passage it has played before, with this player (-1 not) */
} Voice;

/* what the line was given the last time it played these notes: a tune that comes round again is played by the
 * players it had the first time (what the rules choose depends on what came before, which is not the same the
 * second time: the end of the piece, not silence) */
typedef struct {
	UINT32	key;			/* 0 empty */
	int8_t	inst, role, pick;
} Memo;

static Memo s_memo[MEMO_SIZE];

static Voice s_v[TAP_VOICES];
static int s_role[TAP_VOICES];		/* each line's part over the last seconds (roles_update) */
static int s_bass = -1;			/* the line that has the bass */
static int s_bcand = -1;		/* the line that would take the bass, and since when (roles_update) */
static UINT32 s_bcand_at;
static UINT32 s_tick;
static UINT s_rr;			/* round robin: the next recording of a repeated short note */
static float s_loud;			/* the levels of all lines together, smoothed */
static int s_tutti;
static UINT16 s_noise_prev;
static UINT32 s_noise_at;		/* the record of the last stroke */
static float s_noise_peak;
static int s_noise_late;		/* the long noise has been given its cymbal */
static float s_out[TAP_VOICES];		/* what the orchestra puts out for each line (RMS, smoothed) */
static float s_want[TAP_VOICES];	/* ...and what it should (FOLLOW_DB under the chip's level, smoothed alike) */
static float s_gain_db[TAP_VOICES];	/* each line's gain (sym_sampler_line_gain) */

static float db(float d) { return powf(10.0f, d / 20.0f); }

/* the trumpets and trombones ring at every dynamic: their recordings are darkened only a little when soft, and
 * their loud recording is taken from a moderate level on */
static int bright_brass(int inst) { return inst == I_TRUMPET || inst == I_TROMBONE; }

/* how open the low-pass is for a dynamic a (0..1): darker as it is softer */
static float bright_of(int inst, float a)
{
	return bright_brass(inst) ? 0.9f + 0.1f * a : 0.35f + 0.65f * a;
}

static int dyn_of(int inst, float a)
{
	return a > (bright_brass(inst) ? 0.45f : 0.62f);
}
static float semis(float a, float b) { return (a > 0.0f && b > 0.0f) ? 12.0f * log2f(a / b) : 99.0f; }

/* a chip level as the dynamic an orchestra plays: 0..1, with the chip's wide range drawn together */
static float amp_of(UINT level)
{
	return level >= THR ? powf((float)level / (float)TAP_LEVEL_MAX, 0.6f) : 0.0f;
}

static float fold(float hz, float lo, float hi)
{
	if (hz <= 0.0f || lo <= 0.0f) {
		return hz;
	}
	while (hz < lo) hz *= 2.0f;
	while (hz > hi) hz *= 0.5f;
	return hz;
}

static int have(int inst, int art)
{
	return sym_bank_has(inst, art) > 0;
}

void sym_arranger_reset(void)
{
	int i, k;

	memset(s_v, 0, sizeof(s_v));
	memset(s_memo, 0, sizeof(s_memo));
	for (i = 0; i < TAP_VOICES; i++) {
		s_v[i].phrase_inst = -1;
		s_v[i].phrase_pick = -1;
		for (k = 0; k < LAYERS; k++) {
			s_v[i].layer[k].handle = -1;
		}
		s_v[i].accent = -1;
		s_v[i].replay = -1;
	}
	s_tick = 0;
	s_bass = -1;
	s_bcand = -1;
	for (i = 0; i < TAP_VOICES; i++) {
		s_role[i] = ROLE_PART;
	}
	s_loud = 0.0f;
	s_tutti = 0;
	s_noise_prev = 0;
	s_noise_at = 0;
	s_noise_peak = 0.0f;
	s_noise_late = 0;
	for (i = 0; i < TAP_VOICES; i++) {
		s_out[i] = 0.0f;
		s_want[i] = 0.0f;
		s_gain_db[i] = 0.0f;
		sym_sampler_line_gain(i, 1.0f);
	}
}

/* each line's gain, followed toward the chip's balance (FOLLOW_DB). out: what each line put out over the record just
 * rendered; the level it is compared with is that record's (prev_level, before this record's are taken) */
static void follow(void)
{
	float rms[SYM_LINES];
	const float k = TICK_S / FOLLOW_MEAS_S;
	int i;

	sym_sampler_line_rms(rms);
	for (i = 0; i < TAP_VOICES; i++) {
		Voice *v = &s_v[i];
		const int snd = v->prev_level >= THR;
		const float want = snd ? db(FOLLOW_DB) * (float)v->prev_level / (float)TAP_LEVEL_MAX : 0.0f;

		s_out[i] += (rms[i] - s_out[i]) * k;
		s_want[i] += (want - s_want[i]) * k;
		if (snd && v->active && s_tick - v->onset > (UINT32)(FOLLOW_SKIP_S / TICK_S) && s_out[i] > 1e-6f && s_want[i] > 1e-6f) {
			const float err = 20.0f * log10f(s_want[i] / s_out[i]);

			s_gain_db[i] += err * TICK_S / (err > 0.0f ? FOLLOW_UP_S : FOLLOW_DOWN_S);
			s_gain_db[i] = s_gain_db[i] < FOLLOW_MIN_DB ? FOLLOW_MIN_DB : s_gain_db[i] > FOLLOW_MAX_DB ? FOLLOW_MAX_DB : s_gain_db[i];
			sym_sampler_line_gain(i, db(s_gain_db[i]));
		}
	}
}

/* ---- who plays a line ---- */

static int pick(int role, int family, float hz, int ssg)
{
	if (family == FAM_PLUCKED) {
		if (role == ROLE_BASS || hz < 131.0f) return I_CELLI;		/* pizzicato */
		return hz >= 1047.0f ? I_GLOCK : I_HARP;
	}
	if (role == ROLE_BASS) {
		return hz >= 62.0f ? I_CELLI : I_BASSES;
	}
	/* every other part by its sound alone: the square wave and the reeds to the woodwinds, the brass patches to the
	 * brass, the rest to the strings */
	if (ssg || family == FAM_REED) {
		return hz >= 700.0f ? I_FLUTE : hz >= 311.0f ? I_OBOE : hz >= 147.0f ? I_CLARINET : I_BASSOON;
	}
	if (family == FAM_BRASS) {
		return hz >= 233.0f ? I_TRUMPET : hz >= 98.0f ? I_HORN : I_TROMBONE;
	}
	return hz >= 196.0f ? I_VIOLINS : hz >= 131.0f ? I_VIOLAS : I_CELLI;
}

/* another player for a note that one of this kind is already playing in unison (the same recording twice at one
 * pitch is one player with a comb filter on him) */
static int other(int inst, float hz)
{
	switch (inst) {
	case I_VIOLINS: return hz >= 262.0f ? I_FLUTE : I_CLARINET;
	case I_VIOLAS: return I_CLARINET;
	case I_CELLI: return I_BASSOON;
	case I_BASSES: return I_TUBA;
	case I_FLUTE: return I_OBOE;
	case I_OBOE: return I_CLARINET;
	case I_CLARINET: return hz >= 233.0f ? I_OBOE : I_BASSOON;
	case I_BASSOON: return I_CELLI;
	case I_HORN: return I_TROMBONE;
	case I_TRUMPET: return I_HORN;
	case I_TROMBONE: return I_HORN;
	default: return inst;
	}
}

/* the line doubles another that its register gives the same player (the two playing about the same notes over the
 * last seconds, not meeting on one): one of them goes to another player - the later of the two. Judged from where the lines have been, so that it does not flip as they meet and part, and comes out
 * the same whenever Symphony began */
#define DOUBLE_SEMIS	3.0f		/* closer than this: doubled */
#define APART_SEMIS	6.0f		/* a line that has given way takes its own player again this far apart */

static int doubled(int self, int primary)
{
	Voice *v = &s_v[self];
	const float near = v->yielded ? APART_SEMIS : DOUBLE_SEMIS;
	int j;

	v->yielded = 0;
	if (v->act < 0.15f) {
		return 0;
	}
	for (j = 0; j < TAP_VOICES; j++) {
		const Voice *o = &s_v[j];

		if (j == self || o->act < 0.15f || (o->phrase_pick >= 0 ? o->phrase_pick : o->inst) != primary ||
		    fabsf(o->reg - v->reg) * 12.0f >= near) {
			continue;
		}
		if (j < self) {
			v->yielded = 1;
			return 1;
		}
	}
	return 0;
}

/* what each line is, from where it has been playing over the last seconds (not where its present note is): the
 * lowest is the bass when it is low or well below the rest; the others are parts, each played by what its sound and
 * register give it. Which of them is the tune is not guessed: nothing in the chip says it, and a wrong guess gave the
 * tune's players to a figure round it */
#define ROLE_HOLD_S	3.0f		/* s: another line takes the bass when the rule has wanted it this long */
#define REG_TAU_S	2.5f		/* s: a line's register is where it has played over about this long (an arpeggio is one
				 * register, not a run of them) */
#define BASS_KEEP	(3.0f / 12.0f)	/* octaves above the lowest line that the bass may stand and keep it */
#define SETTLE_S	2.0f		/* s: a line's part is known this long after it begins */
#define PHRASE_GAP_S	1.0f		/* s: a rest longer than this ends a phrase */
#define SWITCH_HOLD_S	10.0f		/* s: a line changes player mid-phrase when it has wanted another this long */

/* the rule has wanted `who` (in *cand) for ROLE_HOLD_S: what keeps a part where it is (a hysteresis by pitch alone
 * kept it with whoever had it first, so that the parts came out otherwise when Symphony began elsewhere) */
static int held(int *cand, UINT32 *at, int who)
{
	if (*cand != who) {
		*cand = who;
		*at = s_tick;
	}
	return s_tick - *at >= (UINT32)(ROLE_HOLD_S / TICK_S);
}

static void roles_update(void)
{
	float lowest = 99.0f, second = 99.0f, highest = -99.0f;
	int top = -1, low = -1, n = 0, j, want, keeps;

	for (j = 0; j < TAP_VOICES; j++) {
		const float r = s_v[j].reg;

		if (s_v[j].act < 0.15f) {
			continue;
		}
		n++;
		if (r < lowest) {
			second = lowest;
			lowest = r;
			low = j;
		}
		else if (r < second) {
			second = r;
		}
		if (r > highest) {
			highest = r;
			top = j;
		}
	}
	/* the bass: the lowest line when it is low or well below the rest; and the line that has it keeps it while it
	 * stays about the lowest (BASS_KEEP) and lowish or below the rest (so that it is not an inner part on one note
	 * and the bass on the next) */
	want = (low >= 0 && low != top && n > 1 && (exp2f(lowest) < 175.0f || second - lowest >= 7.0f / 12.0f)) ? low : -1;
	keeps = 0;
	if (s_bass >= 0 && s_bass != top && n > 1 && s_v[s_bass].act >= 0.15f && s_v[s_bass].reg - lowest < BASS_KEEP) {
		float rest = 99.0f;

		for (j = 0; j < TAP_VOICES; j++) {
			if (j != s_bass && s_v[j].act >= 0.15f && s_v[j].reg < rest) {
				rest = s_v[j].reg;
			}
		}
		keeps = exp2f(s_v[s_bass].reg) < 220.0f || rest - s_v[s_bass].reg >= 5.0f / 12.0f;
	}
	if (!keeps) {
		s_bass = want;
		s_bcand = -1;
	}
	else if (want != s_bass) {
		if (held(&s_bcand, &s_bcand_at, want)) {
			s_bass = want;		/* the rule has wanted another for a while */
		}
	}
	else {
		s_bcand = -1;
	}
	for (j = 0; j < TAP_VOICES; j++) {
		if (j == s_bass || (j == top && n <= 1 && exp2f(s_v[j].reg) < 98.0f)) {
			s_role[j] = ROLE_BASS;
		}
		else {
			s_role[j] = ROLE_PART;
		}
	}
}

static int pick(int role, int family, float hz, int ssg);

/* the player for the line as it has been playing: by its register, or by its lowest notes when they are below that
 * player's compass (an arpeggio across two instruments' ranges goes to the one that can play all of it) */
static int pick_line(const Voice *v, int role, int family, int ssg)
{
	int inst = pick(role, family, exp2f(v->reg), ssg);

	if (k_inst[inst].lo > 0.0f && exp2f(v->low) < k_inst[inst].lo * 0.89f) {
		inst = pick(role, family, exp2f(v->low), ssg);
	}
	return inst;
}

/* the note is within the player's compass (a little past it is played folded an octave by start()) */
static int in_compass(int inst, float hz)
{
	return k_inst[inst].lo <= 0.0f || (hz >= k_inst[inst].lo * 0.89f && hz <= k_inst[inst].hi * 1.12f);
}

/* a line that has only begun has no register yet: its own note says it */
static int role_of(int self, float hz)
{
	if (s_v[self].act < 0.15f) {
		const float r = s_v[self].reg, a = s_v[self].act;
		const int bass = s_bass, bcand = s_bcand;
		const UINT32 bcand_at = s_bcand_at;
		int saved[TAP_VOICES], role;

		memcpy(saved, s_role, sizeof(saved));
		s_v[self].reg = log2f(hz);
		s_v[self].act = 0.15f;
		roles_update();
		role = s_role[self];
		s_v[self].reg = r;			/* as it was: only a look */
		s_v[self].act = a;
		s_bass = bass;
		s_bcand = bcand;
		s_bcand_at = bcand_at;
		memcpy(s_role, saved, sizeof(saved));
		return role;
	}
	return s_role[self];
}

/* ---- starting and ending notes ---- */

/* from: where in the recording (SYM_FROM_*). A recording that ends by itself is let go at once, so that it is the
 * first to give its voice up */
static int start(int inst, int art, float hz, float gain, float bright, int dyn, int seat, float attack_ms, int from)
{
	const SymBankZone *zp;
	int zone, h;

	if (!have(inst, art)) {
		art = have(inst, A_SUSTAIN) ? A_SUSTAIN : have(inst, A_HIT) ? A_HIT : art;
	}
	if (k_inst[inst].lo > 0.0f) {
		hz = fold(hz, k_inst[inst].lo * 0.84f, k_inst[inst].hi * 1.19f);	/* three semitones past the compass, then an octave in */
	}
	zone = sym_bank_find(inst, art, hz, dyn, (int)s_rr++);
	if (zone < 0) {
		return -1;
	}
	h = sym_note_on(zone, hz, gain * db(k_inst[inst].db), bright, seat, attack_ms, from);
	zp = sym_bank_zone(zone);
	if (h >= 0 && zp != NULL && zp->loop_end == 0 && art != A_SUSTAIN) {
		sym_note_off(h, 0.0f);
	}
	return h;
}

static void release(Voice *v, float ms)
{
	int k;

	for (k = 0; k < LAYERS; k++) {
		if (v->layer[k].handle >= 0) {
			sym_note_off(v->layer[k].handle, ms > 0.0f ? ms : k_inst[v->inst].release_ms);
			v->layer[k].handle = -1;
		}
	}
}

static void end_note(Voice *v)
{
	if (v->active) {
		const float d = (float)(s_tick - v->onset) * TICK_S;

		v->dur = v->dur > 0.0f ? v->dur * 0.6f + d * 0.4f : d;
		if (v->sustain) {
			release(v, 0.0f);
		}
		else if (v->shot) {
			release(v, SHOT_CUT_MS);	/* the chip has stopped it: a short recording does not ring on past */
			v->shot = 0;
		}
		if (v->accent >= 0) {
			sym_note_off(v->accent, SHOT_CUT_MS);
			v->accent = -1;
		}
		v->active = 0;
		v->last_off = s_tick;
	}
}

static void add_layer(Voice *v, int k, int inst, int art, float hz, float gain_db, float bright, int dyn, float attack_ms,
		      int in_loop)
{
	const float g = db(gain_db);
	const int seat = (k == 0) ? v->seat : k_inst[inst].seat;

	/* always from the loop: the recordings swell from silence to their level over half a second and more (the level
	 * the bank is matched at), which is late for a quick note and a crescendo on every long one. A new stroke is
	 * faded in, and its start is given by the accent (note_on) */
	if (!in_loop && attack_ms <= 0.0f) {
		attack_ms = (v->dur > 0.0f && v->dur < QUICK_S) ? 10.0f : 30.0f;
	}
	(void)in_loop;
	(void)bright;
	(void)dyn;
	bright = bright_of(inst, v->peak);	/* each player by his own kind */
	dyn = dyn_of(inst, v->peak);
	v->layer[k].handle = start(inst, art, hz, g * v->peak, bright, dyn, seat, attack_ms, SYM_FROM_ANY);
	v->layer[k].inst = inst;
	v->layer[k].ratio = hz / v->note_hz;
	v->layer[k].gain = g;
}

/* the players of a held note: the line's own, and those who join by what it is and how loud everything is */
static void sustain_layers(Voice *v, float bright, int dyn, float attack_ms, int in_loop)
{
	const float hz = v->note_hz;

	if (v->inst <= I_BASSES) {
		/* a string section: two desks, each another place in the recording. The recording is of a few players, whose
		 * vibrato comes through as a swell and fall of the level; a section the size of an orchestra's has it out of
		 * step from desk to desk, and evens it out */
		add_layer(v, 0, v->inst, A_SUSTAIN, hz, -3.0f, bright, dyn, attack_ms, in_loop);
		add_layer(v, DESK, v->inst, A_SUSTAIN, hz, -3.0f, bright, dyn, attack_ms, in_loop);
	}
	else {
		add_layer(v, 0, v->inst, A_SUSTAIN, hz, 0.0f, bright, dyn, attack_ms, in_loop);
	}
	if (v->family == FAM_PLUCKED) {
		return;
	}
	if (v->role == ROLE_BASS) {
		if (v->inst == I_CELLI) {		/* the basses an octave below, as they read the same part */
			add_layer(v, 1, I_BASSES, A_SUSTAIN, hz * 0.5f >= 41.0f ? hz * 0.5f : hz, -3.0f, bright, dyn, attack_ms, in_loop);
		}
		if (v->family == FAM_BRASS) {
			add_layer(v, 2, hz >= 82.0f ? I_TROMBONE : I_TUBA, A_SUSTAIN, hz, -5.0f, bright, dyn, attack_ms, in_loop);
		}
		else if (v->family == FAM_REED) {
			add_layer(v, 2, I_BASSOON, A_SUSTAIN, hz, -5.0f, bright, dyn, attack_ms, in_loop);
		}
		else if (s_tutti) {
			add_layer(v, 2, I_TUBA, A_SUSTAIN, hz, -6.0f, bright, dyn, attack_ms, in_loop);
		}
	}
	else if (s_tutti && v->inst != I_HORN && hz >= 87.0f && hz <= 698.0f) {
		add_layer(v, 1, I_HORN, A_SUSTAIN, hz, -7.0f, bright, dyn, attack_ms, in_loop);
	}
}

/* the note is over inside what the arranger can see, or the line has been running in short notes. Over is where
 * the chip stops sounding it, not where the key is let go: a brass stroke is often a short key with a long release,
 * and rings on */
/* the passage that ends with this note (its pitch, and whether a rest came before it, with the MEMO_NOTES - 1
 * before), as a number; 0 while the line has not yet played that many. Not its rhythm: the records' times are not
 * the same to the record each time round */
static UINT32 memo_key(Voice *v, int i, int family, float hz)
{
	const UINT32 rest = !v->active && s_tick - v->last_off >= (UINT32)(PHRASE_GAP_S / TICK_S);
	const UINT32 note = (UINT32)lrintf(12.0f * log2f(hz / 440.0f) + 69.0f) << 1 | rest | 0x80000000u;
	UINT32 h = (UINT32)(i << 4 | family) + 0x9e3779b9u;
	int k;

	/* the same note struck again at once (a chip's channel keyed twice within a few ms, not each time round) is
	 * one note of the passage */
	if (v->hist[MEMO_NOTES - 1] != note || s_tick - v->last_on > (UINT32)(0.06f / TICK_S)) {
		memmove(v->hist, v->hist + 1, (MEMO_NOTES - 1) * sizeof(v->hist[0]));
		v->hist[MEMO_NOTES - 1] = note;
	}
	if (v->hist[0] == 0) {
		return 0;
	}
	for (k = 0; k < MEMO_NOTES; k++) {
		h ^= v->hist[k];
		h ^= h >> 16;			/* every bit of every note into every bit (the slot is the low ones) */
		h *= 0x85ebca6bu;
		h ^= h >> 13;
		h *= 0xc2b2ae35u;
		h ^= h >> 16;
	}
	return h ? h : 1;
}

/* the line changes player: the passages it played wanting this one, while the change waited (SWITCH_HOLD_S), are
 * this one's when they come round again - else a tune that repeats every few seconds would be played by the two in
 * turn. So are those played on a first guess (want -1). Not the others: they were the player's it had, and are played
 * by him again */
static void memo_settle(Voice *v, int inst, int pick)
{
	const int n = v->run_n < RUN_MAX ? v->run_n : RUN_MAX;
	int k;

	for (k = 0; k < n; k++) {
		Memo *m = &s_memo[v->run[k] & (MEMO_SIZE - 1)];

		if (m->key == v->run[k] && (v->run_want[k] == inst || v->run_want[k] < 0)) {
			m->inst = (int8_t)inst;	/* (a note he cannot play is chosen again when it comes: note_on) */
			m->pick = (int8_t)pick;
		}
	}
	v->run_n = 0;
}

static int is_short(const Voice *v, int i, const TapFrame *now, const TapFrame *ahead)
{
	int k;

	for (k = 0; k < SYM_LOOKAHEAD; k++) {
		const TapVoice *f = &ahead[k].v[i];

		if (i < 3) {
			if (f->level < THR || f->serial != now->v[i].serial) return 1;
		}
		else if (f->level < THR || fabsf(semis(f->hz, now->v[i].hz)) > JUMP_SEMIS) {
			return 1;
		}
	}
	return v->dur > 0.0f && v->dur < SHORT_S;
}

static void note_on(int i, const TapFrame *now, const TapFrame *ahead)
{
	Voice *v = &s_v[i];
	const TapVoice *t = &now->v[i];
	const int ssg = i >= 3;
	const int legato = v->active && v->sustain && (ssg || v->prev_key);	/* not from a release: tongued again */
	const int old_inst = v->inst;
	UINT peak = t->level;
	float bright, hz = t->hz;
	int k, dyn, shortn, inst, primary, role, settled, going, want, family = t->family;
	UINT32 key;
	Memo *memo;

	for (k = 0; k < PEAK_AHEAD; k++) {
		if (ahead[k].v[i].level > peak && (i >= 3 || ahead[k].v[i].serial == t->serial)) {
			peak = ahead[k].v[i].level;
		}
	}
	if (peak < THR || hz < 20.0f) {
		return;				/* keyed, but nothing to hear */
	}

	/* an FM drum: a plucked patch whose pitch falls away as it starts. One stroke, no line */
	if (!ssg && family == FAM_PLUCKED && semis(ahead[7].v[i].hz, hz) < -3.0f) {
		const float a = amp_of(peak);

		end_note(v);
		sym_sampler_line(LINE_OTHER);
		if (hz < 110.0f) {
			start(I_BASSDRUM, A_HIT, 100.0f, a, 1.0f, a > 0.6f, SEAT_PERCUSSION, 0.0f, SYM_FROM_ONSET);
		}
		else {
			start(I_TIMPANI, A_HIT, fold(hz, 73.0f, 196.0f), a, 1.0f, a > 0.6f, SEAT_PERCUSSION, 0.0f, SYM_FROM_ONSET);
		}
		return;
	}

	shortn = is_short(v, i, now, ahead);
	going = v->phrase_inst >= 0 && v->phrase_family == family && in_compass(v->phrase_inst, hz) &&
		(v->active || s_tick - v->last_off < (UINT32)(PHRASE_GAP_S / TICK_S));
	key = memo_key(v, i, family, hz);
	memo = &s_memo[key & (MEMO_SIZE - 1)];
	if (key != 0 && memo->key == key && in_compass(memo->inst, hz)) {
		/* played before: as it was then, by one player through the passage (the notes of a passage are remembered
		 * one by one, as they came, and may not all have been given the same: they are given the one it began with).
		 * A line in the middle of a phrase keeps the player it has (one taken over by an old memory in the middle of
		 * a phrase is a change that was not there before), and the memory is made his */
		if (going && !v->guess) {
			v->replay = v->phrase_inst;
			v->replay_pick = v->phrase_pick;
		}
		else if (v->replay < 0 || !going || !in_compass(v->replay, hz)) {
			v->replay = memo->inst;
			v->replay_pick = memo->pick;
		}
		memo->inst = (int8_t)v->replay;
		memo->pick = (int8_t)v->replay_pick;
		role = memo->role;
		inst = v->replay;
		primary = v->replay_pick;
		want = inst;
		settled = 1;
		v->unhappy = 0.0f;
		memo = NULL;			/* nothing new to remember */
		goto chosen;
	}
	v->replay = -1;
	role = role_of(i, hz);
	/* who should play the line now: by where it has been playing once its part is known (by this note before), and
	 * another player when it doubles a line that has this one */
	settled = s_tick - v->since >= (UINT32)(SETTLE_S / TICK_S);
	primary = (settled && v->reg > 4.0f) ? pick_line(v, role, family, ssg) : -1;
	if (primary < 0 || !in_compass(primary, hz)) {
		primary = pick(role, family, hz, ssg);
	}
	inst = (family != FAM_PLUCKED && doubled(i, primary)) ? other(primary, hz) : primary;
	if (!in_compass(inst, hz)) {
		inst = primary;			/* the other player cannot play this note: doubled for it, not moved an octave */
	}
	want = inst;
	/* ...but the player the line has keeps it through the phrase while he can play the note, until the line has, net,
	 * wanted others for SWITCH_HOLD_S (what it wants changes from note to note in an arpeggio among other lines: it
	 * is not followed note by note, and a player that is mostly not the one wanted goes, so that the parts come out
	 * the same wherever Symphony began). A first guess, made before the line's part was known, is kept only until
	 * it is */
	if (going && v->guess && !settled) {
		inst = v->phrase_inst;		/* the first guess, through the line's first seconds */
		primary = v->phrase_pick;
	}
	else if (going && !v->guess) {
		const float dt = (float)(s_tick - v->last_on) * TICK_S;

		v->unhappy += inst != v->phrase_inst ? dt : -dt;
		if (v->unhappy <= 0.0f) {
			v->unhappy = 0.0f;
			v->run_n = 0;		/* content again: what it wanted before is forgotten */
		}
		if (inst != v->phrase_inst) {
			if (v->unhappy < SWITCH_HOLD_S) {
				inst = v->phrase_inst;	/* not yet */
				primary = v->phrase_pick;
			}
			else {
				v->unhappy = 0.0f;
			}
		}
	}
	else {
		v->unhappy = 0.0f;
	}
	if (!settled) {
		want = -1;			/* a first guess: remembered too (a line that comes in after a rest is not guessed
					 * at again each time round), and made the player's that it settles on (memo_settle) */
	}
	if (key == 0) {
		memo = NULL;
	}
chosen:
	if (!going) {
		v->run_n = 0;			/* a new phrase */
	}
	else if (inst != v->phrase_inst) {
		memo_settle(v, inst, primary);	/* the line changes player: what it has played since it last did is his */
	}
	if (memo != NULL) {
		memo->key = key;
		memo->inst = (int8_t)inst;
		memo->role = (int8_t)role;
		memo->pick = (int8_t)primary;
		v->run[v->run_n % RUN_MAX] = key;
		v->run_want[v->run_n++ % RUN_MAX] = (int8_t)want;
	}
	v->last_on = s_tick;

	/* a short note still ringing: one player plays one note at a time */
	if (v->shot) {
		release(v, SHOT_CUT_MS);
		v->shot = 0;
	}
	if (v->accent >= 0) {
		sym_note_off(v->accent, SHOT_CUT_MS);
		v->accent = -1;
	}
	/* the note before: slurred into this one when the same player holds it, else let go */
	if (v->active) {
		if (legato && old_inst == inst && !shortn) {
			release(v, 70.0f);
			v->active = 0;
			v->dur = v->dur > 0.0f ? v->dur * 0.6f + (float)(s_tick - v->onset) * TICK_S * 0.4f : (float)(s_tick - v->onset) * TICK_S;
		}
		else {
			/* one player, one note: the note before stops as this one starts (left to its release, it rang on
			 * under the next and, at about the same pitch, beat against it and cancelled it) */
			release(v, NEXT_NOTE_MS);
			end_note(v);
		}
	}

	v->inst = inst;
	v->role = role;
	v->family = family;
	v->phrase_inst = inst;
	v->guess = !settled;		/* a first guess is kept through the line's first seconds, then chosen again */
	v->phrase_pick = primary;
	v->phrase_role = role;
	v->phrase_family = family;
	v->seat = k_inst[inst].seat;
	v->note_hz = hz;
	v->pitch = log2f(hz);
	v->peak = amp_of(peak);
	v->onset = s_tick;
	v->quiet = 0;
	v->active = 1;
	for (k = 0; k < LAYERS; k++) {
		v->layer[k].handle = -1;
	}
	dyn = dyn_of(inst, v->peak);
	bright = bright_of(inst, v->peak);

	if (family == FAM_PLUCKED) {
		/* plucked: the harp, the bells, or the low strings pizzicato (with the basses below them) */
		v->sustain = 0;
		if (inst == I_CELLI) {
			start(I_CELLI, A_PIZZ, hz, v->peak, 1.0f, dyn, SEAT_CELLI, 0.0f, SYM_FROM_ONSET);
			if (role == ROLE_BASS) {
				start(I_BASSES, A_PIZZ, hz * 0.5f >= 41.0f ? hz * 0.5f : hz, v->peak * db(-3.0f), 1.0f, dyn, SEAT_BASSES, 0.0f, SYM_FROM_ONSET);
			}
		}
		else {
			start(inst, A_HIT, hz, v->peak, 1.0f, dyn, k_inst[inst].seat, 0.0f, SYM_FROM_ONSET);
		}
	}
	else if (shortn) {
		/* off the string, or tongued short: the recording of a short note, which ends by itself */
		/* from where it has spoken: these recordings take 100 ms and more to reach their stroke, longer than a
		 * quick note lasts */
		v->sustain = 0;
		v->shot = 1;
		v->layer[0].handle = start(inst, A_SHORT, hz, v->peak, 1.0f, dyn, v->seat, 3.0f, SYM_FROM_SPOKEN);
		if (role == ROLE_BASS && inst == I_CELLI) {
			v->layer[1].handle = start(I_BASSES, A_SHORT, hz * 0.5f >= 41.0f ? hz * 0.5f : hz, v->peak * db(-3.0f), 1.0f, dyn,
						   SEAT_BASSES, 3.0f, SYM_FROM_SPOKEN);
		}
	}
	else {
		v->sustain = 1;
		sustain_layers(v, bright, dyn, legato && old_inst == inst ? 30.0f : 0.0f, legato && old_inst == inst);
		if (!(legato && old_inst == inst) && have(inst, A_SHORT)) {
			/* the bow or the tongue as the note starts, which the loop has not */
			v->accent = start(inst, A_SHORT, hz, v->peak * db(ACCENT_DB), 1.0f, dyn, v->seat, 3.0f,
					  SYM_FROM_SPOKEN);
		}
	}
}

/* ---- the noise: the percussion ---- */

static void noise(const TapFrame *now, const TapFrame *ahead)
{
	const UINT nl = now->noise_level;

	if (nl >= 2 * THR && (s_noise_prev < 2 * THR || nl > 2u * s_noise_prev) && s_tick - s_noise_at >= 12) {
		UINT peak = nl, k;
		float a, left;

		for (k = 0; k < 6; k++) {
			if (ahead[k].noise_level > peak) peak = ahead[k].noise_level;
		}
		a = amp_of(peak);
		left = (float)ahead[SYM_LOOKAHEAD - 1].noise_level / (float)peak;	/* what is left of it 61 ms on */
		s_noise_at = s_tick;
		s_noise_peak = (float)peak;
		s_noise_late = 0;
		if (now->noise_period >= 20) {
			start(I_BASSDRUM, A_HIT, 100.0f, a, 1.0f, a > 0.6f, SEAT_PERCUSSION, 0.0f, SYM_FROM_ONSET);
		}
		else if (left < 0.2f) {
			/* a tick: the hi-hat of a drum kit. An orchestra has none and does not play one on every quaver;
			 * the lower, louder ones are a light stroke on the snare drum */
			if (now->noise_period >= 8 && a > 0.5f) {
				start(I_SNARE, A_HIT, 100.0f, a * 0.4f, 1.0f, 0, SEAT_PERCUSSION, 0.0f, SYM_FROM_ONSET);
			}
		}
		else {
			start(I_SNARE, A_HIT, 100.0f, a, 1.0f, a > 0.6f, SEAT_PERCUSSION, 0.0f, SYM_FROM_ONSET);
			if (s_tutti && a > 0.75f) {
				start(I_CLASH, A_HIT, 100.0f, a, 1.0f, 1, SEAT_PERCUSSION, 0.0f, SYM_FROM_ONSET);
				s_noise_late = 1;
			}
		}
	}
	else if (!s_noise_late && s_noise_peak > 0.0f && s_tick - s_noise_at == 86 && (float)nl > 0.25f * s_noise_peak) {
		/* a quarter of a second on and still there: a cymbal, not a drum */
		start(I_SUSP, A_HIT, 100.0f, amp_of((UINT)s_noise_peak), 1.0f, 1, SEAT_PERCUSSION, 0.0f, SYM_FROM_ONSET);
		s_noise_late = 1;
	}
	s_noise_prev = (UINT16)nl;
}

/* ---- one record ---- */

/* the pitch a held note is played at: the chip's, less its vibrato. The recordings are of players who make their
 * own (a section's, in the bow and the breath), and the chip's laid over it was a second one, out of step with the
 * first: the note wavered in pitch and, through the strings' resonances, in level. Within VIBRATO_SEMIS of where the
 * note has been, its pitch is the chip's averaged over PITCH_TAU_S (a vibrato of 4 Hz and more is gone); a bend or a
 * slide further than that is followed as it goes */
#define VIBRATO_SEMIS	1.0f
#define PITCH_TAU_S	0.3f

static float follow_pitch(Voice *v, float hz)
{
	const float p = log2f(hz);

	if (fabsf(p - v->pitch) * 12.0f > VIBRATO_SEMIS) {
		v->pitch = p;
	}
	else {
		v->pitch += (p - v->pitch) * (TICK_S / PITCH_TAU_S);
	}
	return exp2f(v->pitch);
}

void sym_arranger_tick(const TapFrame *now, const TapFrame *ahead)
{
	float total = 0.0f;
	int n = 0, i, k;

	/* how loud everything is, and with it whether the whole orchestra plays */
	for (i = 0; i < TAP_VOICES; i++) {
		if (now->v[i].level >= THR) {
			total += (float)now->v[i].level / (float)TAP_LEVEL_MAX;
			n++;
		}
	}
	follow();
	s_loud += (total - s_loud) * (TICK_S / 0.4f);
	if (!s_tutti && s_loud > 1.3f && n >= 3) {
		s_tutti = 1;
	}
	else if (s_tutti && s_loud < 0.9f) {
		s_tutti = 0;
	}

	roles_update();
	for (i = 0; i < TAP_VOICES; i++) {
		Voice *v = &s_v[i];
		const TapVoice *t = &now->v[i];
		const int snd = t->level >= THR && t->hz >= 20.0f;
		int fresh;

		sym_sampler_line(i);
		if (i < 3) {
			fresh = (t->serial != v->prev_serial && t->key) || (t->key && !v->prev_key) || (snd && !v->was_snd && !v->active);
		}
		else {
			/* the SSG has no key: a note starts from silence, or the level is struck up again after falling */
			fresh = (snd && !v->was_snd) ||
				(snd && v->active && (float)t->level > 1.5f * (float)v->prev_level && amp_of(v->prev_level) < 0.7f * v->peak);
		}
		if (!fresh && snd && v->was_snd && fabsf(semis(t->hz, v->prev_hz)) > JUMP_SEMIS) {
			fresh = 1;			/* the next note of a slur */
		}
		if (fresh) {
			note_on(i, now, ahead);
		}
		else if (v->active) {
			const float a = amp_of(t->level);

			if (a > v->peak) {
				v->peak = a;
			}
			if (!snd) {
				if (i >= 3 || ++v->quiet >= 3) {
					end_note(v);		/* the chip no longer sounds it */
				}
			}
			/* else sounding, held or in its release after the key: followed, the chip's release is the player's */
			else {
				v->quiet = 0;
				if (v->sustain) {
					const float hz = follow_pitch(v, t->hz);

					for (k = 0; k < LAYERS; k++) {
						if (v->layer[k].handle >= 0) {
							sym_note_set(v->layer[k].handle, hz * v->layer[k].ratio, v->layer[k].gain * a,
								     bright_of(v->layer[k].inst, a));
						}
					}
				}
				else if (v->family != FAM_PLUCKED && s_tick - v->onset == LATE_SUSTAIN) {
					/* taken for a short note, and held after all: the bow stays on the string. It comes in under the
					 * short note while that is still at its stroke, and takes over from it (after the short note had
					 * died away, the held one faded in from a hole: the note dipped and swelled) */
					if (v->shot) {
						release(v, LATE_HANDOVER_MS);
						v->shot = 0;
					}
					v->note_hz = t->hz;
					v->pitch = log2f(t->hz);
					v->sustain = 1;
					sustain_layers(v, bright_of(v->inst, a), dyn_of(v->inst, a), LATE_ATTACK_MS, 1);
				}
			}
		}

		/* the line's register and how busy it is */
		if (snd) {
			const float r = log2f(t->hz);

			v->reg = v->act < 0.05f ? r : v->reg + (r - v->reg) * (TICK_S / REG_TAU_S);
			v->low = (v->act < 0.05f || r < v->low) ? r : v->low + (r - v->low) * (TICK_S / REG_TAU_S);
		}
		v->act += ((snd ? 1.0f : 0.0f) - v->act) * (TICK_S / 0.6f);
		if (v->act < 0.05f) {
			v->since = s_tick;
		}
		if (!v->active && s_tick - v->last_off > (UINT32)(2.0f / TICK_S)) {
			v->dur = 0.0f;				/* a new phrase: nothing is known of its notes yet */
		}
		v->prev_serial = t->serial;
		v->prev_key = t->key;
		v->prev_level = t->level;
		v->prev_hz = t->hz;
		v->was_snd = (UINT8)snd;
	}
	sym_sampler_line(LINE_OTHER);
	noise(now, ahead);
	s_tick++;
}

void sym_arranger_idle(void)
{
	int i;

	for (i = 0; i < TAP_VOICES; i++) {
		end_note(&s_v[i]);
		s_v[i].was_snd = 0;
		s_v[i].prev_key = 0;
		s_v[i].prev_level = 0;
	}
	s_noise_prev = 0;
	s_tick++;
}
