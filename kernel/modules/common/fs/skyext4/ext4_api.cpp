// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * SkyExt4 内核适配层：把 PartitionManager 的 512 字节扇区 I/O 接到原创
 * ext4 核心，并维护 VFS 挂载点表（HMapS_MP）与全局串行锁。
 */
#include <fs/skyext4.h>
#include <fs/skyfslock.h>
#include <fs/fd.h>
#include <drivers/dev/dev.h>
#include <partition/mgr.h>
#include <partition/identfstype.h>
#include <klib/klib.h>
#include <klib/algorithm/hmap.h>
#include <mem/heap.h>

extern "C" void *kmalloc(uint64_t size);
extern "C" void kfree(void *ptr);

namespace RTC { uint32_t ToUnixTime(); }

namespace {

SkyFsLock g_skyext4_lock = {0, 0, 0};

uint64_t ext4_kernel_clock(void)
{
    return (uint64_t)RTC::ToUnixTime();
}

struct DevCtx {
    VsDevType type;
    uint32_t idx;
    uint32_t wpart;
};

DevCtx g_ctx_pool[16];
uint32_t g_ctx_used = 0;

int dev_read_cb(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
    DevCtx *c = (DevCtx *)ctx;
    if (!c) return -1;
    uint8_t r = PartitionManager::Read(c->type, c->idx, (uint8_t)c->wpart,
                                       lba, count, buf);
    return r == Dev::RW_OK ? 0 : -1;
}
int dev_write_cb(void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
    DevCtx *c = (DevCtx *)ctx;
    if (!c) return -1;
    uint8_t r = PartitionManager::Write(c->type, c->idx, (uint8_t)c->wpart,
                                        lba, count, (void *)buf);
    return r == Dev::RW_OK ? 0 : -1;
}

char *dup_str(const char *s)
{
    size_t n = 0;
    while (s && s[n]) n++;
    char *p = (char *)kmalloc(n + 1);
    if (!p) return nullptr;
    for (size_t i = 0; i <= n; i++) p[i] = s[i];
    return p;
}

static int32_t fs_open(void *file, const char *path, int32_t flags)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_open((SkyExt4File *)file, path, flags);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}
static int32_t fs_read(void *file, void *buf, size_t count, size_t *rcnt)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_read((SkyExt4File *)file, buf, count, rcnt);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}
static int32_t fs_write(void *file, const void *buf, size_t count,
                        size_t *wcnt)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_write((SkyExt4File *)file, buf, count, wcnt);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}
static int32_t fs_lseek(void *file, uint64_t offset, uint32_t whence)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_seek((SkyExt4File *)file, offset, whence);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}
static int32_t fs_close(void *file)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_close((SkyExt4File *)file);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}
static uint64_t fs_fsize(void *file)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    uint64_t sz = skyext4_fsize((SkyExt4File *)file);
    skyfs_lock_release(&g_skyext4_lock);
    return sz;
}

FS_PDESC g_skyext4_fsops = {
    .write = fs_write,
    .read = fs_read,
    .lseek = fs_lseek,
    .close = fs_close,
    .open = fs_open,
    .fsize = fs_fsize,
    .SIZEOF_FILE_DESC = sizeof(SkyExt4File),
};

} // namespace

bool ext4_kernel_init(const char *devname, const char *mpname, uint32_t wpart)
{
    if (!devname || !mpname) return false;
    VDL *info = Dev::GetSDEV(devname);
    if (!info || !info->classp) {
        kprintf("[skyext4] blockdev '%s' not found\n", devname);
        return false;
    }
    if (g_ctx_used >= sizeof(g_ctx_pool) / sizeof(g_ctx_pool[0])) {
        kprintf("[skyext4] device context pool exhausted\n");
        return false;
    }
    DevCtx *ctx = &g_ctx_pool[g_ctx_used++];
    ctx->type = info->type;
    ctx->idx = info->idx;
    ctx->wpart = wpart;
    uint64_t max_sec = PartitionManager::GetMaxSectorCount(
        info->type, info->idx, (uint8_t)wpart);
    if (max_sec < 4) {
        kprintf("[skyext4] device '%s' has no sectors\n", devname);
        return false;
    }
    SkyBlkDev bd;
    bd.ctx = ctx;
    bd.read = dev_read_cb;
    bd.write = dev_write_cb;
    bd.sectors = max_sec;
    skyfs_lock_acquire(&g_skyext4_lock);
    skyext4_set_clock(ext4_kernel_clock);
    int rc = skyext4_mount(bd, mpname, 0);
    skyfs_lock_release(&g_skyext4_lock);
    if (rc < 0) {
        kprintf("[skyext4] mount %s at %s failed rc=%d\n", devname, mpname,
                (int)rc);
        return false;
    }
    /* 登记到全局挂载点表，sys_open/read/write 通过 GetMount 找到这里。 */
    struct __hmap_s_mp key;
    key.MPName = (char *)mpname;
    __hmap_s_mp *hsmp = nullptr;
    if (HMapS_MP) hsmp = (__hmap_s_mp *)hashmap_get(HMapS_MP, &key);
    if (!hsmp) {
        hsmp = (__hmap_s_mp *)kmalloc(sizeof(__hmap_s_mp));
        if (!hsmp) {
            skyext4_umount(mpname);
            return false;
        }
        _memset(hsmp, 0, sizeof(__hmap_s_mp));
        hsmp->MPName = dup_str(mpname);
        hsmp->MP = kmalloc(4);
        if (!hsmp->MPName || !hsmp->MP) {
            if (hsmp->MPName) kfree(hsmp->MPName);
            if (hsmp->MP) kfree(hsmp->MP);
            kfree(hsmp);
            skyext4_umount(mpname);
            return false;
        }
        hsmp->FST = FS_EXT4;
        hsmp->FSOPS = &g_skyext4_fsops;
        if (HMapS_MP) hashmap_set(HMapS_MP, hsmp);
    } else {
        hsmp->FST = FS_EXT4;
        hsmp->FSOPS = &g_skyext4_fsops;
    }
    kprintf("[skyext4] mounted %s at %s (original ext4 core)\n", devname,
            mpname);
    return true;
}

