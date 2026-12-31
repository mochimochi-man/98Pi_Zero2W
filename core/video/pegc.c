/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * pegc.c - the PC-9821's 256-colour graphics (PEGC).
 *
 * Mode flip-flop 2 (port 6Ah, bits 6-1 the address and bit 0 the value, as the other flip-flops of the port):
 *   21h / 20h   the 256-colour mode on / off (the 512 KB extended graphics VRAM is shown instead of the planes)
 *   69h / 68h   one screen of 480 lines / two screens of 400 lines (256 KB each)
 * In the 256-colour mode
 *   A8000h-AFFFFh, B0000h-B7FFFh   two 32 KB windows onto the VRAM, each at the bank (32 KB units) of E0004h / E0006h
 *   E0000h-E7FFFh                  the PEGC's registers in place of the fourth graphics plane:
 *                                    E0004h, E0006h  the banks of the two windows (bits 3-0)
 *                                    E0100h bit 0    0: packed pixels (a byte a dot), 1: plane access
 *                                    E0102h bit 0    the VRAM also at F00000h-F7FFFFh (and FFF00000h-FFF7FFFFh)
 *   A8h        palette number 0-255; AAh green, ACh red, AEh blue: 8 bits each, written and read back
 *   A4h / A6h  in the two-screen mode: the half shown / the half the drawing goes to
 *   9A8h       bit 0: the 31 kHz (480-line) horizontal frequency
 *                                    E0104h-E0118h, E0120h-  the plane access (below, at plane_rd8)
 *
 * Sources: NEC, "PC-9800 Technical Data Book HARDWARE" (1993) 7.5 for the VRAM, the windows and the palette; the
 * register list of satotomi.com SL9821 "技術的なはなし PEGC" for the registers, the ROP and 6Ah 21h/68h/69h. */
#include <compiler.h>
#include <cpulink.h>
#include <pc98.h>
#include <io.h>
#include "viewint.h"

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#else
#ifndef EXT_RAM_BSS_ATTR
#define EXT_RAM_BSS_ATTR
#endif
#endif

Pegc g_pegc;
EXT_RAM_BSS_ATTR UINT8 g_vram256[PEGC_VRAM] __attribute__((aligned(16)));
static UINT8 s_dirty[PEGC_VRAM >> 10];		/* a 1 KB block of the VRAM changed since it was last drawn */
static UINT8 s_changed;
static UINT16 s_pal565[256];

/* ---- the VRAM ---- */
static inline void vw8(UINT32 off, UINT8 v)
{
	off &= PEGC_VRAM - 1;
	if (g_vram256[off] != v) {
		g_vram256[off] = v;
		s_dirty[off >> 10] = 1;
		s_changed = 1;
	}
}
static inline UINT32 bank_off(UINT32 a)
{
	const UINT w = (a >= 0xb0000u) ? 1 : 0;

	return ((UINT32)(g_pegc.bank[w] & 15u) << 15) | (a & 0x7fffu);
}

/* ---- the plane access (E0100h bit 0 = 1) ----
 * A8000h-B7FFFh is then a bit a dot over the VRAM: the byte at offset n holds dots 8n (bit 7) to 8n + 7 (bit 0), from
 * the first dot of the 256 KB half that A6h selects in the two-screen mode (from the start of the VRAM in the
 * one-screen mode). A write takes each dot whose CPU bit and E010Ch mask bit allow it through the ROP of E0108h, a
 * plane (a bit of the dot's colour) at a time; E0104h bit n set keeps plane n as it was. A read latches the dots it
 * covers (the source of the next writes while E0108h bit 8 is 0) and returns, with E010Ah bit 0 set, a 1 for each dot
 * whose enabled planes equal PALETTE1 (E0114h).
 * One transfer is 16 dots, 32 when the length (E0110h) is 31 or more: the dot's place in it picks its pattern colour,
 * latch and mask bit. The shifter (E0112h) is not modelled: the source goes straight through. */
