// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * SkyFAT 内核适配层：PartitionManager 扇区回调、VFS 挂载点登记与全局锁。
 */
#include <fs/skyfat.h>
#include <fs/skyfslock.h>
#include <fs/fd.h>
#include <drivers/dev/dev.h>
#include <partition/mgr.h>
#include <partition/identfstype.h>
#include <klib/klib.h>
#include <klib/kprintf.h>
#include <klib/algorithm/hmap.h>
#include <mem/heap.h>

extern "C" void *kmalloc(uint64_t size);
extern "C" void kfree(void *ptr);

namespace RTC { uint32_t ToUnixTime(); }

namespace {

SkyFsLock g_skyfat_lock = {0, 0, 0};

uint64_t fat_kernel_clock(void)
{
    return (uint64_t)RTC::ToUnixTime();
}

struct FatDevCtx {
    VsDevType type;
    uint32_t idx;
    uint32_t wpart;
};
FatDevCtx g_fat_ctx_pool[16];
uint32_t g_fat_ctx_used = 0;

int fat_dev_read(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
    FatDevCtx *c = (FatDevCtx *)ctx;
    if (!c) return -1;
    uint8_t r = PartitionManager::Read(c->type, c->idx, (uint8_t)c->wpart,
                                       lba, count, buf);
    return r == Dev::RW_OK ? 0 : -1;
}
int fat_dev_write(void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
    FatDevCtx *c = (FatDevCtx *)ctx;
    if (!c) return -1;
    uint8_t r = PartitionManager::Write(c->type, c->idx, (uint8_t)c->wpart,
                                        lba, count, (void *)buf);
    return r == Dev::RW_OK ? 0 : -1;
}

char *fat_dup_str(const char *s)
{
    size_t n = 0;
    while (s && s[n]) n++;
    char *p = (char *)kmalloc(n + 1);
    if (!p) return nullptr;
    for (size_t i = 0; i <= n; i++) p[i] = s[i];
    return p;
}

int32_t fat_fs_open(void *file, const char *path, int32_t flags)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_open((SkyFatFile *)file, path, flags);
    skyfs_lock_release(&g_skyfat_lock);
    return r;
}
int32_t fat_fs_read(void *file, void *buf, size_t count, size_t *rcnt)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_read((SkyFatFile *)file, buf, count, rcnt);
    skyfs_lock_release(&g_skyfat_lock);
    return r;
}
int32_t fat_fs_write(void *file, const void *buf, size_t count, size_t *wcnt)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_write((SkyFatFile *)file, buf, count, wcnt);
    skyfs_lock_release(&g_skyfat_lock);
    return r;
}
int32_t fat_fs_lseek(void *file, uint64_t offset, uint32_t whence)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_seek((SkyFatFile *)file, offset, whence);
    skyfs_lock_release(&g_skyfat_lock);
    return r;
}
int32_t fat_fs_close(void *file)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_close((SkyFatFile *)file);
    skyfs_lock_release(&g_skyfat_lock);
    return r;
}
uint64_t fat_fs_fsize(void *file)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    uint64_t sz = skyfat_fsize((SkyFatFile *)file);
    skyfs_lock_release(&g_skyfat_lock);
    return sz;
}

} /* namespace */

FS_PDESC g_skyfat_fsops = {
    .write = fat_fs_write,
    .read = fat_fs_read,
    .lseek = fat_fs_lseek,
    .close = fat_fs_close,
    .open = fat_fs_open,
    .fsize = fat_fs_fsize,
    .SIZEOF_FILE_DESC = sizeof(SkyFatFile),
};

static void fat_normalize_mp(const char *in, char *out, size_t cap)
{
    size_t n = 0;
    while (in && in[n] && n + 2 < cap) { out[n] = in[n]; n++; }
    while (n > 1 && out[n - 1] == '/') n--;
    out[n++] = '/';
    out[n] = '\0';
}

