/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * i386.c - the 80386 (see i386.h). Written from Intel's "80386 Programmer's Reference Manual" and "i486
 * Microprocessor Programmer's Reference Manual".
 *
 * Exceptions: an instruction that faults longjmps back to i386_exec, which puts EIP and ESP back where the
 * instruction began and delivers the exception. Instructions check everything that can fault before they change
 * anything (a read-modify-write first translates its operand for writing), so nothing has to be undone.
 *
 * Memory: linear addresses go through a direct-mapped TLB of 4KB pages, kept for reads and for writes. An entry
 * of plain RAM holds a host pointer; anything else (VRAM, ROM banks, devices) goes through bus.c by physical
 * address. The TLB is emptied when CR3, CR0, A20, the ITF bank or the memory map change. */
#include <compiler.h>
#include <cpulink.h>
#include <pc98.h>
#include <devices.h>
#include <events.h>
#include <io.h>
#include <setjmp.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "i386.h"

/* debugging: PC98_I386_TRACE=n writes the first n instructions, PC98_I386_EXC=n the first n exceptions (stderr) */
static long s_trace_n = -1, s_exc_n = -1;
static uint32_t s_ring[8192][4];		/* PC98_I386_EXC: the last instructions (CS, EIP, ESP), written out with the first exception */
static unsigned s_ring_i;
static int s_dbg;			/* tracing: every instruction goes the slow way */
static uint32_t s_watch = 0xffffffffu;	/* PC98_I386_WATCH=hex: writes to that linear address are written out */

int g_i386_model = 3;

enum { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };
enum { ES, CS, SS, DS, FS, GS };

#define F_CF	0x00000001u
#define F_PF	0x00000004u
#define F_AF	0x00000010u
#define F_ZF	0x00000040u
#define F_SF	0x00000080u
#define F_TF	0x00000100u
#define F_IF	0x00000200u
#define F_DF	0x00000400u
#define F_OF	0x00000800u
#define F_IOPL	0x00003000u
#define F_NT	0x00004000u
#define F_RF	0x00010000u
#define F_VM	0x00020000u
#define F_AC	0x00040000u
#define F_ARITH	(F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF)

#define CR0_PE	0x00000001u
#define CR0_MP	0x00000002u
#define CR0_EM	0x00000004u
#define CR0_TS	0x00000008u
#define CR0_ET	0x00000010u
#define CR0_NE	0x00000020u
#define CR0_WP	0x00010000u
#define CR0_AM	0x00040000u
#define CR0_PG	0x80000000u

typedef struct {
	uint32_t base, limit;		/* limit in bytes, after G */
	uint32_t lo, hi;		/* the offsets a data access may use (expand-down too) */
	uint16_t sel, attr;		/* attr: the access byte, and the flags nibble (AVL, 0, D/B, G) in bits 12-15 */
	uint8_t rd, wr;			/* data reads / writes allowed */
} Seg;

typedef struct {
	uint32_t tag;			/* linear page | user << 1 | 1 */
	uint32_t pbase;			/* physical page */
	uint8_t *host;			/* plain RAM: the page itself; NULL: through bus.c */
} Tlb;

#define TLB_N	512

static struct {
	uint32_t r[8], eip, fl;
	Seg s[6], ldt, tr;
	uint32_t gdt_base, idt_base;
	uint16_t gdt_lim, idt_lim;
	uint32_t cr0, cr2, cr3, dr[8];
	uint8_t cpl, halted, inhibit, model;
	int irq;			/* an accepted IRQ not yet taken: its vector, else -1 */
	/* the running instruction */
	uint32_t eip0, esp0;
	uint8_t osz, asz;		/* 32-bit operand / address size */
	int8_t sego;			/* segment override, -1 none */
	uint8_t rep;			/* 0, 0xf2, 0xf3 */
	uint8_t nfetch;
	int clk;
	int depth;			/* exception delivery: 0 none, 1 delivering, 2 a double fault */
	/* environment the TLB was filled under */
	uint32_t env_mask;
	uint8_t env_itf;
} C;