static inline UINT plane_reg16(UINT o) { return (UINT)g_pegc.reg[o] | ((UINT)g_pegc.reg[o + 1] << 8); }
static inline UINT plane_span(void) { return ((plane_reg16(0x110) & 0xfffu) >= 31u) ? 3u : 1u; }
static inline UINT32 plane_dot(UINT32 a)
{
	UINT32 d = (a - 0xa8000u) << 3;

	if (!g_pegc.one_screen && (g_vid.access_page & 1)) d += PEGC_VRAM / 2;
	return d & (PEGC_VRAM - 1);
}
static REG8 plane_rd8(UINT32 a)
{
	const UINT32 d = plane_dot(a);
	const UINT i0 = (UINT)(a & plane_span()) << 3;
	const UINT rop = plane_reg16(0x108);
	const UINT8 keep = g_pegc.reg[0x104];
	const UINT8 c1 = g_pegc.reg[0x114];
	UINT j, r = 0;

	for (j = 0; j < 8; j++) {
		const UINT8 v = g_vram256[d + j];

		g_pegc.latch[i0 + j] = v;
		if (rop & 0x2000u) g_pegc.pat[i0 + j] = v;
		if (!((v ^ c1) & (UINT8)~keep)) r |= 0x80u >> j;
	}
	return (REG8)((g_pegc.reg[0x10a] & 1u) ? r : 0);
}
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
/* The 8 dots of a plane byte at once: dot j is byte j of a 64-bit word (VRAM, latch and pattern all hold dot j at
 * offset j). s_bits[v]: byte j = FFh when bit 7-j of v is set. Same results as the dot loop below. */
static UINT64 s_bits[256];
static void plane_bits_init(void)
{
	UINT v, j;

	for (v = 0; v < 256; v++) {
		UINT64 x = 0;
		for (j = 0; j < 8; j++) if (v & (0x80u >> j)) x |= (UINT64)0xffu << (8 * j);
		s_bits[v] = x;
	}
}
#define PLANE_WIDE 1
#else
#define PLANE_WIDE 0
#endif
static void plane_wr8(UINT32 a, UINT8 data)
{
	const UINT32 d = plane_dot(a);
	const UINT span = plane_span();
	const UINT i0 = (UINT)(a & span) << 3;
	const UINT8 m = g_pegc.reg[0x10c + (a & span)];
	const UINT rop = plane_reg16(0x108);
	const UINT8 keep = g_pegc.reg[0x104];
	const UINT8 c1 = g_pegc.reg[0x114], c2 = g_pegc.reg[0x118];
	UINT j;

#if PLANE_WIDE
	{
		const UINT64 one = 0x0101010101010101ull, K = one * keep;
		UINT64 M, dst, s, r, out;

		if (__builtin_expect(!s_bits[0x80], 0)) plane_bits_init();
		M = s_bits[m];
		if (!M) return;
		memcpy(&dst, &g_vram256[d], 8);
		if (rop & 0x100u) s = s_bits[data];
		else memcpy(&s, &g_pegc.latch[i0], 8);
		if (!(rop & 0x1000u)) r = s;
		else {
			UINT64 p;
			switch ((rop >> 10) & 3u) {
			case 0: memcpy(&p, &g_pegc.pat[i0], 8); break;
			case 1: p = one * c2; break;
			case 2: p = one * c1; break;
			default: p = (s & (one * c1)) | (~s & (one * c2)); break;
			}
			r = 0;
			if (rop & 0x80u) r |= s & dst & p;
			if (rop & 0x40u) r |= s & dst & ~p;
			if (rop & 0x20u) r |= s & ~dst & p;
			if (rop & 0x10u) r |= s & ~dst & ~p;
			if (rop & 0x08u) r |= ~s & dst & p;
			if (rop & 0x04u) r |= ~s & dst & ~p;
			if (rop & 0x02u) r |= ~s & ~dst & p;
			if (rop & 0x01u) r |= ~s & ~dst & ~p;
		}
		out = (((r & ~K) | (dst & K)) & M) | (dst & ~M);
		if (out != dst) {
			memcpy(&g_vram256[d], &out, 8);
			s_dirty[d >> 10] = 1;
			s_changed = 1;
		}
		return;
	}
#endif
	for (j = 0; j < 8; j++) {
		const UINT bit = 0x80u >> j;
		UINT8 s, p, r, dst;

		if (!(m & bit)) continue;
		dst = g_vram256[d + j];
		s = (rop & 0x100u) ? ((data & bit) ? 0xffu : 0u) : g_pegc.latch[i0 + j];
		if (!(rop & 0x1000u)) r = s;
		else {
			switch ((rop >> 10) & 3u) {
			case 0: p = g_pegc.pat[i0 + j]; break;
			case 1: p = c2; break;
			case 2: p = c1; break;
			default: p = (UINT8)((s & c1) | (~s & c2)); break;
			}
			r = 0;
			if (rop & 0x80u) r |= s & dst & p;
			if (rop & 0x40u) r |= s & dst & ~p;
			if (rop & 0x20u) r |= s & ~dst & p;
			if (rop & 0x10u) r |= s & ~dst & ~p;
			if (rop & 0x08u) r |= ~s & dst & p;
			if (rop & 0x04u) r |= ~s & dst & ~p;
			if (rop & 0x02u) r |= ~s & ~dst & p;
			if (rop & 0x01u) r |= ~s & ~dst & ~p;
		}
		vw8(d + j, (UINT8)((r & ~keep) | (dst & keep)));
	}
}

