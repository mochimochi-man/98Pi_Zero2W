/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * fdd_hw_sim.c - two floppy drives in memory behind the fdd_hw.h calls, for the tests and pc98run. Drive 0 answers on
 * DS0, drive 1 on DS1; both are 3-mode drives (360 rpm while DENS is active, 300 rpm otherwise). A disk is the cells
 * of every track, one revolution each, built from a raw image (flux_enc.c); reading samples them at the SPI clock as
 * the board does, writing puts the cells of the SPI bits back where the head is. Time is simulated (now() moves only
 * when the caller waits, reads or writes). A capture starts a set latency (with jitter) after the call, as the
 * board's ioctl does, and tells when; like the board's SPI it stops for a while between pieces of SIM_SEG bytes (the
 * pulses then are lost) and tells how long.  A write lands at the time asked for, give or take the jitter. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fdd_hw.h"
#include "flux.h"

#define SIM_HZ		8000000u
#define SIM_WHZ		2000000u
#define SIM_SEG		65500u
#define SIM_TRACKS	168
#define SPINUP_US	300000.0

typedef struct {
	int		present, wp;
	int		cyls, spt, ncode, fm0;
	uint32_t	native_rev_us;
	double		cell_ns;		/* native cell (MFM) */
	uint32_t	ncells;			/* cells of a revolution */
	uint8_t		*trk[SIM_TRACKS];	/* packed cells, NULL = never written */
	int		cyl;
} SimDrive;

static SimDrive s_drv[2];
static double s_now = 1e6;			/* us */
static int s_sel[HW_SEL_COUNT], s_side, s_dens, s_dir;
static double s_motor_since = -1;		/* when the motor line went active */
static uint32_t s_lat = 60, s_jit = 15;
static uint32_t s_rng = 99;

static double jitter(void)
{
	s_rng = s_rng * 1103515245u + 12345u;
	return s_jit ? (double)((s_rng >> 8) % (2 * s_jit + 1)) - (double)s_jit : 0;
}

void fdd_hw_sim_set_latency(uint32_t us, uint32_t jitter_us)
{
	s_lat = us;
	s_jit = jitter_us;
}

static SimDrive *selected(void)
{
	if (s_sel[HW_SEL_DS0] && !s_sel[HW_SEL_DS1]) return &s_drv[0];
	if (s_sel[HW_SEL_DS1] && !s_sel[HW_SEL_DS0]) return &s_drv[1];
	return NULL;
}

static double rev_us(void)
{
	return s_dens ? 166666.667 : 200000.0;
}

static int spinning(const SimDrive *d)
{
	return d && d->present && s_motor_since >= 0 && s_now - s_motor_since >= SPINUP_US;
}

static int track_no(const SimDrive *d)
{
	return d->cyl * 2 + s_side;
}

/* ---- disks ---- */

static void free_disk(SimDrive *d)
{
	int i;

	for (i = 0; i < SIM_TRACKS; i++) {
		free(d->trk[i]);
		d->trk[i] = NULL;
	}
	d->present = 0;
}

int fdd_hw_sim_insert(int drive, const char *path, int write_protect)
{
	SimDrive *d;
	FILE *f;
	long size;
	uint8_t *img;
	int c, h, r;
	size_t len, track_bytes, byte_ns;
	fx_bytes_t b;

	if (drive < 0 || drive > 1) return -1;
	d = &s_drv[drive];
	free_disk(d);
	if (!path) return 0;
	f = fopen(path, "rb");
	if (!f) return -1;
	fseek(f, 0, SEEK_END);
	size = ftell(f);
	fseek(f, 0, SEEK_SET);
	img = (uint8_t *)malloc((size_t)size);
	if (!img || fread(img, 1, (size_t)size, f) != (size_t)size) {
		fclose(f);
		free(img);
		return -1;
	}
	fclose(f);
	switch (size) {
	case 1261568: d->cyls = 77; d->spt = 8; d->ncode = 3; d->native_rev_us = 166667; d->cell_ns = 1000; break;
	case 1228800: d->cyls = 80; d->spt = 15; d->ncode = 2; d->native_rev_us = 166667; d->cell_ns = 1000; break;
	case 1474560: d->cyls = 80; d->spt = 18; d->ncode = 2; d->native_rev_us = 200000; d->cell_ns = 1000; break;
	case 737280: d->cyls = 80; d->spt = 9; d->ncode = 2; d->native_rev_us = 200000; d->cell_ns = 2000; break;
	case 655360: d->cyls = 80; d->spt = 8; d->ncode = 2; d->native_rev_us = 200000; d->cell_ns = 2000; break;
	default: free(img); return -1;
	}
	len = 128u << d->ncode;
	byte_ns = (size_t)(d->cell_ns * 16);
	track_bytes = (size_t)d->native_rev_us * 1000 / byte_ns - 2000000 / byte_ns;
	d->ncells = (uint32_t)((double)d->native_rev_us * 1000.0 / d->cell_ns);
	fx_bytes_init(&b, 16384, 0);
	for (c = 0; c < d->cyls; c++) {
		for (h = 0; h < 2; h++) {
			fx_fmt_sector_t s[32];
			uint8_t *cells = (uint8_t *)calloc(d->ncells / 8 + 1, 1);

			for (r = 0; r < d->spt; r++) {
				memset(&s[r], 0, sizeof(s[r]));
				s[r].c = (uint8_t)c;
				s[r].h = (uint8_t)h;
				s[r].r = (uint8_t)(r + 1);
				s[r].n = (uint8_t)d->ncode;
				s[r].len = (uint16_t)len;
				s[r].data = img + ((size_t)(c * 2 + h) * (size_t)d->spt + (size_t)r) * len;
			}
			if (cells && fx_build_track(&b, s, d->spt, 0, track_bytes)) {
				fx_cells(&b, cells, d->ncells / 8 + 1);
			}
			d->trk[c * 2 + h] = cells;
		}
	}
	fx_bytes_free(&b);
	free(img);
	d->wp = write_protect;
	d->present = 1;
	return 0;
}

