/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * sym_bank.c - Symphony's sample bank, SYMPHONY.BNK: mapped read-only and checked through before it is used, so
 * that a damaged file is refused at the open and the sampler never reads outside it. */
#include <fcntl.h>
#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "sym_bank.h"

_Static_assert(sizeof(SymBankHeader) == 40, "bank header layout");
_Static_assert(sizeof(SymBankInst) == 12, "bank instrument layout");
_Static_assert(sizeof(SymBankZone) == 32, "bank zone layout");

#define BANK_MAGIC	"98SYMBK1"
#define BANK_VERSION	1
#define MAX_INST	65536u
#define MAX_ZONE	(1u << 22)
#define MIN_LENGTH	4u		/* samples: what the interpolation needs */
#define MIN_LOOP	16u
#define SAME_ROOT	0.0005		/* log distance under which two roots count as one (under a cent) */

static const uint8_t *s_map;
static size_t s_size;
static const SymBankHeader *s_head;
static const SymBankInst *s_inst;
static const SymBankZone *s_zone;
static const int16_t *s_pcm;
static volatile int32_t *s_onset;		/* per zone: where it starts to sound, where it has spoken (sym_bank_preload) */
volatile uint8_t sym_bank_sink_;		/* keeps sym_bank_preload's reads from being optimised away */

static int zone_ok(const SymBankZone *z, uint32_t pcm_samples)
{
	if (z->length < MIN_LENGTH || z->offset > pcm_samples || z->length > pcm_samples - z->offset) {
		return 0;
	}
	if (z->rate < 8000 || z->rate > 192000) {
		return 0;
	}
	if (!isfinite(z->root_hz) || z->root_hz < 8.0f || z->root_hz > 20000.0f) {
		return 0;
	}
	if (!isfinite(z->gain) || z->gain <= 0.0f || z->gain > 1000.0f) {
		return 0;
	}
	if (z->dyn > 1) {
		return 0;
	}
	if (z->loop_end != 0) {
		if (z->loop_end > z->length || z->loop_start >= z->loop_end || z->loop_end - z->loop_start < MIN_LOOP) {
			return 0;
		}
	}
	return 1;
}

static int validate(void)
{
	const SymBankHeader *h = (const SymBankHeader *)s_map;
	uint64_t tables;
	uint32_t i;

	if (s_size < sizeof(*h) || memcmp(h->magic, BANK_MAGIC, 8) != 0 || h->version != BANK_VERSION) {
		return 0;
	}
	if (h->n_inst == 0 || h->n_inst > MAX_INST || h->n_zone == 0 || h->n_zone > MAX_ZONE) {
		return 0;
	}
	tables = sizeof(*h) + (uint64_t)h->n_inst * sizeof(SymBankInst) + (uint64_t)h->n_zone * sizeof(SymBankZone);
	if (tables > s_size || h->pcm_offset < tables || (h->pcm_offset & 1) != 0) {
		return 0;
	}
	if ((uint64_t)h->pcm_offset + (uint64_t)h->pcm_samples * 2 > s_size) {
		return 0;
	}
	s_head = h;
	s_inst = (const SymBankInst *)(s_map + sizeof(*h));
	s_zone = (const SymBankZone *)(s_map + sizeof(*h) + (size_t)h->n_inst * sizeof(SymBankInst));
	s_pcm = (const int16_t *)(s_map + h->pcm_offset);
	for (i = 0; i < h->n_inst; i++) {
		if (s_inst[i].first_zone > h->n_zone || s_inst[i].n_zone > h->n_zone - s_inst[i].first_zone) {
			return 0;
		}
	}
	for (i = 0; i < h->n_zone; i++) {
		if (!zone_ok(&s_zone[i], h->pcm_samples)) {
			return 0;
		}
	}
	return 1;
}

int sym_bank_open(const char *path)
{
	struct stat st;
	void *m;
	int fd;

	sym_bank_close();
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return -1;
	}
	if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(SymBankHeader)) {
		close(fd);
		return -1;
	}
	m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (m == MAP_FAILED) {
		return -1;
	}
	s_map = (const uint8_t *)m;
	s_size = (size_t)st.st_size;
	if (!validate()) {
		sym_bank_close();
		return -1;
	}
	s_onset = (volatile int32_t *)calloc((size_t)s_head->n_zone * 2, sizeof(int32_t));	/* 0 until measured */
	return 0;
}

void sym_bank_close(void)
{
	if (s_map != NULL) {
		munmap((void *)s_map, s_size);
	}
	s_map = NULL;
	s_size = 0;
	free((void *)s_onset);
	s_onset = NULL;
	s_head = NULL;
	s_inst = NULL;
	s_zone = NULL;
	s_pcm = NULL;
}

int sym_bank_ready(void)
{
	return s_head != NULL;
}

/* where a recording starts to sound (24 dB under the loudest of its first 1.5 s, less one block) and where it has
 * spoken (10 dB under it, no later than its loop): what a quick note starts from */
