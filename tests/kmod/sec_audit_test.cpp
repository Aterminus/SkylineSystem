// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT
/* ============================================================================
 * tests/kmod/sec_audit_test.cpp —— 安全审计环宿主测试
 * ----------------------------------------------------------------------------
 * 约定：唯一 main 在 test_main.cpp；本文件提供 extern "C" test_sec_audit_run()。
 * 覆盖：推入/快照字段与序号、按类别计数、start_seq 过滤、环覆盖溢出、
 * 空入参防御。
 * ==========================================================================*/
#include <security/sec_audit.h>
#include <security/sky_cap.h>

#include <cstdint>
#include <cstring>

#include "test_common.h"

extern "C" int32_t test_sec_audit_run(void)
{
    /* ---- A1: 推入 + 快照字段 / 序号单调 ---- */
    SecAuditResetForTest();
    SecAuditPush(SKY_SEC_AUDIT_CRED_CHANGE, 10, 1000, 39, 0);
    SecAuditPush(SKY_SEC_AUDIT_VPERM_DENY, 11, 1000, 32, -1);
    SecAuditPush(SKY_SEC_AUDIT_CAP_DENY, 12, 1000, CAP_KILL, -1);

    sky_sec_audit_event_t ev[8];
    const uint64_t n = SecAuditSnapshot(ev, 8, 0);
    KCHECK_EQ_U64(n, 3u);
    KCHECK_EQ(ev[0].seq, 1u);
    KCHECK_EQ(ev[1].seq, 2u);
    KCHECK_EQ(ev[2].seq, 3u);
    KCHECK_EQ(ev[0].kind, (uint32_t)SKY_SEC_AUDIT_CRED_CHANGE);
    KCHECK_EQ(ev[0].pid, 10);
    KCHECK_EQ(ev[0].uid, 1000u);
    KCHECK_EQ(ev[0].detail, 39u);
    KCHECK_EQ(ev[0].result, 0);
    KCHECK_EQ(ev[1].kind, (uint32_t)SKY_SEC_AUDIT_VPERM_DENY);
    KCHECK_EQ(ev[2].detail, (uint32_t)CAP_KILL);

    /* ---- A2: 计数与类别一致 ---- */
    sky_sec_audit_counters_t ct;
    SecAuditCounters(&ct);
    KCHECK_EQ_U64(ct.total, 3u);
    KCHECK_EQ_U64(ct.by_kind[SKY_SEC_AUDIT_CRED_CHANGE], 1u);
    KCHECK_EQ_U64(ct.by_kind[SKY_SEC_AUDIT_VPERM_DENY], 1u);
    KCHECK_EQ_U64(ct.by_kind[SKY_SEC_AUDIT_CAP_DENY], 1u);
    KCHECK_EQ_U64(ct.overflow, 0u);

    /* ---- A3: start_seq 过滤 ---- */
    const uint64_t n2 = SecAuditSnapshot(ev, 8, 2);
    KCHECK_EQ_U64(n2, 2u);
    KCHECK_EQ(ev[0].seq, 2u);

    /* ---- A4: 环覆盖溢出（推入 80 条，环容量 64） ---- */
    SecAuditResetForTest();
    for (int i = 0; i < 80; i++)
        SecAuditPush(SKY_SEC_AUDIT_KILL_DENY, 20, 2000, (uint32_t)i, -1);

    sky_sec_audit_counters_t ct2;
    SecAuditCounters(&ct2);
    KCHECK_EQ_U64(ct2.total, 80u);
    KCHECK_EQ_U64(ct2.by_kind[SKY_SEC_AUDIT_KILL_DENY], 80u);
    KCHECK(ct2.overflow > 0u);

    sky_sec_audit_event_t ring[64];
    const uint64_t n3 = SecAuditSnapshot(ring, 64, 0);
    KCHECK(n3 > 0u && n3 <= 64u);
    uint64_t last = 0;
    for (uint64_t i = 0; i < n3; i++) {
        KCHECK(ring[i].seq > last);
        last = ring[i].seq;
    }
    /* 覆盖后最早一批已丢出，快照末条序号为 80 */
    KCHECK_EQ(ring[n3 - 1].seq, 80u);

    /* ---- A5: 空入参防御 ---- */
    KCHECK_EQ_U64(SecAuditSnapshot(nullptr, 8, 0), 0u);
    KCHECK_EQ_U64(SecAuditSnapshot(ev, 0, 0), 0u);
    SecAuditCounters(nullptr);

    return 0;
}
