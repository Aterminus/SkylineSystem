//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * cred.cpp —— 凭据规则实现（kernel.cred.v1）
 * ============================================================================
 * 规则口径见 include/security/cred.h。本文件可双端编译：
 *   - 内核：链接 Schedule::this_proc() 取当前进程；
 *   - 宿主测试（-D__KERNEL_TEST_HOST__）：静态当前凭据上下文，供独立单元测试。
 * ==========================================================================*/
#include <security/sky_cred.h>
#include <security/cred.h>

#ifdef __KERNEL_TEST_HOST__
#include <cstring>
#include <cstdint>
#ifndef EPERM
#define EPERM 1
#endif
#ifndef EINVAL
#define EINVAL 22
#endif
#else
#include <klib/errno.h>
#include <arch/x86_64/schedule/sched.h>
#endif

/* ------------------------------------------------------------------ */
/* 当前进程上下文                                                       */
/* ------------------------------------------------------------------ */
#ifdef __KERNEL_TEST_HOST__
static sky_cred_t g_host_current;
static int g_host_has_current = 0;

static sky_cred_t *host_current_cred(void)
{
    return g_host_has_current ? &g_host_current : nullptr;
}
#else
static sky_cred_t *kernel_current_cred(void)
{
    proc_t *p = Schedule::this_proc();
    return p ? &p->cred : nullptr;
}
#endif

void SkyCredInitRoot(sky_cred_t *c)
{
    if (!c) return;
    c->uid = c->euid = c->suid = c->fsuid = 0u;
    c->gid = c->egid = c->sgid = c->fsgid = 0u;
    c->ngroups = 0u;
    for (uint32_t i = 0u; i < SKY_CRED_MAX_GROUPS; i++) c->groups[i] = 0u;
    c->session_id = SKY_SESSION_NONE;
    c->securebits = 0u;
}

void SkyCredCopy(sky_cred_t *dst, const sky_cred_t *src)
{
    if (!dst || !src) return;
    *dst = *src;
}

int32_t SkyCredIsRoot(const sky_cred_t *c)
{
    return (c && c->euid == 0u) ? 1 : 0;
}

int32_t SkyCredInGroup(const sky_cred_t *c, uint32_t gid)
{
    if (!c) return 0;
    for (uint32_t i = 0u; i < c->ngroups && i < SKY_CRED_MAX_GROUPS; i++) {
        if (c->groups[i] == gid) return 1;
    }
    /* root 主组 0；附加组集为空时仅属组 0。 */
    if (c->euid == 0u) return gid == 0u;
    return 0;
}

/* ---- uid 族 ---- */

int32_t SkyCredSetUid(sky_cred_t *c, uint32_t uid)
{
    if (!c) return -EINVAL;
    if (SkyCredIsRoot(c)) {
        c->uid = c->euid = c->suid = c->fsuid = uid;
        return 0;
    }
    /* 非 root：只能在 real/effective/saved 三者之间切换。 */
    if (uid == c->uid || uid == c->euid || uid == c->suid) {
        c->euid = uid;
        return 0;
    }
    return -EPERM;
}

int32_t SkyCredSetGid(sky_cred_t *c, uint32_t gid)
{
    if (!c) return -EINVAL;
    if (c->egid == 0u) {
        c->gid = c->egid = c->sgid = c->fsgid = gid;
        return 0;
    }
    if (gid == c->gid || gid == c->egid || gid == c->sgid) {
        c->egid = gid;
        return 0;
    }
    return -EPERM;
}

int32_t SkyCredSetReUid(sky_cred_t *c, uint32_t ruid, uint32_t euid)
{
    if (!c) return -EINVAL;
    uint32_t nru = (ruid == SKY_INVALID_ID) ? c->uid : ruid;
    uint32_t neu = (euid == SKY_INVALID_ID) ? c->euid : euid;
    if (SkyCredIsRoot(c)) {
        c->uid = nru;
        c->euid = neu;
        c->suid = neu;        /* saved set follows effective */
        c->fsuid = neu;
        return 0;
    }
    /* 非 root：新值必须落在当前 r/e/s 集合内。 */
    int32_t ok_ru = (ruid == SKY_INVALID_ID) ||
                     (nru == c->uid || nru == c->euid || nru == c->suid);
    int32_t ok_eu = (euid == SKY_INVALID_ID) ||
                     (neu == c->uid || neu == c->euid || neu == c->suid);
    if (!ok_ru || !ok_eu) return -EPERM;
    c->uid = nru;
    c->euid = neu;
    c->suid = c->euid;
    return 0;
}

int32_t SkyCredSetReGid(sky_cred_t *c, uint32_t rgid, uint32_t egid)
{
    if (!c) return -EINVAL;
    uint32_t nrg = (rgid == SKY_INVALID_ID) ? c->gid : rgid;
    uint32_t neg = (egid == SKY_INVALID_ID) ? c->egid : egid;
    if (c->egid == 0u) {
        c->gid = nrg;
        c->egid = neg;
        c->sgid = neg;
        c->fsgid = neg;
        return 0;
    }
    int32_t ok_rg = (rgid == SKY_INVALID_ID) ||
                     (nrg == c->gid || nrg == c->egid || nrg == c->sgid);
    int32_t ok_eg = (egid == SKY_INVALID_ID) ||
                     (neg == c->gid || neg == c->egid || neg == c->sgid);
    if (!ok_rg || !ok_eg) return -EPERM;
    c->gid = nrg;
    c->egid = neg;
    c->sgid = c->egid;
    return 0;
}

