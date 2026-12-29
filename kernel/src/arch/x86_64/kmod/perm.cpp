//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * perm.cpp —— 跨 eco 虚拟权限系统（vperm）运行时实现
 * ============================================================================
 * 职责：
 *   - 行策略表 / 域掩码 / 有效权限求交；
 *   - 原生行(eco=0) 与 Linux 行(eco=1) 需求表；其余行 fail-closed；
 *   - 分派强制点 KmodPermDispatchGate：未收录 -ENOSYS，位不足 -EPERM；
 *   - 内存审计环（容量 16）与拒绝/管理/无上下文计数；
 *   - 管理槽 34 用到的快照/计数/落权辅助。
 * 热路径 O(1)、零堆分配、无 STL；宿主测试与内核同一份实现。
 * ==========================================================================*/
#include <kmod/kmod_internal.h>
#include <kmod/kmod_perm.h>
#include <security/sec_audit.h>

#ifdef __KERNEL_TEST_HOST__
#include <cstring>
#define perm_zero(p, n) std::memset((p), 0, (n))
#else
#include <arch/x86_64/schedule/sched.h>
#include <klib/klib.h>
#define perm_zero(p, n) _memset((p), 0, (n))
#endif

/* 宿主错误码（与 syscall_registry.cpp 口径一致；内核分支映射 errno） */
#ifdef __KERNEL_TEST_HOST__
#define PERM_SC_EPERM   (-1)
#define PERM_SC_ENOSYS  (-38)
#else
#include <errno.h>
#define PERM_SC_EPERM   (-EPERM)
#define PERM_SC_ENOSYS  (-ENOSYS)
#endif

#define VPERM_AUDIT_CAP 16u

