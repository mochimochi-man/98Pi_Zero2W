/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * i386_ops.inc - included by i386.c: instruction fetch and decoding, the instructions, and the run loop. */

/* ======================================================================== fetch */
/* outside the code window: the limit checked, the page translated, the window set up again where it can be */
static uint8_t __attribute__((noinline)) fetch8_slow(void)
{
	const uint32_t e = C.eip;
	const uint32_t lin = C.s[CS].base + e;
	const Tlb *t;

	if (e > C.s[CS].limit) GP(0);
	t = xlate(lin, 0, user());
	C.eip = e + 1;
	if (t->host) {
		s_cw_page = t->host;
		s_cw_plin = lin & ~0xfffu;
		cw_set();
		return t->host[lin & 0xfff];
	}
	return dev_rd8(t->pbase | (lin & 0xfff));
}
static inline uint8_t fetch8(void)
{
	const uint32_t e = C.eip, k = e - s_cw_lo;

	if (__builtin_expect(k < s_cw_n, 1)) {
		C.eip = e + 1;
		return s_cw[k];
	}
	return fetch8_slow();
}
static uint32_t imm(int sz)
{
	uint32_t v = fetch8();

	if (sz >= 2) v |= (uint32_t)fetch8() << 8;
	if (sz == 4) {
		v |= (uint32_t)fetch8() << 16;
		v |= (uint32_t)fetch8() << 24;
	}
	return v;
}
static inline uint32_t simm8(void) { return (uint32_t)(int32_t)(int8_t)fetch8(); }
static inline int OSZ(void) { return C.osz ? 4 : 2; }
static inline uint32_t MASK(int sz) { return sz == 4 ? 0xffffffffu : sz == 2 ? 0xffffu : 0xffu; }
static inline uint32_t MSB(int sz) { return sz == 4 ? 0x80000000u : sz == 2 ? 0x8000u : 0x80u; }
static inline uint32_t sext(uint32_t v, int sz) { return sz == 1 ? (uint32_t)(int32_t)(int8_t)v : sz == 2 ? (uint32_t)(int32_t)(int16_t)v : v; }

/* ======================================================================== registers */
static inline uint32_t greg(int i, int sz)
{
	if (sz == 1) return i < 4 ? (C.r[i] & 0xffu) : ((C.r[i - 4] >> 8) & 0xffu);
	if (sz == 2) return C.r[i] & 0xffffu;
	return C.r[i];
}
static inline void sreg(int i, int sz, uint32_t v)
{
	if (sz == 1) {
		if (i < 4) C.r[i] = (C.r[i] & ~0xffu) | (v & 0xffu);
		else C.r[i - 4] = (C.r[i - 4] & ~0xff00u) | ((v & 0xffu) << 8);
	}
	else if (sz == 2) C.r[i] = (C.r[i] & 0xffff0000u) | (v & 0xffffu);
	else C.r[i] = v;
}

/* ======================================================================== ModR/M */
typedef struct {
	uint8_t mod, reg, rm, mem, espb;
	int8_t seg;
	uint32_t off;
} Mrm;

static void modrm(Mrm *m)
{
	const uint8_t b = fetch8();
	int seg = DS;
	uint32_t off = 0;

	m->mod = b >> 6;
	m->reg = (b >> 3) & 7;
	m->rm = b & 7;
	m->espb = 0;
	if (m->mod == 3) {
		m->mem = 0;
		return;
	}
	m->mem = 1;
	C.clk += 2;
	if (!C.asz) {
		switch (m->rm) {
		case 0: off = C.r[EBX] + C.r[ESI]; break;
		case 1: off = C.r[EBX] + C.r[EDI]; break;
		case 2: off = C.r[EBP] + C.r[ESI]; seg = SS; break;
		case 3: off = C.r[EBP] + C.r[EDI]; seg = SS; break;
		case 4: off = C.r[ESI]; break;
		case 5: off = C.r[EDI]; break;
		case 6:
			if (m->mod == 0) off = imm(2);
			else { off = C.r[EBP]; seg = SS; }
			break;
		default: off = C.r[EBX]; break;
		}
		if (m->mod == 1) off += simm8();
		else if (m->mod == 2) off += imm(2);
		off &= 0xffffu;
	}
	else {
		if (m->rm == 4) {
			const uint8_t sib = fetch8();
			const unsigned base = sib & 7, idx = (sib >> 3) & 7, sc = sib >> 6;

			if (base == 5 && m->mod == 0) off = imm(4);
			else {
				off = C.r[base];
				if (base == ESP || base == EBP) seg = SS;
				if (base == ESP) m->espb = 1;
			}
			if (idx != 4) off += C.r[idx] << sc;
		}
		else if (m->rm == 5 && m->mod == 0) off = imm(4);
		else {
			off = C.r[m->rm];
			if (m->rm == EBP) seg = SS;
		}
		if (m->mod == 1) off += simm8();
		else if (m->mod == 2) off += imm(4);
	}
	m->seg = (int8_t)(C.sego >= 0 ? C.sego : seg);
	m->off = off;
}
static inline uint32_t rd_rm(const Mrm *m, int sz) { return m->mem ? rdm(m->seg, m->off, sz) : greg(m->rm, sz); }
static inline void wr_rm(const Mrm *m, int sz, uint32_t v) { if (m->mem) wrm(m->seg, m->off, sz, v); else sreg(m->rm, sz, v); }
/* a read-modify-write operand: translated for writing first */
static inline uint32_t rmw_rd(const Mrm *m, int sz)
{
	if (m->mem) {
		wcheck(m->seg, m->off, (uint32_t)sz);
		C.clk += 2;
		return rdm(m->seg, m->off, sz);
	}
	return greg(m->rm, sz);
}
static inline uint32_t addr_mask(void) { return C.asz ? 0xffffffffu : 0xffffu; }

/* ======================================================================== arithmetic */
static inline uint32_t szp(uint32_t r, int sz) { return (r ? 0 : F_ZF) | ((r & MSB(sz)) ? F_SF : 0) | s_parity[r & 0xffu]; }

static uint32_t alu(int op, uint32_t a, uint32_t b, int sz)
{
	const uint32_t mask = MASK(sz), msb = MSB(sz);
	uint32_t r = 0, f = C.fl & ~F_ARITH, c;

	a &= mask;
	b &= mask;
	switch (op) {
	case 0: case 2:			/* ADD ADC */
		c = (op == 2) ? (C.fl & F_CF) : 0;
		r = (a + b + c) & mask;
		if ((uint64_t)a + b + c > mask) f |= F_CF;
		if ((a ^ r) & (b ^ r) & msb) f |= F_OF;
		f |= (a ^ b ^ r) & F_AF;
		break;
	case 3: case 5: case 7:		/* SBB SUB CMP */
		c = (op == 3) ? (C.fl & F_CF) : 0;
		r = (a - b - c) & mask;
		if ((uint64_t)a < (uint64_t)b + c) f |= F_CF;
		if ((a ^ b) & (a ^ r) & msb) f |= F_OF;
		f |= (a ^ b ^ r) & F_AF;
		break;
	case 1: r = a | b; break;
	case 4: r = a & b; break;
	default: r = a ^ b; break;
	}
	C.fl = f | szp(r, sz);
	return r;
}
static uint32_t incdec(uint32_t a, int dec, int sz)
{
	const uint32_t mask = MASK(sz), msb = MSB(sz);
	const uint32_t r = (dec ? a - 1 : a + 1) & mask;
	uint32_t f = (C.fl & ~F_ARITH) | (C.fl & F_CF);

	if (dec ? (a & mask) == msb : r == msb) f |= F_OF;
	f |= (a ^ r) & F_AF;
	C.fl = f | szp(r, sz);
	return r;
}
static int cond(unsigned c)
{
	const uint32_t f = C.fl;
	int r;

	switch (c >> 1) {
	case 0: r = (f & F_OF) != 0; break;
	case 1: r = (f & F_CF) != 0; break;
	case 2: r = (f & F_ZF) != 0; break;
	case 3: r = (f & (F_CF | F_ZF)) != 0; break;
	case 4: r = (f & F_SF) != 0; break;
	case 5: r = (f & F_PF) != 0; break;
	case 6: r = !(f & F_SF) != !(f & F_OF); break;
	default: r = (f & F_ZF) || (!(f & F_SF) != !(f & F_OF)); break;
	}
	return (c & 1) ? !r : r;
}