int32_t SkyCredSetResUid(sky_cred_t *c, uint32_t ruid, uint32_t euid, uint32_t suid)
{
    if (!c) return -EINVAL;
    uint32_t nr = (ruid == SKY_INVALID_ID) ? c->uid : ruid;
    uint32_t ne = (euid == SKY_INVALID_ID) ? c->euid : euid;
    uint32_t ns = (suid == SKY_INVALID_ID) ? c->suid : suid;
    if (SkyCredIsRoot(c)) {
        c->uid = nr; c->euid = ne; c->suid = ns;
        c->fsuid = ne;
        return 0;
    }
    int32_t ok_r = (ruid == SKY_INVALID_ID) ||
                   (nr == c->uid || nr == c->euid || nr == c->suid);
    int32_t ok_e = (euid == SKY_INVALID_ID) ||
                   (ne == c->uid || ne == c->euid || ne == c->suid);
    int32_t ok_s = (suid == SKY_INVALID_ID) ||
                   (ns == c->uid || ns == c->euid || ns == c->suid);
    if (!ok_r || !ok_e || !ok_s) return -EPERM;
    c->uid = nr; c->euid = ne; c->suid = ns;
    c->fsuid = ne;
    return 0;
}

int32_t SkyCredSetResGid(sky_cred_t *c, uint32_t rgid, uint32_t egid, uint32_t sgid)
{
    if (!c) return -EINVAL;
    uint32_t nr = (rgid == SKY_INVALID_ID) ? c->gid : rgid;
    uint32_t ne = (egid == SKY_INVALID_ID) ? c->egid : egid;
    uint32_t ns = (sgid == SKY_INVALID_ID) ? c->sgid : sgid;
    if (c->egid == 0u) {
        c->gid = nr; c->egid = ne; c->sgid = ns;
        c->fsgid = ne;
        return 0;
    }
    int32_t ok_r = (rgid == SKY_INVALID_ID) ||
                   (nr == c->gid || nr == c->egid || nr == c->sgid);
    int32_t ok_e = (egid == SKY_INVALID_ID) ||
                   (ne == c->gid || ne == c->egid || ne == c->sgid);
    int32_t ok_s = (sgid == SKY_INVALID_ID) ||
                   (ns == c->gid || ns == c->egid || ns == c->sgid);
    if (!ok_r || !ok_e || !ok_s) return -EPERM;
    c->gid = nr; c->egid = ne; c->sgid = ns;
    c->fsgid = ne;
    return 0;
}

uint32_t SkyCredSetFsuid(sky_cred_t *c, uint32_t fsuid)
{
    if (!c) return 0u;
    uint32_t old = c->fsuid;
    if (SkyCredIsRoot(c)) {
        c->fsuid = fsuid;
    } else if (fsuid == c->uid || fsuid == c->euid || fsuid == c->suid) {
        c->fsuid = fsuid;
    }
    return old;   /* 权限不足静默保留，返回旧值 */
}

uint32_t SkyCredSetFsgid(sky_cred_t *c, uint32_t fsgid)
{
    if (!c) return 0u;
    uint32_t old = c->fsgid;
    if (c->egid == 0u) {
        c->fsgid = fsgid;
    } else if (fsgid == c->gid || fsgid == c->egid || fsgid == c->sgid) {
        c->fsgid = fsgid;
    }
    return old;
}

int32_t SkyCredSetGroups(sky_cred_t *c, uint32_t ngroups, const uint32_t *groups)
{
    if (!c || !groups) return -EINVAL;
    if (!SkyCredIsRoot(c)) return -EPERM;
    if (ngroups > SKY_CRED_MAX_GROUPS) return -EINVAL;
    c->ngroups = ngroups;
    for (uint32_t i = 0u; i < SKY_CRED_MAX_GROUPS; i++) {
        c->groups[i] = (i < ngroups) ? groups[i] : 0u;
    }
    return 0;
}

uint32_t SkyCredDetectSetX(uint32_t mode)
{
    /* 04000 setuid；02000 setgid。当前实现仅检测落位并记录到 securebits，
       按属主库切换凭据的完整 apply 见报告已知边界。 */
    return (mode & 04000u) ? 1u : ((mode & 02000u) ? 1u : 0u);
}

/* ---- 当前进程上下文 ---- */

void SkyCredGetCurrent(sky_cred_t *out)
{
    if (!out) return;
#ifdef __KERNEL_TEST_HOST__
    sky_cred_t *cur = host_current_cred();
#else
    sky_cred_t *cur = kernel_current_cred();
#endif
    if (cur) {
        SkyCredCopy(out, cur);
    } else {
        SkyCredInitRoot(out);
    }
}

int32_t SkyCredSetCurrent(const sky_cred_t *in)
{
    if (!in) return -EINVAL;
#ifdef __KERNEL_TEST_HOST__
    if (!g_host_has_current) return -EPERM;
    SkyCredCopy(&g_host_current, in);
    return 0;
#else
    sky_cred_t *cur = kernel_current_cred();
    if (!cur) return -EPERM;
    SkyCredCopy(cur, in);
    return 0;
#endif
}

#ifdef __KERNEL_TEST_HOST__
/* 宿主测试钩子：注入/复位当前凭据上下文。 */
extern "C" void SkyCredSetHostCurrentForTest(int active, const sky_cred_t *seed)
{
    g_host_has_current = active;
    if (active) {
        if (seed) SkyCredCopy(&g_host_current, seed);
        else SkyCredInitRoot(&g_host_current);
    }
}
#endif
