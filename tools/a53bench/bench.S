/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * bench.S - small measurements of the Cortex-A53 for PERF_DESIGN.md 5.7 (1): what a dispatch costs in each form,
 * what a mispredicted indirect branch costs, and the latency of the instruction forms the design leans on.
 * Every routine runs x1 iterations and returns; main.c times it. */
	.text

/* ---- a toy interpreter: 16 opcodes, each handler does one add, then goes to the next opcode ----
 * x0 = byte code, x1 = count, x2 = table, x3 = handler area. x5 counts work done (returned). */

/* A: one shared dispatch point (every handler jumps back to it) */
	.global disp_central
	.balign 64
disp_central:
	mov	x5, #0
0:	ldrb	w9, [x0], #1
	ldr	x10, [x2, x9, lsl #3]
	br	x10
	.macro HC n
	.balign 16
hc\n:	add	x5, x5, #\n + 1
	sub	x1, x1, #1
	cbnz	x1, 0b
	mov	x0, x5
	ret
	.endm
	HC 0
	HC 1
	HC 2
	HC 3
	HC 4
	HC 5
	HC 6
	HC 7
	HC 8
	HC 9
	HC 10
	HC 11
	HC 12
	HC 13
	HC 14
	HC 15
	.global tab_central
	.section .data.rel.ro, "aw"
	.balign 8
tab_central:
	.quad	hc0, hc1, hc2, hc3, hc4, hc5, hc6, hc7, hc8, hc9, hc10, hc11, hc12, hc13, hc14, hc15
	.text

/* B: the dispatch at the end of every handler, through a table of addresses */
	.global disp_table
	.balign 64
disp_table:
	mov	x5, #0
	ldrb	w9, [x0], #1
	ldr	x10, [x2, x9, lsl #3]
	br	x10
	.macro HT n
	.balign 64
ht\n:	add	x5, x5, #\n + 1
	sub	x1, x1, #1
	cbz	x1, 9f
	ldrb	w9, [x0], #1
	ldr	x10, [x2, x9, lsl #3]
	br	x10
9:	mov	x0, x5
	ret
	.endm
	HT 0
	HT 1
	HT 2
	HT 3
	HT 4
	HT 5
	HT 6
	HT 7
	HT 8
	HT 9
	HT 10
	HT 11
	HT 12
	HT 13
	HT 14
	HT 15
	.global tab_table
	.section .data.rel.ro, "aw"
	.balign 8
tab_table:
	.quad	ht0, ht1, ht2, ht3, ht4, ht5, ht6, ht7, ht8, ht9, ht10, ht11, ht12, ht13, ht14, ht15
	.text

/* C: the dispatch at the end of every handler, the address computed (handlers in 64-byte slots, x3 = slot 0) */
	.global disp_slot, slot_base
	.balign 64
disp_slot:
	mov	x5, #0
	ldrb	w9, [x0], #1
	add	x10, x3, x9, lsl #6
	br	x10
	.balign 64
slot_base:
	.macro HS n
	.balign 64
	add	x5, x5, #\n + 1
	sub	x1, x1, #1
	cbz	x1, 9f
	ldrb	w9, [x0], #1
	add	x10, x3, x9, lsl #6
	br	x10
9:	mov	x0, x5
	ret
	.endm
	HS 0
	HS 1
	HS 2
	HS 3
	HS 4
	HS 5
	HS 6
	HS 7
	HS 8
	HS 9
	HS 10
	HS 11
	HS 12
	HS 13
	HS 14
	HS 15

/* D: as B, the next opcode loaded at the start of the handler (the load is over before the branch needs it) */
	.global disp_early
	.balign 64
disp_early:
	mov	x5, #0
	ldrb	w9, [x0], #1
	ldr	x10, [x2, x9, lsl #3]
	br	x10
	.macro HE n
	.balign 64
he\n:	ldrb	w9, [x0], #1
	add	x5, x5, #\n + 1
	sub	x1, x1, #1
	ldr	x10, [x2, x9, lsl #3]
	cbz	x1, 9f
	br	x10
9:	mov	x0, x5
	ret
	.endm
	HE 0
	HE 1
	HE 2
	HE 3
	HE 4
	HE 5
	HE 6
	HE 7
	HE 8
	HE 9
	HE 10
	HE 11
	HE 12
	HE 13
	HE 14
	HE 15
	.global tab_early
	.section .data.rel.ro, "aw"
	.balign 8
tab_early:
	.quad	he0, he1, he2, he3, he4, he5, he6, he7, he8, he9, he10, he11, he12, he13, he14, he15
	.text

/* E: two bytes at once through a table of 65536 32-bit offsets (x2 = table, x3 = base the offsets count from);
 * the second byte is the next opcode, so the key walks the code one byte at a time */
	.global disp_pair, pair_h
	.balign 64
disp_pair:
	mov	x5, #0
	ldrh	w9, [x0], #1
	ldr	w10, [x2, x9, lsl #2]
	add	x10, x3, x10
	br	x10
	.macro HP n
	.balign 64
hp\n:	ldrh	w9, [x0], #1
	add	x5, x5, #\n + 1
	sub	x1, x1, #1
	ldr	w10, [x2, x9, lsl #2]
	cbz	x1, 9f
	add	x10, x3, x10
	br	x10
9:	mov	x0, x5
	ret
	.endm
	.balign 64
pair_h:
	HP 0
	HP 1
	HP 2
	HP 3
	HP 4
	HP 5
	HP 6
	HP 7
	HP 8
	HP 9
	HP 10
	HP 11
	HP 12
	HP 13
	HP 14
	HP 15

/* F: no indirect branch at all. The byte code is turned once into a row of "bl handler" instructions (main.c
 * writes them); the handlers return. x5 counts the work. Two kinds of handler: one add, and the same with the
 * handler end of the design (clock, position, two tests). */
	.global hr_base, hr2_base
	.balign 64
hr_base:
	.macro HR n
	.balign 16
	add	x5, x5, #\n + 1
	ret
	.endm
	HR 0
	HR 1
	HR 2
	HR 3
	HR 4
	HR 5
	HR 6
	HR 7
	HR 8
	HR 9
	HR 10
	HR 11
	HR 12
	HR 13
	HR 14
	HR 15
	.balign 64
hr2_base:
	.macro HR2 n
	.balign 32
	add	x5, x5, #\n + 1
	sub	w13, w13, #3
	add	x9, x9, #2
	tbnz	w13, #31, 9f
	ret
9:	ret
	.endm
	HR2 0
	HR2 1
	HR2 2
	HR2 3
	HR2 4
	HR2 5
	HR2 6
	HR2 7
	HR2 8
	HR2 9
	HR2 10
	HR2 11
	HR2 12
	HR2 13
	HR2 14
	HR2 15
/* run a row of bl instructions: x0 = the row, returns the work count */
	.global run_row
	.balign 64
run_row:
	stp	x29, x30, [sp, #-16]!
	mov	x5, #0
	mov	w13, #0x7fffffff
	blr	x0
	mov	x0, x5
	ldp	x29, x30, [sp], #16
	ret

/* ---- latencies: each loop is a chain where one iteration's result feeds the next ---- */
	.macro LOOP name
	.global \name
	.balign 64
\name:
	mov	x9, #0x12340000
	mov	x10, #3
	mov	x11, sp
	sub	sp, sp, #64
	str	x11, [sp]
	str	xzr, [sp, #8]
	.endm
	.macro ENDLOOP
	sub	x1, x1, #1
	cbnz	x1, 1b
	add	sp, sp, #64
	mov	x0, x9
	ret
	.endm

	LOOP lat_empty				/* the loop itself */
1:	ENDLOOP

	LOOP lat_add				/* add, plain operand */
1:	add	w9, w10, w9
	add	w9, w10, w9
	add	w9, w10, w9
	add	w9, w10, w9
	ENDLOOP

	LOOP lat_add_lsr			/* add with the operand shifted right by 16 */
1:	add	w9, w10, w9, lsr #16
	add	w9, w10, w9, lsl #16
	add	w9, w10, w9, lsr #16
	add	w9, w10, w9, lsl #16
	ENDLOOP

	LOOP lat_adds				/* add that sets the flags */
1:	adds	w9, w10, w9
	adds	w9, w10, w9
	adds	w9, w10, w9
	adds	w9, w10, w9
	ENDLOOP

	LOOP lat_mrs				/* flags out to a register and back, four times */
1:	adds	w9, w10, w9
	mrs	x12, nzcv
	msr	nzcv, x12
	mrs	x12, nzcv
	msr	nzcv, x12
	mrs	x12, nzcv
	msr	nzcv, x12
	mrs	x12, nzcv
	msr	nzcv, x12
	ENDLOOP

	LOOP lat_mrs_only			/* flags out to a register only, four times */
1:	adds	w9, w10, w9
	mrs	x12, nzcv
	mrs	x13, nzcv
	mrs	x14, nzcv
	mrs	x15, nzcv
	ENDLOOP

	LOOP lat_load				/* a load whose address comes from the load before: four in a chain */
	str	x11, [x11, #-64]		/* sp points at itself */
	mov	x12, sp
	str	x12, [sp]
1:	ldr	x12, [x12]
	ldr	x12, [x12]
	ldr	x12, [x12]
	ldr	x12, [x12]
	ENDLOOP

	LOOP lat_store_load			/* store a word, load it back, four times */
1:	strh	w9, [sp, #8]
	ldrh	w9, [sp, #8]
	strh	w9, [sp, #8]
	ldrh	w9, [sp, #8]
	strh	w9, [sp, #8]
	ldrh	w9, [sp, #8]
	strh	w9, [sp, #8]
	ldrh	w9, [sp, #8]
	ENDLOOP

	LOOP lat_store_load_b			/* store a word, load one byte of it back, four times */
1:	strh	w9, [sp, #8]
	ldrb	w12, [sp, #9]
	add	w9, w9, w12
	strh	w9, [sp, #8]
	ldrb	w12, [sp, #9]
	add	w9, w9, w12
	strh	w9, [sp, #8]
	ldrb	w12, [sp, #9]
	add	w9, w9, w12
	strh	w9, [sp, #8]
	ldrb	w12, [sp, #9]
	add	w9, w9, w12
	ENDLOOP

	LOOP lat_bfi				/* a byte put into a register and taken out, four times */
1:	ubfx	w12, w9, #16, #8
	add	w12, w12, #1
	bfi	w9, w12, #16, #8
	ubfx	w12, w9, #24, #8
	add	w12, w12, #1
	bfi	w9, w12, #24, #8
	ubfx	w12, w9, #16, #8
	add	w12, w12, #1
	bfi	w9, w12, #16, #8
	ubfx	w12, w9, #24, #8
	add	w12, w12, #1
	bfi	w9, w12, #24, #8
	ENDLOOP

	LOOP lat_pair				/* eight independent adds: how many go at once */
1:	add	w2, w2, #1
	add	w3, w3, #1
	add	w4, w4, #1
	add	w5, w5, #1
	add	w6, w6, #1
	add	w7, w7, #1
	add	w12, w12, #1
	add	w13, w13, #1
	ENDLOOP

	LOOP lat_cbz_chain			/* the end of a handler as designed: sub, add, tbnz, sub, tbnz (never taken) */
	mov	w13, #0x7fffffff
	mov	x14, #0x1000000
1:	sub	w13, w13, #3
	add	x9, x9, #2
	tbnz	w13, #31, 2f
	sub	x12, x14, x9, lsr #40
	tbnz	x12, #63, 2f
	sub	w13, w13, #3
	add	x9, x9, #2
	tbnz	w13, #31, 2f
	sub	x12, x14, x9, lsr #40
	tbnz	x12, #63, 2f
2:	ENDLOOP

	.section .note.GNU-stack, "", %progbits
