/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * i386_sys.inc - included by i386.c: interrupts and exceptions, far transfers through gates, task switches,
 * IRET, the I/O permission check and the flag rules of POPF / IRET. */

static inline uint32_t fl_valid(void) { return C.model == 4 ? 0x77fd5u : 0x37fd5u; }

/* the flags an image may change: what this level is allowed to change */
static void flags_write(uint32_t v, uint32_t may)
{
	const uint32_t if0 = C.fl & F_IF;

	C.fl = (((C.fl & ~may) | (v & may)) & fl_valid()) | 2u;
	if (!if0 && (C.fl & F_IF) && pic_pending()) ev_cut_slice();	/* interrupts on with one waiting: the PIC is asked soon */
}

/* ---- a segment given by value (a stack not loaded yet) ---- */
static uint32_t laddr_s(const Seg *s, uint32_t off, int sz, int vec)
{
	const uint32_t last = off + (uint32_t)sz - 1;

	if (!s->wr || off < s->lo || last > s->hi || last < off) ex(vec, 0);
	return s->base + off;
}
static inline uint32_t sp_add_s(const Seg *s, uint32_t sp, int32_t d)
{
	return (s->attr & 0x4000) ? sp + (uint32_t)d : ((sp + (uint32_t)d) & 0xffffu);
}

/* the stack of level n from the current TSS */
static void tss_stack(unsigned n, uint16_t *ss, uint32_t *esp, int ext)
{
	if ((C.tr.attr & 0x0f) == 0x09 || (C.tr.attr & 0x0f) == 0x0b) {
		if (8 + 8 * n + 1 > C.tr.limit) ex(10, (int)((C.tr.sel & 0xfffc) | (unsigned)ext));
		*esp = lin_rd(C.tr.base + 4 + 8 * n, 4, 0);
		*ss = (uint16_t)lin_rd(C.tr.base + 8 + 8 * n, 2, 0);
	}
	else {
		if (4 + 4 * n + 1 > C.tr.limit) ex(10, (int)((C.tr.sel & 0xfffc) | (unsigned)ext));
		*esp = lin_rd(C.tr.base + 2 + 4 * n, 2, 0);
		*ss = (uint16_t)lin_rd(C.tr.base + 4 + 4 * n, 2, 0);
	}
}
/* a new inner stack checked: #TS for a wrong one, #SS when it is not present */
static void inner_stack(Seg *nss, uint16_t sel, unsigned ncpl, int ext)
{
	uint32_t lo, hi;

	if (!(sel & ~3u)) ex(10, ext);
	if ((sel & 3u) != ncpl || !desc_read(sel, &lo, &hi)) ex(10, (int)((sel & 0xfffc) | (unsigned)ext));
	if (!D_S(hi) || (hi & 0x0a00u) != 0x0200u || D_DPL(hi) != ncpl) ex(10, (int)((sel & 0xfffc) | (unsigned)ext));
	if (!D_P(hi)) ex(12, (int)((sel & 0xfffc) | (unsigned)ext));
	desc_set_bits(sel, hi, 0x100);
	seg_from_desc(nss, sel, lo, hi | 0x100);
}
/* an outer stack (RET / IRET to a less privileged level): #GP for a wrong one */
static void outer_stack(Seg *nss, uint16_t sel, unsigned rpl)
{
	uint32_t lo, hi;

	if (!(sel & ~3u)) GP(0);
	if ((sel & 3u) != rpl || !desc_read(sel, &lo, &hi)) GP(sel);
	if (!D_S(hi) || (hi & 0x0a00u) != 0x0200u || D_DPL(hi) != rpl) GP(sel);
	if (!D_P(hi)) SSF(sel);
	desc_set_bits(sel, hi, 0x100);
	seg_from_desc(nss, sel, lo, hi | 0x100);
}
/* a code segment to return to (RET / IRET) */
static void return_code(uint16_t sel, uint32_t *lo, uint32_t *hi)
{
	const unsigned rpl = sel & 3u;

	if (!(sel & ~3u)) GP(0);
	if (rpl < C.cpl || !desc_read(sel, lo, hi)) GP(sel);
	if (!D_CODE(*hi)) GP(sel);
	if (D_CONF(*hi) ? D_DPL(*hi) > rpl : D_DPL(*hi) != rpl) GP(sel);
	if (!D_P(*hi)) NP(sel);
}
static uint32_t code_limit(uint32_t lo, uint32_t hi)
{
	uint32_t lim = (lo & 0xffffu) | (hi & 0xf0000u);

	return (hi & 0x800000u) ? ((lim << 12) | 0xfffu) : lim;
}

