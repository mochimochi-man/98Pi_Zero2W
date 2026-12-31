/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * fdd_drive.c - see fdd_drive.h. One thread owns the board (fdd_hw.h): it looks for the drives, then runs the queue of
 * reads, writes and formats, spins the motor down when nothing happens, and watches pin 34 for disk changes. Every other
 * thread only touches the cache and the queue, under s_lk.
 *
 * Reading a track: select, motor, speed (DENS), seek, side, wait for the index, capture a little more than a revolution
 * at the SPI clock, decode. Sectors with a bad data CRC are read again (up to 3 captures, the later ones two
 * revolutions long) and the good copies kept, as the Tab5 build did with the Greaseweazle.
 *
 * Writing a sector (WRITE DATA) rewrites its data field only, as a real controller does: from the middle of gap 2 at
 * the place the last read measured, through the data CRC. The time of a read and of a write are both counted from the
 * same index detection followed by the same SPI call, so the board's delay between the two cancels out.
 * Formatting writes the whole track from the index. Whatever was written is read back and compared. */
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <stdlib.h>
#include <string.h>
#include "fdd_drive.h"
#include "pal.h"

#define CAPTURE_MAX	(1024 * 1024)
#define STOP_ROOM	(64 * 1024)		/* the stops of the SPI clock put back into a capture (no pulses) */
#define TRIES		3
#define FDR_ALTS	(TRIES - 1)		/* data with a bad CRC read differently by the other tries, kept */
#define MAX_HOLES	(CAPTURE_MAX / 65536 + 2)
#define CAPTURE_TRIES	5			/* captures whose start was not timed are taken again */
/* how late a write may start: a sector's data written later stays in its gaps (the 1.9 ms of gap 3 at the end; the
 * splice starts mid gap 2); a whole track is written 2 ms short of a turn, so its end does not reach its start */
#define WRITE_LATE_US	150
#define FORMAT_LATE_US	1500
#define WRITE_TRIES	3
#define STEP_US		3000
#define SETTLE_US	15000
#define SPINUP_US	500000
#define SPEED_US	400000
#define MOTOR_IDLE_US	3000000
#define POLL_US		500000
#define READY_POLL_US	20000			/* READY read this often while the motor turns */
#define REPROBE_US	3000000			/* no drive yet: looked for again this often (powered after the Pi) */
#define MAX_CYL		85
#define LOOK_US		1000000		/* a drive whose pin 34 is not READY, with no disk: looked at for one this often */
#define LOOK_INDEX_US	250000		/* and an index waited for this long (more than a turn at 300 rpm) */
#define START_WAIT_US	2500000		/* a 5.25-inch drive can take 2 s after its motor is on to give index pulses */

enum { T_NONE, T_READY, T_FAIL, T_NODISK };
enum { J_READ, J_WRITE, J_FORMAT };

typedef struct {
	uint8_t		state, rot, pending_fmt, queued;
	int		nsec;
	fx_sector_t	*sec;
	uint8_t		*data;
	fx_track_t	bits;			/* the cells, for READ DIAGNOSTIC */
	uint32_t	rev_us, cell_ns;
	/* data with a bad CRC that read differently each time (weak bits): nalt more copies at alt_off; a read of the
	 * sector gets the next one (turn), as the controller reading the disk again would */
	uint8_t		nalt[FX_MAX_SECT], turn[FX_MAX_SECT];
	uint32_t	alt_off[FX_MAX_SECT];
} Trk;

typedef struct {
	int		line;			/* HW_SEL_* */
	int		cyl;			/* -1: not known */
	int		disk, wp;
	int		dens360;		/* DENS level that gives 360 rpm; -1 not known, 2 the drive has one speed */
	uint32_t	period[2];		/* one revolution at each speed, us (0 not measured) */
	/* The last revolutions as timed at the index (0 not known).  The motor's speed wanders a little (0.02 % from one
	 * read to the next, measured): the cached positions are kept at `period` and set to this speed for a write,
	 * else a write at the end of the track misses by tens of microseconds. */
	uint32_t	turn[2];
	volatile int	recheck;		/* fdr_forget(): period and disk measured again at the next ready() */
	uint64_t	last_index;
	uint32_t	changes;
	int		ready_base[2];		/* pin 34 as last seen with the motor off / on */
	volatile int	ready_now;		/* READY now (fdr_ready): 1 / 0, -1 not known (motor off or coming up) */
	/* pin 34 is not READY on this drive (a PC drive: DISK CHANGE, or nothing at all): found when a disk turns and
	 * reads while pin 34 says not ready.  The disk is then told by its index pulses, and DISK CHANGE going active by
	 * a disk taken out (it stays active until a step with a disk in) */
	int		no_ready, chg;
	uint64_t	look_at;
	Trk		trk[FDR_TRACKS];
} Drv;

typedef struct Job {
	int		type, drv, cyl, head, rot;
	int		fresh, sync, done, result, nokeep;
	uint8_t		c, h, r, n, deleted;
	uint8_t		*data;
	size_t		len;
	int		fm, nsect, gap3, dd;
	fx_fmt_sector_t	*fs;
	fdr_trackinfo_t	*info;			/* sync read: the answer */
	uint8_t		*out;
	size_t		out_cap;
	uint8_t		*raw;
	size_t		raw_cap, raw_len;
	struct Job	*next;
} Job;

static const fdd_hw_t *s_hw;
static Drv s_d[FDR_DRIVES];
static int s_count, s_probed, s_board, s_quit, s_running_job;
static pthread_t s_thread;
static pthread_mutex_t s_lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cv = PTHREAD_COND_INITIALIZER;		/* work queued / quit */
static pthread_cond_t s_done_cv = PTHREAD_COND_INITIALIZER;	/* a job done */
static Job *s_head, *s_tail;
static volatile int s_arrived;

/* thread-only state */
static int s_motor;
static uint64_t s_motor_since, s_last_op, s_last_poll, s_last_probe;
static volatile int s_want_motor;		/* the machine's motor line (fdr_set_motor): 94h bit 3 */
static int s_sel = -1;
static int s_level = -1;			/* DENS as set now: one line for both drives (-1 not set) */
static fx_dec_t *s_dec;
static uint8_t *s_cap, *s_spi;
static uint32_t *s_flux;
static uint8_t *s_dbuf;				/* decoded data of a capture */
static uint8_t *s_mdata;			/* merged data */

static const char *const s_line_names[HW_SEL_COUNT] = { "DS0", "DS1", "DS2" };

/* ---- cache (under s_lk) ---- */

static void trk_clear(Trk *t)
{
	free(t->sec);
	free(t->data);
	free(t->bits.bits);
	memset(t, 0, sizeof(*t));
}

static void drive_forget(Drv *d)
{
	int i;

	for (i = 0; i < FDR_TRACKS; i++) {
		trk_clear(&d->trk[i]);
	}
	d->changes++;
}

static int valid(int drv)
{
	return drv >= 0 && drv < s_count;
}

static int tidx(int cyl, int head)
{
	return (cyl >= 0 && cyl < FDR_TRACKS / 2 && (head == 0 || head == 1)) ? cyl * 2 + head : -1;
}

static void enqueue(Job *j)
{
	j->next = NULL;
	if (s_tail) {
		s_tail->next = j;
	}
	else {
		s_head = j;
	}
	s_tail = j;
	pthread_cond_signal(&s_cv);
}

static void info_from(const Trk *t, fdr_trackinfo_t *info)
{
	if (!info) {
		return;
	}
	memset(info, 0, offsetof(fdr_trackinfo_t, sec));
	info->nsec = t->nsec;
	if (t->nsec) {
		memcpy(info->sec, t->sec, sizeof(fx_sector_t) * (size_t)t->nsec);
	}
	info->rev_us = t->rev_us;
	info->cell_ns = t->cell_ns;
	info->media_2hd = t->cell_ns && t->cell_ns < 1500;
	memcpy(info->nalt, t->nalt, sizeof(info->nalt));
	memcpy(info->alt_off, t->alt_off, sizeof(info->alt_off));
}

/* the bytes of t->data in use: the sectors and their other copies */
static size_t data_used(const Trk *t)
{
	size_t used = 0, e;
	int k;

	for (k = 0; k < t->nsec; k++) {
		e = t->sec[k].off + t->sec[k].len;
		used = e > used ? e : used;
		e = t->alt_off[k] + (size_t)t->nalt[k] * t->sec[k].len;
		used = (t->nalt[k] && e > used) ? e : used;
	}
	return used;
}

/* the writes still queued for this track, laid over what was just read (so a read does not undo them) */
static void overlay_queued(int drv, int cyl, int head, Trk *t)
{
	const Job *j;
	int k;

	for (j = s_head; j; j = j->next) {
		if (j->type != J_WRITE || j->drv != drv || j->cyl != cyl || j->head != head) {
			continue;
		}
		for (k = 0; k < t->nsec; k++) {
			fx_sector_t *s = &t->sec[k];

			if (s->c == j->c && s->h == j->h && s->r == j->r && s->n == j->n) {
				memcpy(t->data + s->off, j->data, j->len < s->len ? j->len : s->len);
				s->data_ok = 1;
				s->deleted = j->deleted;
				s->no_data = 0;
				break;
			}
		}
	}
}

/* ---- the drive (thread only) ---- */

static int s_motea;	/* pin 10 is on as the motor line of the drive selected through pin 14 */


/* every select line off; pin 10 stays on while it is the motor line (the motor turns with no drive selected, as a
 * PC-9801's do, and the drive's lamp is off) */
static void deselect_all(void)
{
	int i;

	for (i = 0; i < HW_SEL_COUNT; i++) {
		if (i == 0 && s_motea) {
			continue;
		}
		s_hw->select(i, 0);
	}
	s_sel = -1;
}

