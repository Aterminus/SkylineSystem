//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
.arch armv8-a+lse

// ---------------------------------------------------------------------------
// AArch64 exception vector table (VBAR_EL1).
//
// 16 vectors, each 128 B apart, table 2 KiB aligned. AArch64 requires each
// slot to fit inside its 128 B window, so every slot only loads its vector
// index (x16) and branches to the shared trampoline vec_common, which saves
// the trap frame described in <arch/aarch64/interrupt/exception.h>, hands it
// to the C handler selected by the index, restores the frame and ERETs.
//
// Vector index:
//   0..3  Current EL with SP0:        sync, IRQ, FIQ, SError
//   4..7  Current EL with SPx:       sync, IRQ, FIQ, SError
//   8..11 Lower EL, AArch64:         sync, IRQ, FIQ, SError
//   12..15 Lower EL, AArch32:        sync, IRQ, FIQ, SError
// ---------------------------------------------------------------------------

// Frame layout matches struct trap_frame in exception.h:
//   x0..x30 (0..240), sp (248), ELR_EL1 (256), SPSR_EL1 (264),
//   ESR_EL1 (272), FAR_EL1 (280). 36 slots * 8 bytes.
#define TRAP_FRAME_SIZE   (36 * 8)

    .section .text.vectors, "ax", %progbits