/* ======================================================================== task switch */
enum { TSW_JMP, TSW_CALL, TSW_IRET, TSW_INT };

static void task_switch(uint16_t sel, int how, int err)
{
	uint32_t lo, hi, nbase, nlim, ncr3 = C.cr3, neip, nfl, nr[8], obase;
	uint16_t nseg[6], nldt;
	unsigned type, i;
	int n32, o32;

	if (sel & 4) { if (how == TSW_IRET) TS(sel); GP(sel); }
	if (!desc_read(sel, &lo, &hi)) { if (how == TSW_IRET) TS(sel); GP(sel); }
	type = D_TYPE(hi);
	if (how == TSW_IRET ? (type != 0x03 && type != 0x0b) : (type != 0x01 && type != 0x09)) {
		if (how == TSW_IRET) TS(sel);
		GP(sel);
	}
	if (!D_P(hi)) NP(sel);
	n32 = (type & 8) != 0;
	nbase = (lo >> 16) | ((hi & 0xffu) << 16) | (hi & 0xff000000u);
	nlim = code_limit(lo, hi);
	if (nlim < (n32 ? 0x67u : 0x2bu)) TS(sel);

	/* the new task's state, read before anything changes */
	if (n32) {
		ncr3 = lin_rd(nbase + 0x1c, 4, 0);
		neip = lin_rd(nbase + 0x20, 4, 0);
		nfl = lin_rd(nbase + 0x24, 4, 0);
		for (i = 0; i < 8; i++) nr[i] = lin_rd(nbase + 0x28 + 4 * i, 4, 0);
		for (i = 0; i < 6; i++) nseg[i] = (uint16_t)lin_rd(nbase + 0x48 + 4 * i, 2, 0);
		nldt = (uint16_t)lin_rd(nbase + 0x60, 2, 0);
	}
	else {
		neip = lin_rd(nbase + 0x0e, 2, 0);
		nfl = lin_rd(nbase + 0x10, 2, 0);
		for (i = 0; i < 8; i++) nr[i] = (C.r[i] & 0xffff0000u) | lin_rd(nbase + 0x12 + 2 * i, 2, 0);
		nseg[ES] = (uint16_t)lin_rd(nbase + 0x22, 2, 0);
		nseg[CS] = (uint16_t)lin_rd(nbase + 0x24, 2, 0);
		nseg[SS] = (uint16_t)lin_rd(nbase + 0x26, 2, 0);
		nseg[DS] = (uint16_t)lin_rd(nbase + 0x28, 2, 0);
		nseg[FS] = nseg[GS] = 0;
		nldt = (uint16_t)lin_rd(nbase + 0x2a, 2, 0);
	}

	/* the old task saved */
	obase = C.tr.base;
	o32 = (C.tr.attr & 0x08) != 0;
	if (C.tr.limit < (o32 ? 0x67u : 0x2bu)) TS(C.tr.sel);
	{
		const uint32_t ofl = (how == TSW_IRET) ? (C.fl & ~F_NT) : C.fl;

		if (o32) {
			lin_wcheck(obase + 0x20, 0x48, 0);
			lin_wr(obase + 0x20, 4, C.eip, 0);
			lin_wr(obase + 0x24, 4, ofl, 0);
			for (i = 0; i < 8; i++) lin_wr(obase + 0x28 + 4 * i, 4, C.r[i], 0);
			for (i = 0; i < 6; i++) lin_wr(obase + 0x48 + 4 * i, 2, C.s[i].sel, 0);
		}
		else {
			lin_wcheck(obase + 0x0e, 0x1c, 0);
			lin_wr(obase + 0x0e, 2, C.eip, 0);
			lin_wr(obase + 0x10, 2, ofl, 0);
			for (i = 0; i < 8; i++) lin_wr(obase + 0x12 + 2 * i, 2, C.r[i], 0);
			lin_wr(obase + 0x22, 2, C.s[ES].sel, 0);
			lin_wr(obase + 0x24, 2, C.s[CS].sel, 0);
			lin_wr(obase + 0x26, 2, C.s[SS].sel, 0);
			lin_wr(obase + 0x28, 2, C.s[DS].sel, 0);
		}
	}
	if (how == TSW_JMP || how == TSW_IRET) {
		uint32_t olo, ohi;

		if (desc_read(C.tr.sel, &olo, &ohi)) desc_clear_bits(C.tr.sel, ohi, 0x200);
	}
	if (how == TSW_CALL || how == TSW_INT) {
		lin_wr(nbase, 2, C.tr.sel, 0);
		nfl |= F_NT;
	}
	if (how != TSW_IRET) {
		desc_set_bits(sel, hi, 0x200);
		hi |= 0x200;
	}

	/* the new task loaded: from here a fault belongs to it */
	seg_from_desc(&C.tr, sel, lo, hi);
	C.cr0 |= CR0_TS;
	if (n32) {
		C.cr3 = ncr3;
		i386_tlb_flush();
	}
	C.eip = neip;
	C.fl = (nfl & fl_valid()) | 2u;
	if (!n32) C.fl = (C.fl & 0xffffu) | 2u;
	memcpy(C.r, nr, sizeof(nr));
	for (i = 0; i < 6; i++) C.s[i].sel = nseg[i];
	C.ldt.sel = nldt;
	C.eip0 = C.eip;
	C.esp0 = C.r[ESP];

	s_tsmode = 1;
	if (!(nldt & ~3u)) seg_null(&C.ldt, nldt);
	else {
		uint32_t llo, lhi;

		if ((nldt & 4) || !desc_read(nldt, &llo, &lhi) || D_TYPE(lhi) != 0x02) TS(nldt);
		if (!D_P(lhi)) TS(nldt);
		seg_from_desc(&C.ldt, nldt, llo, lhi);
	}
	if (C.fl & F_VM) {
		set_cpl(3);
		for (i = 0; i < 6; i++) seg_real((int)i, nseg[i]);
	}
	else {
		uint32_t clo, chi;
		const uint16_t cs = nseg[CS];

		if (!(cs & ~3u) || !desc_read(cs, &clo, &chi) || !D_CODE(chi)) TS(cs);
		if (D_CONF(chi) ? D_DPL(chi) > (cs & 3u) : D_DPL(chi) != (cs & 3u)) TS(cs);
		if (!D_P(chi)) NP(cs);
		load_cs_desc(cs, clo, chi, cs & 3u);
		load_seg(SS, nseg[SS]);
		load_seg(DS, nseg[DS]);
		load_seg(ES, nseg[ES]);
		load_seg(FS, nseg[FS]);
		load_seg(GS, nseg[GS]);
	}
	s_tsmode = 0;
	C.inhibit = 0;
	if (C.eip > C.s[CS].limit) GP(0);
	if (err >= 0) push((uint32_t)err, n32 ? 4 : 2);
}

