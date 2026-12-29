//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once
#ifndef _AARCH64_CONTEXT_H
#define _AARCH64_CONTEXT_H

#include <stdint.h>

// ---------------------------------------------------------------------------
// Context switch frame layout (produced by aarch64_switch_context in context.S).
//
// The frame lives on the switched-out task's stack; SP points to the lowest
// slot. Slots are 8 bytes; SIMD slots come first, then callee-saved GP regs:
//
//   offset  0: x19         offset  8: x20
//   offset 16: x21         offset 24: x22
//   offset 32: x23         offset 40: x24
//   offset 48: x25         offset 56: x26
//   offset 64: x27         offset 72: x28
//   offset 80: x29 (fp)    offset 88: x30 (lr)
//   offset 96: d8          offset 104: d9
//   offset 112: d10         offset 120: d11
//   offset 128: d12        offset 136: d13
//   offset 144: d14        offset 152: d15
//
// Frame size: 160 bytes (0xA0).
//
// First switch into a fresh task: the task's saved-SP slot points at a frame
// whose x30 slot holds the task entry address; the final `ret` jumps there.
// ---------------------------------------------------------------------------

#ifdef __cplusplus
extern "C" {
#endif

// Save the callee-saved context of the current task onto its stack, store the
// old SP to *old_sp, then restore the context held by new_sp and return into
// it. x19..x29/x30 and d8..d15 are preserved; argument/volatile registers
// are not part of the saved context.
void aarch64_switch_context(void **old_sp, void *new_sp);

#ifdef __cplusplus
}
#endif

#endif // _AARCH64_CONTEXT_H
