//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * fs_fatfs.cpp —— 内建组件 kernel.fs.fatfs（SkyFAT 挂载实现）
 * ----------------------------------------------------------------------------
 * 文件系统识别、挂载、读写与目录操作全部由原创 SkyFAT 核心完成：
 *   - identify：解析 BPB 判断 FAT12/16/32 与 exFAT；
 *   - mount：通过 PartitionManager 扇区回调挂载，并登记进 VFS 注册表；
 *   - 挂载点同时写入全局挂载点表，sys_open/read/write/mkdir/readdir 可用。
 * ==========================================================================*/
#include <kmod/kmod_component.h>
#include <kmod/contracts/vfs.h>

#include <fs/skyfat.h>
#include <klib/errno.h>

static int32_t comp_fs_fatfs_init(void);
static void comp_fs_fatfs_exit(void);

KCOMPONENT_BEGIN(fs_fatfs, "kernel.fs.fatfs", "1.0.0", KMOD_TIER_POLICY,
                 KMOD_MF_BOOT,
                 (uint64_t)(KMOD_CAP_FS | KMOD_CAP_BLOCK | KMOD_CAP_LOG |
                            KMOD_CAP_MEM_ALLOC), 0,
                 "SkyFAT original FAT12/16/32 implementation registered into kernel.vfs.v1",
                 comp_fs_fatfs_init, comp_fs_fatfs_exit, 0, 0, 500u, 100u)

KCOMPONENT_IMPORT_FN(fs_fatfs, kprintf_, int, (const char *, ...), "kernel",
                     "kprintf_", "kernel.log.v1")
KCOMPONENT_IMPORT(fs_fatfs, vfs_ops_, kmod_vfs_ops_t *, "kernel.fs.vfs",
                  "kernel.vfs.v1", "kernel.vfs.v1")
KCOMPONENT_DEPENDS(fs_fatfs, "kernel.block.core", block_core)
KCOMPONENT_DEPENDS(fs_fatfs, "kernel.fs.ext4", ext4)

namespace {

int32_t fatfs_impl_mount(const char *dev_name, const char *mount_point,
                         uint32_t wpart)
{
    if (!dev_name || !mount_point)
        return -EINVAL;
    if (!fatfs_kernel_init(dev_name, mount_point, wpart))
        return -EIO;
    return 0;
}

int32_t fatfs_impl_umount(const char *mount_point)
{
    int32_t r = fatfs_umount(mount_point);
    return r > 0 ? -r : r;
}

kmod_vfs_fs_impl_t g_fatfs_impl = {
    KMOD_VFS_FS_IMPL_VERSION,
    (uint32_t)sizeof(kmod_vfs_fs_impl_t),
    "fatfs",
    KMOD_VFS_FST_FATFS,
    KMOD_VFS_IMPL_F_MOUNTABLE | KMOD_VFS_IMPL_F_BUILTIN,
    fatfs_impl_mount,
    fatfs_impl_umount,
    {0u, 0u},
};

/* ---- kernel.fs.fatfs.v1 ops ---- */
int32_t fatfs_ops_identify(uint32_t dev_type, uint32_t dev_index,
                           uint32_t partition_id, uint32_t use_virt_image,
                           uint32_t *type_out, uint32_t *error_out)
{
    if (!type_out || !error_out)
        return -EINVAL;
    FS_TYPE fst = IdentifyFat((VsDevType)dev_type, dev_index, partition_id,
                              use_virt_image != 0u);
    *type_out = (uint32_t)fst.TypeID;
    *error_out = (uint32_t)fst.ErrorCode;
    return fst.ErrorCode == 0u ? 0 : -EIO;
}

int32_t fatfs_ops_mount(const char *dev_name, const char *mount_point,
                        uint32_t wpart)
{
    return fatfs_impl_mount(dev_name, mount_point, wpart);
}

uint32_t fatfs_ops_flags(void)
{
    return KMOD_VFS_IMPL_F_MOUNTABLE | KMOD_VFS_IMPL_F_BUILTIN;
}

kmod_fs_fatfs_ops_t g_fatfs_ops = {
    KMOD_FS_FATFS_OPS_VERSION,
    (uint32_t)sizeof(kmod_fs_fatfs_ops_t),
    fatfs_ops_identify,
    fatfs_ops_mount,
    fatfs_ops_flags,
};

bool g_fatfs_registered = false;

} /* namespace */

KCOMPONENT_EXPORT_RAW(fs_fatfs, identify_fat, "_Z11IdentifyFat9VsDevTypejjb",
    &IdentifyFat, 0u, 1u, KMOD_SYM_FUNC, 0u, 0u);