/* ======================================================================== interrupts and exceptions */
/* vector `vec`; sw: INT n / INT3 / INTO (the gate's DPL is checked); err >= 0: the error code to push (protected
 * mode); ret: the EIP to come back to */
static void do_interrupt(int vec, int sw, int err, uint32_t ret)
{
	const unsigned ext = sw ? 0u : 1u;
	uint32_t lo, hi, at = (uint32_t)vec * 8u;

	if (!pm()) {
		uint32_t v;

		C.clk += 37;
		at = (uint32_t)vec * 4u;
		if (at + 3 > C.idt_lim) GP(0);
		v = lin_rd(C.idt_base + at, 4, 0);
		push(C.fl & 0xffffu, 2);
		push(C.s[CS].sel, 2);
		push(ret & 0xffffu, 2);
		C.fl &= ~(F_IF | F_TF | F_AC | F_RF);
		seg_real(CS, (uint16_t)(v >> 16));
		C.eip = v & 0xffffu;
		return;
	}
	C.clk += 59;
	if (at + 7 > C.idt_lim) ex(13, (int)(at | 2u | ext));
	lo = lin_rd(C.idt_base + at, 4, 0);
	hi = lin_rd(C.idt_base + at + 4, 4, 0);
	{
		const unsigned type = D_TYPE(hi);
		unsigned ncpl;
		uint16_t tsel;
		uint32_t toff, clo, chi;
		int gate32, sz;

		if (type != 0x05 && type != 0x06 && type != 0x07 && type != 0x0e && type != 0x0f) ex(13, (int)(at | 2u | ext));
		if (sw && D_DPL(hi) < C.cpl) ex(13, (int)(at | 2u));
		if (!D_P(hi)) ex(11, (int)(at | 2u | ext));
		if (type == 0x05) {
			C.eip = ret;
			task_switch((uint16_t)(lo >> 16), TSW_INT, err);
			return;
		}
		gate32 = (type & 8) != 0;
		sz = gate32 ? 4 : 2;
		tsel = (uint16_t)(lo >> 16);
		toff = (lo & 0xffffu) | (gate32 ? (hi & 0xffff0000u) : 0);
		if (!(tsel & ~3u)) ex(13, (int)ext);
		if (!desc_read(tsel, &clo, &chi)) ex(13, (int)((tsel & 0xfffc) | ext));
		if (!D_CODE(chi) || D_DPL(chi) > C.cpl) ex(13, (int)((tsel & 0xfffc) | ext));
		if (!D_P(chi)) ex(11, (int)((tsel & 0xfffc) | ext));
		if (toff > code_limit(clo, chi)) GP(0);
		if (!D_CONF(chi) && D_DPL(chi) < C.cpl) {
			/* to an inner level: the stack of that level from the TSS */
			Seg nss;
			uint16_t ssel;
			uint32_t nesp, sp;
			const int from_v86 = v86();
			const int n = (from_v86 ? 9 : 5) + (err >= 0 ? 1 : 0);
			int k = 0;
			uint32_t frame[10];

			ncpl = D_DPL(chi);
			if (from_v86 && ncpl != 0) ex(13, (int)((tsel & 0xfffc) | ext));
			tss_stack(ncpl, &ssel, &nesp, (int)ext);
			inner_stack(&nss, ssel, ncpl, (int)ext);
			if (from_v86) {
				frame[k++] = C.s[GS].sel;
				frame[k++] = C.s[FS].sel;
				frame[k++] = C.s[DS].sel;
				frame[k++] = C.s[ES].sel;
			}
			frame[k++] = C.s[SS].sel;
			frame[k++] = C.r[ESP];
			frame[k++] = C.fl;
			frame[k++] = C.s[CS].sel;
			frame[k++] = ret;
			if (err >= 0) frame[k++] = (uint32_t)err;
			sp = (nss.attr & 0x4000) ? nesp : (nesp & 0xffffu);
			for (k = 0; k < n; k++) {
				sp = sp_add_s(&nss, sp, -sz);
				lin_wr(laddr_s(&nss, sp, sz, 12), sz, frame[k], 0);
			}
			if (from_v86) {
				seg_null(&C.s[GS], 0);
				seg_null(&C.s[FS], 0);
				seg_null(&C.s[DS], 0);
				seg_null(&C.s[ES], 0);
			}
			C.s[SS] = nss;
			if (nss.attr & 0x4000) C.r[ESP] = sp;
			else C.r[ESP] = (nesp & 0xffff0000u) | sp;
		}
		else {
			uint32_t sp = sp_val();
			const int n = 3 + (err >= 0 ? 1 : 0);
			uint32_t frame[4];
			int k = 0;

			if (v86()) ex(13, (int)((tsel & 0xfffc) | ext));
			ncpl = C.cpl;
			frame[k++] = C.fl;
			frame[k++] = C.s[CS].sel;
			frame[k++] = ret;
			if (err >= 0) frame[k++] = (uint32_t)err;
			for (k = 0; k < n; k++) {
				sp = sp_add(sp, -sz);
				wrm(SS, sp, sz, frame[k]);
			}
			sp_set(sp);
		}
		C.fl &= ~(F_TF | F_NT | F_RF | F_VM);
		if (!(type & 1)) C.fl &= ~F_IF;
		load_cs_desc(tsel, clo, chi, ncpl);
		C.eip = gate32 ? toff : (toff & 0xffffu);
	}
}

