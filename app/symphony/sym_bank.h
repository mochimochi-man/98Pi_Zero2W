/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * sym_bank.h - Symphony's sample bank, SYMPHONY.BNK (sym_bank.c). Little-endian: the header, the instrument table,
 * the zone table, then 16-bit mono PCM. */
#ifndef SYM_BANK_H
#define SYM_BANK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct { char magic[8]; uint32_t version, n_inst, n_zone, pcm_offset, pcm_samples, reserved[3]; } SymBankHeader;
typedef struct { uint8_t id, art, pad[2]; uint32_t first_zone, n_zone; } SymBankInst;
typedef struct { uint32_t offset, length, loop_start, loop_end, rate; float root_hz, gain; uint8_t dyn, rr, pad[2]; } SymBankZone;

int	sym_bank_open(const char *path);	/* mmap (read-only), validate everything (sizes, ranges); 0 = ok */
void	sym_bank_close(void);
int	sym_bank_ready(void);
void	sym_bank_preload(void);			/* touch every page and measure every zone's start (on a background thread) */
/* where a note of the zone starts: 0 where it starts to sound, 1 where it has spoken (0 until measured) */
int32_t	sym_bank_start_at(int zone, int spoken);
const SymBankZone *sym_bank_zone(int zone);	/* NULL when out of range */
const int16_t *sym_bank_pcm(void);
int	sym_bank_has(int inst, int art);	/* number of zones of that instrument / articulation */
/* the zone of (inst, art) whose root is nearest hz (in log distance), of that dynamic (falls back to the other
 * dynamic when the instrument has only one) and round robin number rr % (how many there are at that root); -1 none */
int	sym_bank_find(int inst, int art, float hz, int dyn, int rr);

#ifdef __cplusplus
}
#endif

#endif