/* rotates and shifts (group 2) */
static uint32_t shift(unsigned op, uint32_t v, unsigned cnt, int sz)
{
	const unsigned bits = (unsigned)sz * 8;
	const uint32_t mask = MASK(sz), msb = MSB(sz);
	uint32_t r = v & mask, f = C.fl;

	cnt &= 31;
	if (!cnt) return r;
	C.clk += 1;
	switch (op) {
	case 0: {			/* ROL */
		const unsigned n = cnt % bits;

		if (n) r = ((r << n) | (r >> (bits - n))) & mask;
		f = (f & ~(F_CF | F_OF)) | ((r & 1) ? F_CF : 0);
		if (!!(r & msb) != !!(r & 1)) f |= F_OF;
		break;
	}
	case 1: {			/* ROR */
		const unsigned n = cnt % bits;

		if (n) r = ((r >> n) | (r << (bits - n))) & mask;
		f = (f & ~(F_CF | F_OF)) | ((r & msb) ? F_CF : 0);
		if (!!(r & msb) != !!(r & (msb >> 1))) f |= F_OF;
		break;
	}
	case 2: {			/* RCL */
		unsigned n = cnt % (bits + 1);
		uint32_t c = (f & F_CF) ? 1 : 0;

		while (n--) {
			const uint32_t out = (r & msb) ? 1 : 0;

			r = ((r << 1) | c) & mask;
			c = out;
		}
		f = (f & ~(F_CF | F_OF)) | (c ? F_CF : 0);
		if (!!(r & msb) != !!c) f |= F_OF;
		break;
	}
	case 3: {			/* RCR */
		unsigned n = cnt % (bits + 1);
		uint32_t c = (f & F_CF) ? 1 : 0;

		f &= ~(F_CF | F_OF);
		if (!!(r & msb) != !!c) f |= F_OF;
		while (n--) {
			const uint32_t out = r & 1;

			r = (r >> 1) | (c ? msb : 0);
			c = out;
		}
		if (c) f |= F_CF;
		break;
	}
	case 4: case 6: {		/* SHL / SAL */
		const uint64_t x = (uint64_t)r << cnt;

		r = (uint32_t)x & mask;
		f = (f & ~F_ARITH) | szp(r, sz);
		if (cnt <= bits && ((x >> bits) & 1)) f |= F_CF;
		if (!!(r & msb) != !!(f & F_CF)) f |= F_OF;
		break;
	}
	case 5: {			/* SHR */
		f = (f & ~F_ARITH);
		if (cnt <= bits && ((r >> (cnt - 1)) & 1)) f |= F_CF;
		if (v & msb) f |= F_OF;
		r = cnt < bits ? (r >> cnt) : 0;
		f |= szp(r, sz);
		break;
	}
	default: {			/* SAR */
		const int64_t s = (int64_t)(int32_t)sext(r, sz);
		const unsigned n = cnt < bits ? cnt : bits - 1;

		f = (f & ~F_ARITH);
		if (((cnt < bits ? (s >> (cnt - 1)) : (s >> (bits - 1))) & 1)) f |= F_CF;
		r = (uint32_t)(s >> n) & mask;
		if (cnt >= bits) r = (s < 0) ? mask : 0;
		f |= szp(r, sz);
		break;
	}
	}
	C.fl = f;
	return r;
}
static uint32_t shld(uint32_t d, uint32_t s, unsigned cnt, int sz, int right)
{
	const unsigned bits = (unsigned)sz * 8;
	const uint32_t mask = MASK(sz), msb = MSB(sz);
	uint64_t x;
	uint32_t r, f;

	cnt &= 31;
	if (!cnt) return d & mask;
	if (!right) {
		x = ((uint64_t)(d & mask) << bits) | (s & mask);
		x <<= cnt;
		r = (uint32_t)(x >> bits) & mask;
		f = (C.fl & ~F_ARITH) | (((x >> (2 * bits)) & 1) ? F_CF : 0);
	}
	else {
		x = ((uint64_t)(s & mask) << bits) | (d & mask);
		f = (C.fl & ~F_ARITH) | (((x >> (cnt - 1)) & 1) ? F_CF : 0);
		x >>= cnt;
		r = (uint32_t)x & mask;
	}
	if (!!(r & msb) != !!(d & msb)) f |= F_OF;
	C.fl = f | szp(r, sz);
	return r;
}

/* MUL / IMUL / DIV / IDIV on the accumulator */
static void muldiv(unsigned op, uint32_t src, int sz)
{
	const uint32_t mask = MASK(sz);
	uint32_t f = C.fl & ~(F_CF | F_OF);

	switch (op) {
	case 4: {			/* MUL */
		const uint64_t r = (uint64_t)(greg(EAX, sz)) * (src & mask);

		C.clk += sz == 1 ? 12 : sz == 2 ? 20 : 36;
		if (sz == 1) { sreg(EAX, 2, (uint32_t)r); if (r >> 8) f |= F_CF | F_OF; }
		else if (sz == 2) { sreg(EAX, 2, (uint32_t)r); sreg(EDX, 2, (uint32_t)(r >> 16)); if (r >> 16) f |= F_CF | F_OF; }
		else { C.r[EAX] = (uint32_t)r; C.r[EDX] = (uint32_t)(r >> 32); if (r >> 32) f |= F_CF | F_OF; }
		C.fl = f;
		break;
	}
	case 5: {			/* IMUL */
		const int64_t r = (int64_t)(int32_t)sext(greg(EAX, sz), sz) * (int64_t)(int32_t)sext(src, sz);

		C.clk += sz == 1 ? 14 : sz == 2 ? 22 : 38;
		if (sz == 1) { sreg(EAX, 2, (uint32_t)r); if (r != (int8_t)r) f |= F_CF | F_OF; }
		else if (sz == 2) { sreg(EAX, 2, (uint32_t)r); sreg(EDX, 2, (uint32_t)((uint64_t)r >> 16)); if (r != (int16_t)r) f |= F_CF | F_OF; }
		else { C.r[EAX] = (uint32_t)r; C.r[EDX] = (uint32_t)((uint64_t)r >> 32); if (r != (int32_t)r) f |= F_CF | F_OF; }
		C.fl = f;
		break;
	}
	case 6: {			/* DIV */
		const uint64_t d = src & mask;
		uint64_t n, q;

		C.clk += sz == 1 ? 14 : sz == 2 ? 22 : 38;
		if (!d) ex(0, -1);
		n = sz == 1 ? (C.r[EAX] & 0xffffu) : sz == 2 ? (((C.r[EDX] & 0xffffu) << 16) | (C.r[EAX] & 0xffffu))
			: (((uint64_t)C.r[EDX] << 32) | C.r[EAX]);
		q = n / d;
		if (q > mask) ex(0, -1);
		if (sz == 1) sreg(EAX, 2, (uint32_t)(q | ((n % d) << 8)));
		else if (sz == 2) { sreg(EAX, 2, (uint32_t)q); sreg(EDX, 2, (uint32_t)(n % d)); }
		else { C.r[EAX] = (uint32_t)q; C.r[EDX] = (uint32_t)(n % d); }
		break;
	}
	default: {			/* IDIV */
		const int64_t d = (int32_t)sext(src, sz);
		int64_t n, q, rm;

		C.clk += sz == 1 ? 19 : sz == 2 ? 27 : 43;
		if (!d) ex(0, -1);
		n = sz == 1 ? (int16_t)C.r[EAX] : sz == 2 ? (int32_t)(((C.r[EDX] & 0xffffu) << 16) | (C.r[EAX] & 0xffffu))
			: (int64_t)(((uint64_t)C.r[EDX] << 32) | C.r[EAX]);
		if (sz == 4 && n == INT64_MIN && d == -1) ex(0, -1);
		q = n / d;
		rm = n % d;
		if (sz == 1 ? (q != (int8_t)q) : sz == 2 ? (q != (int16_t)q) : (q != (int32_t)q)) ex(0, -1);
		if (sz == 1) sreg(EAX, 2, ((uint32_t)q & 0xffu) | (((uint32_t)rm & 0xffu) << 8));
		else if (sz == 2) { sreg(EAX, 2, (uint32_t)q); sreg(EDX, 2, (uint32_t)rm); }
		else { C.r[EAX] = (uint32_t)q; C.r[EDX] = (uint32_t)rm; }
		break;
	}
	}
}
static uint32_t imul3(uint32_t a, uint32_t b, int sz)
{
	const int64_t r = (int64_t)(int32_t)sext(a, sz) * (int64_t)(int32_t)sext(b, sz);
	uint32_t f = C.fl & ~(F_CF | F_OF);

	C.clk += sz == 2 ? 20 : 36;
	if (sz == 2 ? (r != (int16_t)r) : (r != (int32_t)r)) f |= F_CF | F_OF;
	C.fl = f;
	return (uint32_t)r & MASK(sz);
}