/* A drive selected through pin 14 (DS2) as set up now (MON=1) turns its motor with pin 10 (MOTEA), not pin 16, selected
 * or not. Pin 10 is also DS0's select line, so it is used as a motor line only when no drive answers on DS0. */
static void motea_update(void)
{
	int want = s_motor, has2 = 0;
	int i;

	for (i = 0; i < s_count; i++) {
		if (s_d[i].line == 0) {
			want = 0;
		}
		has2 |= s_d[i].line == 2;
	}
	want = want && has2;
	if (want != s_motea) {
		s_hw->select(0, want);
		s_motea = want;
		if (want) {
			s_motor_since = s_hw->now();
			for (i = 0; i < s_count; i++) {
				s_d[i].last_index = 0;
			}
		}
	}
}

static void select_drive(int drv)
{
	if (s_sel != drv) {
		deselect_all();
		s_hw->select(s_d[drv].line, 1);
		s_sel = drv;
		motea_update();
		s_hw->sleep(50);
	}
}

static void motor_on(void)
{
	if (!s_motor) {
		int i;

		s_hw->motor(1);
		s_motor = 1;
		s_motor_since = s_hw->now();
		for (i = 0; i < s_count; i++) {
			s_d[i].last_index = 0;
		}
	}
	motea_update();
}

static void motor_off(void)
{
	int i;

	if (s_motor) {
		s_hw->motor(0);
		s_motor = 0;
	}
	for (i = 0; i < s_count; i++) {
		s_d[i].ready_now = -1;
	}
	motea_update();
	deselect_all();
}

static void step(int inward)
{
	s_hw->step(inward);
	s_hw->sleep(STEP_US);
}

static int recalibrate(Drv *d)
{
	int i;

	for (i = 0; i < MAX_CYL && !(s_hw->inputs() & HW_IN_TRK00); i++) {
		step(0);
	}
	s_hw->sleep(SETTLE_US);
	d->cyl = (s_hw->inputs() & HW_IN_TRK00) ? 0 : -1;
	return d->cyl == 0;
}

static int seek(Drv *d, int cyl)
{
	if (d->cyl < 0 && !recalibrate(d)) {
		return 0;
	}
	if (cyl == d->cyl) {
		return 1;
	}
	while (d->cyl != cyl) {
		step(cyl > d->cyl);
		d->cyl += (cyl > d->cyl) ? 1 : -1;
	}
	s_hw->sleep(SETTLE_US);
	if (cyl == 0 && !(s_hw->inputs() & HW_IN_TRK00)) {
		d->cyl = -1;
		return recalibrate(d);
	}
	return 1;
}

/* how long the last turns took, from the index before */
static void time_turn(Drv *d, int rot, uint64_t prev, uint64_t t)
{
	const uint32_t per = d->period[rot];

	if (per && prev && t > prev) {
		const uint64_t n = (t - prev + per / 2) / per;

		if (n >= 1 && n <= 8) {
			const uint32_t p = (uint32_t)((t - prev) / n);

			if (p > per - per / 50 && p < per + per / 50) {
				d->turn[rot] = p;
			}
		}
	}
}

/* the next index pulse: slept until shortly before the time it is expected, then watched */
static uint64_t next_index(Drv *d, int rot)
{
	const uint32_t per = d->period[rot];
	const uint64_t prev = d->last_index;
	uint64_t t;

	if (per && d->last_index) {
		const uint64_t now = s_hw->now();
		uint64_t due = d->last_index + per;

		while (due < now + 1500) {
			due += per;
		}
		s_hw->sleep((uint32_t)(due - now - 1500));
		t = s_hw->wait_index(4000);
		if (t) {
			time_turn(d, rot, prev, t);
			d->last_index = t;
			return t;
		}
	}
	t = s_hw->wait_index(per ? per + per / 3 : 450000);
	if (!t) {
		t = s_hw->wait_index(450000);
	}
	time_turn(d, rot, prev, t);
	d->last_index = t;
	return t;
}

static uint32_t measure(Drv *d, int rot)
{
	const uint64_t limit = s_motor_since + START_WAIT_US, now = s_hw->now();
	uint64_t a, b;
	uint32_t p = 0, prev = 0;
	int n;

	/* while the motor is still coming up, wait longer for the first pulse, and measure until two turns agree */
	d->last_index = 0;
	a = s_hw->wait_index(limit > now + 450000 ? (uint32_t)(limit - now) : 450000);
	if (!a) {
		return 0;
	}
	for (n = 0; n < 20; n++) {
		b = s_hw->wait_index(450000);
		if (!b) {
			return 0;
		}
		p = (uint32_t)(b - a);
		a = b;
		if (prev && (p > prev ? p - prev : prev - p) <= prev / 200) {
			break;
		}
		prev = p;
	}
	d->last_index = a;
	d->period[rot] = p;
	d->turn[rot] = p;
	return p;
}

/* DENS is one line of the cable: changing it changes the speed of both drives */
static void set_level(int level)
{
	int i;

	if (s_level != level) {
		s_hw->dens(level);
		s_level = level;
		for (i = 0; i < s_count; i++) {
			s_d[i].period[0] = s_d[i].period[1] = 0;
			s_d[i].last_index = 0;
		}
		s_hw->sleep(SPEED_US);
	}
}

/* which DENS level makes the drive turn at 360 rpm: measured once, with a disk in it */
static void learn_speed(Drv *d)
{
	uint32_t p0, p1;

	set_level(0);
	p0 = measure(d, 0);
	set_level(1);
	p1 = measure(d, 0);
	if (!p0 || !p1) {
		return;
	}
	if (p0 > p1 ? p0 - p1 < p0 / 33 : p1 - p0 < p1 / 33) {
		d->dens360 = 2;
	}
	else {
		d->dens360 = (p0 < p1) ? 0 : 1;
	}
	pal_log("fdd: drive on %s turns %u / %u us a revolution with DENS off / on\n", s_line_names[d->line], p0, p1);
	d->period[0] = d->period[1] = 0;
}

/* selected, turning at the speed asked for, a disk in it (0: no disk) */
static int ready(int drv, int rot)
{
	Drv *d = &s_d[drv];
	int level;

	if (d->recheck) {				/* fdr_forget() */
		d->recheck = 0;
		d->period[0] = d->period[1] = 0;
		d->turn[0] = d->turn[1] = 0;
	}
	select_drive(drv);
	motor_on();
	{
		const uint64_t now = s_hw->now();

		if (now - s_motor_since < SPINUP_US) {
			s_hw->sleep((uint32_t)(SPINUP_US - (now - s_motor_since)));
		}
	}
	if (d->dens360 < 0) {
		if (!measure(d, rot)) {
			d->disk = 0;
			return 0;
		}
		learn_speed(d);
	}
	level = (d->dens360 == 2) ? 0 : (d->dens360 < 0) ? (rot == FDR_RPM360) : (rot == FDR_RPM360) ? d->dens360 : !d->dens360;
	set_level(level);
	if (!d->period[rot] && !measure(d, rot)) {
		d->disk = 0;
		return 0;
	}
	if (d->dens360 == 2) {
		d->period[rot ^ 1] = d->period[rot];
		d->turn[rot ^ 1] = d->turn[rot];
	}
	if (!d->no_ready && s_hw->now() - s_motor_since >= START_WAIT_US && !(s_hw->inputs() & HW_IN_READY)) {
		d->no_ready = 1;
		pal_log("fdd: drive on %s: a disk turns, pin 34 says not ready - it is not READY on this drive\n",
			s_line_names[d->line]);
	}
	d->disk = 1;
	d->wp = (s_hw->inputs() & HW_IN_WPT) ? 1 : 0;
	return 1;
}

/* ---- reading ---- */

typedef struct {
	int		nsec;
	fx_sector_t	sec[FX_MAX_SECT];
	size_t		used;
	uint32_t	rev_us, cell_ns;
	uint8_t		nalt[FX_MAX_SECT];	/* see Trk */
	uint32_t	alt_off[FX_MAX_SECT];
	fx_track_t	bits;
} Merged;

static void merge(Merged *m, const fx_track_t *t, const uint8_t *data)
{
	int i, k;

	if (!m->rev_us) {
		m->rev_us = t->rev_us;
	}
	if (!m->cell_ns) {
		m->cell_ns = t->cell_ns;
	}
	for (i = 0; i < t->nsect; i++) {
		const fx_sector_t *c = &t->sec[i];

		for (k = 0; k < m->nsec; k++) {
			if (m->sec[k].c == c->c && m->sec[k].h == c->h && m->sec[k].r == c->r && m->sec[k].n == c->n) {
				break;
			}
		}
		if (k == m->nsec) {
			if (m->nsec >= FX_MAX_SECT || m->used + c->len > (size_t)FX_MAX_SECT * FX_SECT_MAX_LEN) {
				continue;
			}
			m->sec[k] = *c;
			m->sec[k].off = (uint32_t)m->used;
			memcpy(s_mdata + m->used, data + c->off, c->len);
			m->used += c->len;
			m->nsec++;
		}
		else if (!c->data_ok && !m->sec[k].data_ok && !c->no_data && !m->sec[k].no_data && c->len == m->sec[k].len) {
			/* a bad CRC again: what this read found, kept when it differs (weak bits) */
			const uint8_t *nd = data + c->off;
			int a, same = !memcmp(s_mdata + m->sec[k].off, nd, c->len);

			for (a = 0; a < m->nalt[k] && !same; a++) {
				same = !memcmp(s_mdata + m->alt_off[k] + (size_t)a * c->len, nd, c->len);
			}
			if (!same && !m->nalt[k] && m->used + (size_t)FDR_ALTS * c->len <= (size_t)FX_MAX_SECT * FX_SECT_MAX_LEN) {
				m->alt_off[k] = (uint32_t)m->used;
				m->used += (size_t)FDR_ALTS * c->len;
				memcpy(s_mdata + m->alt_off[k], nd, c->len);
				m->nalt[k] = 1;
			}
			else if (!same && m->nalt[k] && m->nalt[k] < FDR_ALTS) {
				memcpy(s_mdata + m->alt_off[k] + (size_t)m->nalt[k] * c->len, nd, c->len);
				m->nalt[k]++;
			}
		}
		else if (c->data_ok && !m->sec[k].data_ok) {
			memcpy(s_mdata + m->sec[k].off, data + c->off, c->len);
			m->nalt[k] = 0;
			m->sec[k].data_ok = 1;
			m->sec[k].deleted = c->deleted;
			m->sec[k].no_data = 0;
			m->sec[k].dam_gap = c->dam_gap;
		}
	}
}

