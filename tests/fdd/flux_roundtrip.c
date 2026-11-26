/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * flux_roundtrip.c - a track built by flux_enc.c, sent as the SPI bits the 98FDD pHAT writes, read back as the SPI bits
 * it captures (sampled at 8 MHz, with the drive's speed off by a few percent and the reversals jittered), decoded by
 * flux_dec.c: every sector must come back with its ID, its marks and its data. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "flux.h"

#define SPI_HZ	8000000u

static int s_fail;

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); s_fail++; } } while (0)

static uint32_t s_rng = 12345;
static double rnd(void)		/* -1 .. 1 */
{
	s_rng = s_rng * 1103515245u + 12345u;
	return ((double)((s_rng >> 8) & 0xffff) / 32768.0) - 1.0;
}

/* the SPI bits of the write -> what the drive gives back at the read: reversals moved by `speed` and jittered by
 * `jitter_ns`, each one a pulse of 250 ns, sampled at 8 MHz (1 = pulse at the GPIO) */
static size_t playback(const uint8_t *wbits, size_t wbytes, double speed, double jitter_ns, uint8_t *rbits, size_t rcap)
{
	const double tick_ns = 1e9 / SPI_HZ;
	size_t i, n = 0;
	int prev = 1;

	memset(rbits, 0, rcap);
	for (i = 0; i < wbytes * 8; i++) {
		const int b = (wbits[i >> 3] >> (7 - (i & 7))) & 1;

		if (!b && prev) {			/* a write pulse starts: a reversal */
			const double t = (double)i * tick_ns * speed + rnd() * jitter_ns;
			const long s0 = (long)(t / tick_ns + 0.5);
			long s;

			for (s = s0; s < s0 + 2; s++) {
				if (s >= 0 && (size_t)s < rcap * 8) {
					rbits[s >> 3] |= (uint8_t)(0x80 >> (s & 7));
					if ((size_t)(s >> 3) + 1 > n) {
						n = (size_t)(s >> 3) + 1;
					}
				}
			}
		}
		prev = b;
	}
	return rcap;
}

