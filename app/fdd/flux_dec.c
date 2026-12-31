/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * flux_dec.c - flux reversals -> sectors (see flux.h). The decoder of ftkconv (gw_mode.cpp) in C, unchanged in what it
 * finds: a histogram gives the cell time, a phase locked loop turns the flux into cells, and the cells are searched for
 * MFM marks (A1 A1 A1 = 4489 x3), then FM marks at the MFM cell time and at twice it. A data field is always read to
 * its declared size and the search goes on from the next bit (never past the field): a protection that claims a larger
 * N than it holds would otherwise hide the next ID. */
#include <stdlib.h>
#include <string.h>
#include "flux.h"

#define HIST_BUCKETS	64
#define MAX_BITS	(2048 * 1024)
#define BTIME_SHIFT	8
/* Measured on the board (8 MHz samples, 22 tracks of a 2HD disk, inner ones with strong peak shift): a loop that
 * follows each reversal less (0.20-0.30) and the speed slowly (0.002-0.008) read every sector that could be read;
 * 0.55 / 0.03 lost lock in 4 tracks of 10 near the spindle, the rest of the sector then slipped. */
#define PLL_PERIOD_ADJ	0.005f
#define PLL_PHASE_ADJ	0.25f
#define DAM_WINDOW	60

#define FM_AM_ID	0xf57e
#define FM_AM_DATA	0xf56f
#define FM_AM_DELETED	0xf56a

typedef struct {
	uint8_t		c, h, r, n;
	uint8_t		id_ok, data_ok, deleted, fm, data_full, has_data;
	uint8_t		dam_gap;
	uint8_t		cellmul;
	int		seen;
	uint32_t	pos_bits;
	uint32_t	id_ticks;
	uint32_t	data_offset_ticks;
	uint32_t	data_ticks;
} hit_t;

struct fx_dec {
	uint8_t		*bits;			/* one cell a byte */
	uint32_t	*btime;			/* flux time of every 256th cell */
	uint8_t		*sdata;			/* FX_MAX_SECT * FX_SECT_MAX_LEN */
	hit_t		hit[FX_MAX_SECT];
};

typedef struct {
	uint32_t	transitions;
	uint32_t	hist[HIST_BUCKETS];
} stats_t;

typedef struct {
	float		cell, centre, phase;
	uint32_t	nbits;
	uint64_t	ticks;
} pll_t;

uint16_t fx_crc16(const uint8_t *p, size_t n, uint16_t crc)
{
	while (n--) {
		int k;

		crc ^= (uint16_t)(*p++) << 8;
		for (k = 0; k < 8; k++) {
			crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
		}
	}
	return crc;
}

fx_dec_t *fx_dec_new(void)
{
	fx_dec_t *d = (fx_dec_t *)calloc(1, sizeof(*d));

	if (!d) {
		return NULL;
	}
	d->bits = (uint8_t *)malloc(MAX_BITS);
	d->btime = (uint32_t *)malloc((MAX_BITS >> BTIME_SHIFT) * sizeof(uint32_t) + sizeof(uint32_t));
	d->sdata = (uint8_t *)malloc((size_t)FX_MAX_SECT * FX_SECT_MAX_LEN);
	if (!d->bits || !d->btime || !d->sdata) {
		fx_dec_free(d);
		return NULL;
	}
	return d;
}

void fx_dec_free(fx_dec_t *d)
{
	if (d) {
		free(d->bits);
		free(d->btime);
		free(d->sdata);
		free(d);
	}
}

/* ---- the flux into cells ---- */

static uint32_t first_index(const fx_stream_t *s)
{
	return s->nindex > 0 ? s->index[0] : 0;
}

static void histogram(const fx_stream_t *s, stats_t *st)
{
	const uint32_t bucket = s->freq / 4000000;
	size_t i;

	memset(st, 0, sizeof(*st));
	if (!bucket) {
		return;
	}
	for (i = 0; i < s->n; i++) {
		const uint32_t k = s->flux[i] / bucket;

		st->transitions++;
		st->hist[k < HIST_BUCKETS ? k : HIST_BUCKETS - 1]++;
	}
}

