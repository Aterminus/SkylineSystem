//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#include <klib/kprintf.h>
#include <arch/aarch64/asm/regs.h>
#include <arch/aarch64/smp/psci.h>
#include <arch/aarch64/smp/smp.h>

#ifdef __aarch64__

struct aarch64_percpu per_cpu[CONFIG_MAX_CPUS];
alignas(16) uint8_t secondary_stack[CONFIG_MAX_CPUS][AARCH64_SECONDARY_STACK_SIZE];

uint32_t aarch64_mpidr_to_cpu_id(uint64_t mpidr) {
    uint32_t aff0 = (uint32_t)(mpidr & 0xFFu);
    uint32_t aff1 = (uint32_t)((mpidr >> 8) & 0xFFu);
    uint32_t aff2 = (uint32_t)((mpidr >> 16) & 0xFFu);
    return aff0 | (aff1 << 8) | (aff2 << 16);
}

static uint64_t aarch64_read_tpidr(void) {
    uint64_t v;
    asm volatile("mrs %0, tpidr_el1" : "=r"(v));
    return v;
}

struct aarch64_percpu *aarch64_current_percpu(void) {
    uint64_t v = aarch64_read_tpidr();
    return v ? (struct aarch64_percpu *)v : NULL;
}

uint32_t aarch64_cpu_id(void) {
    struct aarch64_percpu *p = aarch64_current_percpu();
    if (p != NULL) {
        return p->cpu_id;
    }
    // Boot core before TPIDR_EL1 is programmed: derive from MPIDR_EL1.
    return aarch64_mpidr_to_cpu_id(read_mpidr_el1());
}

struct aarch64_percpu *aarch64_percpu_slot(uint32_t id) {
    if (id >= CONFIG_MAX_CPUS) {
        return NULL;
    }
    return &per_cpu[id];
}

uint32_t aarch64_online_cpu_count(void) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < CONFIG_MAX_CPUS; i++) {
        if (per_cpu[i].online) {
            n++;
        }
    }
    return n;
}

void aarch64_secondary_c_init(void) {
    uint32_t id = aarch64_cpu_id();
    if (id < CONFIG_MAX_CPUS) {
        per_cpu[id].online = true;
    }
    // Optional per-core timer hook; provided by B. Weak so the link stays
    // clean before B's timer object lands. Signature matches B's timer.h.
    extern void aarch64_timer_init(uint32_t hz) __attribute__((weak));
    if (aarch64_timer_init != NULL) {
        aarch64_timer_init(100);
    }
    kinfoln("[smp] cpu %u online", id);
    for (;;) {
        asm volatile("wfe");
    }
}

void aarch64_smp_init(void) {
    uint32_t ver = aarch64_psci_version();
    kinfoln("[smp] PSCI v%u.%u",
            (ver >> 16) & 0xFFFFu, ver & 0xFFFFu);

    uint64_t boot_mpidr = read_mpidr_el1();
    uint32_t boot_id = aarch64_mpidr_to_cpu_id(boot_mpidr);
    if (boot_id < CONFIG_MAX_CPUS) {
        per_cpu[boot_id].mpidr = boot_mpidr;
        per_cpu[boot_id].cpu_id = boot_id;
        per_cpu[boot_id].online = true;
    }

    for (uint32_t i = 1; i < CONFIG_MAX_CPUS; i++) {
        // QEMU virt: affinity Aff0 = core index, Aff1/Aff2 cluster bits 0.
        uint64_t target = (uint64_t)i;
        if (aarch64_mpidr_to_cpu_id(target) == boot_id) {
            continue;
        }
        // Entry point lives in the identity-mapped .text.boot region, so its
        // symbol address is the physical address PSCI_CPU_ON_64 expects.
        uint64_t entry = (uint64_t)(uintptr_t)&aarch64_secondary_entry;
        uint64_t ret = aarch64_psci_call(PSCI_CPU_ON_64, target, entry, 0);
        if ((int64_t)ret == PSCI_RET_SUCCESS) {
            kinfoln("[smp] cpu %u powered on (mpidr=0x%lx)", i, target);
        } else {
            // Uniprocessor machine, absent core, or firmware denied: log and
            // continue, never fault on a -smp 1 QEMU virt.
            kwarnln("[smp] CPU_ON cpu %u mpidr=0x%lx ret=0x%lx (core absent or PSCI denied)",
                    i, target, ret);
        }
    }
}

void aarch64_smp_spinlock_lock(aarch64_smp_spinlock_t *lock) {
    for (;;) {
        int32_t acquired;
        asm volatile(
            "ldaxr %w[acq], [%[lock]]\n"
            "cbnz  %w[acq], 1f\n"
            "stlxr %w[acq], %w[one], [%[lock]]\n"
            "1:\n"
            : [acq] "=&r"(acquired)
            : [lock] "r"(&lock->locked), [one] "r"((int32_t)1)
            : "memory", "cc");
        if (acquired == 0) {
            asm volatile("dmb ish");
            return;
        }
        asm volatile("wfe");
    }
}

void aarch64_smp_spinlock_unlock(aarch64_smp_spinlock_t *lock) {
    asm volatile(
        "stlr wzr, [%[lock]]\n"
        "dmb  ish\n"
        :
        : [lock] "r"(&lock->locked)
        : "memory", "cc");
}

__attribute__((weak)) void aarch64_smp_selftest(void) {
    aarch64_smp_init();
    extern void aarch64_syscall_selftest(void) __attribute__((weak));
    if (aarch64_syscall_selftest != NULL) {
        aarch64_syscall_selftest();
    }
}

#endif // __aarch64__