int32_t ext4_umount(const char *mount_point)
{
    if (!mount_point) return 22;
    skyfs_lock_acquire(&g_skyext4_lock);
    int rc = skyext4_umount(mount_point);
    skyfs_lock_release(&g_skyext4_lock);
    if (rc < 0) return -rc;
    if (HMapS_MP) {
        struct __hmap_s_mp key;
        key.MPName = (char *)mount_point;
        __hmap_s_mp *entry = (__hmap_s_mp *)hashmap_get(HMapS_MP, &key);
        if (entry) {
            __hmap_s_mp *old = (__hmap_s_mp *)hashmap_delete(HMapS_MP, &key);
            if (old) {
                if (old->MPName) kfree(old->MPName);
                if (old->MP) kfree(old->MP);
                kfree(old);
            }
        }
    }
    return 0;
}

int32_t ext4_mount_point_stats(const char *mount_point,
                               struct ext4_mount_stats *stats)
{
    if (!stats) return 22;
    SkyExt4Stats st;
    skyfs_lock_acquire(&g_skyext4_lock);
    int rc = skyext4_stats(mount_point, &st);
    skyfs_lock_release(&g_skyext4_lock);
    if (rc < 0) return -rc;
    _memset(stats, 0, sizeof(*stats));
    stats->inodes_count = st.inodes_count;
    stats->free_inodes_count = st.free_inodes_count;
    stats->blocks_count = st.blocks_count;
    stats->free_blocks_count = st.free_blocks_count;
    stats->block_size = st.block_size;
    stats->block_group_count = st.block_group_count;
    stats->blocks_per_group = st.blocks_per_group;
    stats->inodes_per_group = st.inodes_per_group;
    for (int i = 0; i < 16; i++) stats->volume_name[i] = st.volume_name[i];
    stats->desc_size = st.desc_size;
    stats->features_compat = st.features_compat;
    stats->features_incompat = st.features_incompat;
    stats->features_ro_compat = st.features_ro_compat;
    stats->read_only = st.read_only;
    return 0;
}

int32_t ext4_fopen2(ext4_file *file, const char *path, int32_t flags)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_open(file, path, flags);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}
int32_t ext4_fclose(ext4_file *file)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_close(file);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}
int32_t ext4_fread(ext4_file *file, void *buf, size_t size, size_t *rcnt)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_read(file, buf, size, rcnt);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}
int32_t ext4_fwrite(ext4_file *file, const void *buf, size_t size,
                    size_t *wcnt)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_write(file, buf, size, wcnt);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}
int32_t ext4_fseek(ext4_file *file, uint64_t offset, uint32_t origin)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_seek(file, offset, origin);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}
uint64_t ext4_fsize(ext4_file *file)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    uint64_t sz = skyext4_fsize(file);
    skyfs_lock_release(&g_skyext4_lock);
    return sz;
}

int32_t ext4_dir_mk(const char *path)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_dir_mk(path);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}
int32_t ext4_dir_open(ext4_dir *dir, const char *path)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_dir_open(dir, path);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}
const ext4_direntry *ext4_dir_entry_next(ext4_dir *dir)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    const ext4_direntry *r = skyext4_dir_next(dir);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}
int32_t ext4_dir_close(ext4_dir *dir)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_dir_close(dir);
    skyfs_lock_release(&g_skyext4_lock);
    return r;
}

