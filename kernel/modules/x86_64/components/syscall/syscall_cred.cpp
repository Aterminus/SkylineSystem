//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * syscall_cred.cpp —— 内建组件 kernel.syscall.cred：身份/凭据/会话 syscall
 * ============================================================================
 * 家族槽位（syscalln.h 固定编号，Agent 3 负责）：
 *   35 getuid    36 geteuid    37 getgid    38 getegid
 *   39 setuid    40 setgid     41 setreuid  42 setregid
 *   43 setresuid 44 getresuid 45 setresgid 46 getresgid
 *   47 setfsuid  48 setfsgid   49 getgroups 50 setgroups 51 umask
 *   55 login     56 logout    57 userdb_lookup 58 session_info
 * 52 stat / 53 chmod / 54 chown / 59 access 归 Agent 4。
 *
 * 语义：规则本体在 security/cred.cpp、userdb.cpp、login.cpp；本组件只做
 * 用户态参数拷贝、当前进程定位与返回值封包。vperm 门禁由 Agent 5 的
 * 分派层统一强制（读取类 SELF_INFO / 变更类 SET_CRED），本层不重复判定。
 * ==========================================================================*/
#include <kmod/kmod_component.h>
#include <arch/x86_64/schedule/syscall.h>
#include <arch/x86_64/schedule/sched.h>
#include <arch/x86_64/vmm/vmm.h>
#include <klib/errno.h>
#include <security/sky_cred.h>
#include <security/cred.h>
#include <security/userdb.h>

/* ---- 局部小工具 ---- */
static proc_t *cred_cur_proc(void)
{
    return Schedule::this_proc();
}

/* 从用户态拷一个定长字符串到内核栈（含 NUL）；失败返回负 errno。 */
static int32_t cred_copy_str(char *dst, size_t cap, uint64_t u_src,
                             pagemap_t *pm)
{
    if (!dst || cap == 0u) return -EINVAL;
    dst[0] = '\0';
    if (u_src == 0u) return 0;                 /* 允许空串指针 */
    if (!is_user_address(u_src)) return -EFAULT;
    if (!VMM::UserAccess::CopyFromUser(pm, dst, (const void *)u_src, cap - 1u))
        return -EFAULT;
    dst[cap - 1u] = '\0';
    return 0;
}

/* ---- 35..38：读取身份 ---- */
uint64_t sys_getuid(GENERATE_IGN6())
{
    IGNV_6();
    proc_t *p = cred_cur_proc();
    return p ? p->cred.uid : 0u;
}
uint64_t sys_geteuid(GENERATE_IGN6())
{
    IGNV_6();
    proc_t *p = cred_cur_proc();
    return p ? p->cred.euid : 0u;
}
uint64_t sys_getgid(GENERATE_IGN6())
{
    IGNV_6();
    proc_t *p = cred_cur_proc();
    return p ? p->cred.gid : 0u;
}
uint64_t sys_getegid(GENERATE_IGN6())
{
    IGNV_6();
    proc_t *p = cred_cur_proc();
    return p ? p->cred.egid : 0u;
}

/* ---- 39..40：setuid / setgid ---- */
uint64_t sys_setuid(uint64_t uid, GENERATE_IGN5())
{
    IGNV_5();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;
    return (uint64_t)SkyCredSetUid(&p->cred, (uint32_t)uid);
}
uint64_t sys_setgid(uint64_t gid, GENERATE_IGN5())
{
    IGNV_5();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;
    return (uint64_t)SkyCredSetGid(&p->cred, (uint32_t)gid);
}

/* ---- 41..42：setreuid / setregid ---- */
uint64_t sys_setreuid(uint64_t ruid, uint64_t euid, GENERATE_IGN4())
{
    IGNV_4();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;
    return (uint64_t)SkyCredSetReUid(&p->cred, (uint32_t)ruid, (uint32_t)euid);
}
uint64_t sys_setregid(uint64_t rgid, uint64_t egid, GENERATE_IGN4())
{
    IGNV_4();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;
    return (uint64_t)SkyCredSetReGid(&p->cred, (uint32_t)rgid, (uint32_t)egid);
}