static int has_error_code(int vec)
{
	return vec == 8 || (vec >= 10 && vec <= 14) || vec == 17;
}

/* ======================================================================== far transfers */
static void far_jmp(uint16_t sel, uint32_t off)
{
	uint32_t lo, hi;

	if (!pm() || v86()) {
		seg_real(CS, sel);
		C.eip = off;
		return;
	}
	C.clk += 16;
	if (!(sel & ~3u)) GP(0);
	if (!desc_read(sel, &lo, &hi)) GP(sel);
	if (D_S(hi)) {
		if (!D_CODE(hi)) GP(sel);
		if (D_CONF(hi) ? D_DPL(hi) > C.cpl : ((sel & 3u) > C.cpl || D_DPL(hi) != C.cpl)) GP(sel);
		if (!D_P(hi)) NP(sel);
		if (off > code_limit(lo, hi)) GP(0);
		load_cs_desc(sel, lo, hi, C.cpl);
		C.eip = off;
		return;
	}
	switch (D_TYPE(hi)) {
	case 0x04: case 0x0c: {			/* call gate */
		uint32_t clo, chi, toff;
		const uint16_t tsel = (uint16_t)(lo >> 16);

		if (D_DPL(hi) < C.cpl || D_DPL(hi) < (sel & 3u)) GP(sel);
		if (!D_P(hi)) NP(sel);
		toff = (lo & 0xffffu) | ((D_TYPE(hi) == 0x0c) ? (hi & 0xffff0000u) : 0);
		if (!(tsel & ~3u)) GP(0);
		if (!desc_read(tsel, &clo, &chi) || !D_CODE(chi)) GP(tsel);
		if (D_CONF(chi) ? D_DPL(chi) > C.cpl : D_DPL(chi) != C.cpl) GP(tsel);
		if (!D_P(chi)) NP(tsel);
		if (toff > code_limit(clo, chi)) GP(0);
		load_cs_desc(tsel, clo, chi, C.cpl);
		C.eip = toff;
		return;
	}
	case 0x05:				/* task gate */
		if (D_DPL(hi) < C.cpl || D_DPL(hi) < (sel & 3u)) GP(sel);
		if (!D_P(hi)) NP(sel);
		task_switch((uint16_t)(lo >> 16), TSW_JMP, -1);
		return;
	case 0x01: case 0x09:			/* a TSS */
		if (D_DPL(hi) < C.cpl || D_DPL(hi) < (sel & 3u)) GP(sel);
		task_switch(sel, TSW_JMP, -1);
		return;
	default:
		GP(sel);
	}
}

