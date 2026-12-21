/*
 * The common instructions of a64emu.c (FEAT_CSSC: SMAX, UMAX, SMIN, UMIN, ABS, CTZ), done in the exception vector.
 *
 * iOS 27's shared cache is compiled for CPUs with FEAT_CSSC. On one without, icon drawing alone makes some 6 million
 * undefined instruction traps a second (600 million in 140 s of a boot), each of them a whole kernel entry: the vector
 * registers saved and loaded, the stack switched, the instruction read with copyin(). This does those that hakios_a64emu()
 * has seen before with the general registers only, on the CPU's exception stack, with interrupts still masked.
 *
 * Nothing of the user's memory is read here (a fault in the vector could not be handled): the instruction comes from
 * a64emu_fast_table, which hakios_a64emu() fills after it has read and emulated one. Only addresses in the shared region
 * are entered, whose code is the same in every process. An entry is one 64-bit word, so it is read and written whole:
 *
 *   bit 63        valid
 *   bits 62..32   (pc - SHARED_REGION_BASE_ARM64) / 4
 *   bits 31..0    the instruction
 *
 * This file is also assembled by arch/arm64/kernel/tests/a64emu_fast_test.sh, which checks A64EMU_FAST_BODY against
 * the C emulation on an arm64 machine.
 */
#ifndef _ARM64_A64EMU_FAST_H_
#define _ARM64_A64EMU_FAST_H_

#define A64EMU_FAST_BITS        13
#define A64EMU_FAST_ENTRIES     (1 << A64EMU_FAST_BITS)
#define A64EMU_FAST_FRAME       256     /* x0..x30, then a zero that register number 31 reads */
#define A64EMU_FAST_CPUS        32      /* a64emu_fast_count: one 64-byte line for each CPU */

#ifdef __ASSEMBLER__

/*
 * In:  x0 = the trapping pc; \table = x2, the table; sp = a frame with the user's x0..x3 in their places; everything else the user's.
 * Out: at \miss, x0..x3 clobbered and nothing else changed;
 *      falling through, the frame holds all of the user's registers with the result in place, and x3 = the pc of the
 *      next instruction. x0..x5 are clobbered; the caller loads the registers from the frame.
 */
.macro A64EMU_FAST_BODY table, miss
	mov		x1, #0x180000000				// SHARED_REGION_BASE_ARM64
	subs	x1, x0, x1
	b.lo	\miss
	lsr		x1, x1, #2
	lsr		x3, x1, #31
	cbnz	x3, \miss
	and		x3, x1, #(A64EMU_FAST_ENTRIES - 1)
	ldr		x3, [\table, x3, lsl #3]
	orr		x1, x1, #0x80000000				// (the valid bit, in the upper half)
	cmp		x1, x3, lsr #32
	b.ne	\miss

	stp		x4, x5, [sp, #32]
	stp		x6, x7, [sp, #48]
	stp		x8, x9, [sp, #64]
	stp		x10, x11, [sp, #80]
	stp		x12, x13, [sp, #96]
	stp		x14, x15, [sp, #112]
	stp		x16, x17, [sp, #128]
	stp		x18, x19, [sp, #144]
	stp		x20, x21, [sp, #160]
	stp		x22, x23, [sp, #176]
	stp		x24, x25, [sp, #192]
	stp		x26, x27, [sp, #208]
	stp		x28, x29, [sp, #224]
	stp		x30, xzr, [sp, #240]

	add		x5, x0, #4						// the next pc
	ubfx	x0, x3, #5, #5
	ldr		x0, [sp, x0, lsl #3]			// Rn
	tbz		w3, #30, 1f						// (bit 30: the one-operand group, 0x5ac0....)

	/* CTZ (opcode 6), ABS (opcode 8): the table has no other */
	tbnz	w3, #13, 3f
	rbit	x2, x0
	clz		x2, x2
	tbnz	w3, #31, 9f
	rbit	w2, w0
	clz		w2, w2
	b		9f
3:	cmp		x0, #0
	cneg	x2, x0, lt
	tbnz	w3, #31, 9f
	cmp		w0, #0
	cneg	w2, w0, lt
	b		9f

1:	tbnz	w3, #27, 4f						// (bit 27: 0x1ac0...., two registers; without, 0x11c0...., an immediate)
	ubfx	w4, w3, #18, #2					// 0 SMAX, 1 UMAX, 2 SMIN, 3 UMIN
	ubfx	x1, x3, #10, #8
	tbnz	w4, #0, 5f
	sxtb	x1, w1
	b		5f
4:	ubfx	w4, w3, #10, #2
	ubfx	x1, x3, #16, #5
	ldr		x1, [sp, x1, lsl #3]			// Rm
5:	tbnz	w4, #0, 6f
	/* signed */
	tbnz	w3, #31, 7f
	sxtw	x0, w0
	sxtw	x1, w1
7:	cmp		x0, x1
	csel	x2, x0, x1, gt
	csel	x0, x1, x0, gt
	b		8f
6:	/* unsigned */
	tbnz	w3, #31, 7f
	mov		w0, w0
	mov		w1, w1
7:	cmp		x0, x1
	csel	x2, x0, x1, hi
	csel	x0, x1, x0, hi
8:	tst		w4, #2							// x2 the greater, x0 the lesser
	csel	x2, x0, x2, ne
	tbnz	w3, #31, 9f
	mov		w2, w2
9:	and		x0, x3, #31
	str		x2, [sp, x0, lsl #3]			// (Rd 31: the zero's place, loaded by nobody)
	mov		x3, x5
.endmacro

/* The registers from the frame, x0 and x1 last; sp is left to the caller */
.macro A64EMU_FAST_LOAD
	ldp		x2, x3, [sp, #16]
	ldp		x4, x5, [sp, #32]
	ldp		x6, x7, [sp, #48]
	ldp		x8, x9, [sp, #64]
	ldp		x10, x11, [sp, #80]
	ldp		x12, x13, [sp, #96]
	ldp		x14, x15, [sp, #112]
	ldp		x16, x17, [sp, #128]
	ldp		x18, x19, [sp, #144]
	ldp		x20, x21, [sp, #160]
	ldp		x22, x23, [sp, #176]
	ldp		x24, x25, [sp, #192]
	ldp		x26, x27, [sp, #208]
	ldp		x28, x29, [sp, #224]
	ldr		x30, [sp, #240]
	ldp		x0, x1, [sp]
.endmacro

#endif /* __ASSEMBLER__ */
#endif /* _ARM64_A64EMU_FAST_H_ */