REG8 pegc_bank_rd8(UINT32 a)
{
	g_cpu.slice_left -= g_memwait_vram;
	if (a >= 0xb8000u) return 0xff;
	if (g_pegc.reg[0x100] & 1u) return plane_rd8(a);
	return g_vram256[bank_off(a)];
}
REG16 pegc_bank_rd16(UINT32 a)
{
	return (REG16)(pegc_bank_rd8(a) | (pegc_bank_rd8(a + 1) << 8));
}
void pegc_bank_wr8(UINT32 a, REG8 v)
{
	g_cpu.slice_left -= g_memwait_vram;
	if (a >= 0xb8000u) return;
	if (g_pegc.reg[0x100] & 1u) plane_wr8(a, (UINT8)v);
	else vw8(bank_off(a), (UINT8)v);
}
void pegc_bank_wr16(UINT32 a, REG16 v)
{
	pegc_bank_wr8(a, (REG8)v);
	pegc_bank_wr8(a + 1, (REG8)(v >> 8));
}

/* F00000h-F7FFFFh, while E0102h bit 0 is set */
REG8 pegc_lin_rd8(UINT32 a)
{
	g_cpu.slice_left -= g_memwait_vram;
	return g_vram256[a & (PEGC_VRAM - 1)];
}
REG16 pegc_lin_rd16(UINT32 a) { return (REG16)(pegc_lin_rd8(a) | (pegc_lin_rd8(a + 1) << 8)); }
void pegc_lin_wr8(UINT32 a, REG8 v)
{
	g_cpu.slice_left -= g_memwait_vram;
	vw8(a, (UINT8)v);
}
void pegc_lin_wr16(UINT32 a, REG16 v)
{
	pegc_lin_wr8(a, (REG8)v);
	pegc_lin_wr8(a + 1, (REG8)(v >> 8));
}

/* ---- the registers at E0000h ---- */
/* E0120h-E019Fh: the pattern register, a dword a slot. E0108h bit 15 set: slot k bits 7-0 = the colour of dot k;
 * clear: slot n (0-7) = plane n of the 32 dots, byte b bit 7 being dot 8b (the order of the CPU data). */