void fdd_hw_sim_eject(int drive)
{
	if (drive >= 0 && drive <= 1) free_disk(&s_drv[drive]);
}

static int cell_at(const uint8_t *cells, uint32_t i)
{
	return (cells[i >> 3] >> (7 - (i & 7))) & 1;
}

int fdd_hw_sim_save(int drive, const char *path)
{
	SimDrive *d = (drive >= 0 && drive <= 1) ? &s_drv[drive] : NULL;
	const size_t len = d ? 128u << d->ncode : 0;
	const uint32_t tick_per_cell = d ? (uint32_t)(d->cell_ns * SIM_HZ / 1e9 + 0.5) : 0;
	fx_dec_t *dec;
	uint8_t *img, *out;
	uint32_t *flux;
	FILE *f;
	int t, bad = 0;

	if (!d || !d->present) return -1;
	img = (uint8_t *)calloc((size_t)d->cyls * 2 * (size_t)d->spt, len);
	out = (uint8_t *)malloc(64 * FX_SECT_MAX_LEN);
	flux = (uint32_t *)malloc(sizeof(uint32_t) * d->ncells * 2);
	dec = fx_dec_new();
	for (t = 0; img && out && flux && dec && t < d->cyls * 2; t++) {
		fx_stream_t st;
		fx_track_t tr;
		uint32_t i, last = 0, n = 0;
		int k;

		if (!d->trk[t]) continue;
		for (i = 1; i < d->ncells * 2; i++) {	/* two turns: a field across the index reads whole */
			if (cell_at(d->trk[t], i % d->ncells)) {
				flux[n++] = (i - last) * tick_per_cell;
				last = i;
			}
		}
		memset(&st, 0, sizeof(st));
		st.flux = flux;
		st.n = n;
		st.freq = SIM_HZ;
		st.index[1] = d->ncells * tick_per_cell;
		st.nindex = 2;
		fx_decode(dec, &st, &tr, out, 64 * FX_SECT_MAX_LEN, 0);
		for (k = 0; k < tr.nsect; k++) {
			const fx_sector_t *p = &tr.sec[k];

			if (p->r >= 1 && p->r <= d->spt && p->len == len && p->c == t / 2 && p->h == t % 2) {
				memcpy(img + ((size_t)t * (size_t)d->spt + (size_t)(p->r - 1)) * len, out + p->off, len);
				bad += !p->data_ok;
			}
		}
	}
	f = (img && out && flux && dec) ? fopen(path, "wb") : NULL;
	if (f) {
		fwrite(img, len, (size_t)d->cyls * 2 * (size_t)d->spt, f);
		fclose(f);
	}
	free(img);
	free(out);
	free(flux);
	fx_dec_free(dec);
	return f ? bad : -1;
}

/* ---- the lines ---- */

static int sim_open(void) { return 1; }
static void sim_close(void) {}
static void sim_select(int line, int on) { if (line >= 0 && line < HW_SEL_COUNT) s_sel[line] = on; }
static void sim_motor(int on)
{
	if (on && s_motor_since < 0) s_motor_since = s_now;
	if (!on) s_motor_since = -1;
}
static void sim_side(int head) { s_side = head ? 1 : 0; }
static void sim_dens(int level) { s_dens = level ? 1 : 0; }

static void sim_step(int inward)
{
	SimDrive *d = selected();

	s_dir = inward;
	if (d) {
		d->cyl += inward ? 1 : -1;
		if (d->cyl < 0) d->cyl = 0;
		if (d->cyl > 83) d->cyl = 83;
	}
	s_now += 4;
}

static double angle_now(double t)
{
	const double rv = rev_us();

	return fmod(t, rv) / rv;
}

static int sim_inputs(void)
{
	SimDrive *d = selected();
	int v = 0;

	if (!d) return 0;
	if (spinning(d) && angle_now(s_now) < 0.01) v |= HW_IN_INDEX;
	if (d->cyl == 0) v |= HW_IN_TRK00;
	if (d->present && d->wp) v |= HW_IN_WPT;
	if (d->present) v |= HW_IN_READY;
	return v;
}