static jmp_buf s_jb;
static Tlb s_tlb[2][TLB_N];
/* the code window: the bytes of the page the instructions come from, for EIP in [s_cw_lo, s_cw_lo + s_cw_n) */
static const uint8_t *s_cw;
static uint32_t s_cw_lo, s_cw_n;
static const uint8_t *s_cw_page;	/* the page it is in (NULL: none) */
static uint32_t s_cw_plin;		/* and that page's linear address */
static inline void cw_drop(void) { s_cw_n = 0; s_cw_page = NULL; }
/* the window onto s_cw_page for the CS of now: the EIPs inside the limit that reach the page */
static void cw_set(void)
{
	const uint32_t base = C.s[CS].base, lim = C.s[CS].limit;
	uint32_t lo = s_cw_plin - base, pg = 0, n;

	if (lo > lim) {			/* the page begins before offset 0 (or lies past the limit) */
		pg = base - s_cw_plin;
		if (pg >= 0x1000u) {
			s_cw_n = 0;
			return;
		}
		lo = 0;
	}
	n = 0x1000u - pg;
	if (lim - lo < n - 1) n = lim - lo + 1;
	if (lo + (n - 1) < lo) n = 0u - lo;	/* not past offset FFFFFFFFh */
	s_cw = s_cw_page + pg;
	s_cw_lo = lo;
	s_cw_n = n;
}
static uint8_t s_parity[256];

/* ======================================================================== exceptions */
static int s_exc_vec, s_exc_err;	/* the fault in flight; err -1: none */
static int s_tsmode;			/* loading a task's segments: their #GP faults are #TS */

static void __attribute__((noreturn)) ex(int vec, int err)
{
	if (s_tsmode && vec == 13) vec = 10;
	s_exc_vec = vec;
	s_exc_err = err;
	longjmp(s_jb, 1);
}
#define GP(e)	ex(13, (int)((e) & 0xfffc))
#define SSF(e)	ex(12, (int)((e) & 0xfffc))
#define NP(e)	ex(11, (int)((e) & 0xfffc))
#define TS(e)	ex(10, (int)((e) & 0xfffc))
#define UD()	ex(6, -1)

static inline int pm(void) { return (C.cr0 & CR0_PE) != 0; }
static inline int v86(void) { return (C.fl & F_VM) != 0; }
static inline unsigned iopl(void) { return (C.fl >> 12) & 3u; }
static inline int ss32(void) { return (C.s[SS].attr & 0x4000) != 0; }
static inline int user(void) { return C.cpl == 3; }

/* ======================================================================== physical memory */
static inline uint32_t a20(uint32_t pa) { return (g_cpu.addr_mask & 0x100000u) ? pa : (pa & ~0x100000u); }

/* the page at pa when it is plain RAM (for writes: RAM that takes writes), else NULL */
static uint8_t *host_page(uint32_t pa, int w)
{
	if (pa < 0xa0000u) return (uint8_t *)mem + pa;
	if (pa >= 0xc0000u && pa < 0xd0000u) return (uint8_t *)mem + pa;
	if (!w && pa >= 0xe8000u && pa < 0xf8000u) return (uint8_t *)mem + pa;
	if (!w && pa >= 0xf8000u && pa < 0x100000u) return (uint8_t *)mem + pa + (g_cpu.itf_rom ? 0x100000u : 0);
	if (pa >= 0x100000u && pa < HIMEM_END) return (uint8_t *)mem + pa;
	if (g_cpu.ext) {
		if (pa >= HIMEM_END && pa + 0x1000u <= g_cpu.ext_end16) return g_cpu.ext + (pa - 0x100000u);
		if (pa >= 0x1000000u) {
			const uint32_t i = pa - 0x1000000u + (g_cpu.ext_end16 - 0x100000u);
			if (g_cpu.ext_end16 == 0xf00000u && i + 0x1000u <= g_cpu.ext_size) return g_cpu.ext + i;
		}
	}
	return NULL;
}

