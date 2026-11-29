// SPDX-License-Identifier: BSD-2-Clause
// HakiOS klimt early boot shim with display handoff & XNU loader
.text
.global _start
_start:
  b _entry
  nop
  .quad 0x80000
  .quad 0x02000000 // offset 16: raw kernel size
  .quad 0xA        // offset 24: flags
  .quad 0          // offset 32: payload_offset (patched by make_klimt_boot.py)
  .quad 0          // offset 40
  .quad 0          // offset 48
  .ascii "ARM\x64" // offset 56
  .long 0          // offset 60

_entry:
  msr daifset, #15
  mov x19, x0     // preserve LK FDT pointer
  adr x20, _start // get ACTUAL runtime physical load address of _start

  // Enable FP/SIMD traps disable across EL1/EL2
  mrs x9, CurrentEL
  cmp x9, #0x8 // EL2
  b.ne .Lcheck_el1
  mrs x9, cptr_el2
  bic x9, x9, #(1 << 10) // TFP = 0
  msr cptr_el2, x9
  isb
  b .Lsetup_stack

.Lcheck_el1:
  mrs x9, cpacr_el1
  orr x9, x9, #(0x3 << 20) // FPEN = 0b11 (no traps for EL0 and EL1)
  msr cpacr_el1, x9
  isb

.Lsetup_stack:
  adrp x1, .Lstack_top
  add x1, x1, :lo12:.Lstack_top
  mov sp, x1

  // Call C loader
  mov x0, x19 // fdt_ptr
  mov x1, x20 // load_pa
  bl klimt_boot_entry

.Lspin:
  wfe
  b .Lspin

.global _secondary_entry
_secondary_entry:
  msr daifset, #15
  adrp x1, .Lstack_core1_top
  add x1, x1, :lo12:.Lstack_core1_top
  mov sp, x1
  b core1_refresh_loop

.global jump_to_kernel
jump_to_kernel:
  msr daifset, #15
  mov x19, x0 // x19 = entry_pa
  mov x20, x1 // x20 = boot_args_pa

  // Install fallback exception vector before disabling MMU
  adrp x2, _early_shim_vectors
  add x2, x2, :lo12:_early_shim_vectors
  msr vbar_el1, x2
  isb

  // Turn off MMU and caches in SCTLR_EL1 before jumping to XNU
  mrs x2, sctlr_el1
  bic x2, x2, #0x1    // M=0 (MMU off)
  bic x2, x2, #0x4    // C=0 (D-cache off)
  bic x2, x2, #0x1000 // I=0 (I-cache off)
  msr sctlr_el1, x2
  isb
  ic iallu
  dsb sy
  isb

  mov x0, x20 // x0 = boot_args_pa
  br x19      // jump to XNU entry point

.global _xnu_return_stub
_xnu_return_stub:
  adrp x9, .Lstack_top
  add x9, x9, :lo12:.Lstack_top
  mov sp, x9
  bl xnu_early_trap
2: wfe
  b 2b

.balign 2048
_early_shim_vectors:
  .rept 16
  b _early_shim_trap
  .balign 128
  .endr

_early_shim_trap:
  adrp x0, .Lstack_top
  add x0, x0, :lo12:.Lstack_top
  mov sp, x0
  mov x0, #0
  mov x1, #0
  mov x2, #99
  mrs x3, esr_el1
  mrs x4, elr_el1
  mrs x5, far_el1
  bl xnu_early_trap
1: wfe
  b 1b

.balign 16
.Lstack_bottom:
  .space 16384
.Lstack_top:

.Lstack_core1_bottom:
  .space 16384
.Lstack_core1_top:
