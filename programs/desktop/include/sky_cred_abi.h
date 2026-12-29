//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
//
// sky_cred_abi.h —— 用户态多用户/会话 ABI（与 kernel/include/security/sky_cred.h
// 冻结布局对齐；lib 目录不承载该头，故在 programs 内本地维护一份）。
//
// 系统调用槽位（只读参考 kernel/include/arch/x86_64/schedule/syscalln.h）：
//   35 getuid  36 geteuid  37 getgid  38 getegid
//   55 login(name, pass, tty, tty_name) -> sid / -errno
//   56 logout(sid)                       -> 0 / -errno（0 = 当前会话）
//   57 userdb_lookup(name_or_null, uid, out, cap)
//   58 session_info(index, out, cap)（0xFFFFFFFF = 当前会话）
//   59 access(path, mode)
#ifndef SKY_CRED_ABI_H
#define SKY_CRED_ABI_H

#include <stdint.h>
#include <stddef.h>
#include <syscall.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 本地 errno（与 lib/include/stdc/errno.h 取值一致；这里只取本模块用到的） */
/* （ABI 布局自检见文件末尾） */
#ifndef SKY_EPERM
#define SKY_EPERM   1
#endif
#ifndef SKY_ENOENT
#define SKY_ENOENT  2
#endif
#ifndef SKY_EAGAIN
#define SKY_EAGAIN 11
#endif
#ifndef SKY_EACCES
#define SKY_EACCES 13
#endif
#ifndef SKY_EBUSY
#define SKY_EBUSY 16
#endif
#ifndef SKY_EINVAL
#define SKY_EINVAL 22
#endif

#define SKY_CRED_MAX_GROUPS 32u
#define SKY_SESSION_NONE    0u
#define SKY_SESSION_CURRENT 0xFFFFFFFFu
#define SKY_INVALID_ID      0xFFFFFFFFu
#define SKY_R_OK            4u

/* 与内核 sky_user_info_t 冻结布局一致（272 字节）。 */
typedef struct sky_user_info {
    uint32_t uid;
    uint32_t gid;
    uint32_t ngroups;
    uint32_t flags;
    char     name[32];
    char     home[64];
    char     shell[32];
    uint32_t groups[SKY_CRED_MAX_GROUPS];
} sky_user_info_t;

/* 与内核 sky_session_info_t 冻结布局一致（96 字节）。 */
typedef struct sky_session_info {
    uint32_t sid;
    uint32_t uid;
    uint32_t gid;
    uint32_t active;
    uint32_t pid;
    uint32_t tty;
    uint32_t started_ms;
    uint32_t pad;
    char     name[32];
    char     tty_name[32];
} sky_session_info_t;

/* ---- 槽位编号（本地镜像，避免引用尚未下发到 lib 的 syscalln.h） ---- */
enum {
    SKY_SC_GETUID        = 35,
    SKY_SC_GETEUID       = 36,
    SKY_SC_GETGID        = 37,
    SKY_SC_GETEGID       = 38,
    SKY_SC_LOGIN         = 55,
    SKY_SC_LOGOUT        = 56,
    SKY_SC_USERDB_LOOKUP = 57,
    SKY_SC_SESSION_INFO  = 58,
    SKY_SC_ACCESS        = 59,
};

static inline uint32_t sky_cred_getuid(void)  { return (uint32_t)syscall(SKY_SC_GETUID, 0, 0, 0, 0, 0, 0); }
static inline uint32_t sky_cred_geteuid(void) { return (uint32_t)syscall(SKY_SC_GETEUID, 0, 0, 0, 0, 0, 0); }
static inline uint32_t sky_cred_getgid(void)  { return (uint32_t)syscall(SKY_SC_GETGID, 0, 0, 0, 0, 0, 0); }
static inline uint32_t sky_cred_getegid(void) { return (uint32_t)syscall(SKY_SC_GETEGID, 0, 0, 0, 0, 0, 0); }

/* 登录：成功返回会话 id(>=1)，失败返回负 errno。 */
static inline int sky_cred_login(const char* name, const char* pass,
                                 const char* tty_name)
{
    int64_t rc = (int64_t)syscall(SKY_SC_LOGIN,
            (uint64_t)(uintptr_t)name, (uint64_t)(uintptr_t)pass,
            0u, (uint64_t)(uintptr_t)tty_name, 0, 0);
    return (int)rc;
}

/* 注销：sid=0 表示当前会话；0 成功，负 errno。 */
static inline int sky_cred_logout(uint32_t sid)
{
    int64_t rc = (int64_t)syscall(SKY_SC_LOGOUT, (uint64_t)sid, 0, 0, 0, 0, 0);
    return (int)rc;
}

/* 用户库查询：name 非空按名查，否则按 uid 查；0 成功，负 errno。 */
static inline int sky_cred_userdb_lookup(const char* name, uint32_t uid,
                                         sky_user_info_t* out)
{
    int64_t rc = (int64_t)syscall(SKY_SC_USERDB_LOOKUP,
            (uint64_t)(uintptr_t)name, (uint64_t)uid,
            (uint64_t)(uintptr_t)out, (uint64_t)sizeof(sky_user_info_t), 0, 0);
    return (int)rc;
}

/* 会话信息查询：index=SKY_SESSION_CURRENT 取当前会话；0 成功，负 errno。 */
static inline int sky_cred_session_info(uint32_t index, sky_session_info_t* out)
{
    int64_t rc = (int64_t)syscall(SKY_SC_SESSION_INFO,
            (uint64_t)index, (uint64_t)(uintptr_t)out,
            (uint64_t)sizeof(sky_session_info_t), 0, 0, 0);
    return (int)rc;
}

/* 访问权限检查：0 允许，-EACCES/-EPERM 拒绝。 */
static inline int sky_cred_access(const char* path, uint32_t mode)
{
    int64_t rc = (int64_t)syscall(SKY_SC_ACCESS,
            (uint64_t)(uintptr_t)path, (uint64_t)mode, 0, 0, 0, 0);
    return (int)rc;
}

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
static_assert(sizeof(sky_user_info_t) == 272u, "sky_user_info_t layout frozen");
static_assert(sizeof(sky_session_info_t) == 96u, "sky_session_info_t layout frozen");
#endif

#endif /* SKY_CRED_ABI_H */
