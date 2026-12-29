//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#include <security/perm.h>
#include <security/cred.h>

#if CONFIG_UID_GID

/* NOROOT 剥离后，uid 0 不享有 root 特权。 */
static bool cred_is_root(const sky_cred_t *c)
{
    return c->fsuid == 0u && (c->securebits & SECBIT_NOROOT) == 0u;
}

static bool cred_in_group(const sky_cred_t *c, uint32_t gid)
{
    if (!c) return false;
    if (c->fsgid == gid) return true;
    const uint32_t n = c->ngroups < SKY_CRED_MAX_GROUPS ? c->ngroups
                                                        : SKY_CRED_MAX_GROUPS;
    for (uint32_t i = 0; i < n; i++) {
        if (c->groups[i] == gid) return true;
    }
    return false;
}

bool SkyPermCheckFile(const sky_cred_t *c, uint32_t mode,
                      uint32_t uid, uint32_t gid, uint32_t want)
{
    if (!c) return false;
    if (want == 0u) return true;

    const uint32_t perm = mode & 0777u;
    const bool is_root  = cred_is_root(c);
    const bool owner    = (c->fsuid == uid);
    const bool group    = cred_in_group(c, gid);

    /* 选出当前身份命中的权限子集; 子集位编码 R=4 W=2 X=1, 与 SKY_PERM_* 对齐 */
    uint32_t bits;
    if (owner)       bits = (perm >> 6) & 7u;
    else if (group)  bits = (perm >> 3) & 7u;
    else             bits = perm & 7u;

    if (is_root) {
        /* root 绕过 R/W; 可执行仍需至少一个 x 位 */
        if ((want & SKY_PERM_X) && (perm & 0111u) == 0u) return false;
        return true;
    }

    if ((want & SKY_PERM_R) && !(bits & SKY_PERM_R)) return false;
    if ((want & SKY_PERM_W) && !(bits & SKY_PERM_W)) return false;
    if ((want & SKY_PERM_X) && !(bits & SKY_PERM_X)) return false;
    return true;
}

bool SkyPermChmodAllowed(const sky_cred_t *c, uint32_t file_uid)
{
    if (!c) return false;
    return cred_is_root(c) || c->fsuid == file_uid;
}

bool SkyPermChownAllowed(const sky_cred_t *c,
                         uint32_t file_uid, uint32_t file_gid,
                         uint32_t new_uid, uint32_t new_gid)
{
    (void)file_uid; (void)file_gid; (void)new_uid; (void)new_gid;
    if (!c) return false;
    return c->euid == 0u && (c->securebits & SECBIT_NOROOT) == 0u;
}

uint32_t SkyPermFileMode(uint32_t requested, uint32_t umask)
{
    return (requested & 0666u & ~(umask & 0777u)) & 0777u;
}

uint32_t SkyPermDirMode(uint32_t requested, uint32_t umask)
{
    return (requested & ~(umask & 0777u)) & 0777u;
}

#else /* CONFIG_UID_GID 关闭: 最小 root 桩, 保留旧的宽松语义以免回归 */

bool SkyPermCheckFile(const sky_cred_t *c, uint32_t mode,
                      uint32_t uid, uint32_t gid, uint32_t want)
{
    (void)c; (void)mode; (void)uid; (void)gid; (void)want;
    return true;
}

bool SkyPermChmodAllowed(const sky_cred_t *c, uint32_t file_uid)
{
    (void)c; (void)file_uid;
    return true;
}

bool SkyPermChownAllowed(const sky_cred_t *c,
                         uint32_t file_uid, uint32_t file_gid,
                         uint32_t new_uid, uint32_t new_gid)
{
    (void)c; (void)file_uid; (void)file_gid; (void)new_uid; (void)new_gid;
    return true;
}

uint32_t SkyPermFileMode(uint32_t requested, uint32_t umask)
{
    return (requested & 0666u & ~(umask & 0777u)) & 0777u;
}

uint32_t SkyPermDirMode(uint32_t requested, uint32_t umask)
{
    return (requested & ~(umask & 0777u)) & 0777u;
}

#endif /* CONFIG_UID_GID */
