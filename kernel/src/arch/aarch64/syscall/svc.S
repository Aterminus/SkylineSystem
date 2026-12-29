//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
//
// SVC entry trampoline (fallback for the pre-landing window of agent B).
//
// Boundary with agent B: B's vectors.S saves the trap_frame, then routes
// EC == 0x15 (SVC) through aarch64_el1_sync_handler() to the strong
// aarch64_svc_dispatch() in syscall.cpp. That vector table is the live path;
// this file must NOT modify B's vectors.S. aarch64_svc_entry() below is only
// kept so a standalone SVC stub still links if B's vector table is absent.

.arch armv8-a

// trap_frame offsets (must match trap_frame_t in B's exception.h):
//   x0..x30  @ 0    (31 * 8 = 248 bytes)
//   sp       @ 248
//   elr_el1  @ 256
//   spsr_el1 @ 264
//   esr_el1  @ 272
//   far_el1  @ 280
#define TF_SIZE 288

.section .text.svc,"ax",%progbits
.balign 16

.global aarch64_svc_entry
.type   aarch64_svc_entry,@function
aarch64_svc_entry:
    sub     sp, sp, #TF_SIZE

    // Save x0..x30.
    stp     x0,  x1,  [sp, #0]
    stp     x2,  x3,  [sp, #16]
    stp     x4,  x5,  [sp, #32]
    stp     x6,  x7,  [sp, #48]
    stp     x8,  x9,  [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    str     x30,      [sp, #240]

    // Save exception state per B's exception.h layout.
    mrs     x1, sp_el0
    str     x1, [sp, #248]
    mrs     x1, elr_el1
    str     x1, [sp, #256]
    mrs     x1, spsr_el1
    str     x1, [sp, #264]
    mrs     x1, esr_el1
    str     x1, [sp, #272]
    mrs     x1, far_el1
    str     x1, [sp, #280]

    mov     x0, sp                      // tf
    bl      aarch64_svc_dispatch

    // Restore x0..x30 (return value lives in tf->x[0]).
    ldp     x0,  x1,  [sp, #0]
    ldp     x2,  x3,  [sp, #16]
    ldp     x4,  x5,  [sp, #32]
    ldp     x6,  x7,  [sp, #48]
    ldp     x8,  x9,  [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30,      [sp, #240]

    add     sp, sp, #TF_SIZE
    eret

.size aarch64_svc_entry, .-aarch64_svc_entry
