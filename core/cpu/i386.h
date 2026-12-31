/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * i386.h - the 80386 (CPU menu 2): a whole 386 of its own, beside the V30 / 80286 of cpuadapt.c.
 *
 * Real mode, protected mode (16- and 32-bit segments, gates, privilege levels, the 286 and 386 task state
 * segments), paging, virtual 8086 mode, the exceptions with their error codes, double and triple faults (a triple
 * fault resets the CPU as the PC-98's shutdown detection does). No numeric coprocessor: ESC instructions decode
 * their operand and do nothing, as on a board with an empty 387 socket. Written from Intel's 386 manuals.
 *
 * The CPU reaches the machine by physical address through bus.c (plain RAM directly), and the ports through
 * iobus.c. Interrupts come from the PIC through pc98_adapt_interrupt (cpuadapt.c). */
#ifndef PC98_CPU_I386_H
#define PC98_CPU_I386_H

#include <stdint.h>
#include <cpulink.h>

#ifdef __cplusplus
extern "C" {
#endif

void		i386_reset(int cold);		/* power on (1) or a CPU reset by the machine (0) */
void		i386_exec(void);		/* runs while g_cpu.slice_left > 0 */
void		i386_interrupt(unsigned vector);	/* an IRQ the PIC has accepted: delivered before the next instruction */
unsigned	i386_is_ei(void);		/* IF set and no IRQ waiting to be taken */
unsigned	i386_ax(void);
unsigned	i386_msw(void);
void		i386_mirror(CpuRegCopy *r, Cpu386Copy *x);
void		i386_tlb_flush(void);		/* the memory map changed (extended memory, banks) */

/* Plain real mode, handed between this CPU and the 286 one of cpuadapt.c (menu 2 runs real-mode code on the
 * faster 286 one, with its 386 instructions, and everything else here). */
typedef struct {
	uint32_t	r[8], eip, fl, cr0;
	uint16_t	sel[6];			/* ES CS SS DS FS GS */
	uint32_t	base[6];
	uint16_t	limit[6];
	uint8_t		access[6];
	uint32_t	gdt_base, idt_base;
	uint16_t	gdt_lim, idt_lim;
	uint8_t		halted;
} I386Real;
int		i386_get_real(I386Real *s);	/* 1: the CPU is in plain real mode (s filled), 0: it is not */
void		i386_put_real(const I386Real *s);	/* take over a real-mode CPU (PE may be set already: the instruction that set it has run) */

extern int	g_i386_model;			/* 3: 80386 (the default), 4: i486 instructions too */

struct SsCtx;
void		i386_state(struct SsCtx *c);

#ifdef __cplusplus
}
#endif

#endif
