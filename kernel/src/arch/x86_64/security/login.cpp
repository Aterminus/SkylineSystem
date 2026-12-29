//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * login.cpp —— 登录会话表（kernel.cred.v1，16 项固定槽）
 * ==========================================================================
 * 口径见 include/security/userdb.h：
 *   - sid 从 1 递增；0 = 无会话；
 *   - 登录校验密码后切换当前进程凭据；注销仅 owner 或 euid 0，退出恢复 root；
 *   - 同一用户名连续失败 SKY_USERDB_LOCK_MAX_FAIL 次后锁定
 *     SKY_USERDB_LOCK_MS 毫秒，成功即清零；时钟可由测试注入；
 *   - 同一用户重复登录复用已有活动会话，不额外占用槽位；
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
#ifndef EBUSY
#define EBUSY 16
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

/* 失败计数/锁定记录（按用户名）。 */
typedef struct lock_record {
    char     name[32];
    uint32_t fails;
    uint64_t locked_until;   /* ms 时间戳；0 = 未锁定 */
} lock_record_t;
lock_record_t g_lock[SKY_USERDB_MAX_USERS];

#ifdef __KERNEL_TEST_HOST__
static uint64_t (*g_test_clock)(void) = nullptr;
#endif

#ifndef __KERNEL_TEST_HOST__
uint32_t current_pid(void)
{
    proc_t *p = Schedule::this_proc();
    return p ? (uint32_t)p->id : 0u;
}
#endif

uint32_t now_ms(void)
{
#ifdef __KERNEL_TEST_HOST__
    if (g_test_clock != nullptr) return (uint32_t)(g_test_clock() & 0xFFFFFFFFu);
    return 0u;
#else
    return (uint32_t)(kmod_uptime_ms() & 0xFFFFFFFFu);
#endif
}

sky_session_info_t *find_slot(uint32_t sid)
{
    for (uint32_t i = 0u; i < SKY_SESSION_MAX; i++) {
        if (g_sessions[i].active != 0u && g_sessions[i].sid == sid)
            return &g_sessions[i];
    }
    return nullptr;
}

lock_record_t *find_lock(const char *name)
{
    for (uint32_t i = 0u; i < SKY_USERDB_MAX_USERS; i++) {
#ifdef __KERNEL_TEST_HOST__
        if (std::strcmp(g_lock[i].name, name) == 0) return &g_lock[i];
#else
        if (strcmp(g_lock[i].name, name) == 0) return &g_lock[i];
#endif
    }
    for (uint32_t i = 0u; i < SKY_USERDB_MAX_USERS; i++) {
        if (g_lock[i].name[0] == '\0') {
            size_t j = 0u;
            while (j + 1u < sizeof(g_lock[i].name) && name[j] != '\0') {
                g_lock[i].name[j] = name[j]; j++;
            }
            g_lock[i].name[j] = '\0';
            return &g_lock[i];
        }
    }
    return nullptr;
}

/* 查找同一 uid 的既有活动会话（重复登录复用）。 */
sky_session_info_t *find_active_by_uid(uint32_t uid)
{
    for (uint32_t i = 0u; i < SKY_SESSION_MAX; i++) {
        if (g_sessions[i].active != 0u && g_sessions[i].uid == uid)
            return &g_sessions[i];
    }
    return nullptr;
}

void copy_field(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t i = 0u;
    while (i + 1u < cap && src[i] != '\0') { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

} /* namespace */

int32_t SkyLogin(const char *name, const char *pass, uint32_t tty,
                 const char *tty_name)
{
    if (!name) return -EINVAL;

    lock_record_t *lock = find_lock(name);
    if (lock != nullptr && lock->locked_until > now_ms()) return -EBUSY;

    int32_t chk = SkyUserDbCheckPass(name, pass);
    if (chk < 0) return -ENOENT;
    if (chk == 0) {
        if (lock != nullptr) {
            lock->fails++;
            if (lock->fails >= SKY_USERDB_LOCK_MAX_FAIL)
                lock->locked_until = (uint64_t)now_ms() + SKY_USERDB_LOCK_MS;
        }
        return -EACCES;
    }
    if (lock != nullptr) {
        lock->fails = 0u;
        lock->locked_until = 0u;
    }

    sky_user_info_t info;
    int32_t rc = SkyUserDbLookup(name, SKY_INVALID_ID, &info, sizeof(info));
    if (rc != 0) return -ENOENT;

    /* 重复登录：复用同一用户的既有活动会话，不额外占槽。 */
    sky_session_info_t *slot = find_active_by_uid(info.uid);
    if (slot == nullptr) {
        for (uint32_t i = 0u; i < SKY_SESSION_MAX; i++) {
            if (g_sessions[i].active == 0u) { slot = &g_sessions[i]; break; }
        }
        if (slot == nullptr) return -EAGAIN;

        uint32_t sid = g_next_sid++;
        if (g_next_sid == 0u) g_next_sid = 1u;   /* 回绕兜底，不与 0 冲突 */
        slot->sid = sid;
    }

    slot->uid = info.uid;
    slot->gid = info.gid;
    slot->active = 1u;
#ifdef __KERNEL_TEST_HOST__
    slot->pid = 0u;
#else
    slot->pid = current_pid();
#endif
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
    cred.session_id = slot->sid;

    rc = SkyCredSetCurrent(&cred);
    if (rc != 0) {
        slot->active = 0u;
        return rc;
    }
    g_active_sid = slot->sid;
    return (int32_t)slot->sid;
}

int32_t SkyLogout(uint32_t sid)
{
    uint32_t target = (sid == SKY_SESSION_NONE) ? g_active_sid : sid;
    if (target == SKY_SESSION_NONE) return -EINVAL;

    sky_session_info_t *slot = find_slot(target);
    if (!slot) return -ENOENT;

    sky_cred_t cur;
    SkyCredGetCurrent(&cur);
    /* owner 或 root 可注销；越权（非属主且非 root）拒绝。 */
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

#ifdef __KERNEL_TEST_HOST__
/* 宿主测试钩子：注入可控时钟（毫秒）。 */
extern "C" void SkyLoginSetClockForTest(uint64_t (*fn)(void))
{
    g_test_clock = fn;
}

/* 宿主测试钩子：复位失败计数与锁定状态。 */
extern "C" void SkyLoginResetLockoutForTest(void)
{
    for (uint32_t i = 0u; i < SKY_USERDB_MAX_USERS; i++) {
        g_lock[i].name[0] = '\0';
        g_lock[i].fails = 0u;
        g_lock[i].locked_until = 0u;
    }
}
#endif