static void one(const char *name, int fm, int ncode, int nsect, uint32_t rev_us, uint32_t cell_ns, double speed, double jitter)
{
	const size_t len = 128u << ncode;
	const size_t byte_ns = (size_t)cell_ns * 16 * (fm ? 2 : 1);
	const size_t track_bytes = (size_t)rev_us * 1000 / byte_ns - 2000 * 1000 / byte_ns;
	const int k = (int)((uint64_t)cell_ns * SPI_HZ / 1000000000u) * (fm ? 2 : 1);
	fx_fmt_sector_t s[64];
	uint8_t *data = malloc((size_t)nsect * len), *cells, *wbits, *rbits, *out = malloc(64 * FX_SECT_MAX_LEN);
	uint32_t *flux;
	size_t nc, wb, nf, i;
	fx_bytes_t b;
	fx_track_t t;
	fx_stream_t st;
	fx_dec_t *d = fx_dec_new();
	int got, r, ok = 0;

	for (i = 0; i < (size_t)nsect * len; i++) {
		data[i] = (uint8_t)(i * 7 + (i >> 9) + ncode);
	}
	/* sector numbers interleaved, one deleted */
	for (r = 0; r < nsect; r++) {
		memset(&s[r], 0, sizeof(s[r]));
		s[r].c = 5;
		s[r].h = 1;
		s[r].r = (uint8_t)(((r * 2) % nsect) + 1 + ((nsect % 2 == 0 && r >= nsect / 2) ? 1 : 0));
		s[r].n = (uint8_t)ncode;
		s[r].len = (uint16_t)len;
		s[r].data = data + (size_t)r * len;
		s[r].deleted = (r == 2);
	}
	fx_bytes_init(&b, 32768, fm);
	CHECK(fx_build_track(&b, s, nsect, 0, track_bytes) == track_bytes, "%s: track does not fit", name);
	cells = malloc(b.n * 4 + 16);
	nc = fx_cells(&b, cells, b.n * 4 + 16);
	wbits = malloc(nc * (size_t)k / 8 + 16);
	wb = fx_spi_bits(cells, nc, k, 2, wbits, nc * (size_t)k / 8 + 16);
	rbits = malloc(wb + wb / 10 + 64);
	playback(wbits, wb, speed, jitter, rbits, wb + wb / 10 + 64);
	flux = malloc(sizeof(uint32_t) * nc);
	nf = fx_spi_to_flux(rbits, wb + wb / 10 + 64, flux, nc);

	memset(&st, 0, sizeof(st));
	st.flux = flux;
	st.n = nf;
	st.freq = SPI_HZ;
	st.index[0] = 0;
	st.index[1] = (uint32_t)((double)rev_us * speed * SPI_HZ / 1e6);
	st.nindex = 2;
	got = fx_decode(d, &st, &t, out, 64 * FX_SECT_MAX_LEN, 1);
	CHECK(got == nsect, "%s: %d sectors decoded, %d written", name, got, nsect);
	for (r = 0; r < got; r++) {
		const fx_sector_t *p = &t.sec[r];
		int w;

		for (w = 0; w < nsect; w++) {
			if (s[w].r == p->r) {
				break;
			}
		}
		CHECK(w < nsect, "%s: R%d not written", name, p->r);
		if (w == nsect) {
			continue;
		}
		CHECK(p->c == 5 && p->h == 1 && p->n == ncode, "%s: ID %d %d %d %d", name, p->c, p->h, p->r, p->n);
		CHECK(p->id_ok && p->data_ok, "%s: R%d crc id %d data %d", name, p->r, p->id_ok, p->data_ok);
		CHECK(p->deleted == s[w].deleted, "%s: R%d deleted %d", name, p->r, p->deleted);
		CHECK(p->fm == fm, "%s: R%d fm %d", name, p->r, p->fm);
		CHECK(!memcmp(out + p->off, s[w].data, len), "%s: R%d data differs", name, p->r);
		if (p->id_ok && p->data_ok && !memcmp(out + p->off, s[w].data, len)) {
			ok++;
		}
	}
	/* the sectors pass in the order they were written, the first one after gap 4a/1 */
	if (got == nsect) {
		const double first_us = (double)(fm ? 73 : 146) * (double)byte_ns / 1000.0 * speed;

		CHECK(t.sec[0].pos_us > first_us - 40 && t.sec[0].pos_us < first_us + 40, "%s: first ID at %u us, expected %.0f", name,
		      t.sec[0].pos_us, first_us);
	}
	if (!fm) {
		int bad = -1;
		uint8_t *dg = malloc(16384);
		const int n = fx_diag(&t, ncode, dg, 16384, &bad);
		const size_t want = (size_t)nsect * len < 16384 ? (size_t)nsect * len : 16384;

		CHECK((size_t)n == want && bad == 0, "%s: diag %d bytes, %d bad", name, n, bad);
		CHECK(!memcmp(dg, s[0].data, len), "%s: diag first field differs", name);
		free(dg);
	}
	printf("%-28s %2d/%2d sectors  rev %u us  cell %u ns  first ID %u us\n", name, ok, nsect, t.rev_us, t.cell_ns,
	       got ? t.sec[0].pos_us : 0);
	free(t.bits);
	fx_bytes_free(&b);
	free(cells);
	free(wbits);
	free(rbits);
	free(flux);
	free(data);
	free(out);
	fx_dec_free(d);
}

int main(void)
{
	one("2HD 1.25MB 8x1024", 0, 3, 8, 166667, 1000, 1.0, 0);
	one("2HD 1.25MB +2% jitter", 0, 3, 8, 166667, 1000, 1.02, 60);
	one("2HD 1.25MB -2% jitter", 0, 3, 8, 166667, 1000, 0.98, 60);
	one("2HD 1.44MB 18x512", 0, 2, 18, 200000, 1000, 1.0, 50);
	one("2HD 1.21MB 15x512", 0, 2, 15, 166667, 1000, 1.01, 50);
	one("2DD 640KB 8x512", 0, 2, 8, 200000, 2000, 0.99, 80);
	one("2DD 720KB 9x512", 0, 2, 9, 200000, 2000, 1.0, 80);
	one("2HD FM 26x128", 1, 0, 26, 166667, 1000, 1.0, 50);
	one("2HD MFM 26x256", 0, 1, 26, 166667, 1000, 1.0, 50);
	printf(s_fail ? "flux_roundtrip: %d FAILED\n" : "flux_roundtrip: all passed\n", s_fail);
	return s_fail ? 1 : 0;
}