/* ======================================================================== control flow helpers */
static inline void jump_near(uint32_t target) { C.eip = C.osz ? target : (target & 0xffffu); }
static inline void jump_rel(uint32_t rel) { jump_near(C.eip + rel); C.clk += 5; }

/* ======================================================================== strings */
static inline uint32_t idx_get(int r) { return C.asz ? C.r[r] : (C.r[r] & 0xffffu); }
static inline void idx_adv(int r, int sz)
{
	const uint32_t d = (C.fl & F_DF) ? (uint32_t)-sz : (uint32_t)sz;

	if (C.asz) C.r[r] += d;
	else C.r[r] = (C.r[r] & 0xffff0000u) | ((C.r[r] + d) & 0xffffu);
}
static inline uint32_t cnt_get(void) { return C.asz ? C.r[ECX] : (C.r[ECX] & 0xffffu); }
static inline void cnt_dec(void)
{
	if (C.asz) C.r[ECX]--;
	else C.r[ECX] = (C.r[ECX] & 0xffff0000u) | ((C.r[ECX] - 1) & 0xffffu);
}

static void string_one(uint8_t op, int sz, int sseg)
{
	switch (op) {
	case 0xa4: case 0xa5: {		/* MOVS */
		const uint32_t v = rdm(sseg, idx_get(ESI), sz);

		wrm(ES, idx_get(EDI), sz, v);
		idx_adv(ESI, sz);
		idx_adv(EDI, sz);
		break;
	}
	case 0xa6: case 0xa7: {		/* CMPS */
		const uint32_t a = rdm(sseg, idx_get(ESI), sz), b = rdm(ES, idx_get(EDI), sz);

		(void)alu(7, a, b, sz);
		idx_adv(ESI, sz);
		idx_adv(EDI, sz);
		break;
	}
	case 0xaa: case 0xab:		/* STOS */
		wrm(ES, idx_get(EDI), sz, greg(EAX, sz));
		idx_adv(EDI, sz);
		break;
	case 0xac: case 0xad:		/* LODS */
		sreg(EAX, sz, rdm(sseg, idx_get(ESI), sz));
		idx_adv(ESI, sz);
		break;
	case 0xae: case 0xaf:		/* SCAS */
		(void)alu(7, greg(EAX, sz), rdm(ES, idx_get(EDI), sz), sz);
		idx_adv(EDI, sz);
		break;
	case 0x6c: case 0x6d: {		/* INS */
		uint32_t v;

		wcheck(ES, idx_get(EDI), (uint32_t)sz);
		v = io_rd((uint16_t)C.r[EDX], sz);
		wrm(ES, idx_get(EDI), sz, v);
		idx_adv(EDI, sz);
		break;
	}
	default:			/* OUTS */
		io_wr((uint16_t)C.r[EDX], sz, rdm(sseg, idx_get(ESI), sz));
		idx_adv(ESI, sz);
		break;
	}
}
static void string_op(uint8_t op)
{
	static const uint8_t base[16] = { 7, 7, 10, 10, 0, 0, 4, 4, 5, 5, 7, 7 };	/* A4 .. AF */
	const int sz = (op & 1) ? OSZ() : 1;
	const int sseg = C.sego >= 0 ? C.sego : DS;
	const int cmp = (op >= 0xa6 && op <= 0xa7) || op >= 0xae;
	const int iter = (op >= 0xa4) ? base[op - 0xa4] : 15;

	if (op <= 0x6f) io_check((uint16_t)C.r[EDX], sz);
	if (!C.rep) {
		string_one(op, sz, sseg);
		C.clk += iter;
		return;
	}
	C.clk += 5;
	for (;;) {
		if (!cnt_get()) return;
		string_one(op, sz, sseg);
		cnt_dec();
		C.clk += iter > 2 ? iter - 2 : iter;
		if (cmp) {
			const int z = (C.fl & F_ZF) != 0;

			if ((C.rep == 0xf3 && !z) || (C.rep == 0xf2 && z)) return;
		}
		if (!cnt_get()) return;
		if (C.clk >= g_cpu.slice_left || g_dma_active) {	/* the rest later: the instruction starts again */
			C.eip = C.eip0;
			return;
		}
	}
}

/* ======================================================================== decimal adjust */
static void daa_das(int sub)
{
	uint32_t al = C.r[EAX] & 0xffu, f = C.fl & ~F_ARITH;
	const uint32_t oal = al, ocf = C.fl & F_CF;

	if ((al & 0x0f) > 9 || (C.fl & F_AF)) {
		al = sub ? (al - 6) : (al + 6);
		f |= F_AF;
		if (sub ? (oal < 6) : (oal + 6 > 0xff)) f |= F_CF;
		f |= ocf;
	}
	if (oal > 0x99 || ocf) {
		al = sub ? (al - 0x60) : (al + 0x60);
		f |= F_CF;
	}
	al &= 0xffu;
	sreg(EAX, 1, al);
	C.fl = f | szp(al, 1);
}
static void aaa_aas(int sub)
{
	uint32_t f = C.fl & ~(F_CF | F_AF);

	if ((C.r[EAX] & 0x0fu) > 9 || (C.fl & F_AF)) {
		uint32_t ax = C.r[EAX] & 0xffffu;

		ax = sub ? (((ax - 6) & 0xffu) | ((((ax >> 8) - 1) & 0xffu) << 8)) : (((ax + 6) & 0xffu) | ((((ax >> 8) + 1) & 0xffu) << 8));
		sreg(EAX, 2, ax);
		f |= F_CF | F_AF;
	}
	sreg(EAX, 1, C.r[EAX] & 0x0fu);
	C.fl = f;
}

