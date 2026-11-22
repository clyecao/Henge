// Micro-benchmarks targeting VM hot paths (SVC/ERET, sysreg helpers, stack-frame
// memory groups, stolen registers, and loop chaining).
#include "harness.h"

    .arch armv8.4-a
    .text
    .p2align 14
    .globl _perf_programs_begin
    .globl _perf_programs_finish
_perf_programs_begin:

    .p2align 11
    .globl _perf_vectors
_perf_vectors:
    // 0x000..0x180: EL1t
    .p2align 7
    eret
    .p2align 7
    eret
    .p2align 7
    eret
    .p2align 7
    eret
    // 0x200: Current EL with SPx, Synchronous
    .p2align 7
    add x24, x24, #1
    eret
    .p2align 7
    eret
    .p2align 7
    eret
    .p2align 7
    eret
    // 0x400: Lower EL (AArch64), Synchronous
    .p2align 7
    mrs x20, esr_el1
    add x24, x24, #1
    eret
    .p2align 7
    eret
    .p2align 7
    eret
    .p2align 7
    eret
    // 0x600..0x780: Lower EL (AArch32)
    .p2align 7
    eret
    .p2align 7
    eret
    .p2align 7
    eret
    .p2align 7
    eret

// 100,000 SVC + ERET round trips (run at EL0 mapped to UVA with VBAR at KVA).
PROGRAM perf_svc_eret
    movz x1, #0x1, lsl #16
    movk x1, #0x86a0         // 100,000
    mov x0, #0
1:  svc #0x80
    add x0, x0, #1
    subs x1, x1, #1
    b.ne 1b
END perf_svc_eret

// 100,000 EL1 MRS/MSR helper calls (MIDR_EL1 + MPIDR_EL1 + CNTV_CVAL_EL0).
PROGRAM perf_sysreg_helper
    movz x1, #0x1, lsl #16
    movk x1, #0x86a0         // 100,000
    mov x0, #0
1:  mrs x2, midr_el1
    mrs x3, mpidr_el1
    eor x0, x0, x2
    eor x0, x0, x3
    subs x1, x1, #1
    b.ne 1b
END perf_sysreg_helper

// Stack-frame heavy function prologue/epilogue + stolen-register arithmetic
// (x6, x7, x15, x18): exercises HV_GROUPS, literal/branch chaining, stolen regs.
PROGRAM perf_stack_stolen
    movz x9, #0x4, lsl #16   // 262,144 iterations
    mov x18, #0x1234
    mov x6, #1
    mov x7, #2
    mov x15, #3
    mov x0, #0
1:  stp x19, x20, [sp, #-64]!
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    add x6, x6, x18
    eor x7, x7, x6
    add x15, x15, x7
    add x0, x0, x15
    ldp x25, x26, [sp, #48]
    ldp x23, x24, [sp, #32]
    ldp x21, x22, [sp, #16]
    ldp x19, x20, [sp], #64
    subs x9, x9, #1
    b.ne 1b
END perf_stack_stolen

// Tight conditional backward loop using a stolen register in CBNZ.
PROGRAM perf_stolen_loop
    movz x6, #0x20, lsl #16  // 2,097,152 iterations
1:  sub x6, x6, #1
    cbnz x6, 1b
    mov x0, x6
END perf_stolen_loop

    .p2align 14
_perf_programs_finish:
