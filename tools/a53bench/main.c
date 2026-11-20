/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * a53bench - measurements of the board's processor for PERF_DESIGN.md 5.7 (1). Development only.
 *   a53bench [cpu]      (the core to run on, default 2)
 * Prints nanoseconds per iteration and, with the clock frequency the kernel reports, cycles. */
#define _GNU_SOURCE
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>

typedef uint64_t (*disp_fn)(const uint8_t *code, uint64_t count, const void *table, const void *base);
typedef uint64_t (*lat_fn)(uint64_t unused, uint64_t count);

extern uint64_t disp_central(const uint8_t *, uint64_t, const void *, const void *);
extern uint64_t disp_table(const uint8_t *, uint64_t, const void *, const void *);
extern uint64_t disp_slot(const uint8_t *, uint64_t, const void *, const void *);
extern uint64_t disp_early(const uint8_t *, uint64_t, const void *, const void *);
extern uint64_t disp_pair(const uint8_t *, uint64_t, const void *, const void *);
extern const void *tab_central[], *tab_table[], *tab_early[];
extern const char slot_base[], pair_h[], hr_base[], hr2_base[];
extern uint64_t run_row(const void *row);
extern uint64_t lat_empty(uint64_t, uint64_t), lat_add(uint64_t, uint64_t), lat_add_lsr(uint64_t, uint64_t),
	lat_adds(uint64_t, uint64_t), lat_mrs(uint64_t, uint64_t), lat_mrs_only(uint64_t, uint64_t), lat_load(uint64_t, uint64_t),
	lat_store_load(uint64_t, uint64_t), lat_store_load_b(uint64_t, uint64_t), lat_bfi(uint64_t, uint64_t),
	lat_pair(uint64_t, uint64_t), lat_cbz_chain(uint64_t, uint64_t);

#define CODE_LEN	32768
#define ROUNDS		400			/* x CODE_LEN iterations per timing */

static double s_ghz = 1.0;
static uint8_t s_code[4][CODE_LEN + 64];
static uint32_t s_pair_tab[65536];

static double now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

static double time_disp(disp_fn fn, const uint8_t *code, const void *table, const void *base)
{
	double best = 1e30;
	int run, r;

	for (run = 0; run < 5; run++) {
		const double t0 = now_ns();
		double t;

		for (r = 0; r < ROUNDS; r++) {
			fn(code, CODE_LEN, table, base);
		}
		t = (now_ns() - t0) / ((double)ROUNDS * CODE_LEN);
		if (t < best) {
			best = t;
		}
	}
	return best;
}

static double time_lat(lat_fn fn)
{
	const uint64_t n = 4000000;
	double best = 1e30;
	int run;

	for (run = 0; run < 5; run++) {
		const double t0 = now_ns();
		double t;

		fn(0, n);
		t = (now_ns() - t0) / (double)n;
		if (t < best) {
			best = t;
		}
	}
	return best;
}

