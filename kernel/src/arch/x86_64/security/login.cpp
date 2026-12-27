//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * login.cpp —— 登录会话表（kernel.cred.v1，16 项固定槽）
 * ============================================================================
 * 口径见 include/security/userdb.h：
 *   - sid 从 1 递增；0 = 无会话；
 *   - 登录校验密码后切换当前进程凭据；注销仅 owner 或 euid 0，退出恢复 root；
 *   - 宿主测试双端编译（-D__KERNEL_TEST_HOST__）。
 * ==========================================================================*/
#include <security/sky_cred.h>
#include <security/cred.h>
#include <security/userdb.h>

#ifdef __KERNEL_TEST_HOST__
#include <cstring>
#include <cstdint>
#ifndef EPERM
#define EPERM 1
#endif
#ifndef ENOENT
#define ENOENT 2
#endif
#ifndef EACCES
#define EACCES 13
#endif
#ifndef EINVAL
#define EINVAL 22
#endif
#ifndef EAGAIN
#define EAGAIN 11
#endif
#else
#include <klib/errno.h>
#include <klib/str.h>
#include <kmod/kmod_platform.h>
#include <arch/x86_64/schedule/sched.h>
#endif

namespace {

sky_session_info_t g_sessions[SKY_SESSION_MAX];
uint32_t g_next_sid = 1u;
uint32_t g_active_sid = SKY_SESSION_NONE;

#ifndef __KERNEL_TEST_HOST__
uint32_t current_pid(void)
{
    proc_t *p = Schedule::this_proc();
    return p ? (uint32_t)p->id : 0u;
}
uint32_t now_ms(void)
{
    return (uint32_t)(kmod_uptime_ms() & 0xFFFFFFFFu);
}
#else
uint32_t current_pid(void) { return 0u; }
uint32_t now_ms(void) { return 0u; }
#endif

sky_session_info_t *find_slot(uint32_t sid)
{
    for (uint32_t i = 0u; i < SKY_SESSION_MAX; i++) {
        if (g_sessions[i].active != 0u && g_sessions[i].sid == sid)
            return &g_sessions[i];
    }
    return nullptr;
}

void copy_field(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
#ifdef __KERNEL_TEST_HOST__
    std::strncpy(dst, src, cap - 1u);
#else
    strncpy(dst, src, cap - 1u);
#endif
    dst[cap - 1u] = '\0';
}

} /* namespace */

int32_t SkyLogin(const char *name, const char *pass, uint32_t tty,
                 const char *tty_name)
{
    if (!name) return -EINVAL;
    int32_t chk = SkyUserDbCheckPass(name, pass);
    if (chk < 0) return -ENOENT;
    if (chk == 0) return -EACCES;

    sky_user_info_t info;
    int32_t rc = SkyUserDbLookup(name, SKY_INVALID_ID, &info, sizeof(info));
    if (rc != 0) return -ENOENT;

    /* 找空闲槽 */
    sky_session_info_t *slot = nullptr;
    for (uint32_t i = 0u; i < SKY_SESSION_MAX; i++) {
        if (g_sessions[i].active == 0u) { slot = &g_sessions[i]; break; }
    }
    if (!slot) return -EAGAIN;

    uint32_t sid = g_next_sid++;
    if (g_next_sid == 0u) g_next_sid = 1u;   /* 回绕兜底，不与 0 冲突 */

    slot->sid = sid;
    slot->uid = info.uid;
    slot->gid = info.gid;
    slot->active = 1u;
    slot->pid = current_pid();
    slot->tty = tty;
    slot->started_ms = now_ms();
    slot->pad = 0u;
    copy_field(slot->name, sizeof(slot->name), info.name);
    copy_field(slot->tty_name, sizeof(slot->tty_name), tty_name);

    /* 切换当前进程凭据到该用户 */
    sky_cred_t cred;
    SkyCredInitRoot(&cred);
    cred.uid = cred.euid = cred.suid = cred.fsuid = info.uid;
    cred.gid = cred.egid = cred.sgid = cred.fsgid = info.gid;
    cred.ngroups = info.ngroups;
    for (uint32_t g = 0u; g < SKY_CRED_MAX_GROUPS; g++) {
        cred.groups[g] = info.groups[g];
    }
    cred.session_id = sid;

    rc = SkyCredSetCurrent(&cred);
    if (rc != 0) {
        slot->active = 0u;
        return rc;
    }
    g_active_sid = sid;
    return (int32_t)sid;
}

int32_t SkyLogout(uint32_t sid)
{
    uint32_t target = (sid == SKY_SESSION_NONE) ? g_active_sid : sid;
    if (target == SKY_SESSION_NONE) return -EINVAL;

    sky_session_info_t *slot = find_slot(target);
    if (!slot) return -ENOENT;

    sky_cred_t cur;
    SkyCredGetCurrent(&cur);
    /* owner 或 root 可注销 */
    if (cur.euid != 0u && cur.uid != slot->uid) return -EPERM;

    slot->active = 0u;
    g_active_sid = SKY_SESSION_NONE;

    /* 退出后恢复 root 凭据并清 session_id */
    sky_cred_t root;
    SkyCredInitRoot(&root);
    SkyCredSetCurrent(&root);
    return 0;
}

int32_t SkySessionInfo(uint32_t index, sky_session_info_t *out, uint32_t cap)
{
    if (!out || cap < (uint32_t)sizeof(sky_session_info_t)) return -EINVAL;

    uint32_t target = (index == SKY_INVALID_ID) ? g_active_sid : index;
    if (target == SKY_SESSION_NONE) return -ENOENT;

    sky_session_info_t *slot = find_slot(target);
    if (!slot) return -ENOENT;
    *out = *slot;
    return 0;
}

uint32_t SkySessionCount(void)
{
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < SKY_SESSION_MAX; i++) {
        if (g_sessions[i].active != 0u) n++;
    }
    return n;
}