static float estimate_cell(const fx_stream_t *s, const stats_t *st)
{
	const uint32_t bucket = s->freq / 4000000;
	const uint32_t floor_count = st->transitions / 20;
	uint64_t num = 0, den = 0;
	int k, k0 = -1, k1 = -1;

	for (k = 1; k < HIST_BUCKETS; k++) {
		if (st->hist[k] > floor_count) {
			if (k0 < 0) {
				k0 = k;
			}
			k1 = k;
		}
		else if (k0 >= 0) {
			break;
		}
	}
	if (k0 < 0 || !bucket) {
		return 0;
	}
	/* the shortest peak only: its top, and an eighth of it on either side.  Where the 2-cell and 3-cell peaks are
	 * broad they meet above the floor, and the mean of both made the cell 20 % long (a track that then read nothing) */
	{
		int top = k0, w;

		while (top < k1 && st->hist[top + 1] >= st->hist[top]) {
			top++;
		}
		w = top / 8 > 1 ? top / 8 : 1;
		k0 = top - w > k0 ? top - w : k0;
		k1 = top + w < k1 ? top + w : k1;
	}
	/* a bucket holds whole samples k * bucket ... k * bucket + bucket - 1: its middle is (bucket - 1) / 2 in */
	for (k = k0; k <= k1; k++) {
		num += (uint64_t)st->hist[k] * (uint64_t)(2 * k * bucket + bucket - 1);
		den += st->hist[k];
	}
	if (!den) {
		return 0.0f;
	}
	/* then from the 2-, 3- and 4-cell peaks together: time over cells.  Near the spindle the reversals crowd and
	 * shift (2 cells read long, 3 short, measured): the shortest peak alone gave the cell 3-8 % long */
	{
		float c = (float)num / (float)(den * 4);
		int pass;

		for (pass = 0; pass < 3; pass++) {	/* again from the better cell: the peaks it counts move with it */
			double t = 0, n = 0;

			for (k = 1; k < HIST_BUCKETS - 1; k++) {
				const float v = ((float)(k * bucket) + (float)(bucket - 1) * 0.5f);
				const int m = (int)(v / c + 0.5f);

				if (m >= 2 && m <= 4 && v > ((float)m - 0.3f) * c && v < ((float)m + 0.3f) * c) {
					t += (double)st->hist[k] * v;
					n += (double)st->hist[k] * m;
				}
			}
			if (n <= 0) {
				break;
			}
			c = (float)(t / n);
		}
		return c;
	}
}

static void pll_sink(fx_dec_t *d, pll_t *p, uint32_t flux)
{
	int zeros = 0;

	p->ticks += flux;
	p->phase += (float)flux;
	if (p->phase < p->cell / 2) {
		return;
	}
	for (;;) {
		p->phase -= p->cell;
		if (p->phase < p->cell / 2) {
			break;
		}
		zeros++;
		if (p->nbits < MAX_BITS) {
			if (!(p->nbits & ((1u << BTIME_SHIFT) - 1))) {
				d->btime[p->nbits >> BTIME_SHIFT] = (uint32_t)p->ticks;
			}
			d->bits[p->nbits++] = 0;
		}
	}
	if (p->nbits < MAX_BITS) {
		if (!(p->nbits & ((1u << BTIME_SHIFT) - 1))) {
			d->btime[p->nbits >> BTIME_SHIFT] = (uint32_t)p->ticks;
		}
		d->bits[p->nbits++] = 1;
	}
	if (zeros <= 3) {
		p->cell += p->phase * PLL_PERIOD_ADJ;
	}
	else {
		p->cell += (p->centre - p->cell) * PLL_PERIOD_ADJ;
	}
	if (p->cell < p->centre * 0.9f) {
		p->cell = p->centre * 0.9f;
	}
	if (p->cell > p->centre * 1.1f) {
		p->cell = p->centre * 1.1f;
	}
	p->phase *= (1.0f - PLL_PHASE_ADJ);
}

/* the flux from the first index on (the reversal across it clipped to the part after it), up to the index number
 * `stop_index` (counting the first as 1; 0 = to the end) */