/* Where the SPI clock stood still in a capture (between its pieces), no time passed for the samples: that time is
 * put back as bytes with no pulse, so that what follows is at its true time from the start.  Returns the new length. */
static size_t put_back_stops(uint8_t *cap, size_t bytes, const uint32_t *pause_us, uint32_t hz)
{
	const size_t seg = s_hw->seg;
	size_t add[CAPTURE_MAX / 4096 + 1], extra = 0, end, src;
	int k, n;

	if (!seg || bytes <= seg) {
		return bytes;
	}
	n = (int)((bytes - 1) / seg);
	for (k = 0; k < n; k++) {
		add[k] = (size_t)((uint64_t)pause_us[k] * hz / 8000000u);
		extra += add[k];
	}
	if (bytes + extra > CAPTURE_MAX + STOP_ROOM) {
		return bytes;
	}
	end = bytes + extra;
	src = bytes;
	for (k = n - 1; k >= 0; k--) {
		const size_t from = (size_t)(k + 1) * seg;

		memmove(cap + end - (src - from), cap + from, src - from);
		end -= src - from;
		memset(cap + end - add[k], 0, add[k]);
		end -= add[k];
		src = from;
	}
	return bytes + extra;
}

#define FILL_EDGES	4096

static int cap_bit(const uint8_t *cap, size_t i)
{
	return (cap[i >> 3] >> (7 - (i & 7))) & 1;
}

static void cap_set(uint8_t *cap, size_t i, int b)
{
	if (b) {
		cap[i >> 3] |= (uint8_t)(0x80u >> (i & 7));
	}
	else {
		cap[i >> 3] &= (uint8_t)~(0x80u >> (i & 7));
	}
}

/* no pulse in [i - 4, i + 4] */
static int cap_quiet(const uint8_t *cap, size_t i, size_t n)
{
	size_t k;

	if (i < 4 || i + 4 >= n) {
		return 0;
	}
	for (k = i - 4; k <= i + 4; k++) {
		if (cap_bit(cap, k)) {
			return 0;
		}
	}
	return 1;
}

/* What a stop of the SPI hid (put back as samples with no pulse) is on the track a turn before or after it, read
 * there.  A sector longer than the stops are apart (one of 8 KB fills a turn) is whole in neither turn otherwise.
 * The turn is found from the pulses before the stop (the drive's speed wanders more than a cell over a turn); the
 * samples over the stop are taken from there, joined where neither has a pulse.  Samples: 1 a pulse, `hz` a second. */
static void fill_stops(uint8_t *cap, size_t bytes, const uint32_t *pause_us, uint32_t hz, uint32_t turn_us)
{
	const size_t seg = s_hw->seg, n = bytes * 8;
	const uint32_t us = hz / 1000000u;
	const int32_t t0 = (int32_t)((uint64_t)turn_us * hz / 1000000u);
	static size_t edge[FILL_EDGES];
	size_t at[MAX_HOLES], len[MAX_HOLES], from;
	int nst = 0, k, j, ne;

	if (!seg || !us || bytes <= seg) {
		return;
	}
	from = 0;
	for (k = 0; (size_t)(k + 1) * seg < bytes - from && nst < MAX_HOLES; k++) {
		const size_t add = (size_t)((uint64_t)pause_us[k] * hz / 8000000u);

		at[nst] = ((size_t)(k + 1) * seg + from) * 8;
		len[nst] = add * 8;
		from += add;
		nst++;
	}
	for (k = 0; k < nst; k++) {
		const size_t h0 = at[k], h1 = at[k] + len[k];
		int dir, done = 0;

		if (!len[k] || h0 < 3000u * us) {
			continue;
		}
		for (dir = 1; dir >= -1 && !done; dir -= 2) {		/* a turn later, else a turn earlier */
			int32_t d, best = 0;
			int bs = -1, ok = 1;
			size_t a, b, i;

			if ((dir > 0 && h1 + (size_t)t0 + 400u * us >= n) || (dir < 0 && h0 < (size_t)t0 + 3000u * us)) {
				continue;
			}
			for (j = 0; j < nst; j++) {		/* the samples to take must not be another stop's */
				const int64_t s0 = (int64_t)h0 - 2500 * (int64_t)us + dir * (int64_t)t0;
				const int64_t s1 = (int64_t)h1 + 400 * (int64_t)us + dir * (int64_t)t0;

				if (j != k && len[j] && (int64_t)(at[j] + len[j]) + 100 * (int64_t)us > s0 &&
				    (int64_t)at[j] < s1 + 100 * (int64_t)us) {
					ok = 0;
				}
			}
			if (!ok) {
				continue;
			}
			/* the shift that lines up the rising edges in the 2 ms before the stop */
			ne = 0;
			for (i = h0 - 2000u * us; i < h0 - 100u * us && ne < FILL_EDGES; i++) {
				if (cap_bit(cap, i) && !cap_bit(cap, i - 1)) {
					edge[ne++] = i;
				}
			}
			for (d = dir * t0 - 50 * (int32_t)us; d <= dir * t0 + 50 * (int32_t)us; d++) {
				int c = 0, q;

				for (q = 0; q < ne; q++) {
					const size_t x = (size_t)((int64_t)edge[q] + d);
					int e;

					for (e = -2; e <= 2; e++) {
						if (cap_bit(cap, x + e) && !cap_bit(cap, x + e - 1)) {
							c++;
							break;
						}
					}
				}
				if (c > bs) {
					bs = c;
					best = d;
				}
			}
			/* joined where neither has a pulse */
			for (a = h0 - 100u * us; a > h0 - 1000u * us; a--) {
				if (cap_quiet(cap, a, n) && cap_quiet(cap, (size_t)((int64_t)a + best), n)) {
					break;
				}
			}
			for (b = h1 + 100u * us; b < h1 + 300u * us; b++) {
				if (cap_quiet(cap, b, n) && cap_quiet(cap, (size_t)((int64_t)b + best), n)) {
					break;
				}
			}
			if (bs < 100 || a <= h0 - 1000u * us || b >= h1 + 300u * us) {
				continue;
			}
			for (i = a; i < b; i++) {
				cap_set(cap, i, cap_bit(cap, (size_t)((int64_t)i + best)));
			}
			done = 1;
		}
	}
}

/* one capture of `revs` revolutions from `shift` after the index, decoded (the cells kept when keep) */
static int capture(Drv *d, int rot, int revs, uint32_t shift, fx_track_t *t, int keep, uint8_t *raw, size_t raw_cap,
		   size_t *raw_len, uint32_t *hole, int *nhole)
{
	const uint32_t per = d->period[rot];
	const uint32_t hz = s_hw->spi_hz;
	size_t bytes = (size_t)(((uint64_t)per * (uint64_t)revs + per / 20 + 500) * hz / 8000000u);
	fx_stream_t st;
	size_t nf;
	uint64_t idx, start = 0;
	uint32_t lag = 0, turn, pause[CAPTURE_MAX / 4096 + 1];
	int r, k;

	if (bytes > CAPTURE_MAX) {
		bytes = CAPTURE_MAX;
	}
	/* the capture began `lag` after the index: the times found are moved by it, to be times from the index.  Not
	 * known when: the positions would be wrong, and a write placed by them would land on something else */
	for (k = 0; k < CAPTURE_TRIES; k++) {
		idx = next_index(d, rot);
		if (idx && shift) {
			s_hw->sleep(shift);
		}
		if (!idx || s_hw->capture(s_cap, bytes, &start, pause) != 0) {
			return -1;
		}
		if (start > idx && start - idx < shift + per / 4) {
			break;
		}
	}
	if (k == CAPTURE_TRIES) {
		return -1;
	}
	lag = (uint32_t)(start - idx);
	turn = d->turn[rot] ? d->turn[rot] : per;
	/* where the stops were, as times from the index (at `period`): what they hid is not known */
	if (hole && nhole) {
		const uint64_t seg_us = (uint64_t)s_hw->seg * 8000000u / hz;
		uint64_t at = 0;

		*nhole = 0;
		for (k = 0; s_hw->seg && (size_t)(k + 1) * s_hw->seg < bytes && k < MAX_HOLES; k++) {
			at += seg_us;
			hole[(*nhole)++] = (uint32_t)((uint64_t)((at + lag) % turn) * per / turn);
			at += pause[k];
		}
	}
	bytes = put_back_stops(s_cap, bytes, pause, hz);
	if (revs >= 2) {
		fill_stops(s_cap, bytes, pause, hz, turn);
	}
	if (raw && raw_len) {
		*raw_len = bytes < raw_cap ? bytes : raw_cap;
		memcpy(raw, s_cap, *raw_len);
	}
	nf = fx_spi_to_flux(s_cap, bytes, s_flux, bytes * 8 / 4);
	memset(&st, 0, sizeof(st));
	st.flux = s_flux;
	st.n = nf;
	st.freq = hz;
	st.index[0] = 0;
	st.index[1] = (uint32_t)((uint64_t)turn * hz / 1000000u);	/* the decoder folds the positions into one turn */
	st.index[2] = st.index[1] * 2;
	st.nindex = (revs >= 2) ? 3 : 2;
	r = fx_decode(s_dec, &st, t, s_dbuf, (size_t)FX_MAX_SECT * FX_SECT_MAX_LEN, keep);
	for (k = 0; k < t->nsect; k++) {
		/* at `period`: see Drv.turn */
		t->sec[k].pos_us = (uint32_t)((uint64_t)((t->sec[k].pos_us + lag) % turn) * per / turn);
	}
	return r;
}

