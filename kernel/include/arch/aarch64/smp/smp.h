//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef CONFIG_MAX_CPUS
#define CONFIG_MAX_CPUS 16
#endif

// Per-CPU state. One static slot per possible core; indexed by compact cpu id
// (MPIDR Aff0 | Aff1<<8 | Aff2<<16).
struct aarch64_percpu {
    uint32_t cpu_id;        // Compact cpu id derived from MPIDR_EL1.
    uint64_t mpidr;         // Raw MPIDR_EL1 affinity value.
    void    *stack_top;     // Kernel stack top for this core (secondary boot).
    void    *current_task;  // Scheduler current task (void*; filled by scheduler).
    uint64_t *tick_counter; // Per-CPU tick counter pointer (optional, B timer).
    bool     online;        // Core reached the secondary entry and is online.
};

extern struct aarch64_percpu per_cpu[CONFIG_MAX_CPUS];

// Secondary-core kernel stack slots; secondary.S indexes them by cpu id.
// Each slot is 16 KiB, 16-byte aligned.
#define AARCH64_SECONDARY_STACK_SIZE 16384
extern uint8_t secondary_stack[CONFIG_MAX_CPUS][AARCH64_SECONDARY_STACK_SIZE];

// Compact cpu id from a raw MPIDR_EL1 affinity value.
uint32_t aarch64_mpidr_to_cpu_id(uint64_t mpidr);

// Current core's cpu id. Reads TPIDR_EL1 (which holds the percpu pointer once
// set up); before TPIDR_EL1 is programmed on the boot core, falls back to the
// MPIDR_EL1 affinity.
uint32_t aarch64_cpu_id(void);

// Current core's percpu slot (NULL before TPIDR_EL1 is set up).
struct aarch64_percpu *aarch64_current_percpu(void);

// percpu slot for a compact cpu id (NULL if id >= CONFIG_MAX_CPUS). Used by
// secondary.S before TPIDR_EL1 is programmed.
struct aarch64_percpu *aarch64_percpu_slot(uint32_t id);

// Number of cores marked online.
uint32_t aarch64_online_cpu_count(void);

// PSCI bring-up: query PSCI_VERSION, then CPU_ON every possible secondary core.
// A core absent from the machine, or rejected by firmware (NOT_SUPPORTED /
// INVALID_PARAMETERS / DENIED), is logged and skipped; this function never
// faults on a uniprocessor QEMU virt machine.
void aarch64_smp_init(void);

// Secondary core entry point, linked from secondary.S. This is the physical
// address handed to PSCI_CPU_ON_64; it must live in the identity-mapped
// .text.boot / .boot_data region so secondaries start with the MMU off.
void aarch64_secondary_entry(void);

// C body of the secondary entry, called back from secondary.S after the
// per-core stack / TPIDR_EL1 / VBAR_EL1 are programmed.
void aarch64_secondary_c_init(void);

// ---------------------------------------------------------------------------
// aarch64 raw spinlock.
//
// Relationship to the generic kernel lock in klib (klib.h): klib owns the
// cross-architecture `spinlock_lock(int32_t*)` / `spinlock_unlock(int32_t*)`
// used by generic kernel code; that implementation stays under C's ownership
// and must not be modified here. The lock below is the aarch64-level primitive
// (ldaxr/stlxr + wfe/yield) available for arch-specific SMP code; generic
// mutual exclusion should keep going through the klib interface.
// ---------------------------------------------------------------------------
typedef struct aarch64_smp_spinlock {
    volatile int32_t locked;
} aarch64_smp_spinlock_t;

void aarch64_smp_spinlock_lock(aarch64_smp_spinlock_t *lock);
void aarch64_smp_spinlock_unlock(aarch64_smp_spinlock_t *lock);

// Weak aggregate hook for the aarch64 init path: runs SMP bring-up and the
// SVC self-test. Kept weak so the boot core links cleanly before the SMP /
// syscall objects are wired into the aarch64 image.
void aarch64_smp_selftest(void);

#ifdef __cplusplus
}
#endif
