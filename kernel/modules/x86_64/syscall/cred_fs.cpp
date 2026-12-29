//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * cred_fs.cpp —— 文件属主/权限类原生系统call 实现 (固定槽 52..54、59)
 *
 * 52 stat    -> sys_stat    输出 sky_stat_t
 * 53 chmod   -> sys_chmod   owner/root 授权
 * 54 chown   -> sys_chown   仅 euid==0 授权; SKY_INVALID_ID 表示不变
 * 59 access  -> sys_access  按 fsuid/fsgid/groups 核对 R/W/X
 *
 * 与 vperm 分工: vperm 是 ECO 调用门禁(Agent 5 注册需求位); 本层只做
 * 对象属主/mode 位判断。ext4 与 FATFS 挂载支持, 其它文件系统返回 -ENOSYS。
 * ==========================================================================*/
#include <arch/x86_64/schedule/sched.h>
#include <arch/x86_64/schedule/syscall.h>
#include <klib/errno.h>
#include <fs/fd.h>
#include <fs/fc.h>
#include <fs/skyfat.h>
#include <security/perm.h>
#include <security/cred_syscalls.h>

/* 与 skyext4_internal.h 对齐的特殊位（core 私有头不对外暴露）。 */
#define CF_S_ISUID 04000u
#define CF_S_ISGID 02000u
#define CF_S_ISVTX 01000u

#if CONFIG_UID_GID
static inline const sky_cred_t *cur_cred(proc_t *proc) { return &proc->cred; }
#else
static const sky_cred_t g_cf_root_cred;
static inline const sky_cred_t *cur_cred(proc_t *proc) { (void)proc; return &g_cf_root_cred; }
#endif

/* 复用 fops.cpp 的路径拷贝语义: 逐页校验, 失败返回负 errno。 */
static int64_t cf_copy_path(char *dst, const char *src, size_t max_len,
                            pagemap_t *pagemap)
{
    size_t i = 0;
    while (i < max_len) {
        const uint64_t va = (uint64_t)(uintptr_t)(src + i);
        size_t chunk = (size_t)(PAGE_SIZE - (va & (PAGE_SIZE - 1)));
        if (chunk > max_len - i) chunk = max_len - i;
        if (!VMM::UserAccess::CopyFromUser(pagemap, dst + i, src + i, chunk)) {
            return -EFAULT;
        }
        for (size_t j = 0; j < chunk; j++) {
            if (dst[i + j] == '\0') return (int64_t)(i + j);
        }
        i += chunk;
    }
    return -ENAMETOOLONG;
}

static int32_t cf_stat(const char *path, SkyExt4Stat *out)
{
    return ext4_stat(path, out, 1);
}
static int32_t cf_fat_stat(const char *path, SkyFatStat *out)
{
    return fatfs_stat(path, out);
}

/* 判断 cred 是否属于指定属组（fsgid 或附加组）。 */
static bool cf_in_group(const sky_cred_t *c, uint32_t gid)
{
    if (!c) return false;
    if (c->fsgid == gid) return true;
    uint32_t n = c->ngroups < SKY_CRED_MAX_GROUPS ? c->ngroups
                                                 : SKY_CRED_MAX_GROUPS;
    for (uint32_t i = 0; i < n; i++) {
        if (c->groups[i] == gid) return true;
    }
    return false;
}