static uint32_t half_seg_us(void)
{
	return (uint32_t)((uint64_t)s_hw->seg * 8u * 1000000u / s_hw->spi_hz / 2u);
}

/* A stop of the SPI on a sector's ID (or its sync) leaves no trace: the sector is just not there, nothing to read
 * again for, and the machine got "sector not found".  A stop is harmless in a gap no wider than the others between
 * sectors; one in a wider gap (a sector's room) may have hidden one. */
static int may_hide(const Merged *m, const uint32_t *hole, int nhole, uint32_t per)
{
	uint32_t b[FX_MAX_SECT], e[FX_MAX_SECT], typical = 0xffffffffu;
	int n = 0, i, k;

	if (!per || m->nsec < 2) {
		return 0;
	}
	for (i = 0; i < m->nsec && n < FX_MAX_SECT; i++) {	/* each sector's room: its ID sync to the end of its CRC */
		const fx_sector_t *s = &m->sec[i];
		const uint32_t bn = s->byte_ns ? s->byte_ns : 16000;
		uint32_t len = (s->data_offset_ns && !s->no_data) ? s->data_offset_ns / 1000u + (uint32_t)(s->len + 2) * bn / 1000u
								     : 22u * bn / 1000u;

		for (k = n; k > 0 && b[k - 1] > s->pos_us; k--) {
			b[k] = b[k - 1];
			e[k] = e[k - 1];
		}
		b[k] = s->pos_us;
		e[k] = s->pos_us + len;
		n++;
	}
	for (i = 0; i + 1 < n; i++) {				/* the gaps inside the turn (not the one over the index) */
		if (b[i + 1] > e[i] && b[i + 1] - e[i] < typical) {
			typical = b[i + 1] - e[i];
		}
	}
	if (typical == 0xffffffffu) {
		return 0;
	}
	for (k = 0; k < nhole; k++) {
		const uint32_t h = hole[k];

		for (i = 0; i < n; i++) {
			const uint32_t from = e[i], to = (i + 1 < n) ? b[i + 1] : b[0] + per;
			const uint32_t hh = (h < from) ? h + per : h;

			if (hh >= from && hh < to) {
				if (to - from > typical + typical / 2 + 300) {
					return 1;
				}
				break;
			}
		}
	}
	return 0;
}

#ifdef FDR_TIMING
static int s_tries;
#endif

/* Of a capture of two turns, the stops that fell on the same place in both (the others hid nothing the other turn did
 * not read): those kept at the front of hole[], their count returned.  Stops of one turn are 65.5 ms apart */
static int both_hid(uint32_t *hole, int nhole, uint32_t per)
{
	int i, j, n = 0;

	for (i = 0; i < nhole; i++) {
		for (j = 0; j < nhole; j++) {
			uint32_t dd = hole[i] > hole[j] ? hole[i] - hole[j] : hole[j] - hole[i];

			if (per && dd > per / 2) {
				dd = per - dd;
			}
			if (j != i && dd < 1500) {
				break;
			}
		}
		if (j < nhole) {
			hole[n++] = hole[i];
		}
	}
	return n;
}

static void read_track(int drv, int cyl, int head, int rot, Merged *m, uint8_t *raw, size_t raw_cap, size_t *raw_len)
{
	Drv *d = &s_d[drv];
	uint32_t hole[MAX_HOLES];
	int try, k, nhole = 0;

	memset(m, 0, offsetof(Merged, bits));
	m->bits.bits = NULL;
	for (try = 0; try < TRIES; try++) {
		fx_track_t t;
		int bad = 0;

		/* Two turns from the start: the SPI stops (every 65.5 ms) fall on other sectors in the second, so each sector
		 * is whole in one of them and one capture reads the track (one turn lost two sectors nearly every time, and
		 * reading again made a track 0.8 s).  What both hid is read again with the stops moved */
		if (capture(d, rot, 2, (try & 1) ? half_seg_us() : 0, &t, try == 0, try == 0 ? raw : NULL, raw_cap,
			    raw_len, hole, &nhole) < 0) {
			break;
		}
		if (try == 0) {
			m->bits = t;
		}
		merge(m, &t, s_dbuf);
		if (try) {
			free(t.bits);
		}
		for (k = 0; k < m->nsec; k++) {
			bad += m->sec[k].id_ok && !m->sec[k].no_data && !m->sec[k].data_ok;
		}
		if (try == 0 && !bad && m->nsec && may_hide(m, hole, both_hid(hole, nhole, d->period[rot]), d->period[rot])) {
			bad = 1;			/* a stop where a whole sector could be: read again with them moved */
		}
		if (!bad || !m->nsec) {
			break;
		}
	}
#ifdef FDR_TIMING
	s_tries = try + 1;
#endif
	if (!m->rev_us) {
		m->rev_us = d->period[rot];
	}
}

/* the merged read becomes the cached track (under s_lk) */
static void publish(int drv, int cyl, int head, int rot, Merged *m, int state)
{
	Trk *t = &s_d[drv].trk[tidx(cyl, head)];

	trk_clear(t);
	t->state = (uint8_t)state;
	t->rot = (uint8_t)rot;
	t->rev_us = m->rev_us;
	t->cell_ns = m->cell_ns;
	t->nsec = m->nsec;
	memcpy(t->nalt, m->nalt, sizeof(t->nalt));
	memcpy(t->alt_off, m->alt_off, sizeof(t->alt_off));
	t->bits = m->bits;
	m->bits.bits = NULL;
	if (m->nsec) {
		t->sec = (fx_sector_t *)malloc(sizeof(fx_sector_t) * (size_t)m->nsec);
		t->data = (uint8_t *)malloc(m->used ? m->used : 1);
		if (!t->sec || !t->data) {
			trk_clear(t);
			t->state = T_FAIL;
			return;
		}
		memcpy(t->sec, m->sec, sizeof(fx_sector_t) * (size_t)m->nsec);
		memcpy(t->data, s_mdata, m->used);
	}
	overlay_queued(drv, cyl, head, t);
}

static Merged s_m;

static void run_read(Job *j)
{
	Drv *d = &s_d[j->drv];
	int state, kept;
#ifdef FDR_TIMING
	const uint64_t t0 = s_hw->now();
	uint64_t t1, t2;
#endif

	if (!ready(j->drv, j->rot)) {
		pthread_mutex_lock(&s_lk);
		if (d->trk[tidx(j->cyl, j->head)].state != T_NODISK) {
			int i;			/* the disk is gone: nothing cached from it stays (queued writes keep their tracks) */

			for (i = 0; i < FDR_TRACKS; i++) {
				const Job *q;
				int busy = 0;

				for (q = s_head; q && !busy; q = q->next) {
					busy = q->drv == j->drv && tidx(q->cyl, q->head) == i;
				}
				if (!busy && i != tidx(j->cyl, j->head)) {
					trk_clear(&d->trk[i]);
				}
			}
			d->changes++;
		}
		memset(&s_m, 0, sizeof(s_m));
		publish(j->drv, j->cyl, j->head, j->rot, &s_m, T_NODISK);
		pthread_mutex_unlock(&s_lk);
		j->result = FDR_NODISK;
		return;
	}
	if (!seek(d, j->cyl)) {
		j->result = FDR_ERROR;
		return;
	}
#ifdef FDR_TIMING
	t1 = s_hw->now();
#endif
	s_hw->side(j->head);
	read_track(j->drv, j->cyl, j->head, j->rot, &s_m, j->raw, j->raw_cap, &j->raw_len);
#ifdef FDR_TIMING
	t2 = s_hw->now();
	pal_log("fdrt: C%d H%d ready+seek %u ms, read %u ms, tries %d\n", j->cyl, j->head, (unsigned)((t1 - t0) / 1000),
		(unsigned)((t2 - t1) / 1000), s_tries);
#endif
	state = s_m.nsec ? T_READY : T_FAIL;
	pthread_mutex_lock(&s_lk);
	{
		const Trk *t = &d->trk[tidx(j->cyl, j->head)];

		kept = t->state == T_READY && t->rot == j->rot;	/* cached before: it stays (the machine uses it) */
	}
	publish(j->drv, j->cyl, j->head, j->rot, &s_m, state);
	if (j->info) {				/* what the cache holds now, queued writes included */
		const Trk *t = &d->trk[tidx(j->cyl, j->head)];

		info_from(t, j->info);
		if (j->out && t->data) {
			const size_t used = data_used(t);

			memcpy(j->out, t->data, used < j->out_cap ? used : j->out_cap);
		}
	}
	if (j->nokeep && !kept) {
		trk_clear(&d->trk[tidx(j->cyl, j->head)]);
	}
	pthread_mutex_unlock(&s_lk);
	j->result = FDR_OK;
}

/* ---- writing ---- */

/* the bits of a reversal pulse: 250-500 ns */
static int write_pulse(uint32_t hz)
{
	const int p = (int)(hz / 4000000u);

	return p < 1 ? 1 : p;
}

static uint32_t nominal_cell(uint32_t measured)
{
	return (measured && measured >= 1500) ? 2000 : 1000;
}