/* ======================================================================== system instructions */
static void need_cpl0(void)
{
	if (pm() && (v86() || C.cpl != 0)) GP(0);
}
static void load_ldt(uint16_t sel)
{
	uint32_t lo, hi;

	if (!(sel & ~3u)) {
		seg_null(&C.ldt, sel);
		return;
	}
	if ((sel & 4) || !desc_read(sel, &lo, &hi) || D_TYPE(hi) != 0x02) GP(sel);
	if (!D_P(hi)) NP(sel);
	seg_from_desc(&C.ldt, sel, lo, hi);
}
static void load_tr(uint16_t sel)
{
	uint32_t lo, hi;

	if (!(sel & ~3u)) GP(0);
	if ((sel & 4) || !desc_read(sel, &lo, &hi) || (D_TYPE(hi) != 0x01 && D_TYPE(hi) != 0x09)) GP(sel);
	if (!D_P(hi)) NP(sel);
	desc_set_bits(sel, hi, 0x200);
	seg_from_desc(&C.tr, sel, lo, hi | 0x200);
}
/* LAR / LSL / VERR / VERW: whether the selector is visible at this level (ZF), and its descriptor */
static int sel_visible(uint16_t sel, uint32_t *lo, uint32_t *hi)
{
	if (!(sel & ~3u) || !desc_read(sel, lo, hi)) return 0;
	if (D_S(*hi) && D_CONF(*hi)) return 1;
	return D_DPL(*hi) >= C.cpl && D_DPL(*hi) >= (sel & 3u);
}
static void set_cr0(uint32_t v)
{
	const uint32_t old = C.cr0;

	if ((v & CR0_PG) && !(v & CR0_PE)) GP(0);
	if (C.model == 4) v = (v & 0xe005003fu) | CR0_ET;
	else v = (v & 0x8000001fu);
	C.cr0 = v;
	if ((old ^ v) & (CR0_PE | CR0_PG | CR0_WP)) i386_tlb_flush();
	if ((old & CR0_PE) && !(v & CR0_PE)) {		/* back to real mode: the caches stay, the rights go */
		int i;

		for (i = 0; i < 6; i++) C.s[i].rd = C.s[i].wr = 1;
		set_cpl(0);
	}
}

static void op_0f(void)
{
	const uint8_t op = fetch8();
	Mrm m;

	switch (op) {
	case 0x00: {			/* SLDT STR LLDT LTR VERR VERW */
		if (!pm() || v86()) UD();
		modrm(&m);
		switch (m.reg) {
		case 0: if (m.mem) wrm(m.seg, m.off, 2, C.ldt.sel); else sreg(m.rm, OSZ(), C.ldt.sel); break;
		case 1: if (m.mem) wrm(m.seg, m.off, 2, C.tr.sel); else sreg(m.rm, OSZ(), C.tr.sel); break;
		case 2: need_cpl0(); load_ldt((uint16_t)rd_rm(&m, 2)); C.clk += 18; break;
		case 3: need_cpl0(); load_tr((uint16_t)rd_rm(&m, 2)); C.clk += 25; break;
		case 4: case 5: {
			uint32_t lo, hi;
			const uint16_t sel = (uint16_t)rd_rm(&m, 2);
			int ok = sel_visible(sel, &lo, &hi) && D_S(hi);

			if (ok) ok = (m.reg == 4) ? (!D_CODE(hi) || (hi & 0x200u)) : (!D_CODE(hi) && (hi & 0x200u));
			C.fl = ok ? (C.fl | F_ZF) : (C.fl & ~F_ZF);
			C.clk += 10;
			break;
		}
		default: UD();
		}
		return;
	}
	case 0x01: {			/* SGDT SIDT LGDT LIDT SMSW LMSW INVLPG */
		modrm(&m);
		switch (m.reg) {
		case 0: case 1: {
			const uint32_t base = m.reg ? C.idt_base : C.gdt_base;
			const uint16_t lim = m.reg ? C.idt_lim : C.gdt_lim;

			if (!m.mem) UD();
			wcheck(m.seg, m.off, 6);
			wrm(m.seg, m.off, 2, lim);
			wrm(m.seg, m.off + 2, 4, C.osz ? base : (base & 0x00ffffffu));
			C.clk += 9;
			break;
		}
		case 2: case 3: {
			uint32_t base;
			uint16_t lim;

			if (!m.mem) UD();
			need_cpl0();
			lim = (uint16_t)rdm(m.seg, m.off, 2);
			base = rdm(m.seg, m.off + 2, 4);
			if (!C.osz) base &= 0x00ffffffu;
			if (m.reg == 2) { C.gdt_base = base; C.gdt_lim = lim; }
			else { C.idt_base = base; C.idt_lim = lim; }
			C.clk += 9;
			break;
		}
		case 4:
			if (m.mem) wrm(m.seg, m.off, 2, C.cr0 & 0xffffu);
			else sreg(m.rm, OSZ(), C.cr0);
			break;
		case 6: {
			uint32_t v;

			need_cpl0();
			v = rd_rm(&m, 2) & 0x0fu;
			if (C.cr0 & CR0_PE) v |= CR0_PE;		/* LMSW cannot clear PE */
			set_cr0((C.cr0 & ~0x0fu) | v);
			C.clk += 8;
			break;
		}
		case 7:
			if (C.model != 4 || !m.mem) UD();
			need_cpl0();
			i386_tlb_flush();
			break;
		default: UD();
		}
		return;
	}
	case 0x02: case 0x03: {		/* LAR LSL */
		uint32_t lo, hi;
		uint16_t sel;
		int ok;

		if (!pm() || v86()) UD();
		modrm(&m);
		sel = (uint16_t)rd_rm(&m, 2);
		ok = sel_visible(sel, &lo, &hi);
		if (ok && !D_S(hi)) {
			const unsigned t = D_TYPE(hi);

			ok = (op == 0x02) ? (t == 1 || t == 2 || t == 3 || t == 4 || t == 5 || t == 9 || t == 0x0b || t == 0x0c)
				: (t == 1 || t == 2 || t == 3 || t == 9 || t == 0x0b);
		}
		if (ok) {
			C.fl |= F_ZF;
			if (op == 0x02) sreg(m.reg, OSZ(), hi & (C.osz ? 0x00ffff00u : 0xff00u));
			else sreg(m.reg, OSZ(), code_limit(lo, hi));
		}
		else C.fl &= ~F_ZF;
		C.clk += 20;
		return;
	}
	case 0x06:			/* CLTS */
		need_cpl0();
		C.cr0 &= ~CR0_TS;
		C.clk += 5;
		return;
	case 0x08: case 0x09:		/* INVD WBINVD */
		if (C.model != 4) UD();
		need_cpl0();
		return;
	case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x26: {	/* MOV CRn / DRn / TRn */
		const uint8_t b = fetch8();
		const unsigned n = (b >> 3) & 7, r = b & 7;

		need_cpl0();
		C.clk += 10;
		switch (op) {
		case 0x20:
			if (n == 0) C.r[r] = C.cr0;
			else if (n == 2) C.r[r] = C.cr2;
			else if (n == 3) C.r[r] = C.cr3;
			else UD();
			break;
		case 0x22:
			if (n == 0) set_cr0(C.r[r]);
			else if (n == 2) C.cr2 = C.r[r];
			else if (n == 3) { C.cr3 = C.r[r] & 0xfffff018u; i386_tlb_flush(); }
			else UD();
			break;
		case 0x21: C.r[r] = (n == 4) ? C.dr[6] : (n == 5) ? C.dr[7] : C.dr[n]; break;
		case 0x23: C.dr[(n == 4) ? 6 : (n == 5) ? 7 : n] = C.r[r]; break;
		case 0x24: C.r[r] = 0; break;		/* test registers: nothing to test */
		default: break;
		}
		return;
	}
	case 0xa0: push(C.s[FS].sel, OSZ()); return;
	case 0xa8: push(C.s[GS].sel, OSZ()); return;
	case 0xa1: case 0xa9: {
		const uint32_t v = peek(0, OSZ());

		load_seg(op == 0xa1 ? FS : GS, (uint16_t)v);
		sp_set(sp_add(sp_val(), OSZ()));
		C.clk += pm() ? 19 : 5;
		return;
	}
	case 0xa3: case 0xab: case 0xb3: case 0xbb: case 0xba: {	/* BT BTS BTR BTC */
		const int sz = OSZ();
		unsigned kind;
		uint32_t bit, v, off = 0;

		modrm(&m);
		if (op == 0xba) {
			if (m.reg < 4) UD();
			kind = m.reg - 4;
			bit = fetch8() & (uint32_t)(sz * 8 - 1);
		}
		else {
			kind = (op == 0xa3) ? 0 : (op == 0xab) ? 1 : (op == 0xb3) ? 2 : 3;
			bit = greg(m.reg, sz);
			if (m.mem) {
				const int32_t sb = (int32_t)sext(bit, sz);

				off = (uint32_t)((sb >> (sz == 4 ? 5 : 4)) * sz);
			}
			bit &= (uint32_t)(sz * 8 - 1);
		}
		if (m.mem) {
			Mrm a = m;

			a.off = (m.off + off) & addr_mask();
			v = kind ? rmw_rd(&a, sz) : rdm(a.seg, a.off, sz);
			C.fl = (v >> bit) & 1 ? (C.fl | F_CF) : (C.fl & ~F_CF);
			if (kind == 1) wr_rm(&a, sz, v | (1u << bit));
			else if (kind == 2) wr_rm(&a, sz, v & ~(1u << bit));
			else if (kind == 3) wr_rm(&a, sz, v ^ (1u << bit));
		}
		else {
			v = greg(m.rm, sz);
			C.fl = (v >> bit) & 1 ? (C.fl | F_CF) : (C.fl & ~F_CF);
			if (kind == 1) sreg(m.rm, sz, v | (1u << bit));
			else if (kind == 2) sreg(m.rm, sz, v & ~(1u << bit));
			else if (kind == 3) sreg(m.rm, sz, v ^ (1u << bit));
		}
		C.clk += 4;
		return;
	}
	case 0xa4: case 0xa5: case 0xac: case 0xad: {	/* SHLD SHRD */
		const int sz = OSZ();
		unsigned cnt;
		uint32_t d;

		modrm(&m);
		d = rmw_rd(&m, sz);
		cnt = (op & 1) ? (C.r[ECX] & 0xffu) : fetch8();
		wr_rm(&m, sz, shld(d, greg(m.reg, sz), cnt, sz, op >= 0xac));
		C.clk += 3;
		return;
	}
	case 0xaf: {			/* IMUL Gv,Ev */
		const int sz = OSZ();

		modrm(&m);
		sreg(m.reg, sz, imul3(greg(m.reg, sz), rd_rm(&m, sz), sz));
		return;
	}
	case 0xb0: case 0xb1: {		/* CMPXCHG (i486) */
		const int sz = (op & 1) ? OSZ() : 1;
		uint32_t d;

		if (C.model != 4) UD();
		modrm(&m);
		d = rmw_rd(&m, sz);
		(void)alu(7, greg(EAX, sz), d, sz);
		if (C.fl & F_ZF) wr_rm(&m, sz, greg(m.reg, sz));
		else { wr_rm(&m, sz, d); sreg(EAX, sz, d); }
		return;
	}
	case 0xb2: case 0xb4: case 0xb5: {	/* LSS LFS LGS */
		const int sz = OSZ();
		uint32_t off;
		uint16_t sel;

		modrm(&m);
		if (!m.mem) UD();
		off = rdm(m.seg, m.off, sz);
		sel = (uint16_t)rdm(m.seg, m.off + (uint32_t)sz, 2);
		load_seg(op == 0xb2 ? SS : op == 0xb4 ? FS : GS, sel);
		sreg(m.reg, sz, off);
		C.clk += pm() ? 22 : 7;
		return;
	}
	case 0xb6: case 0xb7: case 0xbe: case 0xbf: {	/* MOVZX MOVSX */
		const int ssz = (op & 1) ? 2 : 1;
		uint32_t v;

		modrm(&m);
		v = rd_rm(&m, ssz);
		if (op >= 0xbe) v = sext(v, ssz);
		sreg(m.reg, OSZ(), v);
		C.clk += 1;
		return;
	}
	case 0xbc: case 0xbd: {		/* BSF BSR */
		const int sz = OSZ();
		const uint32_t v = (modrm(&m), rd_rm(&m, sz));

		C.clk += 10;
		if (!v) { C.fl |= F_ZF; return; }
		C.fl &= ~F_ZF;
		if (op == 0xbc) { unsigned i = 0; while (!((v >> i) & 1)) i++; sreg(m.reg, sz, i); }
		else { unsigned i = 31; while (!((v >> i) & 1)) i--; sreg(m.reg, sz, i); }
		return;
	}
	case 0xc0: case 0xc1: {		/* XADD (i486) */
		const int sz = (op & 1) ? OSZ() : 1;
		uint32_t d, s;

		if (C.model != 4) UD();
		modrm(&m);
		d = rmw_rd(&m, sz);
		s = greg(m.reg, sz);
		wr_rm(&m, sz, alu(0, d, s, sz));
		sreg(m.reg, sz, d);
		return;
	}
	default:
		if (op >= 0x80 && op <= 0x8f) {		/* Jcc near */
			const uint32_t rel = C.osz ? imm(4) : sext(imm(2), 2);

			if (cond(op & 15)) jump_rel(rel);
			return;
		}
		if (op >= 0x90 && op <= 0x9f) {		/* SETcc */
			modrm(&m);
			wr_rm(&m, 1, cond(op & 15) ? 1 : 0);
			C.clk += 2;
			return;
		}
		if (op >= 0xc8 && op <= 0xcf && C.model == 4) {	/* BSWAP (i486) */
			const uint32_t v = C.r[op & 7];

			C.r[op & 7] = (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24);
			return;
		}
		UD();
	}
}

