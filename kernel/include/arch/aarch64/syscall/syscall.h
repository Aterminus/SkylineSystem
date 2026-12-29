//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once

#include <stdint.h>
#include <stdbool.h>

// Reuse agent B's trap_frame definition (interrupt/exception.h). Field order
// and offsets are owned there; do not redefine a parallel layout here.
#include <arch/aarch64/interrupt/exception.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// SVC system-call ABI (aarch64, kernel entry from EL0):
//
//   x8  = syscall number (nr)
//   x0..x5 = up to six arguments (x0 arg1, x1 arg2, ..., x5 arg6)
//   x0  = return value on exit (negative errno on failure)
//
// On an SVC exception B's vector table saves the trap_frame, routes EC == 0x15
// (SVC) through aarch64_el1_sync_handler(), which calls the strong
// aarch64_svc_dispatch() below.
// ---------------------------------------------------------------------------

// Strong SVC dispatcher, owned by agent D. Matches the weak hook declared in
// B's exception.h (C linkage, returns long). Reads nr = tf->x[8] and the
// arguments from tf->x[0..5], invokes aarch64_syscall_dispatch(), writes the
// result back to tf->x[0], and returns the same kernel result.
long aarch64_svc_dispatch(trap_frame_t *tf);

// Weak per-table dispatcher. Default implementation returns -ENOSYS and logs
// the unhandled nr; the real syscall table hooks this once the VFS / process
// layer lands. Returns the kernel result (negative errno on failure).
int64_t aarch64_syscall_dispatch(trap_frame_t *tf);

// One-time syscall-table / hook initialization. Empty for the bring-up phase.
void aarch64_syscall_init(void);

// Drop the current EL1 context into EL0t.
//   entry_pc = EL0 entry point (ELR_EL1)
//   user_sp  = EL0 stack pointer (SP_EL0)
// SPSR_EL1 is set to EL0t (M[3:0] = 0b0000, DAIF unmasked); the return path
// to the kernel is an SVC back to EL0 handled by B's vector table.
void aarch64_enter_el0(uint64_t entry_pc, uint64_t user_sp);

// Weak self-test: builds a synthetic trap_frame, runs one dispatch through the
// SVC path, and logs the ABI parameter/return round-trip. Safe to call from
// the aarch64 init path; absent syscall table still returns -ENOSYS.
void aarch64_syscall_selftest(void);

#ifdef __cplusplus
}
#endif