int32_t ext4_stat(const char *path, SkyExt4Stat *out, int follow)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_stat(path, out, follow);
    skyfs_lock_release(&g_skyext4_lock);
    return r > 0 ? -r : r;
}
int32_t ext4_truncate(const char *path, uint64_t size)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_truncate(path, size);
    skyfs_lock_release(&g_skyext4_lock);
    return r > 0 ? -r : r;
}
int32_t ext4_unlink(const char *path)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_unlink(path);
    skyfs_lock_release(&g_skyext4_lock);
    return r > 0 ? -r : r;
}
int32_t ext4_rmdir(const char *path)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_rmdir(path);
    skyfs_lock_release(&g_skyext4_lock);
    return r > 0 ? -r : r;
}
int32_t ext4_rename(const char *old_path, const char *new_path)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_rename(old_path, new_path);
    skyfs_lock_release(&g_skyext4_lock);
    return r > 0 ? -r : r;
}
int32_t ext4_link(const char *old_path, const char *new_path)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_link(old_path, new_path);
    skyfs_lock_release(&g_skyext4_lock);
    return r > 0 ? -r : r;
}
int32_t ext4_symlink(const char *target, const char *link_path)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_symlink(target, link_path);
    skyfs_lock_release(&g_skyext4_lock);
    return r > 0 ? -r : r;
}
int32_t ext4_readlink(const char *path, char *buf, size_t size,
                      size_t *out_len)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_readlink(path, buf, size, out_len);
    skyfs_lock_release(&g_skyext4_lock);
    return r > 0 ? -r : r;
}
int32_t ext4_chmod(const char *path, uint32_t mode)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_chmod(path, mode);
    skyfs_lock_release(&g_skyext4_lock);
    return r > 0 ? -r : r;
}
int32_t ext4_chown(const char *path, uint32_t uid, uint32_t gid)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_chown(path, uid, gid);
    skyfs_lock_release(&g_skyext4_lock);
    return r > 0 ? -r : r;
}
int32_t ext4_utimens(const char *path, uint64_t atime, uint64_t mtime)
{
    skyfs_lock_acquire(&g_skyext4_lock);
    int32_t r = skyext4_utimens(path, atime, mtime);
    skyfs_lock_release(&g_skyext4_lock);
    return r > 0 ? -r : r;
}
void ext4_set_clock(uint64_t (*clock_fn)(void))
{
    skyfs_lock_acquire(&g_skyext4_lock);
    skyext4_set_clock(clock_fn);
    skyfs_lock_release(&g_skyext4_lock);
}

FS_TYPE IdentifyExtx(VsDevType DriverType, uint32_t DriverID,
                     uint32_t PartitionID, bool Use_Virt_Image)
{
    VDL *d = Dev::GetSDEV(DriverType, DriverID);
    if (!d) return {PARTITION_TYPE_UNKNOWN, 5};
    uint64_t pstart = 0;
    if (!Use_Virt_Image) {
        if (GetPartitionStart(DriverType, DriverID, PartitionID, pstart))
            return {PARTITION_TYPE_UNKNOWN, 5};
    }
    uint8_t sb[1024];
    if (!Dev::ReadBytes(d, pstart + 1024u, sizeof(sb), sb))
        return {PARTITION_TYPE_UNKNOWN, 6};
    uint16_t magic = (uint16_t)(sb[56] | ((uint16_t)sb[57] << 8));
    if (magic != 0xEF53u) return {PARTITION_TYPE_UNKNOWN, 7};
    uint32_t inodes = (uint32_t)sb[0] | ((uint32_t)sb[1] << 8) |
                      ((uint32_t)sb[2] << 16) | ((uint32_t)sb[3] << 24);
    uint32_t bpg = (uint32_t)sb[32] | ((uint32_t)sb[33] << 8) |
                   ((uint32_t)sb[34] << 16) | ((uint32_t)sb[35] << 24);
    uint32_t ipg = (uint32_t)sb[40] | ((uint32_t)sb[41] << 8) |
                   ((uint32_t)sb[42] << 16) | ((uint32_t)sb[43] << 24);
    if (!inodes || !bpg || !ipg) return {PARTITION_TYPE_UNKNOWN, 7};
    uint32_t compat = (uint32_t)sb[92] | ((uint32_t)sb[93] << 8) |
                      ((uint32_t)sb[94] << 16) | ((uint32_t)sb[95] << 24);
    uint32_t incompat = (uint32_t)sb[96] | ((uint32_t)sb[97] << 8) |
                        ((uint32_t)sb[98] << 16) | ((uint32_t)sb[99] << 24);
    if ((compat & 0x4u) && (incompat & 0x40u))
        return {PARTITION_TYPE_EXT4, 0};
    if (compat & 0x4u) return {PARTITION_TYPE_EXT3, 0};
    return {PARTITION_TYPE_EXT2, 0};
}