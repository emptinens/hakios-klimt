/* a64emu_fast_run(regs, pc, table, frame): A64EMU_FAST_BODY as the vector runs it, with registers of the test's own.
 * regs[0..30] in and out, returns the next pc, or 0 for a miss. See a64emu_fast_test.sh. */
#include "../kernel/a64emu_fast.h"
	.text
	.globl a64emu_fast_run
a64emu_fast_run:
	stp		x29, x30, [sp, #-128]!
	stp		x19, x20, [sp, #16]
	stp		x21, x22, [sp, #32]
	stp		x23, x24, [sp, #48]
	stp		x25, x26, [sp, #64]
	stp		x27, x28, [sp, #80]
	stp		x0, x18, [sp, #96]
	adrp	x30, saved
	add		x30, x30, :lo12:saved
	mov		x29, sp
	str		x29, [x30]
	str		x1, [x30, #8]
	str		x2, [x30, #16]
	sub		sp, sp, #A64EMU_FAST_FRAME
	mov		x30, x0
	ldp		x2, x3, [x30, #16]
	ldp		x4, x5, [x30, #32]
	ldp		x6, x7, [x30, #48]
	ldp		x8, x9, [x30, #64]
	ldp		x10, x11, [x30, #80]
	ldp		x12, x13, [x30, #96]
	ldp		x14, x15, [x30, #112]
	ldp		x16, x17, [x30, #128]
	ldp		x18, x19, [x30, #144]
	ldp		x20, x21, [x30, #160]
	ldp		x22, x23, [x30, #176]
	ldp		x24, x25, [x30, #192]
	ldp		x26, x27, [x30, #208]
	ldp		x28, x29, [x30, #224]
	ldp		x0, x1, [x30]
	ldr		x30, [x30, #240]
	/* from here as in the vector */
	stp		x0, x1, [sp]
	stp		x2, x3, [sp, #16]
	adrp	x2, saved
	add		x2, x2, :lo12:saved
	ldr		x0, [x2, #8]
	ldr		x2, [x2, #16]
	A64EMU_FAST_BODY x2, Lmiss
	adrp	x0, saved
	add		x0, x0, :lo12:saved
	str		x3, [x0, #24]
	A64EMU_FAST_LOAD
	add		sp, sp, #A64EMU_FAST_FRAME
	/* the registers as the user would have them */
	stp		x0, x1, [sp, #-16]!
	adrp	x0, saved
	add		x0, x0, :lo12:saved
	ldr		x0, [x0]
	ldr		x0, [x0, #96]
	stp		x2, x3, [x0, #16]
	stp		x4, x5, [x0, #32]
	stp		x6, x7, [x0, #48]
	stp		x8, x9, [x0, #64]
	stp		x10, x11, [x0, #80]
	stp		x12, x13, [x0, #96]
	stp		x14, x15, [x0, #112]
	stp		x16, x17, [x0, #128]
	stp		x18, x19, [x0, #144]
	stp		x20, x21, [x0, #160]
	stp		x22, x23, [x0, #176]
	stp		x24, x25, [x0, #192]
	stp		x26, x27, [x0, #208]
	stp		x28, x29, [x0, #224]
	str		x30, [x0, #240]
	ldp		x1, x2, [sp], #16
	stp		x1, x2, [x0]
	adrp	x1, saved
	add		x1, x1, :lo12:saved
	ldr		x0, [x1, #24]
	b		Lout
Lmiss:
	/* a miss leaves x4..x30 alone; x0..x3 come back from the frame, as the vector does */
	ldp		x0, x1, [sp]
	ldp		x2, x3, [sp, #16]
	add		sp, sp, #A64EMU_FAST_FRAME
	mov		x0, #0
Lout:
	ldp		x19, x20, [sp, #16]
	ldp		x21, x22, [sp, #32]
	ldp		x23, x24, [sp, #48]
	ldp		x25, x26, [sp, #64]
	ldp		x27, x28, [sp, #80]
	ldr		x18, [sp, #104]
	ldp		x29, x30, [sp], #128
	ret
	.globl _start
_start:
	bl		test_main
	mov		x8, #93
	svc		#0
	.globl test_write
test_write:
	mov		x8, #64
	svc		#0
	ret
	.bss
	.p2align 4
saved:	.skip 32