/* ======================================================================== one instruction */
static void exec_op(uint8_t op)
{
	Mrm m;

	if (op < 0x40 && (op & 7) < 6) {		/* ALU: ADD OR ADC SBB AND SUB XOR CMP */
		const int k = op >> 3, f = op & 7;
		const int sz = (f & 1) ? OSZ() : 1;

		if (f < 4) {
			modrm(&m);
			if (f < 2) {			/* Eb,Gb / Ev,Gv */
				const uint32_t d = (k == 7) ? rd_rm(&m, sz) : rmw_rd(&m, sz);
				const uint32_t r = alu(k, d, greg(m.reg, sz), sz);

				if (k != 7) wr_rm(&m, sz, r);
			}
			else {				/* Gb,Eb / Gv,Ev */
				const uint32_t r = alu(k, greg(m.reg, sz), rd_rm(&m, sz), sz);

				if (k != 7) sreg(m.reg, sz, r);
			}
		}
		else {				/* AL,Ib / eAX,Iv */
			const uint32_t r = alu(k, greg(EAX, sz), imm(sz), sz);

			if (k != 7) sreg(EAX, sz, r);
		}
		return;
	}
	switch (op) {
	case 0x06: push(C.s[ES].sel, OSZ()); return;
	case 0x0e: push(C.s[CS].sel, OSZ()); return;
	case 0x16: push(C.s[SS].sel, OSZ()); return;
	case 0x1e: push(C.s[DS].sel, OSZ()); return;
	case 0x07: case 0x17: case 0x1f: {
		const int i = op == 0x07 ? ES : op == 0x17 ? SS : DS;
		const uint32_t v = peek(0, OSZ());

		load_seg(i, (uint16_t)v);
		sp_set(sp_add(sp_val(), OSZ()));
		C.clk += pm() ? 19 : 5;
		return;
	}
	case 0x0f: op_0f(); return;
	case 0x27: daa_das(0); return;
	case 0x2f: daa_das(1); return;
	case 0x37: aaa_aas(0); return;
	case 0x3f: aaa_aas(1); return;
	case 0x60: {			/* PUSHA */
		const int sz = OSZ();
		const uint32_t t = C.r[ESP];
		int i;

		for (i = 0; i < 8; i++) push(i == ESP ? t : C.r[i], sz);
		C.clk += 16;
		return;
	}
	case 0x61: {			/* POPA */
		const int sz = OSZ();
		uint32_t v[8];
		int i;

		for (i = 0; i < 8; i++) v[7 - i] = peek((uint32_t)(i * sz), sz);
		for (i = 0; i < 8; i++) if (i != ESP) sreg(i, sz, v[i]);
		sp_set(sp_add(sp_val(), 8 * sz));
		C.clk += 22;
		return;
	}
	case 0x62: {			/* BOUND */
		const int sz = OSZ();
		int32_t lo, hi, v;

		modrm(&m);
		if (!m.mem) UD();
		lo = (int32_t)sext(rdm(m.seg, m.off, sz), sz);
		hi = (int32_t)sext(rdm(m.seg, (m.off + (uint32_t)sz) & addr_mask(), sz), sz);
		v = (int32_t)sext(greg(m.reg, sz), sz);
		C.clk += 8;
		if (v < lo || v > hi) ex(5, -1);
		return;
	}
	case 0x63: {			/* ARPL */
		uint32_t d, s;

		if (!pm() || v86()) UD();
		modrm(&m);
		d = rmw_rd(&m, 2);
		s = greg(m.reg, 2);
		if ((d & 3) < (s & 3)) {
			wr_rm(&m, 2, (d & ~3u) | (s & 3));
			C.fl |= F_ZF;
		}
		else C.fl &= ~F_ZF;
		C.clk += 18;
		return;
	}
	case 0x68: push(imm(OSZ()), OSZ()); return;
	case 0x6a: push(simm8(), OSZ()); return;
	case 0x69: case 0x6b: {		/* IMUL Gv,Ev,I */
		const int sz = OSZ();
		uint32_t a, b;

		modrm(&m);
		a = rd_rm(&m, sz);
		b = (op == 0x6b) ? simm8() : imm(sz);
		sreg(m.reg, sz, imul3(a, b, sz));
		return;
	}
	case 0x6c: case 0x6d: case 0x6e: case 0x6f:
	case 0xa4: case 0xa5: case 0xa6: case 0xa7: case 0xaa: case 0xab: case 0xac: case 0xad: case 0xae: case 0xaf:
		string_op(op);
		return;
	case 0x80: case 0x81: case 0x82: case 0x83: {	/* group 1 */
		const int sz = (op & 1) ? OSZ() : 1;
		uint32_t d, s;

		modrm(&m);
		d = (m.reg == 7) ? rd_rm(&m, sz) : rmw_rd(&m, sz);
		s = (op == 0x83) ? simm8() : imm(sz);
		s = alu(m.reg, d, s, sz);
		if (m.reg != 7) wr_rm(&m, sz, s);
		return;
	}
	case 0x84: case 0x85: {		/* TEST */
		const int sz = (op & 1) ? OSZ() : 1;

		modrm(&m);
		(void)alu(4, rd_rm(&m, sz), greg(m.reg, sz), sz);
		return;
	}
	case 0x86: case 0x87: {		/* XCHG */
		const int sz = (op & 1) ? OSZ() : 1;
		uint32_t d;

		modrm(&m);
		d = rmw_rd(&m, sz);
		wr_rm(&m, sz, greg(m.reg, sz));
		sreg(m.reg, sz, d);
		C.clk += 1;
		return;
	}
	case 0x88: case 0x89: {		/* MOV Ev,Gv */
		const int sz = (op & 1) ? OSZ() : 1;

		modrm(&m);
		wr_rm(&m, sz, greg(m.reg, sz));
		return;
	}
	case 0x8a: case 0x8b: {		/* MOV Gv,Ev */
		const int sz = (op & 1) ? OSZ() : 1;

		modrm(&m);
		sreg(m.reg, sz, rd_rm(&m, sz));
		return;
	}
	case 0x8c: {			/* MOV Ew,Sw */
		modrm(&m);
		if (m.reg > 5) UD();
		if (m.mem) wrm(m.seg, m.off, 2, C.s[m.reg].sel);
		else sreg(m.rm, OSZ(), C.s[m.reg].sel);
		return;
	}
	case 0x8d:			/* LEA */
		modrm(&m);
		if (!m.mem) UD();
		sreg(m.reg, OSZ(), m.off);
		C.clk = 2;
		return;
	case 0x8e: {			/* MOV Sw,Ew */
		modrm(&m);
		if (m.reg == CS || m.reg > 5) UD();
		load_seg(m.reg, (uint16_t)rd_rm(&m, 2));
		C.clk += pm() ? 16 : 0;
		return;
	}
	case 0x8f: {			/* POP Ev */
		const int sz = OSZ();
		uint32_t v;

		modrm(&m);
		if (m.reg) UD();
		v = peek(0, sz);
		if (m.espb) m.off += (uint32_t)sz;
		if (m.mem) wrm(m.seg, m.off, sz, v);
		sp_set(sp_add(sp_val(), sz));
		if (!m.mem) sreg(m.rm, sz, v);
		C.clk += 3;
		return;
	}
	case 0x90: return;
	case 0x98:			/* CBW CWDE */
		if (C.osz) C.r[EAX] = sext(C.r[EAX], 2);
		else sreg(EAX, 2, sext(C.r[EAX], 1));
		return;
	case 0x99:			/* CWD CDQ */
		if (C.osz) C.r[EDX] = (C.r[EAX] & 0x80000000u) ? 0xffffffffu : 0;
		else sreg(EDX, 2, (C.r[EAX] & 0x8000u) ? 0xffffu : 0);
		return;
	case 0x9a: {			/* CALL far */
		const uint32_t off = imm(OSZ());
		const uint16_t sel = (uint16_t)imm(2);

		C.clk += 15;
		far_call(sel, off, OSZ());
		return;
	}
	case 0x9b:			/* WAIT */
		if ((C.cr0 & (CR0_MP | CR0_TS)) == (CR0_MP | CR0_TS)) ex(7, -1);
		return;
	case 0x9c:			/* PUSHF */
		if (v86() && iopl() < 3) GP(0);
		push(C.fl & ~(F_VM | F_RF), OSZ());
		C.clk += 2;
		return;
	case 0x9d: {			/* POPF */
		const int sz = OSZ();
		uint32_t v, may;

		if (v86() && iopl() < 3) GP(0);
		v = pop(sz);
		may = fl_valid() & ~(F_VM | F_RF);
		if (pm()) {
			if (v86() || C.cpl > 0) may &= ~F_IOPL;
			if (!v86() && C.cpl > iopl()) may &= ~F_IF;
		}
		if (sz == 2) may &= 0xffffu;
		flags_write(v, may);
		C.clk += 3;
		return;
	}
	case 0x9e:			/* SAHF */
		C.fl = (C.fl & ~0xd5u) | ((C.r[EAX] >> 8) & 0xd5u) | 2u;
		return;
	case 0x9f:			/* LAHF */
		sreg(4, 1, (C.fl & 0xd5u) | 2u);
		return;
	case 0xa0: case 0xa1: case 0xa2: case 0xa3: {	/* MOV moffs */
		const int sz = (op & 1) ? OSZ() : 1;
		const uint32_t off = imm(C.asz ? 4 : 2);
		const int sg = C.sego >= 0 ? C.sego : DS;

		C.clk += 2;
		if (op < 0xa2) sreg(EAX, sz, rdm(sg, off, sz));
		else wrm(sg, off, sz, greg(EAX, sz));
		return;
	}
	case 0xa8: case 0xa9: {		/* TEST eAX,I */
		const int sz = (op & 1) ? OSZ() : 1;

		(void)alu(4, greg(EAX, sz), imm(sz), sz);
		return;
	}
	case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3: {	/* group 2 */
		const int sz = (op & 1) ? OSZ() : 1;
		unsigned cnt;
		uint32_t d;

		modrm(&m);
		d = rmw_rd(&m, sz);
		cnt = (op <= 0xc1) ? fetch8() : (op <= 0xd1) ? 1u : (C.r[ECX] & 0xffu);
		wr_rm(&m, sz, shift(m.reg, d, cnt, sz));
		C.clk += 1;
		return;
	}
	case 0xc2: case 0xc3: {		/* RET near */
		const uint32_t n = (op == 0xc2) ? imm(2) : 0;
		const uint32_t v = peek(0, OSZ());

		sp_set(sp_add(sp_val(), OSZ() + (int32_t)n));
		jump_near(v);
		C.clk += 8;
		return;
	}
	case 0xc4: case 0xc5: {		/* LES LDS */
		const int sz = OSZ();
		uint32_t off;
		uint16_t sel;

		modrm(&m);
		if (!m.mem) UD();
		off = rdm(m.seg, m.off, sz);
		sel = (uint16_t)rdm(m.seg, m.off + (uint32_t)sz, 2);
		load_seg(op == 0xc4 ? ES : DS, sel);
		sreg(m.reg, sz, off);
		C.clk += pm() ? 20 : 5;
		return;
	}
	case 0xc6: case 0xc7: {		/* MOV Ev,I */
		const int sz = (op & 1) ? OSZ() : 1;

		modrm(&m);
		if (m.reg) UD();
		wr_rm(&m, sz, imm(sz));
		return;
	}
	case 0xc8: {			/* ENTER */
		const int sz = OSZ();
		const uint32_t size = imm(2);
		const unsigned level = fetch8() & 31u;
		uint32_t frame, bp;
		unsigned i;

		push(C.r[EBP], sz);
		frame = sp_val();
		bp = ss32() ? C.r[EBP] : (C.r[EBP] & 0xffffu);
		if (level) {
			for (i = 1; i < level; i++) {
				bp = sp_add(bp, -sz);
				push(rdm(SS, bp, sz), sz);
			}
			push(frame, sz);
		}
		sp_set(sp_add(sp_val(), -(int32_t)size));
		sreg(EBP, sz, frame);
		C.clk += 10 + 4 * (int)level;
		return;
	}
	case 0xc9: {			/* LEAVE */
		const int sz = OSZ();
		uint32_t v;

		sp_set(ss32() ? C.r[EBP] : (C.r[EBP] & 0xffffu));
		v = pop(sz);
		sreg(EBP, sz, v);
		C.clk += 2;
		return;
	}
	case 0xca: case 0xcb: {		/* RET far */
		const uint32_t n = (op == 0xca) ? imm(2) : 0;

		C.clk += 16;
		far_ret(OSZ(), n);
		return;
	}
	case 0xcc: case 0xcd: case 0xce: {	/* INT3 INT n INTO */
		int vec;

		if (op == 0xcc) vec = 3;
		else if (op == 0xcd) vec = fetch8();
		else {
			if (!(C.fl & F_OF)) return;
			vec = 4;
		}
		if (v86() && iopl() < 3) GP(0);
		do_interrupt(vec, 1, -1, C.eip);
		return;
	}
	case 0xcf: do_iret(OSZ()); return;
	case 0xd4: {			/* AAM */
		const uint32_t b = fetch8(), al = C.r[EAX] & 0xffu;

		if (!b) ex(0, -1);
		sreg(EAX, 2, ((al / b) << 8) | (al % b));
		C.fl = (C.fl & ~F_ARITH) | szp(al % b, 1);
		C.clk += 15;
		return;
	}
	case 0xd5: {			/* AAD */
		const uint32_t b = fetch8();
		const uint32_t al = ((C.r[EAX] & 0xffu) + ((C.r[EAX] >> 8) & 0xffu) * b) & 0xffu;

		sreg(EAX, 2, al);
		C.fl = (C.fl & ~F_ARITH) | szp(al, 1);
		C.clk += 17;
		return;
	}
	case 0xd6:			/* SALC */
		sreg(EAX, 1, (C.fl & F_CF) ? 0xff : 0);
		return;
	case 0xd7: {			/* XLAT */
		const int sg = C.sego >= 0 ? C.sego : DS;

		sreg(EAX, 1, rdm(sg, (C.r[EBX] + (C.r[EAX] & 0xffu)) & addr_mask(), 1));
		C.clk += 3;
		return;
	}
	case 0xd8: case 0xd9: case 0xda: case 0xdb: case 0xdc: case 0xdd: case 0xde: case 0xdf:
		/* no coprocessor: the operand is decoded and nothing happens */
		if (C.cr0 & (CR0_EM | CR0_TS)) ex(7, -1);
		modrm(&m);
		return;
	case 0xe0: case 0xe1: case 0xe2: case 0xe3: {	/* LOOPNE LOOPE LOOP JCXZ */
		const uint32_t rel = simm8();
		int take;

		if (op == 0xe3) take = cnt_get() == 0;
		else {
			cnt_dec();
			take = cnt_get() != 0;
			if (op == 0xe0) take = take && !(C.fl & F_ZF);
			else if (op == 0xe1) take = take && (C.fl & F_ZF);
		}
		if (take) jump_rel(rel);
		C.clk += 2;
		return;
	}
	case 0xe4: case 0xe5: {		/* IN imm */
		const int sz = (op & 1) ? OSZ() : 1;
		const uint16_t p = fetch8();

		sreg(EAX, sz, io_rd(p, sz));
		return;
	}
	case 0xe6: case 0xe7: {		/* OUT imm */
		const int sz = (op & 1) ? OSZ() : 1;
		const uint16_t p = fetch8();

		io_wr(p, sz, greg(EAX, sz));
		return;
	}
	case 0xec: case 0xed: {
		const int sz = (op & 1) ? OSZ() : 1;

		sreg(EAX, sz, io_rd((uint16_t)C.r[EDX], sz));
		return;
	}
	case 0xee: case 0xef: {
		const int sz = (op & 1) ? OSZ() : 1;

		io_wr((uint16_t)C.r[EDX], sz, greg(EAX, sz));
		return;
	}
	case 0xe8: {			/* CALL near */
		const uint32_t rel = C.osz ? imm(4) : sext(imm(2), 2);

		push(C.eip, OSZ());
		jump_rel(rel);
		return;
	}
	case 0xe9: jump_rel(C.osz ? imm(4) : sext(imm(2), 2)); return;
	case 0xeb: jump_rel(simm8()); return;
	case 0xea: {			/* JMP far */
		const uint32_t off = imm(OSZ());
		const uint16_t sel = (uint16_t)imm(2);

		C.clk += 10;
		far_jmp(sel, off);
		return;
	}
	case 0xf1:			/* ICEBP: a debug exception */
		do_interrupt(1, 0, -1, C.eip);
		return;
	case 0xf4:			/* HLT */
		need_cpl0();
		C.halted = 1;
		return;
	case 0xf5: C.fl ^= F_CF; return;
	case 0xf6: case 0xf7: {		/* group 3 */
		const int sz = (op & 1) ? OSZ() : 1;

		modrm(&m);
		switch (m.reg) {
		case 0: case 1: (void)alu(4, rd_rm(&m, sz), imm(sz), sz); break;
		case 2: wr_rm(&m, sz, ~rmw_rd(&m, sz)); break;
		case 3: {
			const uint32_t d = rmw_rd(&m, sz) & MASK(sz);
			const uint32_t r = alu(5, 0, d, sz);

			wr_rm(&m, sz, r);
			break;
		}
		default: muldiv(m.reg, rd_rm(&m, sz), sz); break;
		}
		return;
	}
	case 0xf8: C.fl &= ~F_CF; return;
	case 0xf9: C.fl |= F_CF; return;
	case 0xfa: case 0xfb:		/* CLI STI */
		if (pm() && (v86() ? iopl() < 3 : C.cpl > iopl())) GP(0);
		if (op == 0xfa) C.fl &= ~F_IF;
		else {
			if (!(C.fl & F_IF)) {
				C.inhibit = 1;
				C.fl |= F_IF;
				if (pic_pending()) ev_cut_slice();
			}
		}
		C.clk += 1;
		return;
	case 0xfc: C.fl &= ~F_DF; return;
	case 0xfd: C.fl |= F_DF; return;
	case 0xfe: {			/* group 4 */
		modrm(&m);
		if (m.reg > 1) UD();
		wr_rm(&m, 1, incdec(rmw_rd(&m, 1), m.reg, 1));
		return;
	}
	case 0xff: {			/* group 5 */
		const int sz = OSZ();

		modrm(&m);
		switch (m.reg) {
		case 0: case 1: wr_rm(&m, sz, incdec(rmw_rd(&m, sz), m.reg, sz)); return;
		case 2: {
			const uint32_t t = rd_rm(&m, sz);

			push(C.eip, sz);
			jump_near(t);
			C.clk += 5;
			return;
		}
		case 3: case 5: {
			uint32_t off;
			uint16_t sel;

			if (!m.mem) UD();
			off = rdm(m.seg, m.off, sz);
			sel = (uint16_t)rdm(m.seg, m.off + (uint32_t)sz, 2);
			C.clk += 10;
			if (m.reg == 3) far_call(sel, off, sz);
			else far_jmp(sel, off);
			return;
		}
		case 4: jump_near(rd_rm(&m, sz)); C.clk += 5; return;
		case 6: push(rd_rm(&m, sz), sz); return;
		default: UD();
		}
	}
	default:
		break;
	}
	if (op >= 0x40 && op <= 0x4f) { sreg(op & 7, OSZ(), incdec(greg(op & 7, OSZ()), op >= 0x48, OSZ())); return; }
	if (op >= 0x50 && op <= 0x57) { push(greg(op & 7, OSZ()), OSZ()); return; }
	if (op >= 0x58 && op <= 0x5f) {
		const uint32_t v = pop(OSZ());

		sreg(op & 7, OSZ(), v);
		C.clk += 2;
		return;
	}
	if (op >= 0x70 && op <= 0x7f) {
		const uint32_t rel = simm8();

		if (cond(op & 15)) jump_rel(rel);
		return;
	}
	if (op >= 0x91 && op <= 0x97) {
		const int sz = OSZ();
		const uint32_t t = greg(EAX, sz);

		sreg(EAX, sz, greg(op & 7, sz));
		sreg(op & 7, sz, t);
		return;
	}
	if (op >= 0xb0 && op <= 0xb7) { sreg(op & 7, 1, fetch8()); return; }
	if (op >= 0xb8 && op <= 0xbf) { sreg(op & 7, OSZ(), imm(OSZ())); return; }
	UD();
}

