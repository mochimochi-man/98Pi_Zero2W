/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * flux.h - the magnetic recording of a floppy track, both ways:
 *   flux_dec.c  the time between flux reversals (as read from a drive) -> the sectors on the track
 *   flux_enc.c  sectors / a data field -> the cells to record -> the bits the SPI port sends (98FDD pHAT)
 *
 * Times are in ticks of a sample clock (`freq` ticks a second) on the way in, in microseconds / nanoseconds
 * on the way out. Position 0 is the index pulse. */
#ifndef FDD_FLUX_H
#define FDD_FLUX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FX_MAX_SECT	64			/* sectors a track can hold here */
#define FX_SECT_MAX_LEN	(128u << 7)		/* N is taken as N & 7 */

typedef struct {
	uint8_t		c, h, r, n;
	uint8_t		id_ok, data_ok, deleted, fm;
	uint8_t		no_data;		/* an ID with no data field after it */
	uint8_t		dam_gap;		/* bytes from the end of the ID to the data mark (255: none) */
	uint8_t		seen;			/* how many times the ID passed in the capture */
	uint8_t		pad;
	uint16_t	len;			/* 128 << (n & 7) */
	uint32_t	off;			/* where the data is in the caller's buffer */
	uint32_t	pos_us;			/* the start of the ID's sync after the index */
	uint32_t	rev_us;			/* one revolution (0: not measured) */
	uint32_t	byte_ns;		/* one byte of this sector's density */
	uint32_t	data_ns;		/* how long the data bytes took (0: not known) */
	uint32_t	data_offset_ns;		/* from the ID's sync to the first data byte (0: not known) */
} fx_sector_t;

/* A captured stream: flux[i] is the time from the reversal before (from the start for flux[0]) to this one. */
typedef struct {
	const uint32_t	*flux;
	size_t		n;
	uint32_t	freq;			/* ticks a second */
	uint32_t	index[8];		/* index pulses, ticks from the start */
	int		nindex;
} fx_stream_t;

typedef struct {
	int		nsect;
	fx_sector_t	sec[FX_MAX_SECT];
	uint32_t	rev_us;			/* index to index (0: one index or none) */
	uint32_t	cell_ns;		/* the MFM cell (half a data bit) the decoder found */
	/* the bits after the phase locked loop (MFM cells, 8 to a byte, first bit = bit 7), one revolution:
	 * READ DIAGNOSTIC reads the track from them again */
	uint8_t		*bits;
	uint32_t	nbits;
	uint32_t	rev_bits;		/* the cells of one revolution: a data mark is looked for before this */
} fx_track_t;

typedef struct fx_dec fx_dec_t;

fx_dec_t	*fx_dec_new(void);
void		fx_dec_free(fx_dec_t *d);
/* Decode the stream: sectors into t, their data into data[] (sector k at t->sec[k].off). Returns the number of
 * sectors (0: nothing readable, -1: out of memory). t->bits is malloc'ed when keep_bits (the caller frees it). */
int		fx_decode(fx_dec_t *d, const fx_stream_t *s, fx_track_t *t, uint8_t *data, size_t cap, int keep_bits);
/* READ DIAGNOSTIC on kept bits: from the index, 128 << ncode bytes after each data mark (MFM). Returns bytes. */
int		fx_diag(const fx_track_t *t, int ncode, uint8_t *out, size_t cap, int *crc_bad);

uint16_t	fx_crc16(const uint8_t *p, size_t n, uint16_t crc);

/* ---- the way out ---- */

/* A byte stream to record: value, and whether it is a mark with a missing clock (MFM A1* / C2*, FM marks). */
typedef struct {
	uint8_t		*v;
	uint8_t		*mark;
	size_t		n, cap;
	int		fm;			/* FM: every byte has its own clock pattern (mark[] = the clock byte, 0 = FF) */
} fx_bytes_t;

void		fx_bytes_init(fx_bytes_t *b, size_t cap, int fm);
void		fx_bytes_free(fx_bytes_t *b);
void		fx_bytes_put(fx_bytes_t *b, uint8_t v, size_t count);
void		fx_bytes_mark(fx_bytes_t *b, uint8_t v);	/* MFM: A1 -> 4489, C2 -> 5224; FM: FE/FB/F8 clock C7, FC clock D7 */
/* An ID field (sync, marks, C H R N, CRC) and a data field (sync, marks, data, CRC); deleted: F8 instead of FB. */
void		fx_bytes_id(fx_bytes_t *b, uint8_t c, uint8_t h, uint8_t r, uint8_t n);
void		fx_bytes_data(fx_bytes_t *b, const uint8_t *data, size_t len, int deleted);

/* One sector to format / a track to write. */
typedef struct {
	uint8_t		c, h, r, n;
	uint8_t		deleted;
	const uint8_t	*data;			/* NULL: `fill` */
	uint8_t		fill;
	uint16_t	len;
} fx_fmt_sector_t;

/* A whole track from the index: gap 4a, index mark, gap 1, the sectors with gap 3 (0: chosen to fit), gap 4b up to
 * `track_bytes` (the bytes one revolution holds, minus a margin). 0 when the sectors do not fit. */
size_t		fx_build_track(fx_bytes_t *b, const fx_fmt_sector_t *s, int nsect, int gap3, size_t track_bytes);
/* The usual gap 3 of a FORMAT for that sector size / count on a track of that many bytes. */
int		fx_format_gap3(int ncode, int nsect, size_t track_bytes, int fm);

/* The cells of the bytes (1 = a flux reversal), 8 to a byte, first cell = bit 7. Returns the number of cells. */
size_t		fx_cells(const fx_bytes_t *b, uint8_t *out, size_t cap_bytes);
/* The SPI bits for those cells: each cell takes `k` bits (sample clock / cell rate); a reversal is `pulse` 0 bits,
 * the rest 1 (WDATA is active low through the buffer). Returns bytes. */
size_t		fx_spi_bits(const uint8_t *cells, size_t ncells, int k, int pulse, uint8_t *out, size_t cap_bytes);

/* A captured SPI bit stream (1 = RDATA pulse at the GPIO) -> flux intervals at the SPI clock. Returns the count. */
size_t		fx_spi_to_flux(const uint8_t *bits, size_t nbytes, uint32_t *flux, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
