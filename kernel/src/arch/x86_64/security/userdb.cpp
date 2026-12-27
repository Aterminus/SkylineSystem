//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * userdb.cpp —— 内置用户/组数据库（kernel.cred.v1，只读静态表）
 * ==========================================================================
 * 账户口径见 include/security/userdb.h。表为编译期常量，不含可写状态；
 * 宿主测试双端编译（-D__KERNEL_TEST_HOST__ 用 libc 字符串函数）。
 * ==========================================================================*/
#include <security/sky_cred.h>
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
#ifndef EINVAL
#define EINVAL 22
#endif
#else
#include <klib/errno.h>
#include <klib/str.h>
#endif

namespace {

typedef struct sky_user_entry {
    const char *name;
    const char *pass;
    uint32_t uid;
    uint32_t gid;
    uint32_t ngroups;
    const uint32_t groups[SKY_CRED_MAX_GROUPS];
    const char *home;
    const char *shell;
} sky_user_entry_t;

const sky_user_entry_t k_users[] = {
    { "root",  "root",  0u,    0u,   1u, { 0u },                 "/root",      "/bin/sh" },
    { "sky",   "sky",   1000u, 100u, 2u, { 100u, 10u },         "/home/sky",  "/bin/sh" },
    { "guest", "guest", 1001u, 100u, 1u, { 100u },              "/home/guest","/bin/sh" },
};
const uint32_t k_user_count = sizeof(k_users) / sizeof(k_users[0]);

typedef struct sky_group_entry {
    const char *name;
    uint32_t gid;
} sky_group_entry_t;

const sky_group_entry_t k_groups[] = {
    { "root",  0u },
    { "wheel", 10u },
    { "users", 100u },
};
const uint32_t k_group_count = sizeof(k_groups) / sizeof(k_groups[0]);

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

int32_t SkyUserDbLookup(const char *name, uint32_t uid,
                        sky_user_info_t *out, uint32_t cap)
{
    if (!out || cap < (uint32_t)sizeof(sky_user_info_t)) return -EINVAL;

    for (uint32_t i = 0u; i < k_user_count; i++) {
        const sky_user_entry_t *u = &k_users[i];
        int32_t match = 0;
        if (name != nullptr) {
#ifdef __KERNEL_TEST_HOST__
            match = (std::strcmp(name, u->name) == 0);
#else
            match = (strcmp(name, u->name) == 0);
#endif
        } else {
            match = (uid == u->uid);
        }
        if (!match) continue;

        out->uid = u->uid;
        out->gid = u->gid;
        out->ngroups = u->ngroups;
        out->flags = 0u;
        copy_field(out->name, sizeof(out->name), u->name);
        copy_field(out->home, sizeof(out->home), u->home);
        copy_field(out->shell, sizeof(out->shell), u->shell);
        for (uint32_t g = 0u; g < SKY_CRED_MAX_GROUPS; g++) {
            out->groups[g] = (g < u->ngroups) ? u->groups[g] : 0u;
        }
        return 0;
    }
    return -ENOENT;
}

int32_t SkyGroupDbLookup(uint32_t gid, sky_group_info_t *out, uint32_t cap)
{
    if (!out || cap < (uint32_t)sizeof(sky_group_info_t)) return -EINVAL;

    for (uint32_t i = 0u; i < k_group_count; i++) {
        const sky_group_entry_t *g = &k_groups[i];
        if (g->gid != gid) continue;
        out->gid = g->gid;
        out->flags = 0u;
        out->pad[0] = out->pad[1] = 0u;
        copy_field(out->name, sizeof(out->name), g->name);
        return 0;
    }
    return -ENOENT;
}

int32_t SkyUserDbCheckPass(const char *name, const char *pass)
{
    if (!name || !pass) return -ENOENT;
    for (uint32_t i = 0u; i < k_user_count; i++) {
        const sky_user_entry_t *u = &k_users[i];
#ifdef __KERNEL_TEST_HOST__
        if (std::strcmp(name, u->name) != 0) continue;
        return std::strcmp(pass, u->pass) == 0 ? 1 : 0;
#else
        if (strcmp(name, u->name) != 0) continue;
        return strcmp(pass, u->pass) == 0 ? 1 : 0;
#endif
    }
    return -ENOENT;
}