/* The cell a write uses, and its bit clock in *hz (0: the board's write_hz).  `cell` is the media's (1 us 2HD,
 * 2 us 2DD) at the speed asked for.  A drive of one speed turns at the other one: the disk must still carry the data
 * rate of the speed it is made for (the drive reads it back, and so do other drives, at that rate), so the cell is
 * stretched or shrunk by how much slower or faster it turns, and written with a clock that gives it the same number
 * of bits (a 300 rpm drive and a 1.25 MB disk: 1.2 us at 1.667 MHz). */
static uint32_t write_cell(const Drv *d, int rot, uint32_t cell, uint32_t *hz)
{
	const uint32_t want = (rot == FDR_RPM360) ? 166667u : 200000u;
	const uint32_t per = d->period[rot];
	uint32_t k, c;

	*hz = 0;
	if (!per || (per > want ? per - want : want - per) < want / 33) {
		return cell;
	}
	k = (uint32_t)(((uint64_t)cell * s_hw->write_hz + 500000000u) / 1000000000u);
	c = (uint32_t)((uint64_t)cell * per / want);
	*hz = (uint32_t)((uint64_t)k * 1000000000u / c);
	return c;
}

/* a time from the index kept at `period`, at the speed the disk turns now */
static uint32_t at_speed(const Drv *d, int rot, uint32_t us)
{
	return (d->turn[rot] && d->period[rot]) ? (uint32_t)((uint64_t)us * d->turn[rot] / d->period[rot]) : us;
}

typedef struct {
	Job		*job;
	uint32_t	start_us;
	uint8_t		*bits;
	size_t		nbytes;
	int		written;
} Splice;

static size_t splice_bits(const fx_sector_t *s, uint32_t cell_ns, uint32_t hz, const Job *j, uint8_t **out, uint32_t *start_us)
{
	const int fm = s->fm;
	const uint32_t byte_ns = cell_ns * 16 * (fm ? 2 : 1);
	const int k = (int)(((uint64_t)cell_ns * hz + 500000000u) / 1000000000u) * (fm ? 2 : 1);
	const uint32_t to_data = fm ? 6 + 1 + 4 + 2 + 11 : 12 + 3 + 1 + 4 + 2 + 22;	/* ID sync to the data field's sync */
	const uint32_t lead = fm ? 5 : 11;
	fx_bytes_t b;
	uint8_t *cells;
	size_t nc, n;

	/* at the usual distance from the ID, as an FDC writes it: not where the data field is now, which would carry any
	 * error of one write into the next and walk a sector written again and again away from its ID */
	*start_us = s->pos_us + (to_data - lead) * byte_ns / 1000u;
	fx_bytes_init(&b, j->len + 64, fm);
	fx_bytes_put(&b, fm ? 0xff : 0x4e, lead);
	fx_bytes_data(&b, j->data, j->len, j->deleted);
	fx_bytes_put(&b, fm ? 0xff : 0x4e, fm ? 2 : 3);
	cells = (uint8_t *)malloc(b.n * 4 + 8);
	nc = cells ? fx_cells(&b, cells, b.n * 4 + 8) : 0;
	*out = (uint8_t *)malloc(nc * (size_t)k / 8 + 8);
	n = (*out && nc) ? fx_spi_bits(cells, nc, k, write_pulse(hz), *out, nc * (size_t)k / 8 + 8) : 0;
	free(cells);
	fx_bytes_free(&b);
	return n;
}

static int find_sec(const Trk *t, const Job *j)
{
	int k;

	for (k = 0; k < t->nsec; k++) {
		if (t->sec[k].c == j->c && t->sec[k].h == j->h && t->sec[k].r == j->r && t->sec[k].n == j->n && t->sec[k].id_ok) {
			return k;
		}
	}
	return -1;
}

static int verify(int drv, int cyl, int head, int rot, Job **jobs, int njobs, Merged *m)
{
	int i, k, ok = 1;

	read_track(drv, cyl, head, rot, m, NULL, 0, NULL);
	for (i = 0; i < njobs; i++) {
		const Job *j = jobs[i];

		for (k = 0; k < m->nsec; k++) {
			const fx_sector_t *s = &m->sec[k];

			if (s->c == j->c && s->h == j->h && s->r == j->r && s->n == j->n) {
				break;
			}
		}
		if (k == m->nsec || !m->sec[k].data_ok || m->sec[k].deleted != j->deleted ||
		    memcmp(s_mdata + m->sec[k].off, j->data, j->len < m->sec[k].len ? j->len : m->sec[k].len)) {
			ok = 0;
		}
	}
	return ok;
}

/* the write jobs at the head of the queue for one track, taken off it (under s_lk) */
static int take_writes(Job *first, Job **jobs, int max)
{
	Job **pp = &s_head, *j;
	int n = 0;

	while ((j = *pp) != NULL) {
		if (j->type == J_WRITE && j->drv == first->drv && j->cyl == first->cyl && j->head == first->head && n < max) {
			*pp = j->next;
			if (s_tail == j) {
				s_tail = NULL;
				for (Job *q = s_head; q; q = q->next) {
					s_tail = q;
				}
			}
			jobs[n++] = j;
			continue;
		}
		if (j->type != J_WRITE || j->drv != first->drv) {
			break;				/* keep the order with anything else */
		}
		pp = &j->next;
	}
	return n;
}

static void run_unique_writes(Job **jobs, int njobs)
{
	const Job *j0 = jobs[0];
	Drv *d = &s_d[j0->drv];
	const int ti = tidx(j0->cyl, j0->head);
	Splice sp[FX_MAX_SECT];
	int rot = j0->rot, i, attempt, result = FDR_ERROR;
	uint32_t whz = 0, wcell;

	memset(sp, 0, sizeof(sp));
	if (!ready(j0->drv, rot)) {
		result = FDR_NODISK;
		goto out;
	}
	if (d->wp) {
		pal_log("fdd: the disk in %s is write protected: %d sector(s) not written\n", s_line_names[d->line], njobs);
		result = FDR_PROTECT;
		goto out;
	}
	if (!seek(d, j0->cyl)) {
		goto out;
	}
	s_hw->side(j0->head);
	/* where the sectors are: the cached read at this speed, or a read now */
	pthread_mutex_lock(&s_lk);
	{
		const Trk *t = &d->trk[ti];
		const int have = t->state == T_READY && t->rot == rot;

		for (i = 0; have && i < njobs && i < FX_MAX_SECT; i++) {
			const int k = find_sec(t, jobs[i]);

			sp[i].job = jobs[i];
			if (k >= 0) {
				wcell = write_cell(d, rot, nominal_cell(t->cell_ns), &whz);
				sp[i].nbytes = splice_bits(&t->sec[k], wcell, whz ? whz : s_hw->write_hz, jobs[i], &sp[i].bits, &sp[i].start_us);
			}
		}
	}
	pthread_mutex_unlock(&s_lk);
	for (i = 0; i < njobs; i++) {
		if (!sp[i].nbytes) {
			break;
		}
	}
	if (i < njobs) {				/* not cached at this speed: read it first */
		read_track(j0->drv, j0->cyl, j0->head, rot, &s_m, NULL, 0, NULL);
		for (i = 0; i < njobs; i++) {
			int k;

			free(sp[i].bits);
			sp[i].bits = NULL;
			sp[i].nbytes = 0;
			sp[i].job = jobs[i];
			for (k = 0; k < s_m.nsec; k++) {
				const fx_sector_t *s = &s_m.sec[k];

				if (s->c == jobs[i]->c && s->h == jobs[i]->h && s->r == jobs[i]->r && s->n == jobs[i]->n && s->id_ok) {
					wcell = write_cell(d, rot, nominal_cell(s_m.cell_ns), &whz);
					sp[i].nbytes = splice_bits(s, wcell, whz ? whz : s_hw->write_hz, jobs[i], &sp[i].bits, &sp[i].start_us);
					break;
				}
			}
			if (!sp[i].nbytes) {
				pal_log("fdd: C%u H%u R%u N%u is not on the track: not written\n", jobs[i]->c, jobs[i]->h, jobs[i]->r, jobs[i]->n);
			}
		}
		free(s_m.bits.bits);
		s_m.bits.bits = NULL;
	}
	for (attempt = 0; attempt < WRITE_TRIES; attempt++) {
		int left, revs;

		for (i = 0; i < njobs; i++) {
			sp[i].written = !sp[i].nbytes;
		}
		/* in the order they pass the head; what is missed goes in the next revolution */
		for (revs = 0; revs < njobs + 2; revs++) {
			const uint64_t idx = next_index(d, rot);

			if (!idx) {
				break;
			}
			for (;;) {
				int best = -1;

				for (i = 0; i < njobs; i++) {
					if (!sp[i].written && (best < 0 || sp[i].start_us < sp[best].start_us)) {
						if (s_hw->now() + 300 < idx + at_speed(d, rot, sp[i].start_us)) {
							best = i;
						}
					}
				}
				if (best < 0) {
					break;
				}
				/* not written (started too late, or not timed): again in the next turn */
				if (s_hw->write(sp[best].bits, sp[best].nbytes, idx + at_speed(d, rot, sp[best].start_us), WRITE_LATE_US, whz) == 0) {
					sp[best].written = 1;
				}
			}
			for (left = 0, i = 0; i < njobs; i++) {
				left += !sp[i].written;
			}
			if (!left) {
				break;
			}
		}
		if (verify(j0->drv, j0->cyl, j0->head, rot, jobs, njobs, &s_m)) {
			result = FDR_OK;
			break;
		}
		pal_log("fdd: C%d H%d: the sectors read back differ (try %d)\n", j0->cyl, j0->head, attempt + 1);
		if (attempt + 1 < WRITE_TRIES) {
			free(s_m.bits.bits);
			s_m.bits.bits = NULL;
		}
	}
	pthread_mutex_lock(&s_lk);
	publish(j0->drv, j0->cyl, j0->head, rot, &s_m, s_m.nsec ? T_READY : T_FAIL);
	pthread_mutex_unlock(&s_lk);
out:
	for (i = 0; i < njobs; i++) {
		free(sp[i].bits);
		jobs[i]->result = result;
	}
}

