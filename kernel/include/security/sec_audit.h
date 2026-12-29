//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * sec_audit.h —— 内核安全审计环（凭据/权限/能力/信号拒绝事件）
 * ----------------------------------------------------------------------------
 * 固定容量环形缓冲（64 条，零堆分配）+ 按类别原子计数；布局冻结，扩展升 ABI。
 * 事件来源：凭据变更/登录成败、文件权限拒绝、vperm 分派拒绝、能力拒绝、
 * 跨进程信号拒绝。宿主测试与内核同一份实现。
 * ==========================================================================*/
#ifndef _SKY_SEC_AUDIT_H_
#define _SKY_SEC_AUDIT_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 事件类别 */
typedef enum sky_sec_audit_kind {
    SKY_SEC_AUDIT_CRED_CHANGE = 0,  /* setuid/setgid 类凭据变更成功 */
    SKY_SEC_AUDIT_CRED_LOGIN_FAIL,  /* 登录失败 */
    SKY_SEC_AUDIT_FS_PERM_DENY,     /* 文件权限拒绝 */
    SKY_SEC_AUDIT_VPERM_DENY,       /* vperm 分派拒绝 */
    SKY_SEC_AUDIT_CAP_DENY,         /* 能力判定拒绝 */
    SKY_SEC_AUDIT_KILL_DENY,        /* 跨进程信号拒绝 */
    SKY_SEC_AUDIT_KIND__COUNT,
} sky_sec_audit_kind_t;

/* 审计事件（字段布局冻结） */
typedef struct sky_sec_audit_event {
    uint64_t seq;      /* 单调递增序号（从 1 起） */
    uint32_t kind;    /* sky_sec_audit_kind_t */
    int32_t  pid;     /* 事件主体进程；取不到填 0 */
    uint32_t uid;     /* 事件主体 uid；取不到填 0 */
    uint32_t detail;  /* 能力位号 / 系统调用号，按类别解释 */
    int32_t  result;  /* 0 放行；负 errno 拒绝 */
    uint32_t pad;
} sky_sec_audit_event_t;

/* 审计计数（布局冻结） */
typedef struct sky_sec_audit_counters {
    uint64_t total;                              /* 累计事件数 */
    uint64_t by_kind[SKY_SEC_AUDIT_KIND__COUNT];/* 按类别计数 */
    uint64_t overflow;                           /* 环覆盖丢弃次数 */
} sky_sec_audit_counters_t;

/* 推入一条事件（并发安全；环满覆盖最旧记录并累加 overflow）。 */
void SecAuditPush(uint32_t kind, int32_t pid, uint32_t uid,
                  uint32_t detail, int32_t result);

/* 快照：拷贝 seq >= start_seq 的事件，最多 cap 条；返回写入条数。 */
uint64_t SecAuditSnapshot(sky_sec_audit_event_t *out, uint64_t cap,
                          uint64_t start_seq);

/* 计数快照拷贝；out 为空直接返回。 */
void SecAuditCounters(sky_sec_audit_counters_t *out);

#ifdef __KERNEL_TEST_HOST__
/* 宿主测试：清空环与计数（不影响内核构建）。 */
void SecAuditResetForTest(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _SKY_SEC_AUDIT_H_ */