static void measure(uint32_t zn)
{
	const SymBankZone *z = &s_zone[zn];
	const int16_t *p = s_pcm + z->offset;
	const int32_t blk = (int32_t)(z->rate / 500);		/* 2 ms */
	int32_t span = (int32_t)(z->rate * 3 / 2), i, head = -1, speak = -1, peak = 0;

	if (span > (int32_t)z->length) span = (int32_t)z->length;
	if (blk < 1) return;
	for (i = 0; i < span; i++) {
		const int32_t a = p[i] < 0 ? -p[i] : p[i];

		if (a > peak) peak = a;
	}
	if (peak == 0) return;
	for (i = 0; i + blk <= span && speak < 0; i += blk) {
		int32_t m = 0, k;

		for (k = 0; k < blk; k++) {
			const int32_t a = p[i + k] < 0 ? -p[i + k] : p[i + k];

			if (a > m) m = a;
		}
		if (head < 0 && m * 16 >= peak) head = i > blk ? i - blk : 0;
		if (m * 316 >= peak * 100) speak = i;
	}
	if (head < 0) head = 0;
	if (speak < head) speak = head;
	if (z->loop_end != 0 && speak > (int32_t)z->loop_start) speak = (int32_t)z->loop_start;
	s_onset[2 * zn + 1] = speak;
	s_onset[2 * zn] = head;
}

int32_t sym_bank_start_at(int zone, int spoken)
{
	if (s_onset == NULL || s_head == NULL || zone < 0 || (uint32_t)zone >= s_head->n_zone) {
		return 0;
	}
	return s_onset[2 * zone + (spoken ? 1 : 0)];
}

/* measure the zones of one kind: the one-shots (art != 0, which notes start from where they speak) or the held */
static void measure_all(int held)
{
	uint32_t i, z;

	for (i = 0; i < s_head->n_inst; i++) {
		if ((s_inst[i].art == 0) == !!held) {
			for (z = s_inst[i].first_zone; z < s_inst[i].first_zone + s_inst[i].n_zone; z++) {
				measure(z);
			}
		}
	}
}

void sym_bank_preload(void)
{
	const uint8_t *m = s_map;
	const size_t n = s_size;
	uint8_t acc = 0;
	size_t i;

	if (m == NULL) {
		return;
	}
	/* first what the notes start from (a tenth of the bank): until it is measured they start from the recordings'
	 * first sample, and the music sounded otherwise in its first half minute than ever after */
	if (s_onset != NULL) {
		measure_all(0);
	}
	for (i = 0; i < n; i += 4096) {
		acc ^= m[i];
	}
	acc ^= m[n - 1];
	sym_bank_sink_ = acc;
	if (s_onset != NULL) {
		measure_all(1);
	}
}

const SymBankZone *sym_bank_zone(int zone)
{
	if (s_head == NULL || zone < 0 || (uint32_t)zone >= s_head->n_zone) {
		return NULL;
	}
	return &s_zone[zone];
}

const int16_t *sym_bank_pcm(void)
{
	return s_pcm;
}

int sym_bank_has(int inst, int art)
{
	uint32_t i;
	int n = 0;

	if (s_head == NULL) {
		return 0;
	}
	for (i = 0; i < s_head->n_inst; i++) {
		if (s_inst[i].id == inst && s_inst[i].art == art) {
			n += (int)s_inst[i].n_zone;
		}
	}
	return n;
}

/* runs body with z set to each zone index of (inst, art) */
#define FOR_ZONES(inst, art, z, body) \
	for (uint32_t fi_ = 0; fi_ < s_head->n_inst; fi_++) { \
		if (s_inst[fi_].id != (inst) || s_inst[fi_].art != (art)) { \
			continue; \
		} \
		for (uint32_t z = s_inst[fi_].first_zone; z < s_inst[fi_].first_zone + s_inst[fi_].n_zone; z++) { \
			body \
		} \
	}

int sym_bank_find(int inst, int art, float hz, int dyn, int rr)
{
	double want, best_d = HUGE_VAL, best_root = 0.0;
	int use_dyn = 0, count = 0, k, pick = -1, last_rr = -1, last_z = -1;

	if (s_head == NULL || !(hz > 0.0f) || !isfinite(hz)) {
		return -1;
	}
	want = log((double)hz);
	FOR_ZONES(inst, art, z, if (s_zone[z].dyn == dyn) { use_dyn = 1; })
	FOR_ZONES(inst, art, z,
		if (!use_dyn || s_zone[z].dyn == dyn) {
			const double d = fabs(log((double)s_zone[z].root_hz) - want);

			if (d < best_d) {
				best_d = d;
				best_root = log((double)s_zone[z].root_hz);
			}
		})
	if (best_d == HUGE_VAL) {
		return -1;
	}
#define AT_ROOT(z)	((!use_dyn || s_zone[z].dyn == dyn) && fabs(log((double)s_zone[z].root_hz) - best_root) < SAME_ROOT)
	FOR_ZONES(inst, art, z, if (AT_ROOT(z)) { count++; })
	k = rr % count;
	if (k < 0) {
		k += count;
	}
	/* the k-th of them in order of their round robin numbers (then of their places in the table) */
	for (; k >= 0; k--) {
		int nrr = 256, nz = -1;

		FOR_ZONES(inst, art, z,
			if (AT_ROOT(z)) {
				const int r = s_zone[z].rr;

				if ((r > last_rr || (r == last_rr && (int)z > last_z)) && (r < nrr || (r == nrr && (int)z < nz))) {
					nrr = r;
					nz = (int)z;
				}
			})
		last_rr = nrr;
		last_z = nz;
		pick = nz;
	}
#undef AT_ROOT
	return pick;
}