static void pll_run(fx_dec_t *d, const fx_stream_t *s, pll_t *p, int stop_index)
{
	const uint32_t i0 = first_index(s);
	uint64_t t = 0, stop = UINT64_MAX;
	size_t i;

	if (stop_index > 1 && s->nindex >= stop_index) {
		stop = s->index[stop_index - 1];
	}
	for (i = 0; i < s->n; i++) {
		const uint64_t prev = t;

		t += s->flux[i];
		if (t <= i0) {
			continue;
		}
		if (t > stop) {
			break;
		}
		pll_sink(d, p, (uint32_t)(prev < i0 ? t - i0 : s->flux[i]));
	}
}

static uint32_t bit_time(const fx_dec_t *d, uint32_t b, uint32_t nbits)
{
	uint32_t i, f, t0;

	if (b >= nbits) {
		return 0;
	}
	i = b >> BTIME_SHIFT;
	f = b & ((1u << BTIME_SHIFT) - 1);
	t0 = d->btime[i];
	if (((i + 1) << BTIME_SHIFT) >= nbits) {
		return t0;
	}
	return t0 + (uint32_t)((uint64_t)(d->btime[i + 1] - t0) * f >> BTIME_SHIFT);
}

/* ---- the cells into bytes ---- */

static uint8_t mfm_byte(const uint8_t *bits, uint32_t *p, uint32_t nbits)
{
	uint8_t b = 0;
	int k;

	for (k = 0; k < 8; k++) {
		if (*p + 2 > nbits) {
			return (uint8_t)(b << (8 - k));
		}
		(*p)++;
		b = (uint8_t)((b << 1) | bits[(*p)++]);
	}
	return b;
}

static int field_fits(uint32_t p, uint32_t len, uint32_t nbits)
{
	return (uint64_t)p + (uint64_t)(len + 2) * 16 <= nbits;
}

static int sect_find(const hit_t *v, int cnt, uint8_t c, uint8_t h, uint8_t r, uint8_t n)
{
	int k;

	for (k = 0; k < cnt; k++) {
		if (v[k].c == c && v[k].h == h && v[k].r == r && v[k].n == n) {
			return k;
		}
	}
	return -1;
}

static uint8_t *slot_data(fx_dec_t *d, int slot, uint32_t len)
{
	return (len <= FX_SECT_MAX_LEN && slot < FX_MAX_SECT) ? d->sdata + (size_t)slot * FX_SECT_MAX_LEN : NULL;
}

