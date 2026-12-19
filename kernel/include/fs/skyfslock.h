// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * 文件系统挂载点锁：线程所有者 + 递归深度 + 中断保存。
 * 磁盘 I/O 期间 AHCI 轮询会短暂开中断，必须按线程而不是 CPU 认所有者；
 * 等待者开中断让出 CPU，避免把定时器/TLB shootdown 饿死。
 */
#pragma once
#ifndef _SKYFSLOCK_H_
#define _SKYFSLOCK_H_

#include <stdint.h>
#include <arch/x86_64/schedule/sched.h>
#include <arch/x86_64/smp/smp.h>

struct SkyFsLock {
    volatile uint64_t owner;
    volatile uint32_t depth;
    uint64_t flags;
};

static inline uint64_t skyfs_read_rflags(void)
{
    uint64_t f;
    __asm__ volatile("pushfq; popq %0" : "=r"(f) :: "memory");
    return f;
}
static inline void skyfs_cli(void) { __asm__ volatile("cli" ::: "memory"); }
static inline void skyfs_sti(void) { __asm__ volatile("sti" ::: "memory"); }

static inline void skyfs_lock_acquire(SkyFsLock *lk)
{
    uint64_t me = (uint64_t)(uintptr_t)Schedule::this_thread();
    bool sched_ready = (me != 0);
    if (!me)
        me = 0x8000000000000000ULL | (uint64_t)this_cpu()->id;

    if (__atomic_load_n(&lk->owner, __ATOMIC_ACQUIRE) == me) {
        lk->depth++;
        skyfs_cli();
        return;
    }
    uint64_t flags = skyfs_read_rflags();
    for (;;) {
        uint64_t expected = 0;
        if (__atomic_compare_exchange_n(&lk->owner, &expected, me, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            lk->depth = 1;
            lk->flags = flags;
            skyfs_cli();
            return;
        }
        if (__atomic_load_n(&lk->owner, __ATOMIC_ACQUIRE) == me) {
            lk->depth++;
            skyfs_cli();
            return;
        }
        skyfs_sti();
        if (sched_ready)
            Schedule::Yield();
        else
            __asm__ volatile("pause");
        skyfs_cli();
    }
}

static inline void skyfs_lock_release(SkyFsLock *lk)
{
    if (lk->depth > 1) {
        lk->depth--;
        return;
    }
    lk->depth = 0;
    __atomic_store_n(&lk->owner, 0, __ATOMIC_RELEASE);
    if (lk->flags & 0x200ULL)
        skyfs_sti();
    else
        skyfs_cli();
}

#endif