static void far_call(uint16_t sel, uint32_t off, int sz)
{
	uint32_t lo, hi;

	if (!pm() || v86()) {
		push(C.s[CS].sel, sz);
		push(C.eip, sz);
		seg_real(CS, sel);
		C.eip = off;
		return;
	}
	C.clk += 30;
	if (!(sel & ~3u)) GP(0);
	if (!desc_read(sel, &lo, &hi)) GP(sel);
	if (D_S(hi)) {
		uint32_t sp = sp_val();

		if (!D_CODE(hi)) GP(sel);
		if (D_CONF(hi) ? D_DPL(hi) > C.cpl : ((sel & 3u) > C.cpl || D_DPL(hi) != C.cpl)) GP(sel);
		if (!D_P(hi)) NP(sel);
		if (off > code_limit(lo, hi)) GP(0);
		sp = sp_add(sp, -sz);
		wrm(SS, sp, sz, C.s[CS].sel);
		sp = sp_add(sp, -sz);
		wrm(SS, sp, sz, C.eip);
		sp_set(sp);
		load_cs_desc(sel, lo, hi, C.cpl);
		C.eip = off;
		return;
	}
	switch (D_TYPE(hi)) {
	case 0x04: case 0x0c: {			/* call gate */
		uint32_t clo, chi, toff;
		const uint16_t tsel = (uint16_t)(lo >> 16);
		const int gsz = (D_TYPE(hi) == 0x0c) ? 4 : 2;

		if (D_DPL(hi) < C.cpl || D_DPL(hi) < (sel & 3u)) GP(sel);
		if (!D_P(hi)) NP(sel);
		toff = (lo & 0xffffu) | (gsz == 4 ? (hi & 0xffff0000u) : 0);
		if (!(tsel & ~3u)) GP(0);
		if (!desc_read(tsel, &clo, &chi) || !D_CODE(chi) || D_DPL(chi) > C.cpl) GP(tsel);
		if (!D_P(chi)) NP(tsel);
		if (toff > code_limit(clo, chi)) GP(0);
		if (!D_CONF(chi) && D_DPL(chi) < C.cpl) {
			/* to an inner level, with the parameters copied */
			const unsigned ncpl = D_DPL(chi), count = hi & 0x1fu;
			uint16_t ssel;
			uint32_t nesp, sp, osp = sp_val();
			Seg nss;
			unsigned k;
			uint32_t params[32];

			tss_stack(ncpl, &ssel, &nesp, 0);
			inner_stack(&nss, ssel, ncpl, 0);
			for (k = 0; k < count; k++) params[k] = rdm(SS, sp_add(osp, (int32_t)(k * (unsigned)gsz)), gsz);
			sp = (nss.attr & 0x4000) ? nesp : (nesp & 0xffffu);
			sp = sp_add_s(&nss, sp, -gsz);
			lin_wr(laddr_s(&nss, sp, gsz, 12), gsz, C.s[SS].sel, 0);
			sp = sp_add_s(&nss, sp, -gsz);
			lin_wr(laddr_s(&nss, sp, gsz, 12), gsz, C.r[ESP], 0);
			for (k = count; k-- > 0;) {
				sp = sp_add_s(&nss, sp, -gsz);
				lin_wr(laddr_s(&nss, sp, gsz, 12), gsz, params[k], 0);
			}
			sp = sp_add_s(&nss, sp, -gsz);
			lin_wr(laddr_s(&nss, sp, gsz, 12), gsz, C.s[CS].sel, 0);
			sp = sp_add_s(&nss, sp, -gsz);
			lin_wr(laddr_s(&nss, sp, gsz, 12), gsz, C.eip, 0);
			C.s[SS] = nss;
			if (nss.attr & 0x4000) C.r[ESP] = sp;
			else C.r[ESP] = (nesp & 0xffff0000u) | sp;
			load_cs_desc(tsel, clo, chi, ncpl);
			C.clk += 50;
		}
		else {
			uint32_t sp = sp_val();

			if (D_CONF(chi) ? 0 : D_DPL(chi) != C.cpl) GP(tsel);
			sp = sp_add(sp, -gsz);
			wrm(SS, sp, gsz, C.s[CS].sel);
			sp = sp_add(sp, -gsz);
			wrm(SS, sp, gsz, C.eip);
			sp_set(sp);
			load_cs_desc(tsel, clo, chi, C.cpl);
		}
		C.eip = gsz == 4 ? toff : (toff & 0xffffu);
		return;
	}
	case 0x05:				/* task gate */
		if (D_DPL(hi) < C.cpl || D_DPL(hi) < (sel & 3u)) GP(sel);
		if (!D_P(hi)) NP(sel);
		task_switch((uint16_t)(lo >> 16), TSW_CALL, -1);
		return;
	case 0x01: case 0x09:
		if (D_DPL(hi) < C.cpl || D_DPL(hi) < (sel & 3u)) GP(sel);
		task_switch(sel, TSW_CALL, -1);
		return;
	default:
		GP(sel);
	}
}