/* ---- 43 / 45：setresuid / setresgid ---- */
uint64_t sys_setresuid(uint64_t ruid, uint64_t euid, uint64_t suid,
                       GENERATE_IGN3())
{
    IGNV_3();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;
    return (uint64_t)SkyCredSetResUid(&p->cred, (uint32_t)ruid, (uint32_t)euid,
                                      (uint32_t)suid);
}
uint64_t sys_setresgid(uint64_t rgid, uint64_t egid, uint64_t sgid,
                        GENERATE_IGN3())
{
    IGNV_3();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;
    return (uint64_t)SkyCredSetResGid(&p->cred, (uint32_t)rgid, (uint32_t)egid,
                                      (uint32_t)sgid);
}

/* ---- 44 / 46：getresuid / getresgid（写 3 个 u32 到用户指针） ---- */
uint64_t sys_getresuid(uint64_t u_out, GENERATE_IGN5())
{
    IGNV_5();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;
    if (u_out == 0u || !is_user_address(u_out)) return -EFAULT;
    uint32_t v[3] = { p->cred.uid, p->cred.euid, p->cred.suid };
    if (!VMM::UserAccess::CopyToUser(p->pagemap, u_out, v, sizeof(v)))
        return -EFAULT;
    return 0;
}
uint64_t sys_getresgid(uint64_t u_out, GENERATE_IGN5())
{
    IGNV_5();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;
    if (u_out == 0u || !is_user_address(u_out)) return -EFAULT;
    uint32_t v[3] = { p->cred.gid, p->cred.egid, p->cred.sgid };
    if (!VMM::UserAccess::CopyToUser(p->pagemap, u_out, v, sizeof(v)))
        return -EFAULT;
    return 0;
}

/* ---- 47 / 48：setfsuid / setfsgid（返回旧值） ---- */
uint64_t sys_setfsuid(uint64_t fsuid, GENERATE_IGN5())
{
    IGNV_5();
    proc_t *p = cred_cur_proc();
    if (!p) return 0u;
    return (uint64_t)SkyCredSetFsuid(&p->cred, (uint32_t)fsuid);
}
uint64_t sys_setfsgid(uint64_t fsgid, GENERATE_IGN5())
{
    IGNV_5();
    proc_t *p = cred_cur_proc();
    if (!p) return 0u;
    return (uint64_t)SkyCredSetFsgid(&p->cred, (uint32_t)fsgid);
}

/* ---- 49：getgroups（size==0/list==0 返回 ngroups） ---- */
uint64_t sys_getgroups(uint64_t size, uint64_t u_list, GENERATE_IGN4())
{
    IGNV_4();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;
    if (u_list == 0u) return p->cred.ngroups;
    if (!is_user_address(u_list)) return -EFAULT;
    uint32_t want = (uint32_t)size;
    uint32_t n = p->cred.ngroups;
    if (want < n) n = want;
    if (n > 0u && !VMM::UserAccess::CopyToUser(p->pagemap, u_list, p->cred.groups,
                                                (uint64_t)n * sizeof(uint32_t)))
        return -EFAULT;
    return p->cred.ngroups;
}

/* ---- 50：setgroups（仅 root，规则在 cred.cpp） ---- */
uint64_t sys_setgroups(uint64_t size, uint64_t u_list, GENERATE_IGN4())
{
    IGNV_4();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;
    uint32_t n = (uint32_t)size;
    if (n > SKY_CRED_MAX_GROUPS) return -EINVAL;
    uint32_t local[SKY_CRED_MAX_GROUPS];
    for (uint32_t i = 0u; i < SKY_CRED_MAX_GROUPS; i++) local[i] = 0u;
    if (n > 0u) {
        if (u_list == 0u || !is_user_address(u_list)) return -EFAULT;
        if (!VMM::UserAccess::CopyFromUser(p->pagemap, local, (const void *)u_list,
                                           (uint64_t)n * sizeof(uint32_t)))
            return -EFAULT;
    }
    return (uint64_t)SkyCredSetGroups(&p->cred, n, local);
}

/* ---- 51：umask（返回旧掩码） ---- */
uint64_t sys_umask(uint64_t mask, GENERATE_IGN5())
{
    IGNV_5();
    proc_t *p = cred_cur_proc();
    if (!p) return 0u;
    uint32_t old = p->umask;
    p->umask = (uint32_t)(mask & 0777u);
    return old;
}

