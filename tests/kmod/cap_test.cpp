// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT
/* ============================================================================
 * tests/kmod/cap_test.cpp —— 内核能力模型（sky_cap）宿主测试
 * ----------------------------------------------------------------------------
 * 约定：唯一 main 在 test_main.cpp；本文件提供 extern "C" test_cap_run()。
 * 覆盖：root 全能力 / NOROOT 剥离 / vperm 各域到能力位映射 / 投影掩码 /
 * 空凭据与越界能力号拒绝 / 能力名自省。
 * ==========================================================================*/
#include <security/sky_cap.h>
#include <kmod/kmod_perm.h>

#include <cstdint>
#include <cstring>
#include <errno.h>

#include "test_common.h"

namespace {

void cred_set(sky_cred_t *c, uint32_t euid, uint32_t securebits)
{
    std::memset(c, 0, sizeof(*c));
    c->uid = euid;
    c->euid = euid;
    c->suid = euid;
    c->fsuid = euid;
    c->securebits = securebits;
}

} // namespace

extern "C" int32_t test_cap_run(void)
{
    sky_cred_t root, user, noroot;
    cred_set(&root, 0u, 0u);
    cred_set(&user, 1000u, 0u);
    cred_set(&noroot, 0u, SECBIT_NOROOT);

    /* ---- C1: root 具备全部能力（空 vperm 也放行） ---- */
    KCHECK_EQ(SkyCapCheck(&root, 0ull, CAP_KILL), 0);
    KCHECK_EQ(SkyCapCheck(&root, 0ull, CAP_SYS_ADMIN), 0);
    KCHECK_EQ(SkyCapCheck(&root, 0ull, CAP_CHOWN), 0);
    KCHECK_EQ(SkyCapCheck(&root, 0ull, CAP_SYS_NICE), 0);

    /* ---- C2: NOROOT 剥离 root 特权，回落 vperm 投影 ---- */
    KCHECK_EQ(SkyCapCheck(&noroot, 0ull, CAP_KILL), -EPERM);
    KCHECK_EQ(SkyCapCheck(&noroot, VPERM_PROC_KILL_OTHER, CAP_KILL), 0);

    /* ---- C3: 非 root 空 vperm 一律拒绝 ---- */
    KCHECK_EQ(SkyCapCheck(&user, 0ull, CAP_KILL), -EPERM);
    KCHECK_EQ(SkyCapCheck(&user, 0ull, CAP_SETUID), -EPERM);
    KCHECK_EQ(SkyCapCheck(&user, 0ull, CAP_DAC_OVERRIDE), -EPERM);

    /* ---- C4: PROC_SET_CRED → SETUID / SETGID ---- */
    {
        const uint64_t v = VPERM_PROC_SET_CRED;
        KCHECK_EQ(SkyCapCheck(&user, v, CAP_SETUID), 0);
        KCHECK_EQ(SkyCapCheck(&user, v, CAP_SETGID), 0);
        KCHECK_EQ(SkyCapCheck(&user, v, CAP_KILL), -EPERM);
    }

    /* ---- C5: PROC_KILL_OTHER → KILL ---- */
    {
        const uint64_t v = VPERM_PROC_KILL_OTHER;
        KCHECK_EQ(SkyCapCheck(&user, v, CAP_KILL), 0);
        KCHECK_EQ(SkyCapCheck(&user, v, CAP_SETUID), -EPERM);
    }

    /* ---- C6: FS_META → CHOWN / FOWNER / FSETID ---- */
    {
        const uint64_t v = VPERM_FS_META;
        KCHECK_EQ(SkyCapCheck(&user, v, CAP_CHOWN), 0);
        KCHECK_EQ(SkyCapCheck(&user, v, CAP_FOWNER), 0);
        KCHECK_EQ(SkyCapCheck(&user, v, CAP_FSETID), 0);
        KCHECK_EQ(SkyCapCheck(&user, v, CAP_DAC_OVERRIDE), -EPERM);
    }

    /* ---- C7: FS_READ+WRITE → DAC_OVERRIDE；仅 FS_READ → DAC_READ_SEARCH ---- */
    {
        const uint64_t rw = VPERM_FS_READ | VPERM_FS_WRITE;
        KCHECK_EQ(SkyCapCheck(&user, rw, CAP_DAC_OVERRIDE), 0);
        KCHECK_EQ(SkyCapCheck(&user, VPERM_FS_READ, CAP_DAC_READ_SEARCH), 0);
        KCHECK_EQ(SkyCapCheck(&user, VPERM_FS_READ, CAP_DAC_OVERRIDE), -EPERM);
    }

    /* ---- C8: 模块装载/调度控制 → SYS_MODULE / SYS_NICE；二者齐备 → SYS_ADMIN ---- */
    {
        const uint64_t mod = VPERM_GOV_MOD_LOAD;
        const uint64_t sched = VPERM_GOV_SCHED_CTL;
        KCHECK_EQ(SkyCapCheck(&user, mod, CAP_SYS_MODULE), 0);
        KCHECK_EQ(SkyCapCheck(&user, sched, CAP_SYS_NICE), 0);
        KCHECK_EQ(SkyCapCheck(&user, mod, CAP_SYS_ADMIN), -EPERM);
        KCHECK_EQ(SkyCapCheck(&user, sched, CAP_SYS_ADMIN), -EPERM);
        KCHECK_EQ(SkyCapCheck(&user, mod | sched, CAP_SYS_ADMIN), 0);
    }

    /* ---- C9: MEM_DEVMAP → SYS_RAWIO ---- */
    KCHECK_EQ(SkyCapCheck(&user, VPERM_MEM_DEVMAP, CAP_SYS_RAWIO), 0);
    KCHECK_EQ(SkyCapCheck(&user, 0ull, CAP_SYS_RAWIO), -EPERM);

    /* ---- C10: 投影掩码位一致性 ---- */
    {
        const uint64_t m = SkyCapSetToMask(VPERM_PROC_KILL_OTHER);
        KCHECK((m & (1ull << CAP_KILL)) != 0ull);
        KCHECK((m & (1ull << CAP_SETUID)) == 0ull);

        const uint64_t m2 = SkyCapSetToMask(
            VPERM_FS_READ | VPERM_FS_WRITE | VPERM_FS_META);
        KCHECK((m2 & (1ull << CAP_DAC_OVERRIDE)) != 0ull);
        KCHECK((m2 & (1ull << CAP_CHOWN)) != 0ull);
    }

    /* ---- C11: 能力名自省 + 越界 ---- */
    KCHECK(std::strcmp(SkyCapName(CAP_KILL), "kill") == 0);
    KCHECK(std::strcmp(SkyCapName(CAP_SYS_ADMIN), "sys_admin") == 0);
    KCHECK(std::strcmp(SkyCapName(99u), "UNKNOWN") == 0);

    /* ---- C12: 空凭据 / 非法能力号拒绝 ---- */
    KCHECK_EQ(SkyCapCheck(nullptr, VPERM_PROC_KILL_OTHER, CAP_KILL), -EPERM);
    KCHECK_EQ(SkyCapCheck(&user, VPERM_PROC_KILL_OTHER, 99u), -EPERM);

    return 0;
}
