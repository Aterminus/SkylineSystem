//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * sec_audit.cpp —— 内核安全审计环实现
 * ----------------------------------------------------------------------------
 * 固定容量 64；写序号原子单调递增；环内覆盖时累加 overflow 计数。快照按 seq
 * 升序出队（环形覆盖后槽位序不等于序号序）。零堆分配、无 STL。
 * ==========================================================================*/
#include <security/sec_audit.h>
#include <kmod/kmod_platform.h>

#ifdef __KERNEL_TEST_HOST__
#include <cstring>
#define audit_zero(p, n) std::memset((p), 0, (n))
#else
#include <klib/klib.h>
#define audit_zero(p, n) _memset((p), 0, (n))
#endif

#define SEC_AUDIT_CAP 64u

/* 布局冻结自检（C++ 编译单元） */
static_assert(sizeof(sky_sec_audit_event_t) == 32u,
              "sky_sec_audit_event_t layout frozen");
static_assert(sizeof(sky_sec_audit_counters_t) ==
              8u + 8u * SKY_SEC_AUDIT_KIND__COUNT + 8u,
              "sky_sec_audit_counters_t layout frozen");

namespace {

sky_sec_audit_event_t g_ring[SEC_AUDIT_CAP];
volatile uint32_t g_head;                 /* 下一条写入位置；seq = head + 1 */
volatile int32_t g_audit_lock = 0;
sky_sec_audit_counters_t g_counters;

} // namespace

extern "C" void SecAuditPush(uint32_t kind, int32_t pid, uint32_t uid,
                             uint32_t detail, int32_t result)
{
    if (kind >= SKY_SEC_AUDIT_KIND__COUNT)
        kind = SKY_SEC_AUDIT_CAP_DENY;

    uint64_t flags = kmod_lock_acquire(&g_audit_lock);
    const uint32_t slot = g_head % SEC_AUDIT_CAP;
    sky_sec_audit_event_t *ev = &g_ring[slot];
    ev->seq    = (uint64_t)g_head + 1u;
    ev->kind   = kind;
    ev->pid    = pid;
    ev->uid    = uid;
    ev->detail = detail;
    ev->result = result;
    ev->pad    = 0u;
    g_head++;
    if (g_head > SEC_AUDIT_CAP)
        __atomic_fetch_add(&g_counters.overflow, 1, __ATOMIC_RELAXED);
    kmod_lock_release(&g_audit_lock, flags);

    __atomic_fetch_add(&g_counters.total, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_counters.by_kind[kind], 1, __ATOMIC_RELAXED);
}

extern "C" uint64_t SecAuditSnapshot(sky_sec_audit_event_t *out, uint64_t cap,
                                     uint64_t start_seq)
{
    if (!out || cap == 0u)
        return 0u;

    sky_sec_audit_event_t local[SEC_AUDIT_CAP];
    uint32_t n = 0u;
    uint64_t flags = kmod_lock_acquire(&g_audit_lock);
    for (uint32_t i = 0u; i < SEC_AUDIT_CAP; i++) {
        const sky_sec_audit_event_t *ev = &g_ring[i];
        if (ev->seq == 0u || ev->seq < start_seq)
            continue;
        local[n++] = *ev;
    }
    kmod_lock_release(&g_audit_lock, flags);

    /* 按 seq 升序插入排序（覆盖后槽位序不等于序号序） */
    for (uint32_t i = 1u; i < n; i++) {
        sky_sec_audit_event_t key = local[i];
        uint32_t j = i;
        while (j > 0u && local[j - 1].seq > key.seq) {
            local[j] = local[j - 1];
            j--;
        }
        local[j] = key;
    }

    const uint64_t written = n < cap ? (uint64_t)n : cap;
    for (uint64_t i = 0u; i < written; i++)
        out[i] = local[i];
    return written;
}

extern "C" void SecAuditCounters(sky_sec_audit_counters_t *out)
{
    if (!out)
        return;
    uint64_t flags = kmod_lock_acquire(&g_audit_lock);
    *out = g_counters;
    kmod_lock_release(&g_audit_lock, flags);
}

#ifdef __KERNEL_TEST_HOST__
extern "C" void SecAuditResetForTest(void)
{
    uint64_t flags = kmod_lock_acquire(&g_audit_lock);
    audit_zero(g_ring, sizeof(g_ring));
    g_head = 0u;
    audit_zero(&g_counters, sizeof(g_counters));
    kmod_lock_release(&g_audit_lock, flags);
}
#endif