static int mfm_scan(fx_dec_t *d, uint32_t nbits, hit_t *out, int max_out, int slot0)
{
	static const uint8_t a1[3] = { 0xa1, 0xa1, 0xa1 };
	const uint8_t *bits = d->bits;
	uint64_t sr = 0;
	uint32_t i, pending_sync = 0, pending_end = 0;
	int cnt = 0, pending = -1;

	for (i = 0; i < nbits; i++) {
		uint32_t p;
		uint8_t mark;

		sr = (sr << 1) | bits[i];
		if ((sr & 0xffffffffffffULL) != 0x448944894489ULL) {
			continue;
		}
		p = i + 1;
		mark = mfm_byte(bits, &p, nbits);
		if (mark == 0xfe) {
			uint8_t id[6];
			uint16_t crc;
			int k;

			for (k = 0; k < 6; k++) {
				id[k] = mfm_byte(bits, &p, nbits);
			}
			crc = fx_crc16(a1, 3, 0xffff);
			crc = fx_crc16(&mark, 1, crc);
			crc = fx_crc16(id, 6, crc);
			if (crc != 0) {
				pending = -1;
				continue;
			}
			k = sect_find(out, cnt, id[0], id[1], id[2], id[3]);
			if (k < 0) {
				if (cnt >= max_out) {
					continue;
				}
				k = cnt++;
				memset(&out[k], 0, sizeof(out[k]));
				out[k].c = id[0];
				out[k].h = id[1];
				out[k].r = id[2];
				out[k].n = id[3];
				out[k].pos_bits = i;
				out[k].id_ticks = bit_time(d, i >= 239 ? i + 1 - 240 : 0, nbits);
				out[k].cellmul = 1;
			}
			out[k].id_ok = 1;
			out[k].seen++;
			pending = k;
			pending_sync = i >= 239 ? i + 1 - 240 : 0;
			pending_end = p;
		}
		else if (mark == 0xfb || mark == 0xf8) {
			const int slot = pending;
			uint32_t gap, len, k;
			uint8_t *dst, tail[2];
			uint16_t crc;
			int first, full;

			if (pending < 0) {
				continue;
			}
			pending = -1;
			gap = (p - pending_end) / 16;
			if (gap > DAM_WINDOW) {
				if (!out[slot].has_data) {
					out[slot].dam_gap = 255;
				}
				continue;
			}
			first = !out[slot].has_data;
			out[slot].has_data = 1;
			if (first) {
				out[slot].dam_gap = (uint8_t)gap;
			}
			len = 128u << (out[slot].n & 7);
			if (out[slot].data_ok) {
				continue;
			}
			full = field_fits(p, len, nbits);
			if (!full && out[slot].data_full) {
				continue;
			}
			out[slot].data_full = (uint8_t)full;
			dst = slot_data(d, slot0 + slot, len);
			crc = fx_crc16(a1, 3, 0xffff);
			crc = fx_crc16(&mark, 1, crc);
			{
				const uint32_t t0 = bit_time(d, p, nbits), t1 = bit_time(d, p + len * 16, nbits);
				const uint32_t idt = bit_time(d, pending_sync, nbits);

				out[slot].data_ticks = (t0 && t1 > t0) ? t1 - t0 : 0;
				out[slot].data_offset_ticks = (idt && t0 > idt) ? t0 - idt : 0;
			}
			for (k = 0; k < len; k++) {
				const uint8_t b = mfm_byte(bits, &p, nbits);

				crc = fx_crc16(&b, 1, crc);
				if (dst) {
					dst[k] = b;
				}
			}
			tail[0] = mfm_byte(bits, &p, nbits);
			tail[1] = mfm_byte(bits, &p, nbits);
			crc = fx_crc16(tail, 2, crc);
			out[slot].data_ok = (crc == 0);
			out[slot].deleted = (mark == 0xf8);
		}
	}
	return cnt;
}

static int fm_scan(fx_dec_t *d, uint32_t nbits, hit_t *out, int max_out, int slot0)
{
	const uint8_t *bits = d->bits;
	uint32_t i, sr = 0, pending_sync = 0;
	int cnt = 0, pending = -1;

	for (i = 0; i < nbits; i++) {
		uint16_t w;

		sr = (sr << 1) | bits[i];
		w = (uint16_t)sr;
		if (w == FM_AM_ID) {
			const uint8_t mark = 0xfe;
			uint32_t p = i + 1;
			uint8_t id[6];
			uint16_t crc;
			int k;

			for (k = 0; k < 6; k++) {
				id[k] = mfm_byte(bits, &p, nbits);
			}
			crc = fx_crc16(&mark, 1, 0xffff);
			crc = fx_crc16(id, 6, crc);
			if (crc != 0) {
				pending = -1;
				continue;
			}
			k = sect_find(out, cnt, id[0], id[1], id[2], id[3]);
			if (k < 0) {
				if (cnt >= max_out) {
					continue;
				}
				k = cnt++;
				memset(&out[k], 0, sizeof(out[k]));
				out[k].c = id[0];
				out[k].h = id[1];
				out[k].r = id[2];
				out[k].n = id[3];
				out[k].fm = 1;
				out[k].pos_bits = i;
				out[k].id_ticks = bit_time(d, i >= 111 ? i + 1 - 112 : 0, nbits);
				out[k].cellmul = 1;
			}
			out[k].id_ok = 1;
			out[k].seen++;
			pending = k;
			pending_sync = i >= 111 ? i + 1 - 112 : 0;
		}
		else if (w == FM_AM_DATA || w == FM_AM_DELETED) {
			const int slot = pending;
			const uint8_t mark = (w == FM_AM_DATA) ? 0xfb : 0xf8;
			uint32_t len, k, p = i + 1;
			uint8_t *dst, tail[2];
			uint16_t crc;
			int full;

			if (pending < 0) {
				continue;
			}
			pending = -1;
			out[slot].has_data = 1;
			if (out[slot].data_ok) {
				continue;
			}
			len = 128u << (out[slot].n & 7);
			full = field_fits(p, len, nbits);
			if (!full && out[slot].data_full) {
				continue;
			}
			out[slot].data_full = (uint8_t)full;
			dst = slot_data(d, slot0 + slot, len);
			crc = fx_crc16(&mark, 1, 0xffff);
			{
				const uint32_t t0 = bit_time(d, p, nbits), t1 = bit_time(d, p + len * 16, nbits);
				const uint32_t idt = bit_time(d, pending_sync, nbits);

				out[slot].data_ticks = (t0 && t1 > t0) ? t1 - t0 : 0;
				out[slot].data_offset_ticks = (idt && t0 > idt) ? t0 - idt : 0;
			}
			for (k = 0; k < len; k++) {
				const uint8_t b = mfm_byte(bits, &p, nbits);

				crc = fx_crc16(&b, 1, crc);
				if (dst) {
					dst[k] = b;
				}
			}
			tail[0] = mfm_byte(bits, &p, nbits);
			tail[1] = mfm_byte(bits, &p, nbits);
			crc = fx_crc16(tail, 2, crc);
			out[slot].data_ok = (crc == 0);
			out[slot].deleted = (w == FM_AM_DELETED);
			i = p - 1;
		}
	}
	return cnt;
}

