/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 * Real-mode fast path (stage 7c-1b, DESIGN_CPU.md "fast16") for the V30 (menu 0)
 * and 80286 (menu 1) models. The reference interpreter (execute.c) stays the
 * semantic oracle; this module executes the common one-byte opcode set with
 * bit-identical results (registers, all 16 FLAGS bits, memory writes, port
 * traffic, clocks) and hands everything else back untouched. */
#ifndef PC98_FAST16_H
#define PC98_FAST16_H
#include <stdint.h>
#include "cpuadapt.h"

/* Nonzero when the fast path may run on the adapter's current state: menu 0/1,
 * active, not stopped/halted/faulting, TF=0, A->ram set and, for the 286, real
 * mode (PE=0, no shutdown) with plain 64K hidden segment caches that agree with
 * the CPU bases and a conventional IDT. Evaluate after any reference-step or
 * external state change, and whenever TF may have become set. */
int pc98_fast16_eligible(const Pc98Adapter *A);

/* Nonzero: the fast path is never used (pc98run --ref: everything runs on the reference interpreter). */
extern int g_pc98_fast16_off;

#ifdef PC98_FAST16_STATS
/* Counters for the profile of what runs where (PERF_DESIGN.md C2); printed by pc98_fast16_stats_report(). */
enum { F16ST_X_NOTAB, F16ST_X_MEM, F16ST_X_OTHER, F16ST_X_CLOCK, F16ST_X_WIN, F16ST_X_EVENT, F16ST_X_N };
enum { F16ST_N_STOP, F16ST_N_INH, F16ST_N_NOWIN, F16ST_N_IPEND, F16ST_N_IPHI, F16ST_N_NOTAB, F16ST_N_N };
enum { F16ST_B_LOW, F16ST_B_ROM, F16ST_B_HMA, F16ST_B_OTHER, F16ST_B_N };
typedef struct {
	unsigned long long gen_n, gen_pfx_n, gen_op[256], gen_pfx_op[256];		/* generic loop: instructions, by opcode (prefix removed) */
	unsigned long long mini_n, mini_batches, exit_n[F16ST_X_N], exit_op[F16ST_X_N][256];	/* mini loop: instructions, batches, ends by reason */
	unsigned long long noenter_n[F16ST_N_N], noenter_op[F16ST_N_N][256], noenter_base[F16ST_N_N][F16ST_B_N];	/* where the mini loop was not entered */
	unsigned long long ref_n, ref_op[256], ref_fastoff_n, ref_bail_n, pm_fast_n;	/* reference interpreter */
	unsigned long long opm[65536];	/* every instruction run by the mini and generic loops: opcode << 8 | ModR/M byte (0 when the opcode has none) */
	unsigned why;		/* set by a mini handler just before it hands the instruction back */
} F16Stats;
extern F16Stats g_f16st;
void pc98_fast16_stats_report(void *file);
#endif

/* Execute one instruction (a REP string instruction may run several iterations
 * while the accumulated clocks stay below budget; INS/OUTS run one). Returns 1
 * with *clocks set (same value clocks_of() would give, rep_valid/rep_ip updated
 * the same way), or 0 with no state, memory, port or rep_* change when the
 * instruction or situation is not handled. Caller guarantees eligibility. */
int pc98_fast16_step(Pc98Adapter *A, int32_t budget, unsigned *clocks);

/* Batch form used by the adapter: runs instructions back to back until budget clocks are
 * consumed, max_insn is reached, an instruction touched anything outside plain RAM/ROM
 * (port, device memory), TF got set, an IRQ is latched (A->pending), a REP stopped part-way,
 * or an instruction is refused. Returns 1 if at least one instruction ran (*clocks = total).
 * When A->slice_left_p is set, the consumed clocks are subtracted from it incrementally (before
 * every bus access, so devices see the exact g_cpu.slice_left) and the caller must not subtract. */
int pc98_fast16_run(Pc98Adapter *A, int32_t budget, unsigned max_insn, unsigned *clocks);
#endif