// Save the full trap frame on the current stack.
.macro SAVE_FRAME
    sub     sp, sp, #TRAP_FRAME_SIZE
    str     x0,  [sp, #(0  * 8)]
    str     x1,  [sp, #(1  * 8)]
    str     x2,  [sp, #(2  * 8)]
    str     x3,  [sp, #(3  * 8)]
    str     x4,  [sp, #(4  * 8)]
    str     x5,  [sp, #(5  * 8)]
    str     x6,  [sp, #(6  * 8)]
    str     x7,  [sp, #(7  * 8)]
    str     x8,  [sp, #(8  * 8)]
    str     x9,  [sp, #(9  * 8)]
    str     x10, [sp, #(10 * 8)]
    str     x11, [sp, #(11 * 8)]
    str     x12, [sp, #(12 * 8)]
    str     x13, [sp, #(13 * 8)]
    str     x14, [sp, #(14 * 8)]
    str     x15, [sp, #(15 * 8)]
    str     x16, [sp, #(16 * 8)]
    str     x17, [sp, #(17 * 8)]
    str     x18, [sp, #(18 * 8)]
    str     x19, [sp, #(19 * 8)]
    str     x20, [sp, #(20 * 8)]
    str     x21, [sp, #(21 * 8)]
    str     x22, [sp, #(22 * 8)]
    str     x23, [sp, #(23 * 8)]
    str     x24, [sp, #(24 * 8)]
    str     x25, [sp, #(25 * 8)]
    str     x26, [sp, #(26 * 8)]
    str     x27, [sp, #(27 * 8)]
    str     x28, [sp, #(28 * 8)]
    str     x29, [sp, #(29 * 8)]
    str     x30, [sp, #(30 * 8)]

    // Saved SP (pre-exception) goes in the sp slot.
    add     x0, sp, #TRAP_FRAME_SIZE
    str     x0, [sp, #(31 * 8)]
    mrs     x0, ELR_EL1
    str     x0, [sp, #(32 * 8)]
    mrs     x0, SPSR_EL1
    str     x0, [sp, #(33 * 8)]
    mrs     x0, ESR_EL1
    str     x0, [sp, #(34 * 8)]
    mrs     x0, FAR_EL1
    str     x0, [sp, #(35 * 8)]
.endm

// Restore the full trap frame and ERET.
.macro RESTORE_FRAME
    ldr     x0, [sp, #(33 * 8)]
    msr     spsr_el1, x0
    ldr     x0, [sp, #(32 * 8)]
    msr     elr_el1, x0

    ldr     x1,  [sp, #(1  * 8)]
    ldr     x2,  [sp, #(2  * 8)]
    ldr     x3,  [sp, #(3  * 8)]
    ldr     x4,  [sp, #(4  * 8)]
    ldr     x5,  [sp, #(5  * 8)]
    ldr     x6,  [sp, #(6  * 8)]
    ldr     x7,  [sp, #(7  * 8)]
    ldr     x8,  [sp, #(8  * 8)]
    ldr     x9,  [sp, #(9  * 8)]
    ldr     x10, [sp, #(10 * 8)]
    ldr     x11, [sp, #(11 * 8)]
    ldr     x12, [sp, #(12 * 8)]
    ldr     x13, [sp, #(13 * 8)]
    ldr     x14, [sp, #(14 * 8)]
    ldr     x15, [sp, #(15 * 8)]
    ldr     x16, [sp, #(16 * 8)]
    ldr     x17, [sp, #(17 * 8)]
    ldr     x18, [sp, #(18 * 8)]
    ldr     x19, [sp, #(19 * 8)]
    ldr     x20, [sp, #(20 * 8)]
    ldr     x21, [sp, #(21 * 8)]
    ldr     x22, [sp, #(22 * 8)]
    ldr     x23, [sp, #(23 * 8)]
    ldr     x24, [sp, #(24 * 8)]
    ldr     x25, [sp, #(25 * 8)]
    ldr     x26, [sp, #(26 * 8)]
    ldr     x27, [sp, #(27 * 8)]
    ldr     x28, [sp, #(28 * 8)]
    ldr     x29, [sp, #(29 * 8)]
    ldr     x30, [sp, #(30 * 8)]
    ldr     x0,  [sp, #(0  * 8)]
    add     sp, sp, #TRAP_FRAME_SIZE
.endm

// Shared trampoline: x16 = vector index.
vec_common:
    SAVE_FRAME
    mov     x0, sp
    adrp    x17, aarch64_handler_table
    add     x17, x17, :lo12:aarch64_handler_table
    ldr     x17, [x17, x16, lsl #3]
    blr     x17
    RESTORE_FRAME
    eret

// One 128 B slot per vector.
.macro VEC_SLOT index
    .balign 128
    movz    x16, #\index
    b       vec_common
.endm

    .balign 2048
    .global aarch64_vectors
aarch64_vectors:
    // Current EL with SP0
    VEC_SLOT 0
    VEC_SLOT 1
    VEC_SLOT 2
    VEC_SLOT 3
    // Current EL with SPx
    VEC_SLOT 4
    VEC_SLOT 5
    VEC_SLOT 6
    VEC_SLOT 7
    // Lower EL, AArch64
    VEC_SLOT 8
    VEC_SLOT 9
    VEC_SLOT 10
    VEC_SLOT 11
    // Lower EL, AArch32 (bring-up: same C decode path)
    VEC_SLOT 12
    VEC_SLOT 13
    VEC_SLOT 14
    VEC_SLOT 15

// Dispatch table: one C handler per vector index.
    .section .rodata
    .balign 8
aarch64_handler_table:
    .quad aarch64_el1_sync_handler
    .quad aarch64_el1_irq_handler
    .quad aarch64_el1_fiq_handler
    .quad aarch64_el1_serror_handler
    .quad aarch64_el1_sync_handler
    .quad aarch64_el1_irq_handler
    .quad aarch64_el1_fiq_handler
    .quad aarch64_el1_serror_handler
    .quad aarch64_el1_sync_handler
    .quad aarch64_el1_irq_handler
    .quad aarch64_el1_fiq_handler
    .quad aarch64_el1_serror_handler
    .quad aarch64_el1_sync_handler
    .quad aarch64_el1_irq_handler
    .quad aarch64_el1_fiq_handler
    .quad aarch64_el1_serror_handler

// Install the vector table and unmask all DAIF sources.
    .text
    .global aarch64_exception_init
aarch64_exception_init:
    adrp    x0, aarch64_vectors
    add     x0, x0, :lo12:aarch64_vectors
    msr     vbar_el1, x0
    isb
    msr     daifclr, #0xF
    ret