uint64_t sys_stat(uint64_t path, uint64_t out, GENERATE_IGN4())
{
    IGNV_4();
    proc_t *proc = Schedule::this_proc();
    if (!proc || !proc->pagemap) return -EINVAL;
    if (!is_user_address(path) || !is_user_address(out)) return -EFAULT;

    char *kpath = (char *)kmalloc(PATH_MAX);
    if (!kpath) return -ENOMEM;

    int64_t path_len = cf_copy_path(kpath, (const char *)path, PATH_MAX,
                                    proc->pagemap);
    if (path_len < 0) { kfree(kpath); return (uint64_t)path_len; }

    __hmap_s_mp *MP = GetMount(kpath);
    if (!MP) { kfree(kpath); return -ENOENT; }
    const bool is_ext4 = (MP->FST == FSType::FS_EXT4);
    const bool is_fat  = (MP->FST == FSType::FS_FATFS);
    if (!is_ext4 && !is_fat) { kfree(kpath); return -ENOSYS; }

    sky_stat_t sb;
    _memset(&sb, 0, sizeof(sb));

    if (is_ext4) {
        SkyExt4Stat st;
        _memset(&st, 0, sizeof(st));
        int32_t sr = cf_stat(kpath, &st);
        if (sr != 0) { kfree(kpath); return (uint64_t)(int64_t)sr; }
        sb.ino       = st.inode;
        sb.size      = st.size;
        sb.blocks512 = st.blocks512;
        sb.mtime     = st.mtime;
        sb.mode      = st.mode;
        sb.uid       = st.uid;
        sb.gid       = st.gid;
        sb.nlink     = st.links;
    } else {
        SkyFatStat fst;
        _memset(&fst, 0, sizeof(fst));
        int32_t sr = cf_fat_stat(kpath, &fst);
        if (sr != 0) { kfree(kpath); return (uint64_t)(int64_t)sr; }
        SkyFatStats fs;
        _memset(&fs, 0, sizeof(fs));
        uint32_t cluster_bytes = 512u;
        if (fatfs_statfs(MP->MPName, &fs) == 0) cluster_bytes = fs.cluster_bytes;
        sb.ino       = fst.first_cluster;
        sb.size      = fst.size;
        sb.blocks512 = (uint64_t)fst.clusters * (cluster_bytes / 512u);
        sb.mtime     = fst.mtime;
        sb.mode      = fst.mode;
        sb.uid       = fst.uid;
        sb.gid       = fst.gid;
        sb.nlink     = 1;
    }

    if (!VMM::UserAccess::CopyToUser(proc->pagemap, out, &sb, sizeof(sb))) {
        kfree(kpath);
        return -EFAULT;
    }
    kfree(kpath);
    return 0;
}

uint64_t sys_chmod(uint64_t path, uint64_t mode, GENERATE_IGN4())
{
    IGNV_4();
    proc_t *proc = Schedule::this_proc();
    if (!proc || !proc->pagemap) return -EINVAL;
    if (!is_user_address(path)) return -EFAULT;

    char *kpath = (char *)kmalloc(PATH_MAX);
    if (!kpath) return -ENOMEM;

    int64_t path_len = cf_copy_path(kpath, (const char *)path, PATH_MAX,
                                    proc->pagemap);
    if (path_len < 0) { kfree(kpath); return (uint64_t)path_len; }

    __hmap_s_mp *MP = GetMount(kpath);
    if (!MP) { kfree(kpath); return -ENOENT; }
    if (MP->FST != FSType::FS_EXT4) { kfree(kpath); return -ENOSYS; }

    const sky_cred_t *cred = cur_cred(proc);
    SkyExt4Stat st;
    int32_t sr = cf_stat(kpath, &st);
    if (sr != 0) { kfree(kpath); return (uint64_t)(int64_t)sr; }

    if (!SkyPermChmodAllowed(cred, st.uid)) {
        kfree(kpath);
        return -EPERM;
    }

    /* 只保留 07777 权限/特殊位；类型位由 core 保留。
       非 root: setuid 位只能由 root 设置; setgid 位仅当属于文件组时可设置。 */
    uint32_t new_mode = (uint32_t)mode & 07777u;
    bool is_root = (cred->fsuid == 0u);
    if (!is_root) {
        new_mode &= ~CF_S_ISUID;
        if (!cf_in_group(cred, st.gid)) new_mode &= ~CF_S_ISGID;
    }

    int32_t r = ext4_chmod(kpath, new_mode);
    kfree(kpath);
    return (uint64_t)(int64_t)(r > 0 ? -r : r);
}