/* The same sector more than once in a batch (DOS writes a FAT sector, then again): only the last is written and
 * checked; the ones before it are done with it.  Written all, the disk kept whichever went last, and the check of the
 * other always failed. */
static void run_writes(Job **jobs, int njobs)
{
	Job *last[FX_MAX_SECT];
	int i, k, n = 0;

	for (i = 0; i < njobs; i++) {
		for (k = i + 1; k < njobs; k++) {
			if (jobs[k]->c == jobs[i]->c && jobs[k]->h == jobs[i]->h && jobs[k]->r == jobs[i]->r && jobs[k]->n == jobs[i]->n) {
				break;
			}
		}
		if (k == njobs) {
			last[n++] = jobs[i];
		}
	}
	run_unique_writes(last, n);
	for (i = 0; i < njobs; i++) {
		for (k = 0; k < n; k++) {
			if (last[k]->c == jobs[i]->c && last[k]->h == jobs[i]->h && last[k]->r == jobs[i]->r && last[k]->n == jobs[i]->n) {
				jobs[i]->result = last[k]->result;
			}
		}
	}
}

static void run_format(Job *j)
{
	Drv *d = &s_d[j->drv];
	uint32_t cell_ns = j->dd ? 2000 : 1000;		/* 2HD 500 kbit/s, 2DD 250 kbit/s: MFM cells of 1 / 2 us */
	uint32_t whz = 0;
	fx_bytes_t b;
	uint8_t *cells = NULL;
	size_t track_bytes, nc, n;
	uint32_t byte_ns;
	int k, ok = 0, result = FDR_ERROR;

	memset(&b, 0, sizeof(b));

	if (!ready(j->drv, j->rot)) {
		result = FDR_NODISK;
		goto out;
	}
	if (d->wp) {
		result = FDR_PROTECT;
		goto out;
	}
	if (!seek(d, j->cyl)) {
		goto out;
	}
	s_hw->side(j->head);
	cell_ns = write_cell(d, j->rot, cell_ns, &whz);
	byte_ns = cell_ns * 16 * (j->fm ? 2 : 1);
	track_bytes = (size_t)d->period[j->rot] * 1000u / byte_ns - 2000000u / byte_ns;
	fx_bytes_init(&b, track_bytes + 64, j->fm);
	if (fx_build_track(&b, j->fs, j->nsect, j->gap3 > 0 ? j->gap3 : 0, track_bytes)) {
		const uint32_t hz = whz ? whz : s_hw->write_hz;
		const int kk = (int)(((uint64_t)cell_ns * hz + 500000000u) / 1000000000u) * (j->fm ? 2 : 1);

		cells = (uint8_t *)malloc(b.n * 4 + 8);
		nc = cells ? fx_cells(&b, cells, b.n * 4 + 8) : 0;
		n = nc ? fx_spi_bits(cells, nc, kk, write_pulse(hz), s_spi, CAPTURE_MAX) : 0;
		int tries = 0;

		for (k = 0; n && tries < WRITE_TRIES && k < WRITE_TRIES * 4 && !ok; k++) {
			const uint64_t idx = next_index(d, j->rot);
			int i, good = 0;

			if (!idx) {
				break;
			}
			if (s_hw->write(s_spi, n, idx, FORMAT_LATE_US, whz) != 0) {
				continue;		/* not written: the next turn (only a track written counts as a try) */
			}
			tries++;
			read_track(j->drv, j->cyl, j->head, j->rot, &s_m, NULL, 0, NULL);
			for (i = 0; i < s_m.nsec; i++) {
				good += s_m.sec[i].data_ok;
			}
			ok = (s_m.nsec == j->nsect && good == j->nsect);
			if (!ok) {
				pal_log("fdd: C%d H%d formatted, %d of %d sectors read back\n", j->cyl, j->head, good, j->nsect);
				if (tries < WRITE_TRIES) {
					free(s_m.bits.bits);
					s_m.bits.bits = NULL;
				}
			}
		}
		if (!tries) {				/* never written: the cache gets what is on the track */
			read_track(j->drv, j->cyl, j->head, j->rot, &s_m, NULL, 0, NULL);
		}
		result = ok ? FDR_OK : FDR_ERROR;
		pthread_mutex_lock(&s_lk);
		publish(j->drv, j->cyl, j->head, j->rot, &s_m, s_m.nsec ? T_READY : T_FAIL);
		pthread_mutex_unlock(&s_lk);
	}
	else {
		pal_log("fdd: C%d H%d: %d sectors do not fit on the track\n", j->cyl, j->head, j->nsect);
	}
	free(cells);
	fx_bytes_free(&b);
out:
	pthread_mutex_lock(&s_lk);
	d->trk[tidx(j->cyl, j->head)].pending_fmt = 0;
	pthread_mutex_unlock(&s_lk);
	j->result = result;
}

/* ---- idle: motor, disk changes ---- */

/* a drive whose pin 34 is not READY (v: pin 34 now) */
static void poll_no_ready(int i, Drv *d, int v)
{
	const uint64_t now = s_hw->now();

	if (v && !d->chg) {			/* DISK CHANGE went active: the disk was taken out */
		d->chg = 1;
		pal_log("fdd: drive on %s: pin 34 went active - the disk was taken out\n", s_line_names[d->line]);
		pthread_mutex_lock(&s_lk);
		drive_forget(d);
		d->disk = 0;
		d->period[0] = d->period[1] = 0;
		pthread_mutex_unlock(&s_lk);
		s_arrived = 1;
	}
	if ((d->chg || d->disk == 0) && now - d->look_at >= LOOK_US) {
		d->look_at = now;
		select_drive(i);
		if (d->chg) {			/* a step clears DISK CHANGE when a disk is in */
			if (d->cyl > 0) {
				step(0);
				step(1);
			}
			else {
				step(1);
				step(0);
			}
			s_hw->sleep(SETTLE_US);
			d->chg = (s_hw->inputs() & HW_IN_READY) ? 1 : 0;
		}
		if (!d->chg && s_hw->wait_index(LOOK_INDEX_US)) {
			pal_log("fdd: drive on %s: a disk is in\n", s_line_names[d->line]);
			pthread_mutex_lock(&s_lk);
			drive_forget(d);
			d->disk = -1;
			d->period[0] = d->period[1] = 0;
			pthread_mutex_unlock(&s_lk);
			s_arrived = 1;
		}
		deselect_all();
	}
	d->ready_now = d->disk != 0;
}

static void poll_changes(void)
{
	int i;

	if (!s_motor || s_hw->now() - s_motor_since < START_WAIT_US) {
		for (i = 0; i < s_count; i++) {
			s_d[i].ready_now = -1;	/* stopped or still coming up: READY not what the disk says */
		}
		return;
	}
	deselect_all();
	for (i = 0; i < s_count; i++) {
		Drv *d = &s_d[i];
		const int m = s_motor ? 1 : 0;
		uint64_t t;
		int v, k;

		/* selected for a few microseconds only (a sleep takes 60 us or more): the lamp follows the select line with
		 * the jumpers as they are (USE=2), and a longer select showed as a faint flicker every half second */
		s_hw->select(d->line, 1);
		t = s_hw->now();
		for (k = 0; k < 100000 && s_hw->now() - t < 5; k++) {	/* bounded: the simulated drives' clock stands still */
		}
		v = (s_hw->inputs() & HW_IN_READY) ? 1 : 0;
		s_hw->select(d->line, 0);
		if (d->no_ready) {
			poll_no_ready(i, d, v);
			continue;
		}
		d->ready_now = v;
		if (d->ready_base[m] < 0) {
			d->ready_base[m] = v;
			continue;
		}
		if (v == d->ready_base[m]) {
			continue;
		}
		pal_log("fdd: drive on %s: pin 34 went %s - disk changed\n", s_line_names[d->line], v ? "active" : "inactive");
		/* pin 34 is READY on this drive (no jumper for DISK CHANGE): nothing to clear, no step */
		d->ready_base[0] = d->ready_base[1] = -1;
		d->ready_base[m] = v;
		pthread_mutex_lock(&s_lk);
		drive_forget(d);
		d->disk = -1;
		d->period[0] = d->period[1] = 0;
		pthread_mutex_unlock(&s_lk);
		s_arrived = 1;
	}
	deselect_all();				/* the lamp off: a drive is selected only for a moment, as the FDC polls */
}

static void probe(void);

static void idle(void)
{
	const uint64_t now = s_hw->now();

	/* The motor follows the machine's motor line (94h bit 3), as a PC-9801's drives do: no drive selected, the lamp
	 * off.  READY (pin 34, the only thing this drive tells about its disk) follows the disk while it turns, and is
	 * read every READY_POLL_US like the controller polls its drives.  A read or write turns the motor on by itself;
	 * with the machine's line off it stops MOTOR_IDLE_US after the last one */
	if (s_want_motor && !s_motor && s_count) {
		motor_on();
		deselect_all();
	}
	if (!s_want_motor && s_motor && now - s_last_op > MOTOR_IDLE_US) {
		motor_off();
	}
	if (now - s_last_poll >= (s_motor ? READY_POLL_US : POLL_US)) {
		s_last_poll = now;
		poll_changes();
	}
	/* the drives are powered after the Pi (a drive powered first keeps the Pi from starting): looked for until one
	 * answers */
	if (!s_count && now - s_last_probe >= REPROBE_US) {
		probe();
		if (s_count) {
			s_arrived = 1;
		}
	}
}