namespace {

/* ------------------------------------------------------------------ */
/* 原生行需求表（eco=0，固定槽 0..59；60..63 未收录）                  */
/* ------------------------------------------------------------------ */
constexpr uint64_t g_native_req[KMOD_SYSCALL_CORE_MAX] = {
    /*  0 fopen          */ VPERM_FS_READ,
    /*  1 fwrite         */ VPERM_FS_WRITE,
    /*  2 fread          */ VPERM_FS_READ,
    /*  3 fclose         */ VPERM_FS_META,
    /*  4 flseek         */ VPERM_FS_META,
    /*  5 fsize          */ VPERM_FS_META,
    /*  6 thread_launch  */ VPERM_PROC_FORK,
    /*  7 gettid         */ VPERM_PROC_SELF_INFO,
    /*  8 getpid         */ VPERM_PROC_SELF_INFO,
    /*  9 exit           */ VPERM_PROC_SELF_EXIT,
    /* 10 pmmap          */ VPERM_MEM_ALLOC,
    /* 11 yield          */ VPERM_SYS_CLOCK,
    /* 12 load           */ VPERM_PROC_LOAD_EXEC,
    /* 13 launch         */ VPERM_PROC_FORK,
    /* 14 mmap           */ VPERM_MEM_MAP,
    /* 15 munmap         */ VPERM_MEM_MAP,
    /* 16 sysinfo        */ VPERM_GOV_MOD_QUERY,
    /* 17 time           */ VPERM_SYS_CLOCK,
    /* 18 arch_prctl     */ VPERM_PROC_SELF_INFO,
    /* 19 kill           */ VPERM_PROC_KILL_OTHER,
    /* 20 getrandom      */ VPERM_SYS_RANDOM,
    /* 21 dev_mmap       */ VPERM_MEM_DEVMAP,
    /* 22 mkdir          */ VPERM_FS_CREATE,
    /* 23 readdir        */ VPERM_FS_ENUM,
    /* 24 dbgsout        */ VPERM_SYS_DEBUG,
    /* 25 dev_getinfo    */ VPERM_DEV_INFO,
    /* 26 dev_ioctl      */ VPERM_DEV_IOCTL,
    /* 27 monotonic_ms   */ VPERM_SYS_CLOCK,
    /* 28 sleep_ms      */ VPERM_SYS_CLOCK,
    /* 29 kmod_info      */ VPERM_GOV_MOD_QUERY,
    /* 30 kmod_probe     */ VPERM_GOV_MOD_QUERY,
    /* 31 child_event    */ VPERM_PROC_SELF_INFO,
    /* 32 sched_ctl      */ VPERM_GOV_SCHED_CTL,
    /* 33 eco            */ VPERM_PROC_SWITCH_ECO,
    /* 34 vperm          */ 0ull, /* 由 sc_vperm_impl 内部按操作授权 */
    /* 35 getuid         */ VPERM_PROC_SELF_INFO,
    /* 36 geteuid        */ VPERM_PROC_SELF_INFO,
    /* 37 getgid         */ VPERM_PROC_SELF_INFO,
    /* 38 getegid        */ VPERM_PROC_SELF_INFO,
    /* 39 setuid         */ VPERM_PROC_SET_CRED,
    /* 40 setgid         */ VPERM_PROC_SET_CRED,
    /* 41 setreuid       */ VPERM_PROC_SET_CRED,
    /* 42 setregid       */ VPERM_PROC_SET_CRED,
    /* 43 setresuid      */ VPERM_PROC_SET_CRED,
    /* 44 getresuid      */ VPERM_PROC_SELF_INFO,
    /* 45 setresgid      */ VPERM_PROC_SET_CRED,
    /* 46 getresgid      */ VPERM_PROC_SELF_INFO,
    /* 47 setfsuid       */ VPERM_PROC_SET_CRED,
    /* 48 setfsgid       */ VPERM_PROC_SET_CRED,
    /* 49 getgroups      */ VPERM_PROC_SELF_INFO,
    /* 50 setgroups      */ VPERM_PROC_SET_CRED,
    /* 51 umask          */ VPERM_PROC_SET_CRED,
    /* 52 stat           */ VPERM_FS_READ,
    /* 53 chmod          */ VPERM_FS_META,
    /* 54 chown          */ VPERM_FS_META,
    /* 55 login          */ VPERM_PROC_SET_CRED,
    /* 56 logout         */ VPERM_PROC_SET_CRED,
    /* 57 userdb_lookup  */ VPERM_PROC_SELF_INFO,
    /* 58 session_info   */ VPERM_PROC_SELF_INFO,
    /* 59 access         */ VPERM_FS_READ,
};

constexpr uint32_t kNativeKnownMax = 60u; /* 0..59 已收录 */

/* Linux 行需求表（eco=1，374 条已收录；其余号段未收录），由 staging 生成脚本产出 */
#include "perm_linux_req.inc"

/* ------------------------------------------------------------------ */
/* 运行时状态                                                         */
/* ------------------------------------------------------------------ */
uint64_t g_eco_policy[KMOD_ECO_MAX];
vperm_audit_record_t g_audit_ring[VPERM_AUDIT_CAP];
volatile uint32_t g_audit_head;   /* 下一条写入位置；seq = head 单调递增 */
vperm_audit_counters_t g_perm_counters;
volatile int32_t g_perm_lock = 0;

#ifdef __KERNEL_TEST_HOST__
/* 宿主测试上下文：无内核 proc_t，由测试钩子直接注入 */
struct perm_test_ctx {
    int active;
    uint32_t eco;
    uint64_t vperm;
    int32_t pid;
};
perm_test_ctx g_test_ctx;
#endif

/* 域掩码表（下标 = enum vperm_domain） */
constexpr uint64_t g_domain_masks[VPERM_DOMAIN__COUNT] = {
    /* ROOT           */ VPERM_VALID_MASK,
    /* NATIVE_TRUSTED */ VPERM_NATIVE_TRUSTED_MASK,
    /* NATIVE_USER    */ VPERM_NATIVE_USER_MASK,
    /* LINUX_COMPAT   */ VPERM_LINUX_COMPAT_MASK,
    /* SANDBOX        */ VPERM_SANDBOX_MASK,
    /* MINIMAL        */ VPERM_MINIMAL_MASK,
};

void perm_record_reject(uint32_t eco, int32_t pid, uint32_t nr, uint64_t req)
{
    uint64_t flags = kmod_lock_acquire(&g_perm_lock);
    const uint32_t slot = g_audit_head % VPERM_AUDIT_CAP;
    vperm_audit_record_t *rec = &g_audit_ring[slot];
    rec->eco = eco;
    rec->pid = pid;
    rec->nr = nr;
    rec->pad = 0u;
    rec->req_bits = req & VPERM_VALID_MASK;
    rec->seq = (uint64_t)g_audit_head + 1u;
    g_audit_head++;
    if (g_audit_head > VPERM_AUDIT_CAP)
        __atomic_fetch_add(&g_perm_counters.audit_overflow, 1,
                           __ATOMIC_RELAXED);
    kmod_lock_release(&g_perm_lock, flags);
}

#ifdef __KERNEL_TEST_HOST__
const perm_test_ctx *perm_current(void)
{
    return g_test_ctx.active ? &g_test_ctx : nullptr;
}
#else
proc_t *perm_current(void)
{
    return Schedule::this_proc();
}
#endif

} // namespace