uint64_t sys_chown(uint64_t path, uint64_t new_uid, uint64_t new_gid,
                   GENERATE_IGN3())
{
    IGNV_3();
    proc_t *proc = Schedule::this_proc();
    if (!proc || !proc->pagemap) return -EINVAL;
    if (!is_user_address(path)) return -EFAULT;

    char *kpath = (char *)kmalloc(PATH_MAX);
    if (!kpath) return -ENOMEM;

    int64_t path_len = cf_copy_path(kpath, (const char *)path, PATH_MAX,
                                    proc->pagemap);
    if (path_len < 0) { kfree(kpath); return (uint64_t)path_len; }

    __hmap_s_mp *MP = GetMount(kpath);
    if (!MP) { kfree(kpath); return -ENOENT; }
    if (MP->FST != FSType::FS_EXT4) { kfree(kpath); return -ENOSYS; }

    SkyExt4Stat st;
    int32_t sr = cf_stat(kpath, &st);
    if (sr != 0) { kfree(kpath); return (uint64_t)(int64_t)sr; }

    if (!SkyPermChownAllowed(cur_cred(proc), st.uid, st.gid,
                             (uint32_t)new_uid, (uint32_t)new_gid)) {
        kfree(kpath);
        return -EPERM;
    }

    int32_t r = ext4_chown(kpath, (uint32_t)new_uid, (uint32_t)new_gid);
    kfree(kpath);
    return (uint64_t)(int64_t)(r > 0 ? -r : r);
}

uint64_t sys_access(uint64_t path, uint64_t mode, GENERATE_IGN4())
{
    IGNV_4();
    proc_t *proc = Schedule::this_proc();
    if (!proc || !proc->pagemap) return -EINVAL;
    if (!is_user_address(path)) return -EFAULT;

    /* 仅 F_OK/X_OK/W_OK/R_OK 位合法; 其余位返回 -EINVAL。 */
    if (mode & ~(SKY_ACCESS_F_OK | SKY_ACCESS_X_OK |
                 SKY_ACCESS_W_OK | SKY_ACCESS_R_OK)) {
        return -EINVAL;
    }

    char *kpath = (char *)kmalloc(PATH_MAX);
    if (!kpath) return -ENOMEM;

    int64_t path_len = cf_copy_path(kpath, (const char *)path, PATH_MAX,
                                    proc->pagemap);
    if (path_len < 0) { kfree(kpath); return (uint64_t)path_len; }

    __hmap_s_mp *MP = GetMount(kpath);
    if (!MP) { kfree(kpath); return -ENOENT; }
    const bool is_ext4 = (MP->FST == FSType::FS_EXT4);
    const bool is_fat  = (MP->FST == FSType::FS_FATFS);
    if (!is_ext4 && !is_fat) { kfree(kpath); return -ENOSYS; }

    if (is_ext4) {
        SkyExt4Stat st;
        int32_t sr = cf_stat(kpath, &st);
        if (sr != 0) { kfree(kpath); return (uint64_t)(int64_t)sr; }
        if (mode == SKY_ACCESS_F_OK) { kfree(kpath); return 0; }
        if (!SkyPermCheckFile(cur_cred(proc), st.mode, st.uid, st.gid,
                              (uint32_t)mode)) {
            kfree(kpath);
            return -EACCES;
        }
    } else {
        SkyFatStat fst;
        int32_t sr = cf_fat_stat(kpath, &fst);
        if (sr != 0) { kfree(kpath); return (uint64_t)(int64_t)sr; }
        if (mode == SKY_ACCESS_F_OK) { kfree(kpath); return 0; }
        if (!SkyPermCheckFile(cur_cred(proc), fst.mode, fst.uid, fst.gid,
                              (uint32_t)mode)) {
            kfree(kpath);
            return -EACCES;
        }
    }
    kfree(kpath);
    return 0;
}
