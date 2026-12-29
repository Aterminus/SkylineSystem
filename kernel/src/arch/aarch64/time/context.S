//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
.arch armv8-a+lse

// ---------------------------------------------------------------------------
// Context switch frame layout (see <arch/aarch64/time/context.h>):
//
//   offset  0: x19   8: x20   16: x21  24: x22
//   offset 32: x23  40: x24   48: x25  56: x26
//   offset 64: x27  72: x28   80: x29  88: x30
//   offset 96: d8  104: d9   112: d10 120: d11
//   offset 128: d12 136: d13 144: d14 152: d15
// ---------------------------------------------------------------------------

    .section .text.switch_context, "ax", %progbits

    .global aarch64_switch_context
// void aarch64_switch_context(void **old_sp, void *new_sp)
//   x0 = old_sp: per-task slot receiving the saved old SP
//   x1 = new_sp: per-task slot holding the new SP
aarch64_switch_context:
    // Save callee-saved SIMD registers.
    stp     d14, d15, [sp, #-16]!
    stp     d12, d13, [sp, #-16]!
    stp     d10, d11, [sp, #-16]!
    stp     d8,  d9,  [sp, #-16]!
    // Save callee-saved general-purpose registers.
    stp     x29, x30, [sp, #-16]!
    stp     x27, x28, [sp, #-16]!
    stp     x25, x26, [sp, #-16]!
    stp     x23, x24, [sp, #-16]!
    stp     x21, x22, [sp, #-16]!
    stp     x19, x20, [sp, #-16]!

    mov     x9, sp
    str     x9, [x0]

    // Restore the new task's stack and context.
    ldr     x9, [x1]
    mov     sp, x9

    ldp     x19, x20, [sp], #16
    ldp     x21, x22, [sp], #16
    ldp     x23, x24, [sp], #16
    ldp     x25, x26, [sp], #16
    ldp     x27, x28, [sp], #16
    ldp     x29, x30, [sp], #16
    ldp     d8,  d9,  [sp], #16
    ldp     d10, d11, [sp], #16
    ldp     d12, d13, [sp], #16
    ldp     d14, d15, [sp], #16
    ret