static UINT8 pat_rd(UINT o)
{
	const UINT k = (o - 0x120u) >> 2, b = o & 3u;
	UINT j, r = 0;

	if (g_pegc.reg[0x109] & 0x80u) return (UINT8)(b ? 0 : g_pegc.pat[k]);
	if (k >= 8) return 0;
	for (j = 0; j < 8; j++) if (g_pegc.pat[b * 8 + j] & (1u << k)) r |= 0x80u >> j;
	return (UINT8)r;
}
static void pat_wr(UINT o, UINT8 v)
{
	const UINT k = (o - 0x120u) >> 2, b = o & 3u;
	UINT j;

	if (g_pegc.reg[0x109] & 0x80u) {
		if (!b) g_pegc.pat[k] = v;
		return;
	}
	if (k >= 8) return;
	for (j = 0; j < 8; j++) {
		if (v & (0x80u >> j)) g_pegc.pat[b * 8 + j] |= (UINT8)(1u << k);
		else g_pegc.pat[b * 8 + j] &= (UINT8)~(1u << k);
	}
}
REG8 pegc_reg_rd8(UINT32 a)
{
	const UINT32 o = a & 0x7fffu;

	if (o >= 0x120u && o < 0x1a0u) return pat_rd(o);
	return (o < sizeof(g_pegc.reg)) ? g_pegc.reg[o] : 0xff;
}
REG16 pegc_reg_rd16(UINT32 a) { return (REG16)(pegc_reg_rd8(a) | (pegc_reg_rd8(a + 1) << 8)); }
void pegc_reg_wr8(UINT32 a, REG8 v)
{
	const UINT32 o = a & 0x7fffu;

	if (o >= sizeof(g_pegc.reg)) return;
	if (o >= 0x120u && o < 0x1a0u) {
		pat_wr(o, (UINT8)v);
		return;
	}
	g_pegc.reg[o] = (UINT8)v;
	switch (o) {
	case 0x004: g_pegc.bank[0] = v & 15u; break;
	case 0x006: g_pegc.bank[1] = v & 15u; break;
	case 0x102:
		g_pegc.linear = v & 1u;
		break;
	default: break;
	}
}
void pegc_reg_wr16(UINT32 a, REG16 v)
{
	pegc_reg_wr8(a, (REG8)v);
	pegc_reg_wr8(a + 1, (REG8)(v >> 8));
}

/* ---- the ports ---- */
/* 6Ah: returns 1 when the command was the PEGC's */
int pegc_mode_w(REG8 v)
{
	switch (v) {
	case 0x20: case 0x21:
		if (((v & 1) != 0) != (g_pegc.on != 0)) {
			g_pegc.on = v & 1;
			video_map_update();
			g_vreq.layout = g_vreq.palette = g_vreq.compose = 1;
			memset(s_dirty, 1, sizeof(s_dirty));
		}
		return 1;
	case 0x68: case 0x69:
		g_pegc.one_screen = v & 1;
		g_vreq.compose = 1;
		memset(s_dirty, 1, sizeof(s_dirty));
		return 1;
	default:
		return 0;
	}
}
void pegc_pal_w(UINT k, REG8 v)			/* k: 0 A8h, 1 AAh, 2 ACh, 3 AEh */
{
	if (k == 0) {
		g_pegc.pal_index = (UINT8)v;
		return;
	}
	if (g_pegc.pal[g_pegc.pal_index][k - 1] != (UINT8)v) {
		g_pegc.pal[g_pegc.pal_index][k - 1] = (UINT8)v;
		g_vreq.palette = 1;
	}
}
REG8 pegc_pal_r(UINT k)
{
	if (k == 0) return g_pegc.pal_index;
	return g_pegc.pal[g_pegc.pal_index][k - 1];
}
static void p9a8_w(UINT port, REG8 v)
{
	(void)port;
	g_pegc.khz31 = v & 1u;
}
static REG8 p9a8_r(UINT port)
{
	(void)port;
	return (REG8)(g_pegc.khz31 & 1u);
}

/* ---- the picture ---- */
static UINT16 rgb565(UINT r, UINT g, UINT b) { return (UINT16)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)); }

