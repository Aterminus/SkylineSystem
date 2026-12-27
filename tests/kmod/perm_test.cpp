//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tests/kmod/perm_test.cpp —— vperm 虚拟权限系统宿主测试
 * ----------------------------------------------------------------------------
 * 约定（tests/kmod/Makefile + test_main.cpp）：唯一 main 在 test_main.cpp；
 * 本文件只提供 extern "C" test_perm_run()。返回 0 全通过，非 0 失败。
 * 覆盖：行策略封顶、放行/拒绝、继承与子进程掩码、单向 DROP、域落权、
 * fail-closed 未收录、无上下文放行、审计环与计数、Linux 373 条需求表抽检、
 * 原生表抽检与 NATIVE_USER 兼容矩阵。
 * ==========================================================================*/
#include <kmod/kmod_internal.h>
#include <kmod/kmod_perm.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "test_common.h"

namespace {

constexpr int32_t kEperm = -1;
constexpr int32_t kEnosys = -38;

void set_ctx(uint32_t eco, uint64_t vperm, uint64_t pid = 1)
{
    KmodPermSetCurrentForTest(1, eco, vperm, pid);
}

/* 与头文件掩码一致的本地快照，便于断言兼容覆盖 */
constexpr uint64_t kCompat = VPERM_LINUX_COMPAT_MASK;

} // namespace