static uint32_t period_ticks(const fx_stream_t *s)
{
	return (s->nindex > 1 && s->index[1] > s->index[0]) ? s->index[1] - s->index[0] : 0;
}

static void keep_bits(fx_dec_t *d, fx_track_t *t, uint32_t nbits, uint32_t rev_end)
{
	/* a field that starts before the index is read on past it: keep its length after the revolution too */
	uint32_t n = (rev_end && rev_end + 18 * 1024 * 16 < nbits) ? rev_end + 18 * 1024 * 16 : nbits, i;

	t->rev_bits = (rev_end && rev_end < nbits) ? rev_end : nbits;

	t->bits = (uint8_t *)calloc((n + 7) / 8 + 1, 1);
	t->nbits = t->bits ? n : 0;
	for (i = 0; i < t->nbits; i++) {
		if (d->bits[i]) {
			t->bits[i >> 3] |= (uint8_t)(0x80 >> (i & 7));
		}
	}
}

int fx_decode(fx_dec_t *d, const fx_stream_t *s, fx_track_t *t, uint8_t *data, size_t cap, int keep)
{
	stats_t st;
	pll_t pll;
	float cell, us_per_bit;
	uint32_t period, off = 0;
	int nsect, k, n = 0;

	memset(t, 0, offsetof(fx_track_t, bits));
	t->bits = NULL;
	t->nbits = 0;
	t->rev_bits = 0;
	if (!d || !s->freq) {
		return -1;
	}
	histogram(s, &st);
	cell = estimate_cell(s, &st);
	period = period_ticks(s);
	t->rev_us = period ? (uint32_t)((uint64_t)period * 1000000u / s->freq) : 0;
	if (cell < 4.0f) {
		return 0;				/* blank or unformatted */
	}
	us_per_bit = cell * 1000000.0f / (float)s->freq;
	t->cell_ns = (uint32_t)(us_per_bit * 1000.0f + 0.5f);

	memset(&pll, 0, sizeof(pll));
	pll.cell = pll.centre = cell;
	pll_run(d, s, &pll, 0);
	nsect = mfm_scan(d, pll.nbits, d->hit, FX_MAX_SECT, 0);
	if (nsect < FX_MAX_SECT) {
		nsect += fm_scan(d, pll.nbits, d->hit + nsect, FX_MAX_SECT - nsect, nsect);
	}
	if (keep) {
		keep_bits(d, t, pll.nbits, period ? (uint32_t)((float)period / cell) : 0);
	}
	if (nsect < FX_MAX_SECT) {
		pll_t fmp;
		int base = nsect, got;

		memset(&fmp, 0, sizeof(fmp));
		fmp.cell = fmp.centre = cell * 2.0f;
		pll_run(d, s, &fmp, 3);
		got = fm_scan(d, fmp.nbits, d->hit + base, FX_MAX_SECT - base, base);
		for (k = 0; k < got; k++) {
			d->hit[base + k].cellmul = 2;
		}
		nsect += got;
	}

	for (k = 0; k < nsect && n < FX_MAX_SECT; k++) {
		const hit_t *h = &d->hit[k];
		const uint32_t len = 128u << (h->n & 7);
		const uint32_t prefix = h->fm ? 112u : 240u;
		const uint32_t sync_bit = h->pos_bits + 1 >= prefix ? h->pos_bits + 1 - prefix : 0;
		fx_sector_t *o = &t->sec[n];

		if (off + len > cap) {
			continue;
		}
		memcpy(data + off, d->sdata + (size_t)k * FX_SECT_MAX_LEN, len);
		memset(o, 0, sizeof(*o));
		o->c = h->c;
		o->h = h->h;
		o->r = h->r;
		o->n = h->n;
		o->id_ok = h->id_ok;
		o->data_ok = h->data_ok;
		o->deleted = h->deleted;
		o->fm = h->fm;
		o->no_data = h->has_data ? 0 : 1;
		o->dam_gap = h->has_data ? h->dam_gap : 255;
		o->seen = (uint8_t)(h->seen > 255 ? 255 : h->seen);
		o->len = (uint16_t)len;
		o->off = off;
		o->pos_us = h->id_ticks ? (uint32_t)((uint64_t)h->id_ticks * 1000000u / s->freq) :
			(uint32_t)((float)sync_bit * us_per_bit * (h->cellmul ? h->cellmul : 1));
		if (t->rev_us) {
			o->pos_us %= t->rev_us;
		}
		o->rev_us = t->rev_us;
		o->byte_ns = (uint32_t)(us_per_bit * (h->cellmul ? h->cellmul : 1) * 16000.0f + 0.5f);
		o->data_ns = h->data_ticks ? (uint32_t)((uint64_t)h->data_ticks * 1000000000ull / s->freq) : 0;
		o->data_offset_ns = h->data_offset_ticks ? (uint32_t)((uint64_t)h->data_offset_ticks * 1000000000ull / s->freq) : 0;
		off += len;
		n++;
	}
	t->nsect = n;
	return n;
}

