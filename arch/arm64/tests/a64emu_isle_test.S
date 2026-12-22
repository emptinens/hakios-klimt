/*
 * isle_run(regs, code): the registers x0..x30 and the flags (regs[31]) as given, a jump to code, and everything back.
 * regs[32] is the stack pointer to run on, and gets the one that came out. The code ends with "b" to isle_back's copy
 * (a64emu_isle_test.c), which puts x30 at regs[33] and comes to isle_end.
 */
	.text
	.globl isle_run
isle_run:
	stp		x29, x30, [sp, #-112]!
	stp		x19, x20, [sp, #16]
	stp		x21, x22, [sp, #32]
	stp		x23, x24, [sp, #48]
	stp		x25, x26, [sp, #64]
	stp		x27, x28, [sp, #80]
	str		x18, [sp, #96]
	adrp	x2, isle_saved
	add		x2, x2, :lo12:isle_saved
	mov		x3, sp
	stp		x3, x0, [x2]
	str		x1, [x2, #16]
	mov		x30, x0
	ldr		x1, [x30, #256]
	mov		sp, x1
	ldr		x1, [x30, #248]
	msr		nzcv, x1
	ldp		x0, x1, [x30]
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
	b		isle_code				/* (its first word loads x30, its second is the instruction's place) */

	.globl isle_end
isle_end:							/* x30 is in isle_x30; here it is scratch */
	adrp	x30, isle_saved
	add		x30, x30, :lo12:isle_saved
	ldr		x30, [x30, #8]
	stp		x0, x1, [x30]
	stp		x2, x3, [x30, #16]
	stp		x4, x5, [x30, #32]
	stp		x6, x7, [x30, #48]
	stp		x8, x9, [x30, #64]
	stp		x10, x11, [x30, #80]
	stp		x12, x13, [x30, #96]
	stp		x14, x15, [x30, #112]
	stp		x16, x17, [x30, #128]
	stp		x18, x19, [x30, #144]
	stp		x20, x21, [x30, #160]
	stp		x22, x23, [x30, #176]
	stp		x24, x25, [x30, #192]
	stp		x26, x27, [x30, #208]
	stp		x28, x29, [x30, #224]
	mrs		x0, nzcv
	str		x0, [x30, #248]
	mov		x0, sp
	str		x0, [x30, #256]
	adrp	x0, isle_x30
	ldr		x0, [x0, :lo12:isle_x30]
	str		x0, [x30, #240]
	adrp	x0, isle_saved
	ldr		x0, [x0, :lo12:isle_saved]
	mov		sp, x0
	ldp		x19, x20, [sp, #16]
	ldp		x21, x22, [sp, #32]
	ldp		x23, x24, [sp, #48]
	ldp		x25, x26, [sp, #64]
	ldp		x27, x28, [sp, #80]
	ldr		x18, [sp, #96]
	ldp		x29, x30, [sp], #112
	ret

	.globl isle_call
isle_call:							/* isle_call(number, a..f): a system call */
	mov		x8, x0
	mov		x0, x1
	mov		x1, x2
	mov		x2, x3
	mov		x3, x4
	mov		x4, x5
	mov		x5, x6
	svc		#0
	ret

	.globl _start
_start:
	bl		test_main
	mov		x8, #93
	svc		#0

	.section .isle, "awx", @nobits
	.balign 65536
	.globl isle_code
isle_code:
	.space 65536

	.bss
	.balign 16
	.globl isle_saved
isle_saved:	.space 32
	.globl isle_x30
isle_x30:	.space 16
