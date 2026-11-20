/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 * fast16 mini loop for AArch64 / Cortex-A53 (PERF_DESIGN.md 5). Same contract as fast16_mini.inc, which stays the
 * reference: an instruction this file does not have is run by the C handler, one instruction at a time (f16a_cone).
 *
 * Registers while the loop runs (callee-saved ones survive a call into C; the others are put away around it):
 *   w19-w26  the guest's AX CX DX BX SP BP SI DI, each in the upper half (value << 16, the lower half zero)
 *   x27      A (Pc98Adapter *)
 *   x28      PC: host address of the next opcode
 *   x29      RAM (mem)
 *   x8       TAB: f16a_tab, 65536 entries indexed by the opcode and the byte after it; an entry is the handler's
 *            address less the table's
 *   w10      REM: clocks left, less one (the batch ends when it goes negative, i.e. the C loop's rem <= 0)
 *   x11      LIM: end of the code window, less one (the batch ends when PC > LIM, i.e. pc >= lim)
 *   x12      LA:  the operands' exclusive or, aligned as the result (AF, PERF_DESIGN.md 5.3)
 *   x13      DS base, x14 SS base (linear)
 *   w15      NRET: instructions retired in this batch
 *   w16      LR:  the last result, aligned (PF from its low byte, bits 16-23, or 24-31 for a byte result)
 *   w17      FM:  bit 0 C is inverted (after a subtraction), bit 1 CF is in bit 2 instead of C, bit 3 LR holds a byte
 *   NZCV     the guest's SF ZF CF OF (CF subject to FM)
 * The guest's other FLAGS bits (TF IF DF IOPL NT, bit 1) wait in the frame (FS).
 * Scratch: x0-x7, x9, x30. x18 is not used. */
#include "fast16_a64.h"

#define rA	x27
#define rPC	x28
#define rRAM	x29
#define rTAB	x8
#define wREM	w10
#define rLIM	x11
#define wLA	w12
#define rDS	x13
#define rSS	x14
#define wN	w15
#define wLR	w16
#define wFM	w17

/* stack frame */
#define FR_SIZE	128
#define FR_FS	96	/* the guest's FLAGS bits that are not SF ZF CF OF PF AF */
#define FR_PCB	104	/* A->mo_pcb at the start: a change means CS changed */

/* FLAGS bits */
#define F_ARITH	0x8d5	/* CF PF AF ZF SF OF */

	.text

/* ---- the guest registers between the frame of the C structure and the host registers ---- */
	.macro REGS_LOAD
	ldrh	w0, [rA, #F16A_R + 0]
	ldrh	w1, [rA, #F16A_R + 2]
	ldrh	w2, [rA, #F16A_R + 4]
	ldrh	w3, [rA, #F16A_R + 6]
	lsl	w19, w0, #16
	lsl	w20, w1, #16
	lsl	w21, w2, #16
	lsl	w22, w3, #16
	ldrh	w0, [rA, #F16A_R + 8]
	ldrh	w1, [rA, #F16A_R + 10]
	ldrh	w2, [rA, #F16A_R + 12]
	ldrh	w3, [rA, #F16A_R + 14]
	lsl	w23, w0, #16
	lsl	w24, w1, #16
	lsl	w25, w2, #16
	lsl	w26, w3, #16
	ldr	w0, [rA, #F16A_BASE + 12]
	ldr	w1, [rA, #F16A_BASE + 8]
	mov	rDS, x0
	mov	rSS, x1
	.endm

	.macro REGS_STORE
	lsr	w0, w19, #16
	lsr	w1, w20, #16
	lsr	w2, w21, #16
	lsr	w3, w22, #16
	strh	w0, [rA, #F16A_R + 0]
	strh	w1, [rA, #F16A_R + 2]
	strh	w2, [rA, #F16A_R + 4]
	strh	w3, [rA, #F16A_R + 6]
	lsr	w0, w23, #16
	lsr	w1, w24, #16
	lsr	w2, w25, #16
	lsr	w3, w26, #16
	strh	w0, [rA, #F16A_R + 8]
	strh	w1, [rA, #F16A_R + 10]
	strh	w2, [rA, #F16A_R + 12]
	strh	w3, [rA, #F16A_R + 14]
	.endm

/* ---- FLAGS between the x86 form (w3) and NZCV / LR / LA / FM ---- */
/* in: w3 = FLAGS. Sets NZCV, LR, LA, FM and the frame's FS. Uses w0 w1 w4. */
f16a_flags_in:
	ubfx	w0, w3, #7, #1			/* SF -> N */
	lsl	w4, w0, #31
	ubfx	w0, w3, #6, #1			/* ZF -> Z */
	orr	w4, w4, w0, lsl #30
	and	w0, w3, #1			/* CF -> C */
	orr	w4, w4, w0, lsl #29
	ubfx	w0, w3, #11, #1			/* OF -> V */
	orr	w4, w4, w0, lsl #28
	msr	nzcv, x4
	mov	wFM, #0
	ubfx	w0, w3, #2, #1			/* PF: a result byte with that parity (0 is even: PF set) */
	eor	w0, w0, #1
	lsl	wLR, w0, #16
	ubfx	w0, w3, #4, #1			/* AF: bit 20 of LA ^ LR */
	eor	wLA, wLR, w0, lsl #20
	mov	w1, #F_ARITH
	bic	w0, w3, w1
	str	w0, [sp, #FR_FS]
	ret

/* out: w3 = FLAGS. Uses w0 w1 w2 w4. Leaves NZCV as it was. */
f16a_flags_out:
	mrs	x4, nzcv
	ldr	w3, [sp, #FR_FS + 16]		/* called with bl from a place that pushed nothing: see FLAGS_OUT */
	ubfx	w0, w4, #31, #1			/* N -> SF */
	orr	w3, w3, w0, lsl #7
	ubfx	w0, w4, #30, #1			/* Z -> ZF */
	orr	w3, w3, w0, lsl #6
	ubfx	w0, w4, #28, #1			/* V -> OF */
	orr	w3, w3, w0, lsl #11
	ubfx	w0, w4, #29, #1			/* C ^ inverted, or the CF kept in FM */
	and	w1, wFM, #1
	eor	w0, w0, w1
	ubfx	w1, wFM, #2, #1
	tst	wFM, #2				/* (NZCV is restored at the end) */
	csel	w0, w0, w1, eq
	orr	w3, w3, w0
	tst	wFM, #8				/* the result byte: bits 16-23 of a word result, 24-31 of a byte */
	lsr	w1, wLR, #16
	lsr	w2, wLR, #24
	csel	w1, w1, w2, eq
	and	w1, w1, #0xff
	eor	w1, w1, w1, lsr #4		/* parity */
	eor	w1, w1, w1, lsr #2
	eor	w1, w1, w1, lsr #1
	and	w1, w1, #1
	eor	w1, w1, #1			/* even -> PF */
	orr	w3, w3, w1, lsl #2
	eor	w1, wLA, wLR			/* AF: bit 20, or 28 for a byte */
	lsr	w2, w1, #20
	lsr	w1, w1, #28
	csel	w1, w2, w1, eq			/* (flags of the tst #8 above) */
	and	w1, w1, #1
	orr	w3, w3, w1, lsl #4
	msr	nzcv, x4
	ret

	.macro FLAGS_OUT			/* w3 = FLAGS */
	sub	sp, sp, #16
	str	x30, [sp]
	bl	f16a_flags_out
	ldr	x30, [sp]
	add	sp, sp, #16
	.endm

/* ---- the end of an instruction ---- */
	.macro DISPATCH
	ldrh	w9, [rPC]
	ldr	w9, [rTAB, x9, lsl #2]
	add	x9, rTAB, w9, sxtw
	br	x9
	.endm

/* retire: clocks (an immediate), length; leave when the clocks are used up or the window ends */
	.macro NEXT clk, len
	sub	wREM, wREM, #\clk
	add	rPC, rPC, #\len
	add	wN, wN, #1
	tbnz	wREM, #31, f16a_exit
	sub	x9, rLIM, rPC
	tbnz	x9, #63, f16a_exit
	DISPATCH
	.endm

/* ---- unsigned f16a_start(Pc98Adapter *A, const uint8_t *pc, int32_t rem, unsigned fl, const uint8_t *lim, uint8_t *ram) ---- */
	.global f16a_start
	.balign 64
f16a_start:
	sub	sp, sp, #FR_SIZE
	stp	x19, x20, [sp, #0]
	stp	x21, x22, [sp, #16]
	stp	x23, x24, [sp, #32]
	stp	x25, x26, [sp, #48]
	stp	x27, x28, [sp, #64]
	stp	x29, x30, [sp, #80]
	mov	rA, x0
	mov	rPC, x1
	sub	wREM, w2, #1
	sub	rLIM, x4, #1
	mov	rRAM, x5
	ldr	x0, [rA, #F16A_MOPCB]
	str	x0, [sp, #FR_PCB]
	mov	wN, #0
	adrp	rTAB, f16a_tab
	add	rTAB, rTAB, :lo12:f16a_tab
	bl	f16a_flags_in			/* w3 = fl */
	REGS_LOAD
	DISPATCH

/* ---- leave: the state into A->mo_* (as m_exit does) and the registers into A ---- */
	.global f16a_exit
f16a_exit:
	REGS_STORE
	FLAGS_OUT
	ldr	x0, [rA, #F16A_MOPCB]
	sub	x0, rPC, x0
	str	w0, [rA, #F16A_MOIP]
	add	w0, wREM, #1
	str	w0, [rA, #F16A_MOREM]
	str	w3, [rA, #F16A_MOFL]
	str	wN, [rA, #F16A_MONRET]
f16a_return:
	mov	w0, #0
	ldp	x19, x20, [sp, #0]
	ldp	x21, x22, [sp, #16]
	ldp	x23, x24, [sp, #32]
	ldp	x25, x26, [sp, #48]
	ldp	x27, x28, [sp, #64]
	ldp	x29, x30, [sp, #80]
	add	sp, sp, #FR_SIZE
	ret

/* ---- an instruction this file does not have: the C handler runs it (f16a_cone), then on here if nothing ended
 * the batch. The C side has written A->mo_* (m_exit) whatever happened, so every way out returns at once. ---- */
	.global f16a_h_cstep
	.balign 64
f16a_h_cstep:
	REGS_STORE
	FLAGS_OUT
	mov	x0, rA
	mov	x1, rPC
	add	w2, wREM, #1
	mov	w4, wN
	stp	x8, x11, [sp, #-32]!		/* TAB, LIM, NRET: the call does not keep them */
	str	x15, [sp, #16]
	bl	f16a_cone			/* (A, pc, rem, fl = w3, nret) */
	ldr	x15, [sp, #16]
	ldp	x8, x11, [sp], #32
	ldr	w0, [rA, #F16A_MONRET]
	cmp	w0, wN
	b.eq	f16a_return			/* handed back without retiring anything */
	mov	wN, w0
	ldr	w0, [rA, #F16A_MOEV]
	cbnz	w0, f16a_return			/* an event: the generic loop acts on it */
	ldr	x0, [rA, #F16A_MOPCB]
	ldr	x1, [sp, #FR_PCB]
	cmp	x0, x1
	b.ne	f16a_return			/* CS changed: the window is the generic loop's to work out */
	ldr	w2, [rA, #F16A_MOREM]
	cmp	w2, #0
	b.le	f16a_return
	ldr	w1, [rA, #F16A_MOIP]
	add	rPC, x0, x1
	sub	x9, rLIM, rPC
	tbnz	x9, #63, f16a_return
	sub	wREM, w2, #1
	ldr	w3, [rA, #F16A_MOFL]
	bl	f16a_flags_in
	REGS_LOAD
	DISPATCH

/* ---- an opcode the C loop has no handler for either: back to the generic loop before it ---- */
	.global f16a_h_exit
	.balign 16
f16a_h_exit:
	b	f16a_exit

	.bss
	.balign 64
	.global f16a_tab
f16a_tab:
	.space	65536 * 4

	.section .note.GNU-stack, "", %progbits