int fx_diag(const fx_track_t *t, int ncode, uint8_t *out, size_t cap, int *crc_bad)
{
	const uint8_t *bits = t->bits;
	const uint32_t nbits = t->nbits, rev_end = t->rev_bits ? t->rev_bits : t->nbits;
	static const uint8_t a1[3] = { 0xa1, 0xa1, 0xa1 };
	const uint32_t chunk = 128u << (ncode & 7);
	uint8_t *u;
	uint64_t sr = 0;
	size_t got = 0;
	uint32_t i;

	*crc_bad = 0;
	if (!bits || !nbits) {
		return 0;
	}
	u = (uint8_t *)malloc(nbits);
	if (!u) {
		return 0;
	}
	for (i = 0; i < nbits; i++) {
		u[i] = (bits[i >> 3] >> (7 - (i & 7))) & 1;
	}
	for (i = 0; i < nbits && i < rev_end && got < cap; i++) {
		uint32_t p, k;
		uint8_t mark, tail[2];
		uint16_t crc;

		sr = (sr << 1) | u[i];
		if ((sr & 0xffffffffffffULL) != 0x448944894489ULL) {
			continue;
		}
		p = i + 1;
		mark = mfm_byte(u, &p, nbits);
		if (mark != 0xfb && mark != 0xf8) {
			continue;
		}
		crc = fx_crc16(a1, 3, 0xffff);
		crc = fx_crc16(&mark, 1, crc);
		for (k = 0; k < chunk; k++) {
			const uint8_t b = mfm_byte(u, &p, nbits);

			crc = fx_crc16(&b, 1, crc);
			if (got < cap) {
				out[got++] = b;
			}
		}
		tail[0] = mfm_byte(u, &p, nbits);
		tail[1] = mfm_byte(u, &p, nbits);
		if (fx_crc16(tail, 2, crc) != 0) {
			(*crc_bad)++;
		}
		i = p - 1;
		sr = 0;
	}
	free(u);
	return (int)got;
}