int main(int argc, char **argv)
{
	static const char *const pat[4] = { "one opcode", "cycle of 4", "loop of 64", "random" };
	static const struct { const char *name; disp_fn fn; int kind; } d[5] = {
		{ "A shared dispatch point", disp_central, 0 }, { "B per handler, table", disp_table, 1 },
		{ "C per handler, computed", disp_slot, 2 }, { "D per handler, table, early load", disp_early, 3 },
		{ "E two bytes, 64K table", disp_pair, 4 },
	};
	static const struct { const char *name; lat_fn fn; int per; } l[] = {
		{ "add (plain) x4", lat_add, 4 }, { "add (lsr/lsl #16 operand) x4", lat_add_lsr, 4 }, { "adds x4", lat_adds, 4 },
		{ "adds + (mrs, msr) x4", lat_mrs, 4 }, { "adds + mrs x4", lat_mrs_only, 4 }, { "load -> address of next load x4", lat_load, 4 },
		{ "strh -> ldrh same place x4", lat_store_load, 4 }, { "strh -> ldrb (one byte of it) x4", lat_store_load_b, 4 },
		{ "ubfx, add, bfi x4", lat_bfi, 4 }, { "8 independent adds", lat_pair, 8 }, { "handler end (sub add tbnz sub tbnz) x2", lat_cbz_chain, 2 },
	};
	const int cpu = (argc > 1) ? atoi(argv[1]) : 2;
	cpu_set_t set;
	uint32_t seed = 12345;
	double empty;
	FILE *f;
	int i, p;
	unsigned k;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	sched_setaffinity(0, sizeof(set), &set);
	f = fopen("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", "r");
	if (f) {
		long khz = 0;

		if (fscanf(f, "%ld", &khz) == 1 && khz > 0) {
			s_ghz = (double)khz / 1e6;
		}
		fclose(f);
	}
	printf("core %d, %.3f GHz\n\n", cpu, s_ghz);

	for (i = 0; i < CODE_LEN + 64; i++) {
		s_code[0][i] = 5;
		s_code[1][i] = (uint8_t)("\x01\x07\x03\x0c"[i & 3]);
		/* a loop body of 64 instructions with the opcodes a program has: some repeat, some come in runs */
		s_code[2][i] = (uint8_t)("\x01\x02\x01\x03\x04\x04\x01\x05\x06\x01\x02\x07\x08\x01\x03\x09"
					 "\x0a\x01\x02\x01\x0b\x04\x0c\x01\x05\x05\x01\x02\x0d\x0e\x01\x0f"
					 "\x00\x01\x02\x01\x03\x04\x06\x01\x05\x06\x09\x02\x07\x08\x01\x03"
					 "\x0a\x0a\x01\x02\x01\x0b\x04\x0c\x01\x05\x07\x01\x02\x0d\x0e\x01"[i & 63]);
		seed = seed * 1103515245u + 12345u;
		s_code[3][i] = (uint8_t)((seed >> 16) & 15);
	}
	for (k = 0; k < 65536; k++) {
		s_pair_tab[k] = ((k & 255u) < 16u) ? (k & 255u) * 64u : 0u;
	}

	printf("dispatch: ns (cycles) per interpreted instruction, each with one add of work\n");
	printf("%-36s", "");
	for (p = 0; p < 4; p++) {
		printf("%-18s", pat[p]);
	}
	printf("\n");
	for (i = 0; i < 5; i++) {
		printf("%-36s", d[i].name);
		for (p = 0; p < 4; p++) {
			const void *table = (d[i].kind == 0) ? (const void *)tab_central : (d[i].kind == 1) ? (const void *)tab_table :
					    (d[i].kind == 3) ? (const void *)tab_early : (const void *)s_pair_tab;
			const void *base = (d[i].kind == 2) ? (const void *)slot_base : (const void *)pair_h;
			const double t = time_disp(d[i].fn, s_code[p], table, base);

			printf("%5.2f (%5.2f)     ", t, t * s_ghz);
		}
		printf("\n");
	}

	/* F: the byte code turned into a row of bl instructions, ending in ret (the row saves the link register itself) */
	{
		const size_t len = (CODE_LEN + 8) * 4;
		uint32_t *row = (uint32_t *)mmap((void *)(((uintptr_t)hr_base + (16u << 20)) & ~(uintptr_t)0xffff), len, PROT_READ | PROT_WRITE | PROT_EXEC,
						 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		int kind;

		for (kind = 0; row != MAP_FAILED && kind < 2; kind++) {
			printf("%-36s", kind ? "F bl row, handler with its end" : "F bl row, one add");
			for (p = 0; p < 4; p++) {
				double best = 1e30;
				int run, r, n = 0;

				row[n++] = 0xa9bf7bfd;			/* stp x29, x30, [sp, #-16]! */
				for (i = 0; i < CODE_LEN; i++) {
					const char *h = kind ? hr2_base + 32 * s_code[p][i] : hr_base + 16 * s_code[p][i];
					const intptr_t d = (h - (const char *)&row[n]) / 4;

					row[n++] = 0x94000000u | ((uint32_t)d & 0x03ffffffu);	/* bl h */
				}
				row[n++] = 0xa8c17bfd;			/* ldp x29, x30, [sp], #16 */
				row[n++] = 0xd65f03c0;			/* ret */
				__builtin___clear_cache((char *)row, (char *)&row[n]);
				for (run = 0; run < 5; run++) {
					const double t0 = now_ns();
					double t;

					for (r = 0; r < ROUNDS; r++) {
						run_row(row);
					}
					t = (now_ns() - t0) / ((double)ROUNDS * CODE_LEN);
					if (t < best) {
						best = t;
					}
				}
				printf("%5.2f (%5.2f)     ", best, best * s_ghz);
			}
			printf("\n");
		}
	}

	empty = time_lat(lat_empty);
	printf("\nlatency: cycles per operation (the loop's own %.2f cycles taken off)\n", empty * s_ghz);
	for (i = 0; i < (int)(sizeof(l) / sizeof(l[0])); i++) {
		const double t = time_lat(l[i].fn);

		printf("%-44s %6.2f per iteration, %5.2f each\n", l[i].name, (t - empty) * s_ghz, (t - empty) * s_ghz / l[i].per);
	}
	return 0;
}