/* ================================================================== */
/* 生命周期                                                           */
/* ================================================================== */
extern "C" int32_t KmodPermInit(void)
{
    for (uint32_t e = 0; e < KMOD_ECO_MAX; e++)
        g_eco_policy[e] = KmodPermRowPolicyConst(e);

    uint64_t flags = kmod_lock_acquire(&g_perm_lock);
    for (uint32_t i = 0; i < VPERM_AUDIT_CAP; i++) {
        perm_zero(&g_audit_ring[i], sizeof(g_audit_ring[i]));
    }
    g_audit_head = 0u;
    kmod_lock_release(&g_perm_lock, flags);

    perm_zero(&g_perm_counters, sizeof(g_perm_counters));

#ifdef __KERNEL_TEST_HOST__
    perm_zero(&g_test_ctx, sizeof(g_test_ctx));
#endif
    return KMOD_OK;
}

/* ================================================================== */
/* 策略/掩码观测                                                      */
/* ================================================================== */
extern "C" uint64_t KmodPermRowPolicy(uint32_t eco)
{
    if (eco >= KMOD_ECO_MAX)
        return 0ull;
    return g_eco_policy[eco];
}

extern "C" uint64_t KmodPermDomainMask(uint32_t domain)
{
    if (domain >= VPERM_DOMAIN__COUNT)
        return 0ull;
    return g_domain_masks[domain] & VPERM_VALID_MASK;
}

extern "C" uint64_t KmodPermEffective(uint64_t vperm, uint32_t eco)
{
    return KmodPermRowPolicy(eco) & (vperm & VPERM_VALID_MASK);
}

extern "C" uint64_t KmodPermApplyDomain(uint32_t domain, uint32_t eco)
{
    return KmodPermDomainMask(domain) & KmodPermRowPolicy(eco);
}

/* ================================================================== */
/* 分派强制点                                                         */
/* ================================================================== */
extern "C" int32_t KmodPermDispatchGate(uint32_t eco, uint32_t nr)
{
#ifdef __KERNEL_TEST_HOST__
    const perm_test_ctx *cur = perm_current();
#else
    proc_t *cur = perm_current();
#endif
    if (!cur) {
        /* 无进程上下文（内核线程/宿主直调）：放行，记 contextless 观测。 */
        __atomic_fetch_add(&g_perm_counters.contextless, 1, __ATOMIC_RELAXED);
        return KMOD_OK;
    }

    uint64_t req = 0ull;
    int known = 0;

    if (eco == KMOD_ECO_NATIVE) {
        if (nr < KMOD_SYSCALL_CORE_MAX) {
            if (nr < kNativeKnownMax) {
                req = g_native_req[nr];
                known = 1;
            }
        } else if (nr >= KMOD_SYSCALL_DYNAMIC_MIN &&
                   nr <= KMOD_SYSCALL_DYNAMIC_MAX) {
            /* 动态命名空间槽：保守按自省位对待 */
            req = VPERM_PROC_SELF_INFO;
            known = 1;
        }
    } else if (eco == KMOD_ECO_EXTERNAL) {
        if (nr < KMOD_ECO_SYSCALL_MAX && g_linux_req_known[nr]) {
            req = g_linux_req[nr];
            known = 1;
        }
    }
    /* eco 2..15：行策略为 0，需求表未注册，一律 fail-closed。 */

    if (!known) {
#ifdef __KERNEL_TEST_HOST__
        const int32_t pid = cur->pid;
        const uint32_t uid = 0u;
#else
        const int32_t pid = (int32_t)cur->id;
        const uint32_t uid = cur->cred.uid;
#endif
        perm_record_reject(eco, pid, nr, 0ull);
        SecAuditPush(SKY_SEC_AUDIT_VPERM_DENY, pid, uid, nr, PERM_SC_ENOSYS);
        __atomic_fetch_add(&g_perm_counters.reject_total, 1, __ATOMIC_RELAXED);
        if (eco < KMOD_ECO_MAX)
            __atomic_fetch_add(&g_perm_counters.reject_by_eco[eco], 1,
                               __ATOMIC_RELAXED);
        return PERM_SC_ENOSYS;
    }

    const uint64_t row = KmodPermRowPolicy(eco);
#ifdef __KERNEL_TEST_HOST__
    const uint64_t eff = row & cur->vperm;
#else
    const uint64_t eff = row & (__atomic_load_n(&cur->vperm, __ATOMIC_ACQUIRE) &
                                VPERM_VALID_MASK);
#endif
    if ((eff & req) != req) {
#ifdef __KERNEL_TEST_HOST__
        const int32_t pid = cur->pid;
        const uint32_t uid = 0u;
#else
        const int32_t pid = (int32_t)cur->id;
        const uint32_t uid = cur->cred.uid;
#endif
        perm_record_reject(eco, pid, nr, req);
        SecAuditPush(SKY_SEC_AUDIT_VPERM_DENY, pid, uid, nr, PERM_SC_EPERM);
        __atomic_fetch_add(&g_perm_counters.reject_total, 1, __ATOMIC_RELAXED);
        if (eco < KMOD_ECO_MAX)
            __atomic_fetch_add(&g_perm_counters.reject_by_eco[eco], 1,
                               __ATOMIC_RELAXED);
        return PERM_SC_EPERM;
    }
    return KMOD_OK;
}