static void far_ret(int sz, uint32_t imm)
{
	const uint32_t neip = peek(0, sz);
	const uint16_t ncs = (uint16_t)peek((uint32_t)sz, sz);
	uint32_t lo, hi;

	if (!pm() || v86()) {
		sp_set(sp_add(sp_val(), 2 * sz + (int32_t)imm));
		seg_real(CS, ncs);
		C.eip = neip;
		return;
	}
	C.clk += 14;
	return_code(ncs, &lo, &hi);
	if (neip > code_limit(lo, hi)) GP(0);
	if ((ncs & 3u) == C.cpl) {
		sp_set(sp_add(sp_val(), 2 * sz + (int32_t)imm));
		load_cs_desc(ncs, lo, hi, C.cpl);
		C.eip = neip;
		return;
	}
	{
		const uint32_t nesp = peek((uint32_t)(2 * sz) + imm, sz);
		const uint16_t nss_sel = (uint16_t)peek((uint32_t)(3 * sz) + imm, sz);
		Seg nss;

		outer_stack(&nss, nss_sel, ncs & 3u);
		load_cs_desc(ncs, lo, hi, ncs & 3u);
		C.s[SS] = nss;
		if (sz == 4) C.r[ESP] = nesp;
		else C.r[ESP] = (C.r[ESP] & 0xffff0000u) | (nesp & 0xffffu);
		sp_set(sp_add(sp_val(), (int32_t)imm));
		C.eip = neip;
		scrub_segs();
		C.clk += 30;
	}
}