void pegc_palette(void)
{
	UINT i;

	for (i = 0; i < 256; i++) s_pal565[i] = rgb565(g_pegc.pal[i][1], g_pegc.pal[i][0], g_pegc.pal[i][2]);
}

/* the line of the screen at row y: its first byte in the VRAM */
static UINT32 line_start(UINT y)
{
	/* a word of the graphics GDC is 16 dots at 2.5 MHz (pitch 40 for 640 dots), 8 at 5 MHz (pitch 80); a wider pitch
	 * (a screen wider than 640 dots) counts 8 dots a word */
	const UINT32 pitch = g_ggdc.pitch ? (UINT32)g_ggdc.pitch : 40u;
	const UINT32 dpw = (pitch <= 40u) ? 16u : 8u;
	const UINT32 bpl = (pitch <= 80u) ? 640u : pitch * 8u;
	UINT32 base = (UINT32)GDC_SAD(&g_ggdc, 0) * dpw;

	if (!g_pegc.one_screen && (g_vid.disp_page & 1)) base += PEGC_VRAM / 2;
	return (base + (UINT32)y * bpl) & (PEGC_VRAM - 1);
}

/* the 256-colour graphics and the text over them into the host's picture; text value 0 lets the graphics through */
/* the blocks written since the last frame, handed to the composite (which may run on another thread) and forgotten */
void pegc_take_dirty(UINT8 *blocks)
{
	memcpy(blocks, s_dirty, sizeof(s_dirty));
	memset(s_dirty, 0, sizeof(s_dirty));
	s_changed = 0;
}

void pegc_compose(UINT8 *fb, int stride, int lines, const UINT8 *text, const UINT8 *dirty, const UINT8 *blocks, int all, const UINT16 *tpal)
{
	int y;

	for (y = 0; y < lines; y++) {
		const UINT32 s = line_start((UINT)y);
		const UINT8 *g = g_vram256 + s;
		const UINT8 *t = text ? text + (size_t)y * SURFACE_WIDTH : NULL;
		UINT16 *d = (UINT16 *)(fb + (size_t)y * stride);
		int x;

		if (!all && !dirty[y] && !blocks[s >> 10] && !blocks[((s + SURFACE_WIDTH - 1) & (PEGC_VRAM - 1)) >> 10]) continue;
		if (s + SURFACE_WIDTH <= PEGC_VRAM) {
			if (t) for (x = 0; x < SURFACE_WIDTH; x++) d[x] = t[x] ? tpal[t[x]] : s_pal565[g[x]];
			else for (x = 0; x < SURFACE_WIDTH; x++) d[x] = s_pal565[g[x]];
		}
		else {
			for (x = 0; x < SURFACE_WIDTH; x++) {
				const UINT8 c = g_vram256[(s + (UINT32)x) & (PEGC_VRAM - 1)];

				d[x] = (t && t[x]) ? tpal[t[x]] : s_pal565[c];
			}
		}
	}
}
int pegc_changed(void) { return s_changed; }

/* ---- reset ---- */
void pegc_reset(const struct Pc98Settings *cfg)
{
	UINT i;

	(void)cfg;
	memset(&g_pegc, 0, sizeof(g_pegc));
	memset(g_vram256, 0, sizeof(g_vram256));
	memset(s_dirty, 1, sizeof(s_dirty));
	for (i = 0; i < 256; i++) {		/* a start: the 16 colours of the planes, then a grey ramp */
		g_pegc.pal[i][0] = g_pegc.pal[i][1] = g_pegc.pal[i][2] = (UINT8)i;
	}
	pegc_palette();
}
void pegc_bind(void)
{
	io_port(0x9a8, p9a8_w, p9a8_r);
}

/* ---- state save / load (state.c) ---- */
#include <stateint.h>
void pegc_state(SsCtx *c)
{
	SS_VAR(c, "PEGs", g_pegc);
	ss_blk(c, "PEGv", g_vram256, sizeof(g_vram256));
	if (ss_loading(c)) {
		memset(s_dirty, 1, sizeof(s_dirty));
		pegc_palette();
	}
}