/* ================================================================== */
/* 审计快照 / 计数                                                    */
/* ================================================================== */
extern "C" uint64_t KmodPermAuditSnapshot(vperm_audit_record_t *out, uint64_t cap,
                                          uint64_t start_seq)
{
    if (!out || cap == 0u)
        return 0u;
    vperm_audit_record_t local[VPERM_AUDIT_CAP];
    uint32_t n = 0u;
    uint64_t flags = kmod_lock_acquire(&g_perm_lock);
    for (uint32_t i = 0; i < VPERM_AUDIT_CAP; i++) {
        const vperm_audit_record_t *rec = &g_audit_ring[i];
        if (rec->seq == 0u || rec->seq < start_seq)
            continue;
        local[n++] = *rec;
    }
    kmod_lock_release(&g_perm_lock, flags);

    /* 环形覆盖后槽位序不等于序号序；按 seq 升序插入排序后再出队。 */
    for (uint32_t i = 1u; i < n; i++) {
        vperm_audit_record_t key = local[i];
        uint32_t j = i;
        while (j > 0u && local[j - 1].seq > key.seq) {
            local[j] = local[j - 1];
            j--;
        }
        local[j] = key;
    }

    const uint64_t written = n < cap ? (uint64_t)n : cap;
    for (uint64_t i = 0; i < written; i++)
        out[i] = local[i];
    return written;
}

extern "C" void KmodPermAuditCounters(vperm_audit_counters_t *out)
{
    if (!out)
        return;
    uint64_t flags = kmod_lock_acquire(&g_perm_lock);
    *out = g_perm_counters;
    kmod_lock_release(&g_perm_lock, flags);
}

/* 管理操作计数（SET/审计读取等受信操作），供管理槽调用。 */
extern "C" void KmodPermAdminOp(void)
{
    __atomic_fetch_add(&g_perm_counters.admin_ops, 1, __ATOMIC_RELAXED);
}

#ifdef __KERNEL_TEST_HOST__
/* ================================================================== */
/* 宿主测试钩子                                                       */
/* ================================================================== */
extern "C" void KmodPermSetCurrentForTest(int active, uint32_t eco, uint64_t vperm,
                                          uint64_t pid)
{
    g_test_ctx.active = active ? 1 : 0;
    g_test_ctx.eco = eco;
    g_test_ctx.vperm = vperm & VPERM_VALID_MASK;
    g_test_ctx.pid = (int32_t)pid;
}

extern "C" void KmodPermResetForTest(void)
{
    perm_zero(&g_test_ctx, sizeof(g_test_ctx));
}

extern "C" uint64_t KmodPermNativeReq(uint32_t nr, int *known)
{
    if (nr < KMOD_SYSCALL_CORE_MAX && nr < kNativeKnownMax) {
        if (known) *known = 1;
        return g_native_req[nr];
    }
    if (known) *known = 0;
    return 0ull;
}

extern "C" uint64_t KmodPermLinuxReq(uint32_t nr, int *known)
{
    if (nr < KMOD_ECO_SYSCALL_MAX && g_linux_req_known[nr]) {
        if (known) *known = 1;
        return g_linux_req[nr];
    }
    if (known) *known = 0;
    return 0ull;
}

extern "C" uint32_t KmodPermLinuxKnownCount(void)
{
    uint32_t n = 0u;
    for (uint32_t i = 0; i < KMOD_ECO_SYSCALL_MAX; i++)
        if (g_linux_req_known[i])
            n++;
    return n;
}
#endif