bool fatfs_kernel_init(const char *devname, const char *mpname, uint32_t wpart)
{
    if (!devname || !mpname) return false;
    VDL *info = Dev::GetSDEV(devname);
    if (!info || !info->classp) {
        kprintf("[skyfat] blockdev '%s' not found\n", devname);
        return false;
    }
    if (g_fat_ctx_used >= sizeof(g_fat_ctx_pool) / sizeof(g_fat_ctx_pool[0])) {
        kprintf("[skyfat] device context pool exhausted\n");
        return false;
    }
    FatDevCtx *ctx = &g_fat_ctx_pool[g_fat_ctx_used++];
    ctx->type = info->type;
    ctx->idx = info->idx;
    ctx->wpart = wpart;
    uint64_t max_sec = PartitionManager::GetMaxSectorCount(
        info->type, info->idx, (uint8_t)wpart);
    if (max_sec < 16) {
        kprintf("[skyfat] device '%s' has too few sectors\n", devname);
        return false;
    }
    SkyBlkDev bd;
    bd.ctx = ctx;
    bd.read = fat_dev_read;
    bd.write = fat_dev_write;
    bd.sectors = max_sec;
    char mp_norm[64];
    fat_normalize_mp(mpname, mp_norm, sizeof(mp_norm));
    /* 挂载点名字去掉尾斜杠后再交给核心；核心内部按路径前缀匹配。 */
    char core_mp[64];
    size_t l = 0;
    while (mp_norm[l] && l + 1 < sizeof(core_mp)) { core_mp[l] = mp_norm[l]; l++; }
    core_mp[l] = '\0';
    while (l > 1 && core_mp[l - 1] == '/') core_mp[--l] = '\0';
    skyfs_lock_acquire(&g_skyfat_lock);
    skyfat_set_clock(fat_kernel_clock);
    int rc = skyfat_mount(bd, core_mp, 0);
    skyfs_lock_release(&g_skyfat_lock);
    if (rc < 0) {
        kprintf("[skyfat] mount %s at %s failed rc=%d\n", devname, mp_norm,
                (int)rc);
        return false;
    }
    struct __hmap_s_mp key;
    key.MPName = mp_norm;
    __hmap_s_mp *hsmp = nullptr;
    if (HMapS_MP) hsmp = (__hmap_s_mp *)hashmap_get(HMapS_MP, &key);
    if (!hsmp) {
        hsmp = (__hmap_s_mp *)kmalloc(sizeof(__hmap_s_mp));
        if (!hsmp) {
            skyfs_lock_acquire(&g_skyfat_lock);
            skyfat_umount(core_mp);
            skyfs_lock_release(&g_skyfat_lock);
            return false;
        }
        _memset(hsmp, 0, sizeof(__hmap_s_mp));
        hsmp->MPName = fat_dup_str(mp_norm);
        hsmp->MP = kmalloc(4);
        if (!hsmp->MPName || !hsmp->MP) {
            if (hsmp->MPName) kfree(hsmp->MPName);
            if (hsmp->MP) kfree(hsmp->MP);
            kfree(hsmp);
            skyfs_lock_acquire(&g_skyfat_lock);
            skyfat_umount(core_mp);
            skyfs_lock_release(&g_skyfat_lock);
            return false;
        }
        hsmp->FST = FS_FATFS;
        hsmp->FSOPS = &g_skyfat_fsops;
        if (HMapS_MP) hashmap_set(HMapS_MP, hsmp);
    } else {
        hsmp->FST = FS_FATFS;
        hsmp->FSOPS = &g_skyfat_fsops;
    }
    kprintf("[skyfat] mounted %s at %s (original FAT12/16/32 core)\n",
            devname, mp_norm);
    return true;
}

int32_t fatfs_umount(const char *mount_point)
{
    if (!mount_point) return 22;
    char mp_norm[64];
    fat_normalize_mp(mount_point, mp_norm, sizeof(mp_norm));
    char core_mp[64];
    size_t l = 0;
    while (mp_norm[l] && l + 1 < sizeof(core_mp)) { core_mp[l] = mp_norm[l]; l++; }
    core_mp[l] = '\0';
    while (l > 1 && core_mp[l - 1] == '/') core_mp[--l] = '\0';
    skyfs_lock_acquire(&g_skyfat_lock);
    int rc = skyfat_umount(core_mp);
    skyfs_lock_release(&g_skyfat_lock);
    if (rc < 0) return -rc;
    if (HMapS_MP) {
        struct __hmap_s_mp key;
        key.MPName = mp_norm;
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

int32_t fatfs_stat(const char *path, SkyFatStat *out)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_stat(path, out);
    skyfs_lock_release(&g_skyfat_lock);
    return r > 0 ? -r : r;
}
int32_t fatfs_statfs(const char *mount_point, SkyFatStats *out)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_statfs(mount_point, out);
    skyfs_lock_release(&g_skyfat_lock);
    return r > 0 ? -r : r;
}
int32_t fatfs_truncate(const char *path, uint32_t size)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_truncate(path, size);
    skyfs_lock_release(&g_skyfat_lock);
    return r > 0 ? -r : r;
}
int32_t fatfs_unlink(const char *path)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_unlink(path);
    skyfs_lock_release(&g_skyfat_lock);
    return r > 0 ? -r : r;
}
int32_t fatfs_rmdir(const char *path)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_rmdir(path);
    skyfs_lock_release(&g_skyfat_lock);
    return r > 0 ? -r : r;
}
int32_t fatfs_rename(const char *old_path, const char *new_path)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_rename(old_path, new_path);
    skyfs_lock_release(&g_skyfat_lock);
    return r > 0 ? -r : r;
}
int32_t fatfs_set_attr(const char *path, uint8_t attr)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_set_attr(path, attr);
    skyfs_lock_release(&g_skyfat_lock);
    return r > 0 ? -r : r;
}
int32_t fatfs_utime(const char *path, uint64_t atime, uint64_t mtime)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_utime(path, atime, mtime);
    skyfs_lock_release(&g_skyfat_lock);
    return r > 0 ? -r : r;
}
int32_t fatfs_check(const char *mount_point, int repair, uint32_t *issues)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_check(mount_point, repair, issues);
    skyfs_lock_release(&g_skyfat_lock);
    return r > 0 ? -r : r;
}
int32_t fatfs_dir_mk(const char *path)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_dir_mk(path);
    skyfs_lock_release(&g_skyfat_lock);
    return r > 0 ? -r : r;
}
int32_t fatfs_dir_open(SkyFatDir *dir, const char *path)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_dir_open(dir, path);
    skyfs_lock_release(&g_skyfat_lock);
    return r > 0 ? -r : r;
}
const SkyFatDirEntry *fatfs_dir_next(SkyFatDir *dir)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    const SkyFatDirEntry *r = skyfat_dir_next(dir);
    skyfs_lock_release(&g_skyfat_lock);
    return r;
}
int32_t fatfs_dir_close(SkyFatDir *dir)
{
    skyfs_lock_acquire(&g_skyfat_lock);
    int32_t r = skyfat_dir_close(dir);
    skyfs_lock_release(&g_skyfat_lock);
    return r > 0 ? -r : r;
}
void fatfs_set_clock(uint64_t (*clock_fn)(void))
{
    skyfs_lock_acquire(&g_skyfat_lock);
    skyfat_set_clock(clock_fn);
    skyfs_lock_release(&g_skyfat_lock);
}