KCOMPONENT_EXPORT_RAW(fs_fatfs, dir_mk, "_Z12fatfs_dir_mkPKc",
    &fatfs_dir_mk, 0u, 1u, KMOD_SYM_FUNC, 0u, 0u);
KCOMPONENT_EXPORT_RAW(fs_fatfs, dir_open, "_Z14fatfs_dir_openP9SkyFatDirPKc",
    &fatfs_dir_open, 0u, 1u, KMOD_SYM_FUNC, 0u, 0u);
KCOMPONENT_EXPORT_RAW(fs_fatfs, dir_next, "_Z14fatfs_dir_nextP9SkyFatDir",
    &fatfs_dir_next, 0u, 1u, KMOD_SYM_FUNC, 0u, 0u);
KCOMPONENT_EXPORT_RAW(fs_fatfs, dir_close, "_Z15fatfs_dir_closeP9SkyFatDir",
    &fatfs_dir_close, 0u, 1u, KMOD_SYM_FUNC, 0u, 0u);
KCOMPONENT_EXPORT_RAW(fs_fatfs, stat_path, "_Z10fatfs_statPKcP10SkyFatStat",
    &fatfs_stat, 0u, 1u, KMOD_SYM_FUNC, 0u, 0u);
KCOMPONENT_EXPORT_RAW(fs_fatfs, statfs_path, "_Z12fatfs_statfsPKcP11SkyFatStats",
    &fatfs_statfs, 0u, 1u, KMOD_SYM_FUNC, 0u, 0u);
KCOMPONENT_EXPORT_RAW(fs_fatfs, truncate_path, "_Z14fatfs_truncatePKcj",
    &fatfs_truncate, 0u, 1u, KMOD_SYM_FUNC, 0u, 0u);
KCOMPONENT_EXPORT_RAW(fs_fatfs, unlink_path, "_Z12fatfs_unlinkPKc",
    &fatfs_unlink, 0u, 1u, KMOD_SYM_FUNC, 0u, 0u);
KCOMPONENT_EXPORT_RAW(fs_fatfs, rmdir_path, "_Z11fatfs_rmdirPKc",
    &fatfs_rmdir, 0u, 1u, KMOD_SYM_FUNC, 0u, 0u);
KCOMPONENT_EXPORT_RAW(fs_fatfs, rename_path, "_Z12fatfs_renamePKcS0_",
    &fatfs_rename, 0u, 1u, KMOD_SYM_FUNC, 0u, 0u);
KCOMPONENT_EXPORT_RAW(fs_fatfs, utime_path, "_Z11fatfs_utimePKcmm",
    &fatfs_utime, 0u, 1u, KMOD_SYM_FUNC, 0u, 0u);
KCOMPONENT_EXPORT_CONTRACT(fs_fatfs, KMOD_CONTRACT_FS_FATFS_V1, g_fatfs_ops, 1)

/* ==================================================================== */
/* 生命周期                                                              */
/* ==================================================================== */
static int32_t comp_fs_fatfs_init(void)
{
    if (g_fatfs_registered)
        return KMOD_OK;

    if (!vfs_ops_) {
        kprintf_("[fs.fatfs] init FAILED: kernel.vfs.v1 import not bound\n");
        return KMOD_ERR_UNRESOLVED;
    }
    if (vfs_ops_->version != KMOD_VFS_OPS_VERSION ||
        vfs_ops_->size != (uint32_t)sizeof(kmod_vfs_ops_t)) {
        kprintf_("[fs.fatfs] init FAILED: kernel.vfs.v1 layout mismatch\n");
        return KMOD_ERR_CONTRACT;
    }
    if (!vfs_ops_->register_fs) {
        kprintf_("[fs.fatfs] init FAILED: register_fs missing\n");
        return KMOD_ERR_CONTRACT;
    }
    int32_t idx = vfs_ops_->register_fs(&g_fatfs_impl);
    if (idx < 0) {
        kprintf_("[fs.fatfs] register_fs(fatfs) failed rc=%d\n", (int)idx);
        return idx;
    }
    g_fatfs_registered = true;
    kprintf_("[fs.fatfs] ready: SkyFAT original core registered at vfs slot %d\n",
             (int)idx);
    return KMOD_OK;
}

static void comp_fs_fatfs_exit(void)
{
    if (g_fatfs_registered && vfs_ops_ && vfs_ops_->unregister_fs) {
        int32_t rc = vfs_ops_->unregister_fs("fatfs");
        if (rc != 0)
            kprintf_("[fs.fatfs] exit: unregister_fs rc=%d\n", (int)rc);
    }
    g_fatfs_registered = false;
}

KCOMPONENT_END(fs_fatfs)