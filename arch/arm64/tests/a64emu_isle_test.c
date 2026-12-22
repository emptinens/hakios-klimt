/* What a64emu_isle.h makes for the instructions of FEAT_CSSC, run on the processor against C written from the Arm ARM. No libc. */
#include "../kernel/a64emu_isle.h"
typedef uint64_t u64; typedef uint32_t u32; typedef int64_t s64; typedef int32_t s32;
extern u32 isle_code[]; extern u64 isle_x30; extern char isle_end[];
void isle_run(u64 *regs, u32 *code); long isle_call(long n, long a, long b, long c, long d, long e, long f);
static u64 seed = 0x9e3779b97f4a7c15UL;
static u64 rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }
static u64 value(void) {
	static const u64 edge[] = { 0, 1, ~0UL, 0x7fffffffUL, 0x80000000UL, 0xffffffffUL, 0x100000000UL,
	    0x7fffffffffffffffUL, 0x8000000000000000UL, 127, 128, 255, 256, 0xffffffffffffff80UL, 0xffffff80UL };
	u64 r = rnd();
	return (r & 3) ? edge[(r >> 8) % (sizeof(edge) / 8)] : (r & 4) ? rnd() : rnd() >> 40;
}
static void put(const char *s) { long n = 0; while (s[n]) n++; isle_call(64, 1, (long)s, n, 0, 0, 0); }
static void num(u64 v, unsigned base) { char b[24]; int i = 23; b[i] = 0; do { b[--i] = "0123456789abcdef"[v % base]; v /= base; } while (v); put(b + i); }
static u64 want(u32 i, const u64 *r) {
	int sf = i >> 31; u64 a = ((i >> 5) & 31) == 31 ? 0 : r[(i >> 5) & 31], b, x; unsigned op;
	if ((i & 0x7ffffc00) == 0x5ac01800) { unsigned n = 0, w = sf ? 64 : 32; while (n < w && !((a >> n) & 1)) n++; return n; }
	if ((i & 0x7ffffc00) == 0x5ac01c00) { unsigned n = 0; for (b = sf ? a : (u32)a; b != 0; b &= b - 1) n++; return n; }
	if ((i & 0x7ffffc00) == 0x5ac02000) return sf ? ((s64)a < 0 ? 0 - a : a) : ((s32)a < 0 ? (u32)(0 - (u32)a) : (u32)a);
	if ((i & 0x7fe0f000) == 0x1ac06000) { op = (i >> 10) & 3; b = ((i >> 16) & 31) == 31 ? 0 : r[(i >> 16) & 31]; }
	else { op = (i >> 18) & 3; b = (i >> 10) & 255; if (!(op & 1)) b = (u64)(s64)(signed char)b; }
	if (!sf) { a = (u32)a; b = (u32)b; if (!(op & 1)) { a = (u64)(s64)(s32)a; b = (u64)(s64)(s32)b; } }
	int gt = (op & 1) ? a > b : (s64)a > (s64)b;
	x = (op & 2) ? (gt ? b : a) : (gt ? a : b);
	return sf ? x : (u32)x;
}
static void sync(void *from, u64 bytes) {
	for (u64 a = (u64)from & ~15UL; a < (u64)from + bytes; a += 16) __asm__ volatile("dc cvau, %0" :: "r"(a));
	__asm__ volatile("dsb ish");
	for (u64 a = (u64)from & ~15UL; a < (u64)from + bytes; a += 16) __asm__ volatile("ic ivau, %0" :: "r"(a));
	__asm__ volatile("dsb ish; isb");
}
static u32 branch(u32 *from, u32 *to) { return 0x14000000U | (u32)((to - from) & 0x3ffffff); }
/* ---- the flags' life: programs of a few words, with the answer ---- */
static const struct { bool dead; u32 w[8]; } lives[] = {
	{ true,  { 0, 0xd65f03c0 } },                                   /* ret */
	{ true,  { 0, 0xeb01001f, 0x54000040 } },                       /* cmp x0, x1; b.eq */
	{ false, { 0, 0x54000040 } },                                   /* b.eq */
	{ false, { 0, 0x8b010000, 0x9a810000 } },                       /* add; csel */
	{ true,  { 0, 0x8b010000, 0x94000010 } },                       /* add; bl */
	{ true,  { 0, 0x7100041f, 0x1a9f17e0 } },                       /* cmp w0, #1; cset */
	{ false, { 0, 0x1a9f17e0 } },                                   /* cset */
	{ true,  { 0, 0xf240001f, 0 } },                                /* tst x0, #1 */
	{ true,  { 0, 0x1e602000, 0 } },                                /* fcmp d0, d0 */
	{ false, { 0, 0x1e610c00, 0 } },                                /* fcsel d0, d0, d1, eq */
	{ false, { 0, 0xfa410000, 0 } },                                /* ccmp */
	{ false, { 0, 0xd61f0200 } },                                   /* br x16 */
	{ true,  { 0, 0xd63f0100 } },                                   /* blr x8 */
	{ true,  { 0, 0x14000002, 0x54000040, 0xd65f03c0 } },           /* b over a b.eq; ret */
	{ false, { 0, 0x14000002, 0xd65f03c0, 0x54000040 } },           /* b to a b.eq */
	{ true,  { 0, 0xb4000060, 0xd65f03c0, 0, 0xd65f03c0 } },        /* cbz: both ways to a ret */
	{ false, { 0, 0xb4000060, 0xd65f03c0, 0, 0x54000040 } },        /* cbz: one way to a b.eq */
	{ false, { 0, 0x36000060, 0x54000040, 0, 0xd65f03c0 } },        /* tbz: the other way */
	{ false, { 0, 0xd53b4200 } },                                   /* mrs x0, nzcv */
	{ true,  { 0, 0xd503201f, 0xd5033bbf, 0xd65f03c0 } },           /* nop, dmb ish, ret */
	{ false, { 0, 0x9a010000, 0xd65f03c0 } },                       /* adc x0, x0, x1 */
	{ true,  { 0, 0xd4200020 } },                                   /* brk #1 */
	{ false, { 0, 0xd4001001 } },                                   /* svc #0x80 */
	{ false, { 0, 0x8b010000, 0x8b010000, 0x8b010000, 0x8b010000, 0x8b010000, 0x8b010000, 0x8b010000 } },   /* its end */
};
/* (a word left out is a ret: what reads the flags must be seen itself, and not be missed and pass by an undefined word behind it) */
static bool from_life(void *context, u64 pc, u32 *w) { if (pc / 4 >= 8) return false; *w = ((const u32 *)context)[pc / 4]; if (*w == 0) *w = 0xd65f03c0; return true; }
int test_main(void) {
	static u64 stack[128]; u64 bad = 0, ran = 0, refused = 0, words = 0;
	for (unsigned k = 0; k < sizeof(lives) / sizeof(lives[0]); k++) {
		unsigned left = A64EMU_ISLE_LOOK;
		if (isle_flags_dead(from_life, (void *)(uintptr_t)lives[k].w, 0, 2, &left) != lives[k].dead) { bad++; put("LIFE "); num(k, 10); put("\n"); }
	}
	isle_call(226, (long)isle_code, 65536, 7, 0, 0, 0);             /* mprotect: read, write, execute */
	/* 0: x30's value; 1: the instruction's place; then x30 goes to isle_x30 by way of the stack, and on to isle_end */
	u32 *site = isle_code + 1, *back = isle_code + 2, *isle = isle_code + 256;
	for (u64 t = 0; t < 1200000; t++) {
		u64 p = rnd(); u32 i = (u32)((p & 1) << 31) | (u32)((p >> 1) & 0x3ff), out[A64EMU_ISLE_WORDS];
		if ((p >> 60) == 0) i = (i & ~31U) | ((i >> 5) & 31);   /* more of Rd = Rn */
		switch ((p >> 12) & 7) {
		case 0: i |= (p >> 20) & 1 ? 0x5ac01800 : 0x5ac01c00; break;
		case 1: i |= 0x5ac02000; break;
		case 2: case 3: case 4: i |= 0x11c00000 | (u32)((p >> 20) & 0x3ff) << 10; break;
		default: i |= 0x1ac06000 | (u32)((p >> 20) & 3) << 10 | (u32)((p >> 24) & 31) << 16; break;
		}
		bool dead = (p >> 50) & 1; unsigned rd = i & 31, n = isle_build(i, dead, out);
		if (n == 0) { refused++; if (rd != 31 && ((i >> 5) & 31) != 31) { bad++; put("REFUSED "); num(i, 16); put("\n"); } continue; }
		if (n > A64EMU_ISLE_WORDS) { bad++; put("TOO LONG\n"); break; }
		words += n;
		u64 r[34], o[34], *sp = stack + 64, mark = rnd();
		for (int k = 0; k < 31; k++) o[k] = r[k] = value();
		o[31] = r[31] = (rnd() & 15) << 28; o[32] = r[32] = (u64)sp;
		for (int k = 0; k < 128; k++) stack[k] = mark + (u64)k;
		isle_code[0] = 0xf9407bde;                              /* ldr x30, [x30, #240] */
		*site = branch(site, isle);
		back[0] = 0xf90043fe;                                   /* str x30, [sp, #128] */
		back[1] = 0x10000000 | (u32)((((u64)&isle_x30 - (u64)(back + 1)) & 3) << 29) | (u32)((((u64)&isle_x30 - (u64)(back + 1)) >> 2 & 0x7ffff) << 5) | 30;    /* adr x30, isle_x30 */
		back[2] = 0xa9bf03e0;         /* stp x0, x0, [sp, #-16]! */
		back[3] = 0xf9404be0;                                   /* ldr x0, [sp, #144] */
		back[4] = 0xf90003c0;                                   /* str x0, [x30] */
		back[5] = 0xf84107e0;                                   /* ldr x0, [sp], #16 */
		back[6] = branch(back + 6, (u32 *)isle_end);
		for (unsigned k = 0; k < n; k++) isle[k] = out[k];
		isle[n] = branch(isle + n, back);
		sync(isle_code, 64); sync(isle, 64);
		u64 q[2] = { rnd(), rnd() }, q_after[2];                /* v31 whole: the function may have something in it */
		__asm__ volatile(".arch_extension fp\n.arch_extension simd\nldr q31, [%0]" :: "r"(q) : "memory");
		isle_run(r, isle_code); ran++;
		__asm__ volatile(".arch_extension fp\n.arch_extension simd\nstr q31, [%0]" :: "r"(q_after) : "memory");
		o[rd] = want(i, o);
		int wrong = r[32] != o[32] || (!dead && r[31] != o[31]) || q[0] != q_after[0] || q[1] != q_after[1];
		if ((i & 0x7ffffc00) == 0x5ac01c00) wrong |= r[31] != o[31];    /* (it never touches the flags) */
		for (int k = 0; k < 31; k++) wrong |= r[k] != o[k];
		for (int k = 64 - 16; k < 128; k++) if (k != 64 + 16 && k != 62 && k != 63) wrong |= stack[k] != mark + (u64)k;     /* the 128 bytes below the stack pointer, and above it (62, 63: the test's own) */
		if (wrong && bad++ < 10) { put("WRONG "); num(i, 16); put(dead ? " (flags free) got " : " (flags kept) got "); num(r[rd], 16); put(" want "); num(o[rd], 16);
			put(" flags "); num(r[31] >> 28, 16); put(" were "); num(o[31] >> 28, 16); put("\n"); }
		if (bad > 20) break;
	}
	num(ran, 10); put(" run, "); num(words * 100 / (ran ? ran : 1), 10); put("/100 words each, "); num(refused, 10); put(" refused, "); num(bad, 10); put(" wrong\n");
	return bad != 0;
}