/* ---- 55：login(name, pass, tty, tty_name) -> sid / -errno ---- */
uint64_t sys_login(uint64_t u_name, uint64_t u_pass, uint64_t tty,
                   uint64_t u_tty_name, GENERATE_IGN3())
{
    IGNV_3();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;

    char name[32], pass[32], tty_name[32];
    int32_t rc = cred_copy_str(name, sizeof(name), u_name, p->pagemap);
    if (rc != 0) return (uint64_t)rc;
    rc = cred_copy_str(pass, sizeof(pass), u_pass, p->pagemap);
    if (rc != 0) return (uint64_t)rc;
    rc = cred_copy_str(tty_name, sizeof(tty_name), u_tty_name, p->pagemap);
    if (rc != 0) return (uint64_t)rc;

    int32_t sid = SkyLogin(name, pass, (uint32_t)tty, tty_name);
    return (sid < 0) ? (uint64_t)sid : (uint64_t)sid;
}

/* ---- 56：logout(sid)；0 = 当前会话 ---- */
uint64_t sys_logout(uint64_t sid, GENERATE_IGN5())
{
    IGNV_5();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;
    return (uint64_t)SkyLogout((uint32_t)sid);
}

/* ---- 57：userdb_lookup(name_or_null, uid, out, cap) ---- */
uint64_t sys_userdb_lookup(uint64_t u_name, uint64_t uid, uint64_t u_out,
                            uint64_t cap, GENERATE_IGN3())
{
    IGNV_3();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;
    if (u_out == 0u || !is_user_address(u_out)) return -EFAULT;
    if (cap < sizeof(sky_user_info_t)) return -EINVAL;

    char name[32];
    const char *name_ptr = nullptr;
    if (u_name != 0u) {
        int32_t rc = cred_copy_str(name, sizeof(name), u_name, p->pagemap);
        if (rc != 0) return (uint64_t)rc;
        name_ptr = name;
    }

    sky_user_info_t info;
    int32_t rc = SkyUserDbLookup(name_ptr, (uint32_t)uid, &info, sizeof(info));
    if (rc != 0) return (uint64_t)rc;
    if (!VMM::UserAccess::CopyToUser(p->pagemap, u_out, &info, sizeof(info)))
        return -EFAULT;
    return 0;
}

/* ---- 58：session_info(index, out, cap)；0xFFFFFFFF = 当前会话 ---- */
uint64_t sys_session_info(uint64_t index, uint64_t u_out, uint64_t cap,
                          GENERATE_IGN3())
{
    IGNV_3();
    proc_t *p = cred_cur_proc();
    if (!p) return -EPERM;
    if (u_out == 0u || !is_user_address(u_out)) return -EFAULT;
    if (cap < sizeof(sky_session_info_t)) return -EINVAL;

    sky_session_info_t info;
    int32_t rc = SkySessionInfo((uint32_t)index, &info, sizeof(info));
    if (rc != 0) return (uint64_t)rc;
    if (!VMM::UserAccess::CopyToUser(p->pagemap, u_out, &info, sizeof(info)))
        return -EFAULT;
    return 0;
}

/* ---- 组件注册 ---- */
KCOMPONENT_BEGIN(syscall_cred, "kernel.syscall.cred", "1.0.0",
                 KMOD_TIER_POLICY, KMOD_MF_BOOT,
                 (uint64_t)(KMOD_CAP_MEM_ALLOC | KMOD_CAP_LOG), 0,
                 "syscall cred family (35-51,55-58): uid/gid/groups/umask/session",
                 nullptr, nullptr, nullptr, nullptr, 0u, 0u)

KCOMPONENT_DEPENDS(syscall_cred, "kernel.sched.core", sched)

KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 35u, sys_getuid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 36u, sys_geteuid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 37u, sys_getgid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 38u, sys_getegid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 39u, sys_setuid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 40u, sys_setgid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 41u, sys_setreuid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 42u, sys_setregid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 43u, sys_setresuid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 44u, sys_getresuid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 45u, sys_setresgid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 46u, sys_getresgid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 47u, sys_setfsuid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 48u, sys_setfsgid)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 49u, sys_getgroups)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 50u, sys_setgroups)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 51u, sys_umask)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 55u, sys_login)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 56u, sys_logout)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 57u, sys_userdb_lookup)
KCOMPONENT_EXPORT_SYSCALL_LOCAL(syscall_cred, 58u, sys_session_info)

KCOMPONENT_END(syscall_cred)