static void do_iret(int sz)
{
	uint32_t lo, hi, neip, nfl;
	uint16_t ncs;

	if (!pm()) {
		neip = peek(0, sz);
		ncs = (uint16_t)peek((uint32_t)sz, sz);
		nfl = peek((uint32_t)(2 * sz), sz);
		sp_set(sp_add(sp_val(), 3 * sz));
		seg_real(CS, ncs);
		C.eip = neip;
		flags_write(nfl, sz == 4 ? (fl_valid() & ~F_VM) : 0xffffu);
		C.clk += 22;
		return;
	}
	if (v86()) {
		if (iopl() < 3) GP(0);
		neip = peek(0, sz);
		ncs = (uint16_t)peek((uint32_t)sz, sz);
		nfl = peek((uint32_t)(2 * sz), sz);
		sp_set(sp_add(sp_val(), 3 * sz));
		seg_real(CS, ncs);
		C.eip = neip & (sz == 4 ? 0xffffffffu : 0xffffu);
		flags_write(nfl, (sz == 4 ? fl_valid() : 0xffffu) & ~(F_IOPL | F_VM | F_RF));
		C.clk += 22;
		return;
	}
	C.clk += 38;
	if (C.fl & F_NT) {
		const uint16_t back = (uint16_t)lin_rd(C.tr.base, 2, 0);

		task_switch(back, TSW_IRET, -1);
		return;
	}
	neip = peek(0, sz);
	ncs = (uint16_t)peek((uint32_t)sz, sz);
	nfl = peek((uint32_t)(2 * sz), sz);
	if (sz == 2) nfl = (C.fl & 0xffff0000u) | (nfl & 0xffffu);
	if (sz == 4 && (nfl & F_VM) && C.cpl == 0) {
		/* back to virtual 8086 mode */
		const uint32_t nesp = peek(12, 4);
		const uint16_t nss = (uint16_t)peek(16, 4), nes = (uint16_t)peek(20, 4), nds = (uint16_t)peek(24, 4);
		const uint16_t nfs = (uint16_t)peek(28, 4), ngs = (uint16_t)peek(32, 4);

		C.fl = (nfl & fl_valid()) | 2u;
		set_cpl(3);
		seg_real(CS, ncs);
		seg_real(SS, nss);
		seg_real(ES, nes);
		seg_real(DS, nds);
		seg_real(FS, nfs);
		seg_real(GS, ngs);
		C.r[ESP] = nesp;
		C.eip = neip & 0xffffu;
		return;
	}
	return_code(ncs, &lo, &hi);
	if (neip > code_limit(lo, hi)) GP(0);
	{
		uint32_t may = fl_valid() & ~F_VM;

		if (C.cpl > 0) may &= ~F_IOPL;
		if (C.cpl > iopl()) may &= ~F_IF;
		if (sz == 2) may &= 0xffffu;
		if ((ncs & 3u) == C.cpl) {
			sp_set(sp_add(sp_val(), 3 * sz));
			load_cs_desc(ncs, lo, hi, C.cpl);
			flags_write(nfl, may);
		}
		else {
			const uint32_t nesp = peek((uint32_t)(3 * sz), sz);
			const uint16_t nss_sel = (uint16_t)peek((uint32_t)(4 * sz), sz);
			Seg nss;

			outer_stack(&nss, nss_sel, ncs & 3u);
			load_cs_desc(ncs, lo, hi, ncs & 3u);
			C.s[SS] = nss;
			if (sz == 4) C.r[ESP] = nesp;
			else C.r[ESP] = (C.r[ESP] & 0xffff0000u) | (nesp & 0xffffu);
			flags_write(nfl, may);
			scrub_segs();
		}
	}
	C.eip = sz == 4 ? neip : (neip & 0xffffu);
}