/* ---- looking for the drives ---- */

static void probe(void)
{
	int line;

	deselect_all();
	for (line = 0; line < HW_SEL_COUNT && s_count < FDR_DRIVES; line++) {
		Drv *d = &s_d[s_count];
		int i, found = 0;

		memset(d, 0, sizeof(*d));
		d->line = line;
		d->cyl = -1;
		d->ready_now = -1;
		s_hw->select(line, 1);
		s_hw->sleep(100);
		for (i = 0; i < MAX_CYL && !(s_hw->inputs() & HW_IN_TRK00); i++) {
			step(0);
		}
		if (s_hw->inputs() & HW_IN_TRK00) {
			step(1);
			step(1);
			s_hw->sleep(SETTLE_US);
			if (!(s_hw->inputs() & HW_IN_TRK00)) {
				step(0);
				step(0);
				s_hw->sleep(SETTLE_US);
				found = (s_hw->inputs() & HW_IN_TRK00) != 0;
			}
		}
		s_hw->select(line, 0);
		if (found) {
			d->cyl = 0;
			d->disk = -1;
			d->dens360 = -1;
			d->ready_base[0] = d->ready_base[1] = -1;
			pal_log("fdd: drive %d on %s\n", s_count + 1, s_line_names[line]);
			s_count++;
		}
	}
	s_sel = -1;
	if (!s_count && !s_probed) {
		pal_log("fdd: the board is there, but no drive answers on DS0-DS2 (looked for again every 3 s)\n");
	}
	s_last_probe = s_hw->now();
}

/* ---- the thread ---- */

static void *thread_main(void *arg)
{
	(void)arg;
	/* it watches the index and starts transfers to the microsecond: the most a normal thread gets (see fdd_hw_pi.c) */
	if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -20)) {
	}
	probe();
	pthread_mutex_lock(&s_lk);
	s_probed = 1;
	s_arrived = 1;
	pthread_cond_broadcast(&s_done_cv);
	while (!s_quit) {
		Job *j = s_head, *batch[FX_MAX_SECT];
		int nb = 0, i;

		if (!j) {
			struct timespec ts;

			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += (s_motor ? READY_POLL_US : 100000) * 1000L;
			if (ts.tv_nsec >= 1000000000L) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000L;
			}
			pthread_cond_timedwait(&s_cv, &s_lk, &ts);
			if (!s_head && !s_quit) {
				pthread_mutex_unlock(&s_lk);
				idle();
				pthread_mutex_lock(&s_lk);
			}
			continue;
		}
		if (j->type == J_WRITE) {
			nb = take_writes(j, batch, FX_MAX_SECT);
		}
		else {
			s_head = j->next;
			if (!s_head) {
				s_tail = NULL;
			}
			batch[0] = j;
			nb = 1;
		}
		s_running_job = 1;
		pthread_mutex_unlock(&s_lk);
		if (j->type == J_READ) {
			run_read(j);
		}
		else if (j->type == J_WRITE) {
			run_writes(batch, nb);
		}
		else {
			run_format(j);
		}
		s_last_op = s_hw->now();
		pthread_mutex_lock(&s_lk);
		s_running_job = 0;
		for (i = 0; i < nb; i++) {
			Job *b = batch[i];

			if (b->type == J_READ) {
				Trk *t = &s_d[b->drv].trk[tidx(b->cyl, b->head)];

				t->queued = 0;
			}
			if (b->sync) {
				b->done = 1;
			}
			else {
				free(b->data);
				free(b->fs);
				free(b);
			}
		}
		s_arrived = 1;
		pthread_cond_broadcast(&s_done_cv);
	}
	pthread_mutex_unlock(&s_lk);
	motor_off();
	return NULL;
}

int fdr_start(const fdd_hw_t *hw)
{
	if (s_board) {
		return 1;
	}
	if (!hw || !hw->open()) {
		return 0;
	}
	s_hw = hw;
	s_dec = fx_dec_new();
	s_cap = (uint8_t *)malloc(CAPTURE_MAX + STOP_ROOM);
	s_spi = (uint8_t *)malloc(CAPTURE_MAX);
	s_flux = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)(CAPTURE_MAX + STOP_ROOM) * 2);
	s_dbuf = (uint8_t *)malloc((size_t)FX_MAX_SECT * FX_SECT_MAX_LEN);
	s_mdata = (uint8_t *)malloc((size_t)FX_MAX_SECT * FX_SECT_MAX_LEN);
	if (!s_dec || !s_cap || !s_spi || !s_flux || !s_dbuf || !s_mdata) {
		hw->close();
		return 0;
	}
	s_quit = 0;
	s_board = 1;
	s_last_op = s_last_poll = hw->now();
	if (pthread_create(&s_thread, NULL, thread_main, NULL)) {
		hw->close();
		s_board = 0;
		return 0;
	}
	pal_thread_setup(s_thread, 0, 0);
	return 1;
}

void fdr_stop(void)
{
	if (!s_board) {
		return;
	}
	fdr_wait_idle();
	pthread_mutex_lock(&s_lk);
	s_quit = 1;
	pthread_cond_broadcast(&s_cv);
	pthread_mutex_unlock(&s_lk);
	pthread_join(s_thread, NULL);
	s_hw->close();
	s_board = 0;
}

int fdr_board(void) { return s_board; }
int fdr_probed(void) { return s_probed; }
int fdr_count(void) { return s_probed ? s_count : 0; }

const char *fdr_line_name(int drv)
{
	return valid(drv) ? s_line_names[s_d[drv].line] : "";
}

int fdr_disk_in(int drv)
{
	int v;

	if (!s_probed || !valid(drv)) return 0;
	pthread_mutex_lock(&s_lk);
	v = s_d[drv].disk;
	pthread_mutex_unlock(&s_lk);
	return v;
}

int fdr_protected(int drv)
{
	return (s_probed && valid(drv)) ? s_d[drv].wp : 0;
}

uint32_t fdr_changes(int drv)
{
	return (s_probed && valid(drv)) ? s_d[drv].changes : 0;
}

int fdr_busy(void)
{
	int v;

	pthread_mutex_lock(&s_lk);
	v = (s_head != NULL) || s_running_job;
	pthread_mutex_unlock(&s_lk);
	return v;
}

void fdr_wait_idle(void)
{
	if (!s_board) {
		return;
	}
	pthread_mutex_lock(&s_lk);
	while ((s_head || s_running_job || !s_probed) && !s_quit) {
		pthread_cond_wait(&s_done_cv, &s_lk);
	}
	pthread_mutex_unlock(&s_lk);
}

void fdr_forget(int drv)
{
	if (!s_probed || !valid(drv)) {
		return;
	}
	pthread_mutex_lock(&s_lk);
	{
		/* tracks with writes still queued stay: the writes need their positions */
		Drv *d = &s_d[drv];
		int i;

		for (i = 0; i < FDR_TRACKS; i++) {
			const Job *j;
			int busy = d->trk[i].queued || d->trk[i].pending_fmt;

			for (j = s_head; j && !busy; j = j->next) {
				busy = j->drv == drv && tidx(j->cyl, j->head) == i;
			}
			if (!busy) {
				trk_clear(&d->trk[i]);
			}
		}
		d->changes++;
		d->disk = -1;
		/* timed again (is there a disk?) before the next job: not now, the drive's thread may be in the middle of
		 * one that uses the times (zeroed under it, every capture of a FORMAT's check failed: 2026-12-03) */
		d->recheck = 1;
	}
	pthread_mutex_unlock(&s_lk);
}

int fdr_poll(void)
{
	if (s_arrived) {
		s_arrived = 0;
		return 1;
	}
	return 0;
}

/* ---- the machine ---- */

int fdr_track(int drv, int cyl, int head, int rot, fdr_trackinfo_t *info)
{
	const int ti = tidx(cyl, head);
	Trk *t;
	int r;

	if (!s_probed || !valid(drv)) return FDR_NODRIVE;
	if (ti < 0) return FDR_ERROR;
	pthread_mutex_lock(&s_lk);
	t = &s_d[drv].trk[ti];
	if (t->pending_fmt || t->queued) {
		r = FDR_NOTREADY;
	}
	else if ((t->state == T_READY || t->state == T_FAIL) && t->rot == rot) {
		info_from(t, info);
		r = FDR_OK;
	}
	else if (t->state == T_NODISK && s_d[drv].disk == 0) {
		r = FDR_NODISK;
	}
	else {
		Job *j = (Job *)calloc(1, sizeof(*j));

		if (j) {
			j->type = J_READ;
			j->drv = drv;
			j->cyl = cyl;
			j->head = head;
			j->rot = rot;
			t->queued = 1;
			enqueue(j);
		}
		r = j ? FDR_NOTREADY : FDR_ERROR;
	}
	pthread_mutex_unlock(&s_lk);
	return r;
}

int fdr_sector_data(int drv, int cyl, int head, int idx, uint8_t *dst, size_t cap)
{
	const int ti = tidx(cyl, head);
	int n = -1;

	if (!s_probed || !valid(drv) || ti < 0) return -1;
	pthread_mutex_lock(&s_lk);
	{
		Trk *t = &s_d[drv].trk[ti];

		if (t->data && idx >= 0 && idx < t->nsec) {
			const uint8_t *src = t->data + t->sec[idx].off;

			n = t->sec[idx].len < cap ? t->sec[idx].len : (int)cap;
			if (t->nalt[idx] && !t->sec[idx].data_ok) {	/* weak bits: each read the next of what was read */
				const int c = t->turn[idx] % (t->nalt[idx] + 1);

				if (c) {
					src = t->data + t->alt_off[idx] + (size_t)(c - 1) * t->sec[idx].len;
				}
				t->turn[idx] = (uint8_t)(c + 1);
			}
			memcpy(dst, src, (size_t)n);
		}
	}
	pthread_mutex_unlock(&s_lk);
	return n;
}

