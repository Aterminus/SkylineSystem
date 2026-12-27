//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * sky_cred.h —— 身份/凭据共享 ABI（kernel.cred.v1，纯 C 兼容，32 位打包固定）
 * ============================================================================
 * 本头是内核、内建组件、SSFL 与宿主测试之间唯一固定的二进制边界：
 * 结构体布局冻结；任何字段增减必须升 SKY_CRED_ABI_VERSION 并同步
 * kmod_abi.h 的 KMOD_CONTRACT_KERNEL_CRED。
 *
 * 语义分工（与契约 §3/§4/§5/§7 一致）：
 *   - uid/gid 族管对象归属与文件权限判断；
 *   - vperm（kmod/kmod_perm.h）是 ECO 系统调用门禁，两者互不替代。
 * ==========================================================================*/
#ifndef _SKY_CRED_H_
#define _SKY_CRED_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 凭据子系统总开关（Agent 1 的 skylin_config.h 注入 CONFIG_UID_GID）。
   默认开；关闭时 ABI 结构仍保留，规则实现退化为 root 桩（见 cred.cpp）。 */
#ifndef CONFIG_UID_GID
#define CONFIG_UID_GID 1
#endif

#define SKY_CRED_ABI_VERSION   1u
#define SKY_CRED_MAX_GROUPS    32u

/* 未占用/不变哨兵：setreuid/setresuid 等调用中 -1(0xFFFFFFFF) 表示该项不变；
   lookup 找不到条目时返回 SKY_INVALID_ID。 */
#define SKY_INVALID_ID         0xFFFFFFFFu
/* 无会话（session_id 初值与注销后取值）。 */
#define SKY_SESSION_NONE      0u

/* access() 权限位（与 POSIX R_OK/W_OK/X_OK/F_OK 对应） */
#define SKY_ACCESS_F_OK        0u
#define SKY_ACCESS_X_OK        1u
#define SKY_ACCESS_W_OK        2u
#define SKY_ACCESS_R_OK        4u

/* ------------------------------------------------------------------ */
/* 进程凭据                                                             */
/* ------------------------------------------------------------------ */
typedef struct sky_cred {
    uint32_t uid;     /* 真实用户 ID */
    uint32_t euid;    /* 有效用户 ID（权限判定主依据） */
    uint32_t suid;    /* 保存的设置用户 ID（exec setuid 位遗留） */
    uint32_t fsuid;   /* 文件系统用户 ID（FS 归属/检查，跟随 euid 的规则见 cred.cpp） */
    uint32_t gid;
    uint32_t egid;
    uint32_t sgid;
    uint32_t fsgid;
    uint32_t ngroups;
    uint32_t groups[SKY_CRED_MAX_GROUPS];
    uint32_t session_id;  /* 所属登录会话；0 = 无会话 */
    uint32_t securebits;  /* 保留：特权位剥离标记（检测位落位，策略后续扩展） */
} sky_cred_t;

/* ------------------------------------------------------------------ */
/* 用户/组数据库记录                                                    */
/* ------------------------------------------------------------------ */
typedef struct sky_user_info {
    uint32_t uid;
    uint32_t gid;
    uint32_t ngroups;
    uint32_t flags;
    char name[32];
    char home[64];
    char shell[32];
    uint32_t groups[SKY_CRED_MAX_GROUPS];
} sky_user_info_t;

typedef struct sky_group_info {
    uint32_t gid;
    uint32_t flags;
    uint32_t pad[2];
    char name[32];
} sky_group_info_t;

/* ------------------------------------------------------------------ */
/* 登录会话记录（会话表固定 16 项）                                     */
/* ------------------------------------------------------------------ */
typedef struct sky_session_info {
    uint32_t sid;
    uint32_t uid;
    uint32_t gid;
    uint32_t active;
    uint32_t pid;
    uint32_t tty;
    uint32_t started_ms;
    uint32_t pad;
    char name[32];
    char tty_name[32];
} sky_session_info_t;

/* ------------------------------------------------------------------ */
/* 文件属主/权限统计（Agent 4 的 stat 输出；这里冻结线格式）             */
/* ------------------------------------------------------------------ */
typedef struct sky_stat {
    uint64_t ino;
    uint64_t size;
    uint64_t blocks512;
    uint64_t mtime;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t nlink;
} sky_stat_t;

/* ---- 布局尺寸自检（ABI 冻结；C 用 _Static_assert，C++ 用 static_assert） ---- */
#ifdef __cplusplus
#define SKY_CRED_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define SKY_CRED_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

SKY_CRED_STATIC_ASSERT(sizeof(sky_cred_t)      == 172u, "sky_cred_t layout frozen");
SKY_CRED_STATIC_ASSERT(sizeof(sky_user_info_t) == 272u, "sky_user_info_t layout frozen");
SKY_CRED_STATIC_ASSERT(sizeof(sky_group_info_t) == 48u, "sky_group_info_t layout frozen");
SKY_CRED_STATIC_ASSERT(sizeof(sky_session_info_t) == 96u, "sky_session_info_t layout frozen");
SKY_CRED_STATIC_ASSERT(sizeof(sky_stat_t)      == 48u, "sky_stat_t layout frozen");

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* _SKY_CRED_H_ */