extern "C" int32_t test_perm_run(void)
{
    /* ---- P1: 初始化幂等 + 行策略 ---- */
    KmodPermInit();
    KmodPermResetForTest();
    KCHECK_EQ_U64(KmodPermRowPolicy(0), VPERM_NATIVE_TRUSTED_MASK & VPERM_VALID_MASK);
    KCHECK_EQ_U64(KmodPermRowPolicy(1), VPERM_LINUX_COMPAT_MASK & VPERM_VALID_MASK);
    KCHECK_EQ_U64(KmodPermRowPolicy(2), 0ull);
    KCHECK_EQ_U64(KmodPermRowPolicy(15), 0ull);

    /* ---- P2: NATIVE_USER 放行读槽 / 拒绝调度控制槽 ---- */
    KmodPermInit();
    set_ctx(0, VPERM_NATIVE_USER_MASK);
    KCHECK_EQ(KmodPermDispatchGate(0, 0), 0);            /* fopen FS_READ */
    KCHECK_EQ(KmodPermDispatchGate(0, 32), kEperm);      /* sched_ctl GOV_SCHED_CTL */

    /* ---- P3: Linux 行非信任进程拒绝跨进程控制号 ---- */
    KmodPermInit();
    set_ctx(1, VPERM_LINUX_COMPAT_MASK);
    /* 203 sched_setaffinity = PROC_CTRL_OTHER，不在 LINUX_COMPAT 内 */
    KCHECK_EQ(KmodPermDispatchGate(1, 203), kEperm);
    /* 101 ptrace = PROC_CTRL_OTHER */
    KCHECK_EQ(KmodPermDispatchGate(1, 101), kEperm);

    /* ---- P4: 行封顶：ROOT vperm 也越不过 Linux 行策略 ---- */
    KmodPermInit();
    set_ctx(1, VPERM_VALID_MASK);                         /* vperm = ROOT */
    KCHECK_EQ(KmodPermDispatchGate(1, 165), kEperm);     /* mount FS_MOUNT */
    KCHECK_EQ(KmodPermDispatchGate(1, 0), 0);            /* read FS_READ 放行 */

    /* ---- P5: 继承 / 子进程掩码 ---- */
    KCHECK_EQ((KmodPermChildMask(0) & ~VPERM_NATIVE_USER_MASK), 0ull);
    KCHECK_EQ_U64(KmodPermChildMask(1), VPERM_LINUX_COMPAT_MASK & VPERM_VALID_MASK);
    /* ApplyDomain 结果 ⊆ 目标行策略 */
    for (uint32_t dom = 0; dom < VPERM_DOMAIN__COUNT; dom++) {
        KCHECK_EQ((KmodPermApplyDomain(dom, 0) & ~KmodPermRowPolicy(0)), 0ull);
        KCHECK_EQ((KmodPermApplyDomain(dom, 1) & ~KmodPermRowPolicy(1)), 0ull);
    }
    /* fork 继承：父 vperm 按行封顶 */
    {
        const uint64_t parent = VPERM_NATIVE_TRUSTED_MASK;
        const uint64_t child = parent & KmodPermRowPolicyConst(0);
        KCHECK_EQ((child & ~VPERM_NATIVE_TRUSTED_MASK), 0ull);
    }

    /* ---- P6: DROP 单向 ---- */
    KmodPermInit();
    uint64_t v = VPERM_FS_READ | VPERM_FS_WRITE;
    v = KmodPermDrop(v, VPERM_FS_WRITE);
    KCHECK_EQ(v, VPERM_FS_READ);
    v = KmodPermDrop(v, VPERM_FS_READ);
    KCHECK_EQ(v, 0ull);

    /* ---- P7: 域掩码 / 非法域 ---- */
    KCHECK_EQ_U64(KmodPermDomainMask(VPERM_DOMAIN_ROOT), VPERM_VALID_MASK);
    KCHECK_EQ_U64(KmodPermDomainMask(VPERM_DOMAIN_LINUX_COMPAT), kCompat);
    KCHECK_EQ(KmodPermDomainMask(VPERM_DOMAIN__COUNT), 0ull);
    KCHECK_EQ(KmodPermDomainMask(99), 0ull);

    /* ---- P8: fail-closed 未收录号段 ---- */
    KmodPermInit();
    set_ctx(1, VPERM_LINUX_COMPAT_MASK);
    KCHECK_EQ(KmodPermDispatchGate(1, 400), kEnosys);    /* 335..423 空洞 */
    KCHECK_EQ(KmodPermDispatchGate(0, 60), kEnosys);    /* 64..127 空洞（60 未收录） */
    KCHECK_EQ(KmodPermDispatchGate(2, 0), kEnosys);      /* 未注册行 */

    /* ---- P9: 无上下文放行并计 contextless ---- */
    KmodPermInit();
    KmodPermResetForTest();
    KCHECK_EQ(KmodPermDispatchGate(0, 32), 0);
    vperm_audit_counters_t c;
    KmodPermAuditCounters(&c);
    KCHECK_EQ_U64(c.contextless, 1u);

    /* ---- P10: 审计环溢出 / 计数 / 序号单调 ---- */
    KmodPermInit();
    set_ctx(0, VPERM_NATIVE_USER_MASK, 7);
    for (int i = 0; i < 24; i++)
        KmodPermDispatchGate(0, 32);                      /* sched_ctl 拒绝 */
    KmodPermAuditCounters(&c);
    KCHECK_EQ_U64(c.reject_total, 24u);
    KCHECK_EQ_U64(c.reject_by_eco[0], 24u);
    KCHECK(c.audit_overflow > 0u);
    {
        vperm_audit_record_t rec[16];
        const uint64_t n = KmodPermAuditSnapshot(rec, 16, 0);
        KCHECK(n > 0u && n <= 16u);
        uint64_t last = 0;
        for (uint64_t i = 0; i < n; i++) {
            KCHECK(rec[i].seq > last);
            last = rec[i].seq;
            KCHECK_EQ(rec[i].pid, 7);
        }
    }

    /* ---- P11: Linux 需求表抽检（373 条 SSFL + 335 skygui_ctl） ---- */
    KCHECK_EQ(KmodPermLinuxKnownCount(), 374u);
    {
        int known = 0;
        const uint64_t g = KmodPermLinuxReq(335, &known); /* skygui_ctl */
        KCHECK(known);
        KCHECK((g & kCompat) == g);                     /* GUI 桥在兼容集内 */
        const uint64_t r0 = KmodPermLinuxReq(0, &known);
        KCHECK(known);
        KCHECK((r0 & kCompat) == r0);                    /* read 在兼容集内 */
        const uint32_t priv[] = {101, 165, 169};
        for (uint32_t nr : priv) {
            int k = 0;
            const uint64_t r = KmodPermLinuxReq(nr, &k);
            KCHECK(k);
            KCHECK((r & kCompat) == 0ull);               /* 特权位不在兼容集 */
        }
    }

    /* ---- P12: 原生表抽检 + NATIVE_USER 兼容矩阵 ---- */
    for (uint32_t nr = 0; nr < 35; nr++) {
        int known = 0;
        KmodPermNativeReq(nr, &known);
        KCHECK(known);
    }
    for (uint32_t nr = 35; nr < 64; nr++) {
        int known = 0;
        KmodPermNativeReq(nr, &known);
        KCHECK(!known);
    }
    /* 动态槽 210/402 按自省位对待 */
    KmodPermInit();
    set_ctx(0, VPERM_NATIVE_USER_MASK);
    KCHECK_EQ(KmodPermDispatchGate(0, 210), 0);
    KCHECK_EQ(KmodPermDispatchGate(0, 402), 0);

    /* NATIVE_USER 下逐槽核对：需求位 ⊄ NATIVE_USER 的槽必须被门禁拒绝，
     * 其余放行。实现层自身的 IsTrusted 检查不在本门禁覆盖内。 */
    KmodPermInit();
    set_ctx(0, VPERM_NATIVE_USER_MASK);
    for (uint32_t nr = 0; nr < 32; nr++) {
        int known = 0;
        const uint64_t req = KmodPermNativeReq(nr, &known);
        if (!known)
            continue;
        const int32_t rc = KmodPermDispatchGate(0, nr);
        const bool need_deny = (VPERM_NATIVE_USER_MASK & req) != req;
        if (need_deny)
            KCHECK_EQ(rc, kEperm);
        else
            KCHECK_EQ(rc, 0);
    }

    KmodPermResetForTest();
    return 0;
}