/* above 16MB: the top of the 4GB space mirrors the ROM (the CPU starts at FFFFFFF0h); nothing else is there */
static uint8_t dev_rd8(uint32_t pa)
{
	if (pa < 0x1000000u) return (uint8_t)bus_rd8(pa);
	if (pa >= 0xffe00000u) return (uint8_t)bus_rd8(0xf00000u | (pa & 0xfffffu));	/* A20 off too */
	return 0xff;
}
static void dev_wr8(uint32_t pa, uint8_t v)
{
	if (pa < 0x1000000u) bus_wr8(pa, v);
}
static uint32_t dev_rd(uint32_t pa, int sz)
{
	if (sz == 1) return dev_rd8(pa);
	if (pa < 0x1000000u && !(pa & 1)) {
		if (sz == 2) return bus_rd16(pa);
		return bus_rd16(pa) | ((uint32_t)bus_rd16(pa + 2) << 16);
	}
	{
		uint32_t v = 0;
		int i;

		for (i = 0; i < sz; i++) v |= (uint32_t)dev_rd8(pa + (uint32_t)i) << (8 * i);
		return v;
	}
}
static void dev_wr(uint32_t pa, int sz, uint32_t v)
{
	if (sz == 1) { dev_wr8(pa, (uint8_t)v); return; }
	if (pa < 0x1000000u && !(pa & 1)) {
		bus_wr16(pa, (REG16)v);
		if (sz == 4) bus_wr16(pa + 2, (REG16)(v >> 16));
		return;
	}
	{
		int i;

		for (i = 0; i < sz; i++) dev_wr8(pa + (uint32_t)i, (uint8_t)(v >> (8 * i)));
	}
}
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
static inline uint32_t host_rd(const uint8_t *p, int sz)
{
	if (sz == 1) return p[0];
	if (sz == 2) { uint16_t v; memcpy(&v, p, 2); return v; }
	{ uint32_t v; memcpy(&v, p, 4); return v; }
}
static inline void host_wr(uint8_t *p, int sz, uint32_t v)
{
	if (sz == 1) p[0] = (uint8_t)v;
	else if (sz == 2) { const uint16_t w = (uint16_t)v; memcpy(p, &w, 2); }
	else memcpy(p, &v, 4);
}
#else
static inline uint32_t host_rd(const uint8_t *p, int sz)
{
	if (sz == 1) return p[0];
	if (sz == 2) return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void host_wr(uint8_t *p, int sz, uint32_t v)
{
	p[0] = (uint8_t)v;
	if (sz >= 2) p[1] = (uint8_t)(v >> 8);
	if (sz == 4) { p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
}
#endif
static uint32_t phys_rd32(uint32_t pa)
{
	uint8_t *h = host_page(pa & ~0xfffu, 0);

	return h ? host_rd(h + (pa & 0xfff), 4) : dev_rd(pa, 4);
}
static void phys_wr32(uint32_t pa, uint32_t v)
{
	uint8_t *h = host_page(pa & ~0xfffu, 1);

	if (h) host_wr(h + (pa & 0xfff), 4, v);
	else dev_wr(pa, 4, v);
}

/* ======================================================================== paging */
void i386_tlb_flush(void)
{
	memset(s_tlb, 0, sizeof(s_tlb));
	cw_drop();
	C.env_mask = g_cpu.addr_mask;
	C.env_itf = g_cpu.itf_rom;
}

static void __attribute__((noreturn)) page_fault(uint32_t lin, int present, int w, int u)
{
	C.cr2 = lin;
	ex(14, (present ? 1 : 0) | (w ? 2 : 0) | (u ? 4 : 0));
}

static const Tlb *xlate(uint32_t lin, int w, int u)
{
	const uint32_t tag = (lin & ~0xfffu) | ((uint32_t)u << 1) | 1u;
	Tlb *e = &s_tlb[w][(lin >> 12) & (TLB_N - 1)];
	uint32_t pa;

	if (e->tag == tag) return e;
	if (C.cr0 & CR0_PG) {
		const uint32_t pde_a = a20((C.cr3 & 0xfffff000u) | ((lin >> 20) & 0xffcu));
		const uint32_t pde = phys_rd32(pde_a);
		uint32_t pte_a, pte;

		if (!(pde & 1)) page_fault(lin, 0, w, u);
		pte_a = a20((pde & 0xfffff000u) | ((lin >> 10) & 0xffcu));
		pte = phys_rd32(pte_a);
		if (!(pte & 1)) page_fault(lin, 0, w, u);
		if (u) {
			if (!(pde & 4) || !(pte & 4)) page_fault(lin, 1, w, u);
			if (w && (!(pde & 2) || !(pte & 2))) page_fault(lin, 1, w, u);
		}
		else if (w && (C.cr0 & CR0_WP) && (!(pde & 2) || !(pte & 2))) page_fault(lin, 1, w, u);
		if (!(pde & 0x20)) phys_wr32(pde_a, pde | 0x20);
		if (!(pte & 0x20) || (w && !(pte & 0x40))) phys_wr32(pte_a, pte | 0x20 | (w ? 0x40 : 0));
		pa = pte & 0xfffff000u;
	}
	else pa = lin & 0xfffff000u;
	pa = a20(pa);
	e->tag = tag;
	e->pbase = pa;
	e->host = host_page(pa, w);
	return e;
}

/* linear memory; sys: a system access (tables, TSS) is a supervisor one whatever the CPL */
static uint32_t lin_rd(uint32_t lin, int sz, int u)
{
	if ((lin & 0xfff) + (uint32_t)sz <= 0x1000u) {
		const Tlb *t = xlate(lin, 0, u);

		return t->host ? host_rd(t->host + (lin & 0xfff), sz) : dev_rd(t->pbase | (lin & 0xfff), sz);
	}
	{
		uint32_t v = 0;
		int i;

		(void)xlate(lin, 0, u);
		(void)xlate(lin + (uint32_t)sz - 1, 0, u);
		for (i = 0; i < sz; i++) v |= lin_rd(lin + (uint32_t)i, 1, u) << (8 * i);
		return v;
	}
}
static void lin_wr(uint32_t lin, int sz, uint32_t v, int u)
{
	if (s_watch != 0xffffffffu && lin <= s_watch + 3 && lin + (uint32_t)sz > s_watch)
		fprintf(stderr, "write %08x <- %0*x (%d) at %04x:%08x\n", lin, sz * 2, v, sz, C.s[1].sel, C.eip0);
	if ((lin & 0xfff) + (uint32_t)sz <= 0x1000u) {
		const Tlb *t = xlate(lin, 1, u);

		if (t->host) host_wr(t->host + (lin & 0xfff), sz, v);
		else dev_wr(t->pbase | (lin & 0xfff), sz, v);
		return;
	}
	{
		int i;

		(void)xlate(lin, 1, u);
		(void)xlate(lin + (uint32_t)sz - 1, 1, u);
		for (i = 0; i < sz; i++) lin_wr(lin + (uint32_t)i, 1, v >> (8 * i), u);
	}
}
/* both ends of a linear range translated for writing: what follows cannot fault */
static void lin_wcheck(uint32_t lin, uint32_t n, int u)
{
	(void)xlate(lin, 1, u);
	if (n > 1) (void)xlate(lin + n - 1, 1, u);
	if (n > 0x1000u) {
		uint32_t a;

		for (a = (lin & ~0xfffu) + 0x1000u; a < lin + n - 1; a += 0x1000u) (void)xlate(a, 1, u);
	}
}

/* ======================================================================== segments */
static void seg_ranges(Seg *s)
{
	const uint16_t a = s->attr;

	if (!(a & 0x80) || !(a & 0x10)) {		/* not present / a system segment: no data access */
		s->rd = s->wr = 0;
		s->lo = 1;
		s->hi = 0;
		return;
	}
	if (a & 0x08) {				/* code */
		s->rd = (a & 2) ? 1 : 0;
		s->wr = 0;
		s->lo = 0;
		s->hi = s->limit;
	}
	else {
		s->rd = 1;
		s->wr = (a & 2) ? 1 : 0;
		if (a & 4) {			/* expand-down */
			s->lo = s->limit + 1;
			s->hi = (a & 0x4000) ? 0xffffffffu : 0xffffu;
		}
		else {
			s->lo = 0;
			s->hi = s->limit;
		}
	}
}
static void seg_from_desc(Seg *s, uint16_t sel, uint32_t lo, uint32_t hi)
{
	uint32_t lim = (lo & 0xffffu) | (hi & 0xf0000u);

	if (hi & 0x800000u) lim = (lim << 12) | 0xfffu;
	s->sel = sel;
	s->base = (lo >> 16) | ((hi & 0xffu) << 16) | (hi & 0xff000000u);
	s->limit = lim;
	s->attr = (uint16_t)((hi >> 8) & 0xf0ffu);
	seg_ranges(s);
}
static void seg_null(Seg *s, uint16_t sel)
{
	s->sel = sel;
	s->attr = 0;
	s->base = 0;
	s->limit = 0;
	seg_ranges(s);
}
/* CS moved in real mode or V86 (the CPL stays): the code window keeps its page, at the EIPs that reach it now */
static void cw_rebase(void)
{
	if (s_cw_page) cw_set();
	else s_cw_n = 0;
}
/* real mode and V86: the base follows the selector; real mode keeps the cached limit and rights */
static void seg_real(int i, uint16_t sel)
{
	Seg *s = &C.s[i];

	s->sel = sel;
	s->base = (uint32_t)sel << 4;
	if (v86()) {
		s->limit = 0xffff;
		s->attr = (i == CS) ? 0xfb : 0xf3;
		s->lo = 0;
		s->hi = 0xffff;
	}
	s->rd = s->wr = 1;
	if (i == CS) cw_rebase();
}

/* a data access: the offset and the rights checked, the linear address returned */
static uint32_t laddr(int sg, uint32_t off, int sz, int w)
{
	const Seg *s = &C.s[sg];
	const uint32_t last = off + (uint32_t)sz - 1;

	if ((w ? !s->wr : !s->rd) || off < s->lo || last > s->hi || last < off) {
		if (sg == SS) SSF(0);
		GP(0);
	}
	return s->base + off;
}
/* data access: the common case (the rights and the limit fine, a TLB hit on plain RAM) inline */
static inline uint32_t rdm(int sg, uint32_t off, int sz)
{
	const Seg *s = &C.s[sg];
	const uint32_t last = off + (uint32_t)sz - 1;

	if (__builtin_expect(s->rd && off >= s->lo && last <= s->hi && last >= off, 1)) {
		const uint32_t lin = s->base + off;

		if (__builtin_expect((lin & 0xfff) <= 0x1000u - (uint32_t)sz, 1)) {
			const Tlb *e = &s_tlb[0][(lin >> 12) & (TLB_N - 1)];

			if (e->tag == ((lin & ~0xfffu) | ((uint32_t)user() << 1) | 1u) && e->host) return host_rd(e->host + (lin & 0xfff), sz);
		}
		return lin_rd(lin, sz, user());
	}
	return lin_rd(laddr(sg, off, sz, 0), sz, user());
}
static inline void wrm(int sg, uint32_t off, int sz, uint32_t v)
{
	const Seg *s = &C.s[sg];
	const uint32_t last = off + (uint32_t)sz - 1;

	if (__builtin_expect(s->wr && off >= s->lo && last <= s->hi && last >= off && s_watch == 0xffffffffu, 1)) {
		const uint32_t lin = s->base + off;

		if (__builtin_expect((lin & 0xfff) <= 0x1000u - (uint32_t)sz, 1)) {
			const Tlb *e = &s_tlb[1][(lin >> 12) & (TLB_N - 1)];

			if (e->tag == ((lin & ~0xfffu) | ((uint32_t)user() << 1) | 1u) && e->host) { host_wr(e->host + (lin & 0xfff), sz, v); return; }
		}
		lin_wr(lin, sz, v, user());
		return;
	}
	lin_wr(laddr(sg, off, sz, 1), sz, v, user());
}
static void wcheck(int sg, uint32_t off, uint32_t n) { lin_wcheck(laddr(sg, off, (int)n, 1), n, user()); }

/* descriptor tables */
static int desc_addr(uint16_t sel, uint32_t *at)
{
	const uint32_t i = sel & ~7u;

	if (sel & 4) {
		if (!(C.ldt.attr & 0x80) || i + 7 > C.ldt.limit) return 0;
		*at = C.ldt.base + i;
	}
	else {
		if (i + 7 > C.gdt_lim) return 0;
		*at = C.gdt_base + i;
	}
	return 1;
}
static int desc_read(uint16_t sel, uint32_t *lo, uint32_t *hi)
{
	uint32_t at;

	if (!desc_addr(sel, &at)) return 0;
	*lo = lin_rd(at, 4, 0);
	*hi = lin_rd(at + 4, 4, 0);
	return 1;
}
static void desc_set_bits(uint16_t sel, uint32_t hi, uint32_t bits)
{
	uint32_t at;

	if ((hi & bits) != bits && desc_addr(sel, &at)) lin_wr(at + 5, 1, ((hi | bits) >> 8) & 0xff, 0);
}
static void desc_clear_bits(uint16_t sel, uint32_t hi, uint32_t bits)
{
	uint32_t at;

	if ((hi & bits) && desc_addr(sel, &at)) lin_wr(at + 5, 1, ((hi & ~bits) >> 8) & 0xff, 0);
}
#define D_DPL(hi)	(((hi) >> 13) & 3u)
#define D_P(hi)		((hi) & 0x8000u)
#define D_S(hi)		((hi) & 0x1000u)
#define D_CODE(hi)	(((hi) & 0x1800u) == 0x1800u)
#define D_CONF(hi)	(((hi) & 0x1c00u) == 0x1c00u)
#define D_TYPE(hi)	(((hi) >> 8) & 0x1fu)	/* S and the type */

static void set_cpl(unsigned cpl)
{
	C.cpl = (uint8_t)cpl;
	cw_drop();
}

/* DS, ES, FS, GS or SS from a selector, with every protected-mode check */
static void load_seg(int i, uint16_t sel)
{
	uint32_t lo, hi;

	if (!pm() || v86()) {
		seg_real(i, sel);
		if (i == SS) C.inhibit = 1;
		return;
	}
	if (i == SS) {
		if (!(sel & ~3u)) GP(0);
		if ((sel & 3u) != C.cpl || !desc_read(sel, &lo, &hi)) GP(sel);
		if (!D_S(hi) || (hi & 0x0a00u) != 0x0200u || D_DPL(hi) != C.cpl) GP(sel);	/* writable data */
		if (!D_P(hi)) SSF(sel);
		desc_set_bits(sel, hi, 0x100);
		seg_from_desc(&C.s[SS], sel, lo, hi | 0x100);
		C.inhibit = 1;
		return;
	}
	if (!(sel & ~3u)) {
		seg_null(&C.s[i], sel);
		return;
	}
	if (!desc_read(sel, &lo, &hi)) GP(sel);
	if (!D_S(hi) || (D_CODE(hi) && !(hi & 0x200u))) GP(sel);		/* data, or readable code */
	if (!D_CONF(hi) && ((sel & 3u) > D_DPL(hi) || C.cpl > D_DPL(hi))) GP(sel);
	if (!D_P(hi)) NP(sel);
	desc_set_bits(sel, hi, 0x100);
	seg_from_desc(&C.s[i], sel, lo, hi | 0x100);
}
static void load_cs_desc(uint16_t sel, uint32_t lo, uint32_t hi, unsigned cpl)
{
	desc_set_bits(sel, hi, 0x100);
	seg_from_desc(&C.s[CS], (uint16_t)((sel & ~3u) | cpl), lo, hi | 0x100);
	set_cpl(cpl);
}
/* after a return to an outer level: data segments the new level may not use become null */
static void scrub_segs(void)
{
	static const int list[4] = { ES, DS, FS, GS };
	int k;

	for (k = 0; k < 4; k++) {
		Seg *s = &C.s[list[k]];
		const unsigned dpl = (s->attr >> 5) & 3u;

		if ((s->attr & 0x10) && !((s->attr & 0x0c) == 0x0c) && dpl < C.cpl) seg_null(s, 0);
	}
}

/* ======================================================================== stack */
static inline uint32_t sp_val(void) { return ss32() ? C.r[ESP] : (C.r[ESP] & 0xffffu); }
static inline void sp_set(uint32_t v)
{
	if (ss32()) C.r[ESP] = v;
	else C.r[ESP] = (C.r[ESP] & 0xffff0000u) | (v & 0xffffu);
}
static inline uint32_t sp_add(uint32_t sp, int32_t d) { return ss32() ? sp + (uint32_t)d : ((sp + (uint32_t)d) & 0xffffu); }
static void push(uint32_t v, int sz)
{
	const uint32_t sp = sp_add(sp_val(), -sz);

	wrm(SS, sp, sz, v);
	sp_set(sp);
}
static uint32_t pop(int sz)
{
	const uint32_t sp = sp_val(), v = rdm(SS, sp, sz);

	sp_set(sp_add(sp, sz));
	return v;
}
/* the value n bytes above the top of the stack, without popping */
static uint32_t peek(uint32_t n, int sz) { return rdm(SS, sp_add(sp_val(), (int32_t)n), sz); }

#include "i386_sys.inc"
#include "i386_ops.inc"

/* ======================================================================== the machine's side */
void i386_reset(int cold)
{
	int i;

	(void)cold;
	memset(&C, 0, sizeof(C));
	if (getenv("PC98_I386_MODEL")) g_i386_model = atoi(getenv("PC98_I386_MODEL"));	/* debugging: 4 = i486 */
	C.model = (uint8_t)(g_i386_model == 4 ? 4 : 3);
	C.fl = 2;
	C.eip = 0xfff0;
	for (i = 0; i < 6; i++) {
		C.s[i].sel = 0;
		C.s[i].base = 0;
		C.s[i].limit = 0xffff;
		C.s[i].attr = 0x93;
		seg_ranges(&C.s[i]);
		C.s[i].rd = C.s[i].wr = 1;
	}
	C.s[CS].sel = 0xf000;
	C.s[CS].base = 0xffff0000u;
	C.s[CS].attr = 0x9b;
	seg_ranges(&C.s[CS]);
	C.s[CS].rd = C.s[CS].wr = 1;
	C.ldt.attr = 0x82;
	C.ldt.limit = 0xffff;
	C.tr.attr = 0x8b;
	C.tr.limit = 0xffff;
	C.idt_lim = 0x3ff;
	C.gdt_lim = 0xffff;
	C.cr0 = (C.model == 4) ? 0x60000010u : 0;
	C.dr[6] = 0xffff0ff0u;
	C.dr[7] = 0x00000400u;
	C.r[EDX] = (C.model == 4) ? 0x0402u : 0x0308u;	/* the component and revision, as the CPU leaves them */
	C.irq = -1;
	for (i = 0; i < 256; i++) {
		unsigned b = (unsigned)i, p = 1;

		while (b) { p ^= b & 1u; b >>= 1; }
		s_parity[i] = (uint8_t)(p ? F_PF : 0);
	}
	i386_tlb_flush();
}

/* ---- real mode handed over (cpuadapt.c) ---- */
int i386_get_real(I386Real *s)
{
	int i;

	if ((C.cr0 & (CR0_PE | CR0_PG)) || (C.fl & F_VM) || C.eip > 0xffffu || C.inhibit || C.irq >= 0 || C.depth || C.cpl) return 0;
	for (i = 0; i < 6; i++) {
		const Seg *g = &C.s[i];

		if (g->base != (uint32_t)g->sel << 4 || g->limit != 0xffffu || (g->attr & 0xc000u) || (g->attr & 0x90u) != 0x90u ||
		    (g->attr & 0x0cu) == 0x04u || !g->rd || !g->wr) return 0;
	}
	memcpy(s->r, C.r, sizeof(s->r));
	s->eip = C.eip;
	s->fl = C.fl;
	s->cr0 = C.cr0;
	for (i = 0; i < 6; i++) {
		s->sel[i] = C.s[i].sel;
		s->base[i] = C.s[i].base;
		s->limit[i] = 0xffffu;
		s->access[i] = (uint8_t)C.s[i].attr;
	}
	s->gdt_base = C.gdt_base; s->idt_base = C.idt_base;
	s->gdt_lim = C.gdt_lim; s->idt_lim = C.idt_lim;
	s->halted = C.halted;
	return 1;
}
void i386_put_real(const I386Real *s)
{
	int i;

	memcpy(C.r, s->r, sizeof(C.r));
	C.eip = s->eip;
	C.fl = s->fl | 2u;
	C.cr0 = s->cr0;
	for (i = 0; i < 6; i++) {
		Seg *g = &C.s[i];

		g->sel = s->sel[i];
		g->base = s->base[i];
		g->limit = s->limit[i];
		g->attr = s->access[i];
		seg_ranges(g);
		g->rd = g->wr = 1;
	}
	C.gdt_base = s->gdt_base; C.idt_base = s->idt_base;
	C.gdt_lim = s->gdt_lim; C.idt_lim = s->idt_lim;
	C.cpl = 0;
	C.halted = s->halted;
	C.inhibit = 0;
	C.irq = -1;
	C.depth = 0;
	i386_tlb_flush();
}

void i386_interrupt(unsigned vector)
{
	C.irq = (int)(vector & 0xffu);
}

unsigned i386_is_ei(void) { return (C.fl & F_IF) && C.irq < 0; }
unsigned i386_ax(void) { return C.r[EAX] & 0xffffu; }
unsigned i386_msw(void) { return C.cr0 & 0xffffu; }

void i386_mirror(CpuRegCopy *r, Cpu386Copy *x)
{
	unsigned i;

	r->ax = (UINT16)C.r[EAX]; r->cx = (UINT16)C.r[ECX]; r->dx = (UINT16)C.r[EDX]; r->bx = (UINT16)C.r[EBX];
	r->sp = (UINT16)C.r[ESP]; r->bp = (UINT16)C.r[EBP]; r->si = (UINT16)C.r[ESI]; r->di = (UINT16)C.r[EDI];
	r->es = C.s[ES].sel; r->cs = C.s[CS].sel; r->ss = C.s[SS].sel; r->ds = C.s[DS].sel;
	r->es_base = C.s[ES].base; r->cs_base = C.s[CS].base; r->ss_base = C.s[SS].base; r->ds_base = C.s[DS].base;
	r->ip = (UINT16)C.eip;
	r->flags = (UINT16)C.fl;
	r->msw = (UINT16)C.cr0;
	for (i = 0; i < 8; i++) x->hi[i] = (UINT16)(C.r[i] >> 16);
	x->fs = C.s[FS].sel; x->fs_base = C.s[FS].base;
	x->gs = C.s[GS].sel; x->gs_base = C.s[GS].base;
	x->flags_hi = (UINT16)(C.fl >> 16);
}

/* ---- state save / load ---- */
#include <stateint.h>
void i386_state(SsCtx *c)
{
	struct {
		uint32_t r[8], eip, fl;
		Seg s[6], ldt, tr;
		uint32_t gdt_base, idt_base;
		uint16_t gdt_lim, idt_lim;
		uint32_t cr0, cr2, cr3, dr[8];
		uint8_t cpl, halted, inhibit, model;
		int irq;
	} a;

	memset(&a, 0, sizeof(a));
	if (!ss_loading(c)) {
		memcpy(a.r, C.r, sizeof(a.r)); a.eip = C.eip; a.fl = C.fl;
		memcpy(a.s, C.s, sizeof(a.s)); a.ldt = C.ldt; a.tr = C.tr;
		a.gdt_base = C.gdt_base; a.idt_base = C.idt_base; a.gdt_lim = C.gdt_lim; a.idt_lim = C.idt_lim;
		a.cr0 = C.cr0; a.cr2 = C.cr2; a.cr3 = C.cr3; memcpy(a.dr, C.dr, sizeof(a.dr));
		a.cpl = C.cpl; a.halted = C.halted; a.inhibit = C.inhibit; a.model = C.model; a.irq = C.irq;
	}
	ss_blk(c, "I386", &a, sizeof(a));
	if (ss_loading(c)) {
		memcpy(C.r, a.r, sizeof(a.r)); C.eip = a.eip; C.fl = a.fl;
		memcpy(C.s, a.s, sizeof(a.s)); C.ldt = a.ldt; C.tr = a.tr;
		C.gdt_base = a.gdt_base; C.idt_base = a.idt_base; C.gdt_lim = a.gdt_lim; C.idt_lim = a.idt_lim;
		C.cr0 = a.cr0; C.cr2 = a.cr2; C.cr3 = a.cr3; memcpy(C.dr, a.dr, sizeof(a.dr));
		C.cpl = a.cpl; C.halted = a.halted; C.inhibit = a.inhibit; C.model = a.model; C.irq = a.irq;
		C.depth = 0;
		i386_tlb_flush();
	}
}
