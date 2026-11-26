/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * flux_enc.c - sectors -> bytes -> cells -> SPI bits (see flux.h), and the SPI bits read back -> flux intervals.
 * The layout is the IBM System 34 one that PC-98 formats use (MFM): gap 4a 4E x80, 00 x12, C2* x3 FC, gap 1 4E x50,
 * then per sector 00 x12, A1* x3 FE C H R N CRC, gap 2 4E x22, 00 x12, A1* x3 FB data CRC, gap 3 4E; FM the same with
 * FF gaps, 00 x6 syncs and the marks' clock patterns (FC: D7, FE/FB/F8: C7). */
#include <stdlib.h>
#include <string.h>
#include "flux.h"

#define MFM_GAP	0x4e
#define FM_GAP	0xff

void fx_bytes_init(fx_bytes_t *b, size_t cap, int fm)
{
	b->v = (uint8_t *)malloc(cap ? cap : 1);
	b->mark = (uint8_t *)calloc(cap ? cap : 1, 1);
	b->n = 0;
	b->cap = (b->v && b->mark) ? cap : 0;
	b->fm = fm;
}

void fx_bytes_free(fx_bytes_t *b)
{
	free(b->v);
	free(b->mark);
	memset(b, 0, sizeof(*b));
}

static void put1(fx_bytes_t *b, uint8_t v, uint8_t mark)
{
	if (b->n < b->cap) {
		b->v[b->n] = v;
		b->mark[b->n] = mark;
		b->n++;
	}
}

void fx_bytes_put(fx_bytes_t *b, uint8_t v, size_t count)
{
	while (count--) {
		put1(b, v, 0);
	}
}

void fx_bytes_mark(fx_bytes_t *b, uint8_t v)
{
	if (b->fm) {
		put1(b, v, (v == 0xfc) ? 0xd7 : 0xc7);
	}
	else {
		put1(b, v, 1);				/* A1 -> 4489, C2 -> 5224 */
	}
}

static void put_crc(fx_bytes_t *b, uint16_t crc)
{
	put1(b, (uint8_t)(crc >> 8), 0);
	put1(b, (uint8_t)crc, 0);
}

void fx_bytes_id(fx_bytes_t *b, uint8_t c, uint8_t h, uint8_t r, uint8_t n)
{
	const uint8_t id[4] = { c, h, r, n };
	uint16_t crc;

	if (b->fm) {
		fx_bytes_put(b, 0x00, 6);
		fx_bytes_mark(b, 0xfe);
		crc = fx_crc16((const uint8_t *)"\xfe", 1, 0xffff);
	}
	else {
		fx_bytes_put(b, 0x00, 12);
		fx_bytes_mark(b, 0xa1);
		fx_bytes_mark(b, 0xa1);
		fx_bytes_mark(b, 0xa1);
		put1(b, 0xfe, 0);
		crc = fx_crc16((const uint8_t *)"\xa1\xa1\xa1\xfe", 4, 0xffff);
	}
	crc = fx_crc16(id, 4, crc);
	put1(b, c, 0);
	put1(b, h, 0);
	put1(b, r, 0);
	put1(b, n, 0);
	put_crc(b, crc);
}

void fx_bytes_data(fx_bytes_t *b, const uint8_t *data, size_t len, int deleted)
{
	const uint8_t mark = deleted ? 0xf8 : 0xfb;
	uint16_t crc;
	size_t i;

	if (b->fm) {
		fx_bytes_put(b, 0x00, 6);
		fx_bytes_mark(b, mark);
		crc = fx_crc16(&mark, 1, 0xffff);
	}
	else {
		fx_bytes_put(b, 0x00, 12);
		fx_bytes_mark(b, 0xa1);
		fx_bytes_mark(b, 0xa1);
		fx_bytes_mark(b, 0xa1);
		put1(b, mark, 0);
		crc = fx_crc16((const uint8_t *)"\xa1\xa1\xa1", 3, 0xffff);
		crc = fx_crc16(&mark, 1, crc);
	}
	crc = fx_crc16(data, len, crc);
	for (i = 0; i < len; i++) {
		put1(b, data[i], 0);
	}
	put_crc(b, crc);
}

static size_t pre_bytes(int fm)
{
	return fm ? 40 + 6 + 1 + 26 : 80 + 12 + 3 + 1 + 50;
}

static size_t sector_overhead(int fm)
{
	return fm ? (6 + 1 + 4 + 2) + 11 + (6 + 1 + 2) : (12 + 3 + 1 + 4 + 2) + 22 + (12 + 3 + 1 + 2);
}

int fx_format_gap3(int ncode, int nsect, size_t track_bytes, int fm)
{
	const size_t len = 128u << (ncode & 7);
	const size_t need = pre_bytes(fm) + (size_t)nsect * (sector_overhead(fm) + len);
	int usual, fit;

	if (nsect <= 0) {
		return 1;
	}
	if (fm) {
		usual = (ncode == 0) ? 27 : 42;
	}
	else {
		switch (ncode) {
		case 1: usual = 54; break;
		case 2: usual = (nsect >= 18) ? 108 : (nsect >= 15) ? 84 : 80; break;
		case 3: usual = 116; break;
		default: usual = 54; break;
		}
	}
	if (need >= track_bytes) {
		return 0;
	}
	fit = (int)((track_bytes - need) / (size_t)nsect);
	if (fit < 1) {
		return 0;
	}
	return usual < fit ? usual : fit;
}