int fdr_diag(int drv, int cyl, int head, int ncode, uint8_t *out, size_t cap, int *crc_bad)
{
	const int ti = tidx(cyl, head);
	int n = 0;

	*crc_bad = 0;
	if (!s_probed || !valid(drv) || ti < 0) return 0;
	pthread_mutex_lock(&s_lk);
	if (s_d[drv].trk[ti].bits.bits) {
		n = fx_diag(&s_d[drv].trk[ti].bits, ncode, out, cap, crc_bad);
	}
	pthread_mutex_unlock(&s_lk);
	return n;
}

static Job *write_job(int drv, int cyl, int head, int rot, uint8_t c, uint8_t h, uint8_t r, uint8_t n, int deleted,
		      const uint8_t *src, size_t len)
{
	Job *j = (Job *)calloc(1, sizeof(*j));

	if (!j) return NULL;
	j->data = (uint8_t *)malloc(len ? len : 1);
	if (!j->data) {
		free(j);
		return NULL;
	}
	memcpy(j->data, src, len);
	j->type = J_WRITE;
	j->drv = drv;
	j->cyl = cyl;
	j->head = head;
	j->rot = rot;
	j->c = c;
	j->h = h;
	j->r = r;
	j->n = n;
	j->deleted = (uint8_t)(deleted ? 1 : 0);
	j->len = len;
	return j;
}

int fdr_write_sector(int drv, int cyl, int head, int idx, const uint8_t *src, size_t len, int deleted)
{
	const int ti = tidx(cyl, head);
	int r = FDR_ERROR;

	if (!s_probed || !valid(drv) || ti < 0) return FDR_NODRIVE;
	pthread_mutex_lock(&s_lk);
	{
		Trk *t = &s_d[drv].trk[ti];

		if (s_d[drv].wp) {
			r = FDR_PROTECT;
		}
		else if (t->data && idx >= 0 && idx < t->nsec) {
			fx_sector_t *s = &t->sec[idx];
			Job *j;

			if (len > s->len) len = s->len;
			memcpy(t->data + s->off, src, len);
			s->data_ok = 1;
			s->deleted = (uint8_t)(deleted ? 1 : 0);
			s->no_data = 0;
			j = write_job(drv, cyl, head, t->rot, s->c, s->h, s->r, s->n, deleted, t->data + s->off, s->len);
			if (j) {
				enqueue(j);
				r = FDR_OK;
			}
		}
	}
	pthread_mutex_unlock(&s_lk);
	return r;
}

static Job *format_job(int drv, int cyl, int head, int rot, int dd, int fm, const fx_fmt_sector_t *s, int nsect, int gap3)
{
	Job *j = (Job *)calloc(1, sizeof(*j));
	size_t dl = 0, off = 0;
	int k;

	if (!j) return NULL;
	for (k = 0; k < nsect; k++) {
		dl += s[k].data ? (s[k].len ? s[k].len : 128u << (s[k].n & 7)) : 0;
	}
	j->fs = (fx_fmt_sector_t *)malloc(sizeof(fx_fmt_sector_t) * (size_t)(nsect ? nsect : 1));
	j->data = (uint8_t *)malloc(dl ? dl : 1);
	if (!j->fs || !j->data) {
		free(j->fs);
		free(j->data);
		free(j);
		return NULL;
	}
	for (k = 0; k < nsect; k++) {
		j->fs[k] = s[k];
		if (s[k].data) {
			const size_t len = s[k].len ? s[k].len : 128u << (s[k].n & 7);

			memcpy(j->data + off, s[k].data, len);
			j->fs[k].data = j->data + off;
			off += len;
		}
	}
	j->type = J_FORMAT;
	j->drv = drv;
	j->cyl = cyl;
	j->head = head;
	j->rot = rot;
	j->fm = fm;
	j->dd = dd;
	j->nsect = nsect;
	j->gap3 = gap3;
	return j;
}

int fdr_format(int drv, int cyl, int head, int rot, int dd, int fm, const fx_fmt_sector_t *s, int nsect, int gap3)
{
	const int ti = tidx(cyl, head);
	int r = FDR_ERROR;

	if (!s_probed || !valid(drv) || ti < 0) return FDR_NODRIVE;
	pthread_mutex_lock(&s_lk);
	if (s_d[drv].wp) {
		r = FDR_PROTECT;
	}
	else {
		Job *j = format_job(drv, cyl, head, rot, dd, fm, s, nsect, gap3);

		if (j) {
			trk_clear(&s_d[drv].trk[ti]);
			s_d[drv].trk[ti].pending_fmt = 1;
			enqueue(j);
			r = FDR_OK;
		}
	}
	pthread_mutex_unlock(&s_lk);
	return r;
}

/* ---- the PC link ---- */

static int run_sync(Job *j, size_t *raw_len)
{
	int r;

	j->sync = 1;
	pthread_mutex_lock(&s_lk);
	enqueue(j);
	while (!j->done && !s_quit) {
		pthread_cond_wait(&s_done_cv, &s_lk);
	}
	pthread_mutex_unlock(&s_lk);
	r = j->done ? j->result : FDR_ERROR;
	if (raw_len) {
		*raw_len = j->raw_len;
	}
	free(j->data);
	free(j->fs);
	free(j);
	return r;
}

int fdr_sync_read(int drv, int cyl, int head, int rot, int flags, fdr_trackinfo_t *info, uint8_t *data, size_t cap,
		  uint8_t *raw, size_t raw_cap, size_t *raw_len)
{
	const int ti = tidx(cyl, head);
	Job *j;
	int r;

	if (!s_probed || !valid(drv)) return FDR_NODRIVE;
	if (ti < 0) return FDR_ERROR;
	if (raw_len) *raw_len = 0;
	if (!(flags & FDR_READ_FRESH) && !raw) {
		int k;

		pthread_mutex_lock(&s_lk);
		{
			const Trk *t = &s_d[drv].trk[ti];

			if (t->state == T_READY && t->rot == rot && !t->pending_fmt) {
				info_from(t, info);
				for (k = 0; k < t->nsec; k++) {
					if (t->sec[k].off + t->sec[k].len <= cap) {
						memcpy(data + t->sec[k].off, t->data + t->sec[k].off, t->sec[k].len);
					}
					if (t->nalt[k] && t->alt_off[k] + (size_t)t->nalt[k] * t->sec[k].len <= cap) {
						memcpy(data + t->alt_off[k], t->data + t->alt_off[k], (size_t)t->nalt[k] * t->sec[k].len);
					}
				}
				pthread_mutex_unlock(&s_lk);
				return FDR_OK;
			}
		}
		pthread_mutex_unlock(&s_lk);
	}
	j = (Job *)calloc(1, sizeof(*j));
	if (!j) return FDR_ERROR;
	j->type = J_READ;
	j->drv = drv;
	j->cyl = cyl;
	j->head = head;
	j->rot = rot;
	j->info = info;
	j->out = data;
	j->out_cap = cap;
	j->raw = raw;
	j->raw_cap = raw_cap;
	j->nokeep = (flags & FDR_READ_NOKEEP) != 0;
	r = run_sync(j, raw_len);
	return r;
}

int fdr_sync_write(int drv, int cyl, int head, int rot, uint8_t c, uint8_t h, uint8_t r, uint8_t n, int deleted,
		   const uint8_t *data, size_t len)
{
	Job *j;

	if (!s_probed || !valid(drv) || tidx(cyl, head) < 0) return FDR_NODRIVE;
	if (s_d[drv].wp) return FDR_PROTECT;
	j = write_job(drv, cyl, head, rot, c, h, r, n, deleted, data, len);
	if (!j) return FDR_ERROR;
	pthread_mutex_lock(&s_lk);
	{
		Trk *t = &s_d[drv].trk[tidx(cyl, head)];
		int k;

		for (k = 0; k < t->nsec; k++) {	/* the cache shows it at once, as for the machine */
			fx_sector_t *s = &t->sec[k];

			if (t->data && s->c == c && s->h == h && s->r == r && s->n == n) {
				memcpy(t->data + s->off, data, len < s->len ? len : s->len);
				s->data_ok = 1;
				s->deleted = (uint8_t)(deleted ? 1 : 0);
			}
		}
	}
	pthread_mutex_unlock(&s_lk);
	return run_sync(j, NULL);
}

int fdr_sync_format(int drv, int cyl, int head, int rot, int dd, int fm, const fx_fmt_sector_t *s, int nsect, int gap3)
{
	Job *j;

	if (!s_probed || !valid(drv) || tidx(cyl, head) < 0) return FDR_NODRIVE;
	if (s_d[drv].wp) return FDR_PROTECT;
	j = format_job(drv, cyl, head, rot, dd, fm, s, nsect, gap3);
	if (!j) return FDR_ERROR;
	pthread_mutex_lock(&s_lk);
	trk_clear(&s_d[drv].trk[tidx(cyl, head)]);
	s_d[drv].trk[tidx(cyl, head)].pending_fmt = 1;
	pthread_mutex_unlock(&s_lk);
	return run_sync(j, NULL);
}

void fdr_set_motor(int on)
{
	if (s_want_motor != !!on) {
		pthread_mutex_lock(&s_lk);
		s_want_motor = !!on;
		pthread_cond_signal(&s_cv);
		pthread_mutex_unlock(&s_lk);
	}
}

int fdr_ready(int drv)
{
	return (s_probed && valid(drv)) ? s_d[drv].ready_now : -1;
}

void fdr_motor_off(void)
{
	pthread_mutex_lock(&s_lk);
	s_last_op = 0;
	pthread_cond_signal(&s_cv);
	pthread_mutex_unlock(&s_lk);
}
