//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once
#ifndef _AARCH64_EXCEPTION_H
#define _AARCH64_EXCEPTION_H

#include <stdint.h>
#include <stddef.h>

// ============================================================================
// AArch64 exception trap frame.
//
// Layout on the stack (low address -> high address) matches the save order in
// kernel/src/arch/aarch64/interrupt/vectors.S. Every slot is 8 bytes.
// ============================================================================
typedef struct trap_frame {
    uint64_t x[31];      // x0 .. x30, saved from the exception entry context
    uint64_t sp;         // SP at exception entry (SP_EL1 when taken from EL1)
    uint64_t elr_el1;    // return address
    uint64_t spsr_el1;   // saved PSTATE
    uint64_t esr_el1;    // exception syndrome
    uint64_t far_el1;    // faulting address (synchronous abort)
} trap_frame_t;

// ESR_EL1 EC (Exception Class) field, bits [31:26].
#define AARCH64_EC_UNKNOWN          0x00
#define AARCH64_EC_SVC_AARCH64      0x15  // SVC executed in AArch64 state
#define AARCH64_EC_SVC_AARCH32      0x16  // SVC executed in AArch32 state
#define AARCH64_EC_INSN_ABT_LOWEL   0x20
#define AARCH64_EC_INSN_ABT_CUREL   0x21
#define AARCH64_EC_DATA_ABT_LOWEL   0x24
#define AARCH64_EC_DATA_ABT_CUREL   0x25
#define AARCH64_EC_SERROR           0x2F
#define AARCH64_EC_BREAKPOINT_LOWEL 0x30
#define AARCH64_EC_BREAKPOINT_CUREL 0x31

#ifdef __cplusplus
extern "C" {
#endif

// Install the vector table (VBAR_EL1), clear DAIF masks. Called once after the
// MMU is up, before any interrupt is enabled.
void aarch64_exception_init(void);

// C handlers reached from vectors.S. The asm trampoline passes a pointer to the
// trap frame in x0.
void aarch64_el1_sync_handler(trap_frame_t *tf);
void aarch64_el1_irq_handler(trap_frame_t *tf);
void aarch64_el1_fiq_handler(trap_frame_t *tf);
void aarch64_el1_serror_handler(trap_frame_t *tf);

// SVC dispatch hook. Module D (syscall.S) may supply a strong definition; the
// weak default below logs the unknown number and returns -1.
// SVC ABI: x8 = syscall number, x0..x5 = arguments, x0 = return value.
long aarch64_svc_dispatch(trap_frame_t *tf);

// Self test: GICv3 init, generic timer at 100 Hz, unmask IRQ. Invoked from the
// A bring-up chain after "KERNEL STARTED!"; safe to call even if unused.
void aarch64_irq_selftest(void);

#ifdef __cplusplus
}
#endif

#endif // _AARCH64_EXCEPTION_H
