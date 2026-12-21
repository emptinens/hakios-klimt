/* The vector's CSSC emulation (a64emu_fast.h) against plain C written from the Arm ARM. No libc. */
typedef unsigned long u64; typedef unsigned int u32; typedef long s64; typedef int s32;
#define A64EMU_FAST_ENTRIES 8192
#define BASE 0x180000000UL
u64 a64emu_fast_run(u64 *regs, u64 pc, u64 *table);
long test_write(int fd, const void *p, u64 n);
static u64 table[A64EMU_FAST_ENTRIES];
static u64 seed = 0x9e3779b97f4a7c15UL;
static u64 rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }
static u64 value(void) {
	static const u64 edge[] = { 0, 1, ~0UL, 0x7fffffffUL, 0x80000000UL, 0xffffffffUL, 0x100000000UL,
	    0x7fffffffffffffffUL, 0x8000000000000000UL, 127, 128, 255, 256, 0xffffffffffffff80UL, 0xffffff80UL };
	u64 r = rnd();
	return (r & 3) ? edge[(r >> 8) % (sizeof(edge) / 8)] : (r & 4) ? rnd() : rnd() >> 40;
}
static void put(const char *s) { u64 n = 0; while (s[n]) n++; test_write(1, s, n); }
static void num(u64 v, int base) { char b[24]; int i = 23; b[i] = 0; do { b[--i] = "0123456789abcdef"[v % base]; v /= base; } while (v); put(b + i); }
static u64 want(u32 i, const u64 *r) {
	int sf = i >> 31; u64 a = ((i >> 5) & 31) == 31 ? 0 : r[(i >> 5) & 31], b, x; unsigned op;
	if ((i & 0x7ffffc00) == 0x5ac01800) {
		unsigned n = 0, w = sf ? 64 : 32; while (n < w && !((a >> n) & 1)) n++; return n;
	}
	if ((i & 0x7ffffc00) == 0x5ac02000) return sf ? ((s64)a < 0 ? 0 - a : a) : ((s32)a < 0 ? (u32)(0 - (u32)a) : (u32)a);
	if ((i & 0x7fe0f000) == 0x1ac06000) { op = (i >> 10) & 3; b = ((i >> 16) & 31) == 31 ? 0 : r[(i >> 16) & 31]; }
	else { op = (i >> 18) & 3; b = (i >> 10) & 255; if (!(op & 1)) b = (u64)(s64)(signed char)b; }
	if (!sf) { a = (u32)a; b = (u32)b; if (!(op & 1)) { a = (u64)(s64)(s32)a; b = (u64)(s64)(s32)b; } }
	int gt = (op & 1) ? a > b : (s64)a > (s64)b;
	x = (op & 2) ? (gt ? b : a) : (gt ? a : b);
	return sf ? x : (u32)x;
}
int test_main(void) {
	static u64 r[31], o[31]; u64 bad = 0, hits = 0, misses = 0;
	for (u64 t = 0; t < 4000000; t++) {
		u64 p = rnd(); u32 i = (u32)((p & 1) << 31) | (u32)((p >> 1) & 0x3ff);         /* sf, Rn, Rd */
		switch ((p >> 12) & 7) {
		case 0: i |= 0x5ac01800; break;
		case 1: i |= 0x5ac02000; break;
		case 2: case 3: case 4: i |= 0x11c00000 | (u32)((p >> 20) & 0x3ff) << 10; break;
		default: i |= 0x1ac06000 | (u32)((p >> 20) & 3) << 10 | (u32)((p >> 24) & 31) << 16; break;
		}
		u64 off = rnd() % (0x1C0000000UL >> 2), pc = BASE + off * 4, slot = off % A64EMU_FAST_ENTRIES;
		for (int k = 0; k < 31; k++) o[k] = r[k] = value();
		int miss = (p >> 40) % 8 == 0;
		if (!miss) table[slot] = 1UL << 63 | off << 32 | i;
		else switch ((p >> 44) & 3) {
		case 0: table[slot] = 0; break;
		case 1: table[slot] = 1UL << 63 | (off ^ (1UL << (13 + (p >> 48) % 18))) << 32 | i; break;     /* another pc's */
		case 2: table[slot] = 1UL << 63 | off << 32 | i; pc = pc - BASE; break;                         /* below */
		default: table[slot] = 1UL << 63 | off << 32 | i; pc += 0x200000000UL; break;                   /* above */
		}
		if (miss && ((p >> 44) & 3) == 2 && pc >= BASE) continue;       /* (still inside: no miss to expect) */
		u64 next = a64emu_fast_run(r, pc, table);
		if (miss) { misses++; if (next != 0) { bad++; put("no miss\n"); } }
		else {
			hits++; u64 w = want(i, o); unsigned rd = i & 31;
			if (rd != 31) o[rd] = w;
			int wrong = next != pc + 4;
			for (int k = 0; k < 31; k++) wrong |= r[k] != o[k];
			if (wrong && bad++ < 10) { put("WRONG "); num(i, 16); put(" got "); num(rd < 31 ? r[rd] : 0, 16); put(" want "); num(w, 16); put("\n"); }
		}
		table[slot] = 0;
		if (bad > 20) break;
	}
	num(hits, 10); put(" emulated, "); num(misses, 10); put(" misses, "); num(bad, 10); put(" wrong\n");
	/* the cost of the body itself */
	u64 t0, t1, f; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	table[0x55] = 1UL << 63 | 0x55UL << 32 | 0x1ac96962;
	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(t0));
	for (int k = 0; k < 10000000; k++) a64emu_fast_run(r, BASE + 0x55 * 4, table);
	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(t1));
	put("body with the test's own register swaps: "); num((t1 - t0) * 100000 / f, 10); put(" ps each\n");
	return bad != 0;
}