static void step(void)
{
	const int d32 = (C.s[CS].attr & 0x4000) != 0;
	uint8_t op;

	C.eip0 = C.eip;
	C.esp0 = C.r[ESP];
	C.nfetch = 0;
	C.clk = 2;
	C.osz = C.asz = (uint8_t)d32;
	C.sego = -1;
	C.rep = 0;
	for (;;) {
		if (++C.nfetch > 15) GP(0);	/* prefixes past the 15-byte limit of an instruction */
		op = fetch8();
		switch (op) {
		case 0x26: C.sego = ES; continue;
		case 0x2e: C.sego = CS; continue;
		case 0x36: C.sego = SS; continue;
		case 0x3e: C.sego = DS; continue;
		case 0x64: C.sego = FS; continue;
		case 0x65: C.sego = GS; continue;
		case 0x66: C.osz = (uint8_t)!d32; continue;
		case 0x67: C.asz = (uint8_t)!d32; continue;
		case 0xf0: continue;
		case 0xf2: case 0xf3: C.rep = op; continue;
		default: break;
		}
		break;
	}
	exec_op(op);
}

/* ======================================================================== the run loop */
void i386_exec(void)
{
	if (g_cpu.addr_mask != C.env_mask || g_cpu.itf_rom != C.env_itf) i386_tlb_flush();
	if (setjmp(s_jb)) {
		/* an exception: back to the start of the instruction, then into its handler */
		int vec = s_exc_vec, err = s_exc_err;

		if (s_exc_n > 0) {
			static int dumped;

			if (!dumped) {
				unsigned k;

				dumped = 1;
				for (k = 0; k < 8192; k++) {
					const uint32_t *e = s_ring[(s_ring_i + k) & 8191];

					if (e[0] || e[1]) fprintf(stderr, "  %04x:%08x esp=%08x  %08x\n", e[0], e[1], e[2], e[3]);
				}
			}
			s_exc_n--;
			fprintf(stderr, "i386 exception %d err %x at %04x:%08x (depth %d) cr2=%08x\n", vec, err, C.s[CS].sel, C.eip0, C.depth, C.cr2);
		}
		s_tsmode = 0;
		C.eip = C.eip0;
		C.r[ESP] = C.esp0;
		C.halted = 0;
		if (C.depth >= 2) {		/* a fault while delivering a double fault: shutdown, and the machine resets the CPU */
			C.depth = 0;
			g_cpu.reset_pending = 1;
			ev_cut_slice();
			if (g_cpu.slice_left > 0) g_cpu.slice_left = -1;
			goto out;
		}
		if (C.depth == 1) {
			vec = 8;
			err = 0;
			C.depth = 2;
		}
		else C.depth = 1;
		do_interrupt(vec, 0, (pm() && has_error_code(vec)) ? err : -1, C.eip);
		C.depth = 0;
		g_cpu.slice_left -= C.clk;
	}
	if (s_trace_n < 0) {
		const char *t = getenv("PC98_I386_TRACE"), *e = getenv("PC98_I386_EXC");

		s_trace_n = t ? atol(t) : 0;
		s_exc_n = e ? atol(e) : 0;
		if (getenv("PC98_I386_WATCH")) s_watch = (uint32_t)strtoul(getenv("PC98_I386_WATCH"), NULL, 16);
		s_dbg = s_trace_n > 0 || s_exc_n > 0;
	}
	while (g_cpu.slice_left > 0) {
		uint32_t tf;

		if (__builtin_expect(!(C.irq >= 0 || C.halted || C.inhibit || (C.fl & F_TF) || s_dbg), 1)) {
			step();
			g_cpu.slice_left -= C.clk;
			if (__builtin_expect(g_dma_active != 0, 0)) dma_cycle();
			continue;
		}
		if (C.irq >= 0 && (C.fl & F_IF) && !C.inhibit) {
			const int v = C.irq;

			C.eip0 = C.eip;
			C.esp0 = C.r[ESP];
			C.clk = 0;
			C.halted = 0;
			do_interrupt(v, 0, -1, C.eip);
			C.irq = -1;
			g_cpu.slice_left -= C.clk;
			continue;
		}
		if (C.halted) {
			if (g_cpu.slice_left > 0) g_cpu.slice_left = -1;
			break;
		}
		C.inhibit = 0;
		tf = C.fl & F_TF;
		if (s_exc_n > 0) {
			uint32_t *e = s_ring[s_ring_i++ & 8191];

			e[0] = C.s[CS].sel;
			e[1] = C.eip;
			e[2] = C.r[ESP];
			{
				const uint32_t a = C.s[CS].base + C.eip;

				e[3] = (a < 0x9fffcu) ? ((uint32_t)mem[a] << 24 | (uint32_t)mem[a + 1] << 16 | (uint32_t)mem[a + 2] << 8 | mem[a + 3]) : 0;
			}
		}
		if (s_trace_n > 0) {
			s_trace_n--;
			fprintf(stderr, "%04x:%08x  eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x ebp=%08x esp=%08x fl=%05x cr0=%x ds=%04x es=%04x ss=%04x\n",
				C.s[CS].sel, C.eip, C.r[EAX], C.r[EBX], C.r[ECX], C.r[EDX], C.r[ESI], C.r[EDI], C.r[EBP], C.r[ESP], C.fl, C.cr0,
				C.s[DS].sel, C.s[ES].sel, C.s[SS].sel);
		}
		{
			const uint32_t if0 = C.fl & F_IF;

			step();
			g_cpu.slice_left -= C.clk;
			if (!if0 && (C.fl & F_IF) && pic_pending()) ev_cut_slice();
		}
		if (tf && !C.inhibit) {
			C.dr[6] |= 0x4000u;
			C.eip0 = C.eip;
			C.esp0 = C.r[ESP];
			C.clk = 0;
			C.depth = 1;
			do_interrupt(1, 0, -1, C.eip);
			C.depth = 0;
			g_cpu.slice_left -= C.clk;
		}
		if (g_cpu.addr_mask != C.env_mask || g_cpu.itf_rom != C.env_itf) i386_tlb_flush();
		if (g_dma_active) dma_cycle();
	}
out:
	return;
}
