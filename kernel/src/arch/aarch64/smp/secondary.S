//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
//
// Secondary core bring-up entry for aarch64.
//
// This symbol is the physical address handed to PSCI_CPU_ON_64. Secondary
// cores start with the MMU off, so this code and the per-CPU data it touches
// must reside in the identity-mapped .text.boot / .boot_data region (see the
// bring-up linker script owned by agent A).
//
// Boundary with agent B: B owns the exception vectors (`aarch64_vectors`) and
// `aarch64_exception_init()`. This entry only programs VBAR_EL1 from that
// weak symbol; if B's object has not landed yet, the reference resolves to 0
// and the VBAR write is skipped.

.arch armv8-a

// B's vector table (weak reference; defined in B's interrupt object).
.weak   aarch64_vectors

.section .text.boot,"ax",%progbits
.balign 16

.global aarch64_secondary_entry
.type   aarch64_secondary_entry,@function
aarch64_secondary_entry:
    // x0 = PSCI context argument (unused; firmware hands back arg3).
    mrs     x1, mpidr_el1

    // Compact cpu id: Aff0 | Aff1<<8 | Aff2<<16 (mirror of the C helper).
    and     x2, x1, #0xFF
    lsr     x3, x1, #8
    and     x3, x3, #0xFF
    orr     x2, x2, x3, lsl #8
    lsr     x3, x1, #16
    and     x3, x3, #0xFF
    orr     x2, x2, x3, lsl #16
    mov     x0, x2                      // arg: cpu id

    // Per-core stack: secondary_stack[id][AARCH64_SECONDARY_STACK_SIZE].
    adrp    x3, secondary_stack
    add     x3, x3, :lo12:secondary_stack
    add     x3, x3, x0, lsl #14         // id * 16384
    add     sp, x3, #16384              // 16-byte aligned top

    // percpu slot through the C accessor, then publish it in TPIDR_EL1.
    bl      aarch64_percpu_slot
    cbz     x0, 2f
    msr     tpidr_el1, x0

    // VBAR_EL1 <- B's vector table (skip when the weak ref is unresolved).
    adrp    x1, aarch64_vectors
    add     x1, x1, :lo12:aarch64_vectors
    cbz     x1, 1f
    msr     vbar_el1, x1
1:
    // Unmask DAIF on this core.
    msr     daifclr, #0xF

    bl      aarch64_secondary_c_init
2:
    wfe
    b       2b

.size aarch64_secondary_entry, .-aarch64_secondary_entry
