//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * cap.cpp —— 内核能力模型实现（无状态，纯判定）
 * ----------------------------------------------------------------------------
 * vperm → 能力位映射（注释见 SkyCapSetToMask）；与 kmod/kmod_perm.h 位布局对齐，
 * 不引入新的授权状态。宿主测试与内核同一份实现。
 * ==========================================================================*/
#include <security/sky_cap.h>
#include <kmod/kmod_perm.h>

#ifdef __KERNEL_TEST_HOST__
#include <errno.h>
#else
#include <klib/errno.h>
#endif

namespace {

struct cap_name_pair {
    uint32_t cap;
    const char *name;
};

const cap_name_pair kCapNames[] = {
    {CAP_CHOWN,           "chown"},
    {CAP_DAC_OVERRIDE,    "dac_override"},
    {CAP_DAC_READ_SEARCH, "dac_read_search"},
    {CAP_FOWNER,           "fowner"},
    {CAP_FSETID,          "fsetid"},
    {CAP_KILL,            "kill"},
    {CAP_SETGID,          "setgid"},
    {CAP_SETUID,          "setuid"},
    {CAP_SETPCAP,         "setpcap"},
    {CAP_NET_RAW,         "net_raw"},
    {CAP_SYS_MODULE,      "sys_module"},
    {CAP_SYS_RAWIO,       "sys_rawio"},
    {CAP_SYS_ADMIN,       "sys_admin"},
    {CAP_SYS_NICE,        "sys_nice"},
};

} // namespace

extern "C" uint64_t SkyCapSetToMask(uint64_t vperm)
{
    uint64_t m = 0ull;

    /* 身份凭据变更 → SETUID / SETGID */
    if (vperm & VPERM_PROC_SET_CRED)
        m |= (1ull << CAP_SETUID) | (1ull << CAP_SETGID);

    /* 跨进程信号 → KILL */
    if (vperm & VPERM_PROC_KILL_OTHER)
        m |= (1ull << CAP_KILL);

    /* 文件属主/元数据改动 → CHOWN / FOWNER / FSETID */
    if (vperm & VPERM_FS_META)
        m |= (1ull << CAP_CHOWN) | (1ull << CAP_FOWNER) | (1ull << CAP_FSETID);

    /* 读写齐备 → DAC 绕过；仅有读 → DAC 读取搜索绕过 */
    if ((vperm & (VPERM_FS_READ | VPERM_FS_WRITE)) ==
        (VPERM_FS_READ | VPERM_FS_WRITE))
        m |= (1ull << CAP_DAC_OVERRIDE);
    else if (vperm & VPERM_FS_READ)
        m |= (1ull << CAP_DAC_READ_SEARCH);

    /* 网络收发 → NET_RAW */
    if (vperm & (VPERM_NET_CONNECT | VPERM_NET_IO))
        m |= (1ull << CAP_NET_RAW);

    /* 模块装载 → SYS_MODULE */
    if (vperm & VPERM_GOV_MOD_LOAD)
        m |= (1ull << CAP_SYS_MODULE);

    /* 调度控制 → SYS_NICE */
    if (vperm & VPERM_GOV_SCHED_CTL)
        m |= (1ull << CAP_SYS_NICE);

    /* 设备直映射 → SYS_RAWIO */
    if (vperm & VPERM_MEM_DEVMAP)
        m |= (1ull << CAP_SYS_RAWIO);

    /* 模块装载 + 调度控制齐备 → SYS_ADMIN（系统管理综合能力） */
    if ((vperm & (VPERM_GOV_MOD_LOAD | VPERM_GOV_SCHED_CTL)) ==
        (VPERM_GOV_MOD_LOAD | VPERM_GOV_SCHED_CTL))
        m |= (1ull << CAP_SYS_ADMIN);

    return m;
}

extern "C" int32_t SkyCapCheck(const sky_cred_t *c, uint64_t vperm, uint32_t cap)
{
    if (!c || cap > CAP__LAST)
        return -EPERM;

    /* root：euid==0 且未被 NOROOT 剥离，视为全能力。 */
    if (c->euid == 0u && !(c->securebits & SECBIT_NOROOT))
        return 0;

    const uint64_t mask = SkyCapSetToMask(vperm);
    if (mask & (1ull << cap))
        return 0;
    return -EPERM;
}

extern "C" const char *SkyCapName(uint32_t cap)
{
    for (const cap_name_pair &p : kCapNames) {
        if (p.cap == cap)
            return p.name;
    }
    return "UNKNOWN";
}