/* ======================================================================== I/O permission */
static void io_check(uint16_t port, int sz)
{
	uint32_t base, at, bits;

	if (!pm() || (!v86() && C.cpl <= iopl())) return;
	if ((C.tr.attr & 0x0f) != 0x09 && (C.tr.attr & 0x0f) != 0x0b) GP(0);
	if (C.tr.limit < 0x67) GP(0);
	base = lin_rd(C.tr.base + 0x66, 2, 0);
	at = base + (port >> 3);
	if (at + 1 > C.tr.limit) GP(0);
	bits = lin_rd(C.tr.base + at, 2, 0) >> (port & 7);
	if (bits & ((1u << sz) - 1)) GP(0);
}
static uint32_t io_rd(uint16_t port, int sz)
{
	io_check(port, sz);
	C.clk += pm() ? 26 : 12;
	if (sz == 1) return io_in8(port);
	if (sz == 2) return io_in16(port);
	return io_in32(port);
}
static void io_wr(uint16_t port, int sz, uint32_t v)
{
	io_check(port, sz);
	C.clk += pm() ? 24 : 10;
	if (sz == 1) io_out8(port, (REG8)v);
	else if (sz == 2) io_out16(port, (REG16)v);
	else io_out32(port, v);
	if (g_cpu.addr_mask != C.env_mask || g_cpu.itf_rom != C.env_itf) i386_tlb_flush();	/* A20, the ITF bank */
}
