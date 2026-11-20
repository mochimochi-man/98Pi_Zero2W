/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 * fast16_a64.h - offsets into Pc98Adapter used by the AArch64 mini loop (fast16_mini_a64.S). fast16.c checks every
 * one of them against the structure with _Static_assert, so a change of the structure stops the build instead of
 * running with wrong offsets. */
#ifndef PC98_FAST16_A64_H
#define PC98_FAST16_A64_H

#define F16A_R		224	/* s.low.r[8]: AX CX DX BX SP BP SI DI */
#define F16A_FLAGS	250	/* s.low.flags */
#define F16A_SEG	240	/* s.low.seg[4]: ES CS SS DS */
#define F16A_BASE	252	/* s.low.base[4] */
#define F16A_RAM	1032	/* ram */
#define F16A_SLICEP	1112	/* slice_left_p */
#define F16A_MCKN	1156	/* mck_n[256] */
#define F16A_MCKM	1412	/* mck_m[512] */
#define F16A_MOPCB	1952	/* mo_pcb */
#define F16A_MOREM	1968	/* mo_rem */
#define F16A_MOOFF	1972	/* mo_off */
#define F16A_MOFL	1976	/* mo_fl */
#define F16A_MONRET	1980	/* mo_nret */
#define F16A_MOIP	1984	/* mo_ip */
#define F16A_MOEV	1988	/* mo_ev */

#endif