static uint64_t sim_wait_index(uint32_t timeout_us)
{
	SimDrive *d = selected();
	const double rv = rev_us();
	double next;

	if (d && d->present && s_motor_since >= 0 && s_now - s_motor_since < SPINUP_US) {
		s_now = s_motor_since + SPINUP_US;	/* no index pulses until it turns */
	}
	if (!spinning(d)) {
		s_now += timeout_us;
		return 0;
	}
	next = (floor(s_now / rv) + 1) * rv;
	if (next < s_now + 1) {				/* s_now on an index already (rounding): the next one */
		next += rv;
	}
	if (next - s_now > timeout_us) {
		s_now += timeout_us;
		return 0;
	}
	s_now = next;
	return (uint64_t)next;
}

static int sim_capture(uint8_t *buf, size_t bytes, uint64_t *start_out, uint32_t *pause_us)
{
	SimDrive *d = selected();
	const double start = s_now + s_lat + jitter();
	double t0 = start;				/* when the piece starts */
	size_t off;
	int k = 0;

	memset(buf, 0, bytes);
	for (off = 0; off < bytes; off += SIM_SEG, k++) {
		const size_t len = (bytes - off < SIM_SEG) ? bytes - off : SIM_SEG;
		const double dur_us = (double)len * 8 * 1e6 / SIM_HZ;

		if (k > 0) {
			s_rng = s_rng * 1103515245u + 12345u;
			pause_us[k - 1] = 40 + (s_rng >> 8) % 21;	/* 40-60 us, as measured on the board */
			t0 += pause_us[k - 1];
		}
		if (spinning(d) && d->trk[track_no(d)]) {
			const uint8_t *cells = d->trk[track_no(d)];
			const double cell_us = rev_us() / d->ncells;
			const double c0 = angle_now(t0) * d->ncells;
			const long j_end = (long)(c0 + dur_us / cell_us);
			long j;

			for (j = (long)ceil(c0); j < j_end; j++) {
				if (cell_at(cells, (uint32_t)(j % (long)d->ncells))) {
					const double s = (j - c0) * cell_us * SIM_HZ / 1e6;
					const size_t si = off * 8 + (size_t)(s + 0.5);

					if (si < (off + len) * 8) buf[si >> 3] |= (uint8_t)(0x80 >> (si & 7));
					if (si + 1 < (off + len) * 8) buf[(si + 1) >> 3] |= (uint8_t)(0x80 >> ((si + 1) & 7));
				}
			}
		}
		t0 += dur_us;
	}
	*start_out = (uint64_t)(start + 0.5);
	s_now = t0;
	return 0;
}

static int sim_write(const uint8_t *bits, size_t bytes, uint64_t at, uint32_t late_us, uint32_t hz)
{
	const double whz = hz ? (double)hz : (double)SIM_WHZ;
	SimDrive *d = selected();
	double start, dur_us;

	if ((double)at > s_now) s_now = (double)at;
	start = s_now + s_jit + jitter();
	if (bytes > SIM_SEG) {
		return -1;
	}
	if (at && start > (double)at + late_us) {
		s_now = start;
		return -1;
	}
	dur_us = (double)bytes * 8 * 1e6 / whz;
	if (spinning(d) && !d->wp) {
		const int t = track_no(d);
		const double cell_us = rev_us() / d->ncells;
		const double c0 = angle_now(start) * d->ncells;
		const long span = (long)(dur_us / cell_us);
		long j;
		size_t i;
		int prev = 1;

		if (!d->trk[t]) d->trk[t] = (uint8_t *)calloc(d->ncells / 8 + 1, 1);
		for (j = 0; j < span && d->trk[t]; j++) {	/* the write gate erases what was there */
			const uint32_t c = (uint32_t)(((long)ceil(c0) + j) % (long)d->ncells);

			d->trk[t][c >> 3] &= (uint8_t)~(0x80 >> (c & 7));
		}
		for (i = 0; i < bytes * 8 && d->trk[t]; i++) {
			const int b = (bits[i >> 3] >> (7 - (i & 7))) & 1;

			if (!b && prev) {
				const double pos = c0 + (double)i * 1e6 / whz / cell_us;
				const uint32_t c = (uint32_t)((long)floor(pos + 0.5) % (long)d->ncells);

				d->trk[t][c >> 3] |= (uint8_t)(0x80 >> (c & 7));
			}
			prev = b;
		}
	}
	s_now = start + dur_us;
	return 0;
}

static uint64_t sim_now(void) { return (uint64_t)s_now; }
static void sim_sleep(uint32_t us) { s_now += us; }

const fdd_hw_t fdd_hw_sim = {
	"simulated", SIM_HZ, SIM_WHZ, SIM_SEG, sim_open, sim_close, sim_select, sim_motor, sim_side, sim_dens, sim_step, sim_inputs,
	sim_wait_index, sim_capture, sim_write, sim_now, sim_sleep
};