size_t fx_build_track(fx_bytes_t *b, const fx_fmt_sector_t *s, int nsect, int gap3, size_t track_bytes)
{
	const int fm = b->fm;
	const uint8_t gap = fm ? FM_GAP : MFM_GAP;
	static uint8_t fillbuf[FX_SECT_MAX_LEN];
	int i;

	b->n = 0;
	if (gap3 <= 0) {
		gap3 = fx_format_gap3(nsect ? s[0].n : 0, nsect, track_bytes, fm);
		if (gap3 <= 0) {
			return 0;
		}
	}
	if (fm) {
		fx_bytes_put(b, gap, 40);
		fx_bytes_put(b, 0x00, 6);
		fx_bytes_mark(b, 0xfc);
		fx_bytes_put(b, gap, 26);
	}
	else {
		fx_bytes_put(b, gap, 80);
		fx_bytes_put(b, 0x00, 12);
		fx_bytes_mark(b, 0xc2);
		fx_bytes_mark(b, 0xc2);
		fx_bytes_mark(b, 0xc2);
		put1(b, 0xfc, 0);
		fx_bytes_put(b, gap, 50);
	}
	for (i = 0; i < nsect; i++) {
		const size_t len = s[i].len ? s[i].len : (128u << (s[i].n & 7));
		const uint8_t *data = s[i].data;

		if (!data) {
			memset(fillbuf, s[i].fill, len > sizeof(fillbuf) ? sizeof(fillbuf) : len);
			data = fillbuf;
		}
		fx_bytes_id(b, s[i].c, s[i].h, s[i].r, s[i].n);
		fx_bytes_put(b, gap, fm ? 11 : 22);
		fx_bytes_data(b, data, len > FX_SECT_MAX_LEN ? FX_SECT_MAX_LEN : len, s[i].deleted);
		fx_bytes_put(b, gap, (size_t)gap3);
	}
	if (b->n > track_bytes || b->n >= b->cap) {
		return 0;
	}
	fx_bytes_put(b, gap, track_bytes - b->n);
	return b->n;
}

/* ---- cells ---- */

static void cell(uint8_t *out, size_t *nc, size_t cap_cells, int v)
{
	if (*nc < cap_cells) {
		if (v) {
			out[*nc >> 3] |= (uint8_t)(0x80 >> (*nc & 7));
		}
		(*nc)++;
	}
}

size_t fx_cells(const fx_bytes_t *b, uint8_t *out, size_t cap_bytes)
{
	const size_t cap = cap_bytes * 8;
	size_t i, nc = 0;
	int prev = 0, k;

	memset(out, 0, cap_bytes);
	for (i = 0; i < b->n; i++) {
		const uint8_t v = b->v[i];

		if (b->fm) {
			const uint8_t clk = b->mark[i] ? b->mark[i] : 0xff;

			for (k = 7; k >= 0; k--) {
				cell(out, &nc, cap, (clk >> k) & 1);
				cell(out, &nc, cap, (v >> k) & 1);
			}
		}
		else if (b->mark[i]) {
			const uint16_t w = (v == 0xc2) ? 0x5224 : 0x4489;

			for (k = 15; k >= 0; k--) {
				cell(out, &nc, cap, (w >> k) & 1);
			}
			prev = v & 1;
		}
		else {
			for (k = 7; k >= 0; k--) {
				const int d = (v >> k) & 1;

				cell(out, &nc, cap, !prev && !d);
				cell(out, &nc, cap, d);
				prev = d;
			}
		}
	}
	return nc;
}

size_t fx_spi_bits(const uint8_t *cells, size_t ncells, int k, int pulse, uint8_t *out, size_t cap_bytes)
{
	const size_t nbits = ncells * (size_t)k, nbytes = (nbits + 7) / 8;
	size_t i, o = 0;
	int j;

	if (nbytes > cap_bytes) {
		return 0;
	}
	memset(out, 0xff, nbytes);
	for (i = 0; i < ncells; i++, o += (size_t)k) {
		if ((cells[i >> 3] >> (7 - (i & 7))) & 1) {
			for (j = 0; j < pulse && j < k; j++) {
				out[(o + (size_t)j) >> 3] &= (uint8_t)~(0x80 >> ((o + (size_t)j) & 7));
			}
		}
	}
	return nbytes;
}

size_t fx_spi_to_flux(const uint8_t *bits, size_t nbytes, uint32_t *flux, size_t cap)
{
	size_t i, n = 0, last = 0;
	int prev = 1;					/* a pulse at the very start is not an edge we saw */

	for (i = 0; i < nbytes; i++) {
		const uint8_t v = bits[i];
		int k;

		if (v == 0 && !prev) {
			continue;
		}
		if (v == 0xff && prev) {
			continue;
		}
		for (k = 7; k >= 0; k--) {
			const int b = (v >> k) & 1;

			if (b && !prev) {
				const size_t at = i * 8 + (size_t)(7 - k);

				if (n < cap) {
					flux[n++] = (uint32_t)(at - last);
				}
				last = at;
			}
			prev = b;
		}
	}
	return n;
}