FS_TYPE IdentifyFat(VsDevType DriverType, uint32_t DriverID,
                    uint32_t PartitionID, bool Use_Virt_Image)
{
    VDL *d = Dev::GetSDEV(DriverType, DriverID);
    if (!d) return {PARTITION_TYPE_UNKNOWN, 5};
    uint64_t pstart = 0;
    if (!Use_Virt_Image) {
        if (GetPartitionStart(DriverType, DriverID, PartitionID, pstart))
            return {PARTITION_TYPE_UNKNOWN, 5};
    }
    uint8_t boot[64];
    if (!Dev::ReadBytes(d, pstart, 64, boot))
        return {PARTITION_TYPE_UNKNOWN, 6};
    {
        static const char ex[] = "EXFAT   ";
        bool exfat = true;
        for (int i = 0; i < 8; i++) {
            if (boot[3 + i] != (uint8_t)ex[i]) { exfat = false; break; }
        }
        if (exfat) return {PARTITION_TYPE_EXFAT, 0};
    }
    uint16_t bps = (uint16_t)(boot[11] | ((uint16_t)boot[12] << 8));
    uint8_t spc = boot[13];
    uint16_t rsvd = (uint16_t)(boot[14] | ((uint16_t)boot[15] << 8));
    uint8_t nfats = boot[16];
    uint16_t root_ent = (uint16_t)(boot[17] | ((uint16_t)boot[18] << 8));
    uint16_t tot16 = (uint16_t)(boot[19] | ((uint16_t)boot[20] << 8));
    uint16_t fatsz16 = (uint16_t)(boot[22] | ((uint16_t)boot[23] << 8));
    uint32_t tot32 = (uint32_t)boot[32] | ((uint32_t)boot[33] << 8) |
                     ((uint32_t)boot[34] << 16) | ((uint32_t)boot[35] << 24);
    uint32_t fatsz32 = (uint32_t)boot[36] | ((uint32_t)boot[37] << 8) |
                       ((uint32_t)boot[38] << 16) | ((uint32_t)boot[39] << 24);
    if (bps < 512 || bps > 4096 || (bps & (bps - 1u)))
        return {PARTITION_TYPE_UNKNOWN, 7};
    if (spc == 0 || (spc & (spc - 1u))) return {PARTITION_TYPE_UNKNOWN, 7};
    if (nfats != 1 && nfats != 2) return {PARTITION_TYPE_UNKNOWN, 7};
    if (rsvd == 0) return {PARTITION_TYPE_UNKNOWN, 7};
    uint32_t fatsz = fatsz16 ? fatsz16 : fatsz32;
    if (!fatsz) return {PARTITION_TYPE_UNKNOWN, 7};
    uint32_t tot = tot16 ? tot16 : tot32;
    if (!tot) return {PARTITION_TYPE_UNKNOWN, 7};
    uint32_t root_sec = ((uint32_t)root_ent * 32u + bps - 1u) / bps;
    uint32_t sysect = (uint32_t)rsvd + (uint32_t)nfats * fatsz + root_sec;
    if (tot <= sysect) return {PARTITION_TYPE_UNKNOWN, 7};
    uint32_t nclst = (tot - sysect) / spc;
    if (nclst == 0) return {PARTITION_TYPE_UNKNOWN, 7};
    if (nclst < 4085u) return {PARTITION_TYPE_FAT12, 0};
    if (nclst < 65525u) return {PARTITION_TYPE_FAT16, 0};
    return {PARTITION_TYPE_FAT32, 0};
}