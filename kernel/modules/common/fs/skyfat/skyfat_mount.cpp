// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * 挂载/卸载、引导扇区回写与 skyfat_format 格式化。
 * （按职责从 skyfat_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyfat_internal.h"


int skyfat_mount(SkyBlkDev dev, const char *mount_point, int read_only)
{
    if (!mount_point || !dev.read || !dev.write || dev.sectors < 16)
        return -SK_E_INVAL;
    char norm[64];
    normalize_mount_name(mount_point, norm, sizeof(norm));
    if (!norm[0]) return -SK_E_INVAL;
    SkyFatVol *v = nullptr;
    for (int i = 0; i < SKY_FAT_MAX_MOUNTS; i++) {
        if (!g_fat_mounts[i].used) {
            if (!v) v = &g_fat_mounts[i];
        } else if (str_eq(g_fat_mounts[i].name, norm)) {
            return -SK_E_EXIST;
        }
    }
    if (!v) return -SK_E_NOMEM;
    uint8_t boot[512];
    if (dev.read(dev.ctx, 0, 1, boot) != 0) return -SK_E_IO;
    if (boot[510] != 0x55 || boot[511] != 0xAA) return -SK_E_INVAL;
    uint16_t bps = rd16(boot + 11);
    uint8_t spc = boot[13];
    uint16_t rsvd = rd16(boot + 14);
    uint8_t nfats = boot[16];
    uint16_t root_ent = rd16(boot + 17);
    uint16_t tot16 = rd16(boot + 19);
    uint16_t fatsz16 = rd16(boot + 22);
    uint32_t tot32 = rd32(boot + 32);
    uint32_t fatsz32 = rd32(boot + 36);
    uint32_t root_clus = rd32(boot + 44);
    uint16_t fsi_sec = rd16(boot + 48);
    uint16_t bkb_sec = rd16(boot + 50);
    if (bps < 512 || bps > 4096 || (bps & (bps - 1u))) return -SK_E_INVAL;
    if (spc == 0 || (spc & (spc - 1u)) || spc > 128) return -SK_E_INVAL;
    if (rsvd == 0 || nfats < 1 || nfats > 2) return -SK_E_INVAL;
    uint32_t fatsz = fatsz16 ? fatsz16 : fatsz32;
    uint32_t totsec = tot16 ? tot16 : tot32;
    if (!fatsz || !totsec) return -SK_E_INVAL;
    if ((uint64_t)totsec * bps > dev.sectors * 512u) return -SK_E_INVAL;
    uint32_t root_sec = ((uint32_t)root_ent * 32u + bps - 1u) / bps;
    uint32_t data_start = (uint32_t)rsvd + (uint32_t)nfats * fatsz + root_sec;
    if (data_start >= totsec) return -SK_E_INVAL;
    uint32_t clusters = (totsec - data_start) / spc;
    if (clusters == 0 || clusters >= 0x0FFFFFF0u) return -SK_E_INVAL;
    uint8_t bits;
    if (clusters < 4085u) bits = 12;
    else if (clusters < 65525u) bits = 16;
    else bits = 32;
    uint64_t need_bytes;
    if (bits == 12)
        need_bytes = ((uint64_t)(clusters + 2u) * 3u + 1u) / 2u;
    else if (bits == 16)
        need_bytes = (uint64_t)(clusters + 2u) * 2u;
    else
        need_bytes = (uint64_t)(clusters + 2u) * 4u;
    if (need_bytes > (uint64_t)fatsz * bps) return -SK_E_INVAL;
    if (bits == 32 && (root_clus < 2 || root_clus > clusters + 1u))
        return -SK_E_INVAL;
    if (root_sec == 0 && bits != 32) return -SK_E_INVAL;
    sf_memset(v, 0, sizeof(*v));
    v->used = true;
    v->read_only = read_only != 0;
    v->dev = dev;
    copy_str(v->name, norm, sizeof(v->name));
    v->bps = bps;
    v->spc = spc;
    v->reserved = rsvd;
    v->num_fats = nfats;
    v->root_ent_cnt = root_ent;
    v->fat_sz = fatsz;
    v->tot_sec = totsec;
    v->root_start_sec = (uint64_t)rsvd + (uint64_t)nfats * fatsz;
    v->data_start_sec = data_start;
    v->clusters = clusters;
    v->max_cluster = clusters + 1u;
    v->cluster_bytes = (uint32_t)spc * bps;
    v->root_cluster = (bits == 32) ? root_clus : 0u;
    v->fat_bits = bits;
    sf_memcpy(v->boot_sec, boot, 512);
    if (bits == 32) {
        v->fsinfo_sec = (fsi_sec && fsi_sec < rsvd) ? fsi_sec : 1u;
        v->backup_boot_sec = (bkb_sec && bkb_sec < rsvd) ? bkb_sec : 0u;
    }
    const uint8_t *lbl = (bits == 32) ? (boot + 71) : (boot + 43);
    int ln = 0;
    for (int i = 0; i < 11; i++) {
        char c = (char)lbl[i];
        if (c == '\0') break;
        v->volume_label[ln++] = c;
    }
    while (ln > 0 && v->volume_label[ln - 1] == ' ') ln--;
    v->volume_label[ln] = '\0';
    uint32_t free_n = 0, first_free = 0;
    int have_free = 0;
    uint32_t alloc_hint = 0;
    if (bits == 32 && v->fsinfo_sec) {
        uint8_t fsi[512];
        if (vol_read_secs(v, v->fsinfo_sec, 1, fsi) == 0) {
            uint32_t ff = 0, fn = 0;
            if (fsinfo_check_sec(fsi, &ff, &fn)) {
                v->fsinfo_valid = true;
                if (ff != 0xFFFFFFFFu && ff <= clusters) {
                    free_n = ff;
                    have_free = 1;
                }
                if (fn >= 2 && fn <= v->max_cluster) alloc_hint = fn;
            }
        }
    }
    if (!have_free) {
        int r = fat_scan_free(v, &free_n, &first_free);
        if (r) { sf_memset(v, 0, sizeof(*v)); return -r; }
    }
    if (!alloc_hint) {
        if (first_free) alloc_hint = first_free;
        else if (have_free) alloc_hint = 2;
        else {
            int r = fat_scan_free(v, nullptr, &first_free);
            if (r) { sf_memset(v, 0, sizeof(*v)); return -r; }
            alloc_hint = first_free ? first_free : 2u;
        }
    }
    v->free_clusters = free_n;
    v->alloc_hint = alloc_hint;
    return 0;
}


int skyfat_umount(const char *mount_point)
{
    SkyFatVol *v = find_fat_mount_name(mount_point);
    if (!v) return -SK_E_NOENT;
    sf_memset(v, 0, sizeof(*v));
    return 0;
}


static int dev_write_sec_raw(SkyBlkDev *dev, uint64_t lba, uint32_t count,
                             const void *buf)
{
    if (!dev || !dev->write || lba + count > dev->sectors) return SK_E_IO;
    return dev->write(dev->ctx, lba, count, buf) == 0 ? SK_E_OK : SK_E_IO;
}


int skyfat_format(SkyBlkDev dev, int fat_bits, uint32_t total_sectors)
{
    if (!dev.read || !dev.write) return SK_E_INVAL;
    if (fat_bits != 12 && fat_bits != 16 && fat_bits != 32)
        return SK_E_INVAL;
    if (total_sectors == 0) {
        if (dev.sectors == 0 || dev.sectors > 0xFFFFFFFFULL)
            return SK_E_INVAL;
        total_sectors = (uint32_t)dev.sectors;
    }
    const uint32_t bps = 512u;
    const uint32_t spc = 1u;
    uint32_t reserved = (fat_bits == 32) ? 32u : 1u;
    uint32_t num_fats = 2u;
    uint32_t root_ent = (fat_bits == 32) ? 0u
                      : (fat_bits == 12) ? 224u : 512u;
    uint32_t root_sec = (root_ent * 32u + bps - 1u) / bps;
    if ((uint64_t)total_sectors * bps > dev.sectors * 512u)
        return SK_E_NOMEM;
    uint32_t fatsz = 1;
    uint32_t clusters = 0;
    for (int it = 0; it < 32; it++) {
        uint32_t meta = reserved + num_fats * fatsz + root_sec;
        if (total_sectors <= meta) return SK_E_INVAL;
        clusters = (total_sectors - meta) / spc;
        uint64_t need;
        if (fat_bits == 12) need = ((uint64_t)(clusters + 2u) * 3u + 1u) / 2u;
        else if (fat_bits == 16) need = (uint64_t)(clusters + 2u) * 2u;
        else need = (uint64_t)(clusters + 2u) * 4u;
        uint32_t ns = (uint32_t)((need + bps - 1u) / bps);
        if (ns == 0) ns = 1;
        if (ns == fatsz) break;
        fatsz = ns;
    }
    if (clusters == 0) return SK_E_INVAL;
    if (fat_bits == 12 && clusters >= 4085u) return SK_E_INVAL;
    if (fat_bits == 16 && (clusters < 4085u || clusters >= 65525u))
        return SK_E_INVAL;
    if (fat_bits == 32 && clusters < 65525u) return SK_E_INVAL;
    if (total_sectors > 0xFFFFFFFFu) return SK_E_INVAL;

    uint8_t boot[512];
    sf_memset(boot, 0, sizeof(boot));
    boot[0] = 0xEB; boot[1] = 0x3C; boot[2] = 0x90;
    const char *oem = "SKYFAT  ";
    for (int i = 0; i < 8; i++) boot[3 + i] = (uint8_t)oem[i];
    wr16(boot + 11, (uint16_t)bps);
    boot[13] = (uint8_t)spc;
    wr16(boot + 14, (uint16_t)reserved);
    boot[16] = (uint8_t)num_fats;
    wr16(boot + 17, (uint16_t)root_ent);
    wr16(boot + 19, (fat_bits != 32 && total_sectors < 65536u)
                        ? (uint16_t)total_sectors : 0);
    boot[21] = 0xF8;
    wr16(boot + 22, fat_bits == 32 ? 0 : (uint16_t)fatsz);
    wr16(boot + 24, 63);
    wr16(boot + 26, 16);
    wr32(boot + 28, 0);
    wr32(boot + 32, (fat_bits == 32 || total_sectors >= 65536u)
                        ? total_sectors : 0u);
    const char *label = "SKYFAT     ";
    const uint32_t volid = 0x534B5946u;
    if (fat_bits == 32) {
        wr32(boot + 36, fatsz);
        wr16(boot + 40, 0);
        wr16(boot + 42, 0);
        wr32(boot + 44, 2u);
        wr16(boot + 48, 1u);
        wr16(boot + 50, 6u);
        boot[64] = 0x80;
        boot[66] = 0x29;
        wr32(boot + 67, volid);
        for (int i = 0; i < 11; i++) boot[71 + i] = (uint8_t)label[i];
        const char *fst = "FAT32   ";
        for (int i = 0; i < 8; i++) boot[82 + i] = (uint8_t)fst[i];
    } else {
        boot[36] = 0x80;
        boot[38] = 0x29;
        wr32(boot + 39, volid);
        for (int i = 0; i < 11; i++) boot[43 + i] = (uint8_t)label[i];
        const char *fst = fat_bits == 12 ? "FAT12   " : "FAT16   ";
        for (int i = 0; i < 8; i++) boot[54 + i] = (uint8_t)fst[i];
    }
    boot[510] = 0x55; boot[511] = 0xAA;
    int r = dev_write_sec_raw(&dev, 0, 1, boot);
    if (r) return r;

    if (fat_bits == 32) {
        uint32_t free_clusters = clusters - 1u;
        uint32_t next_free = clusters >= 2u ? 3u : 0xFFFFFFFFu;
        uint8_t fsi[512];
        sf_memset(fsi, 0, sizeof(fsi));
        wr32(fsi + 0, 0x41615252u);
        wr32(fsi + 484, 0x61417272u);
        wr32(fsi + 488, free_clusters);
        wr32(fsi + 492, next_free);
        wr32(fsi + 508, 0xAA550000u);
        r = dev_write_sec_raw(&dev, 1, 1, fsi);
        if (r) return r;
        r = dev_write_sec_raw(&dev, 6, 1, boot);
        if (r) return r;
        r = dev_write_sec_raw(&dev, 7, 1, fsi);
        if (r) return r;
    }

    uint8_t fat0[512];
    sf_memset(fat0, 0, sizeof(fat0));
    if (fat_bits == 12) {
        fat0[0] = 0xF8; fat0[1] = 0xFF; fat0[2] = 0xFF;
    } else if (fat_bits == 16) {
        fat0[0] = 0xF8; fat0[1] = 0xFF; fat0[2] = 0xFF; fat0[3] = 0xFF;
    } else {
        wr32(fat0 + 0, 0x0FFFFFF8u);
        wr32(fat0 + 4, 0x0FFFFFFFu);
        wr32(fat0 + 8, 0x0FFFFFFFu);
    }
    uint8_t zero[512];
    sf_memset(zero, 0, sizeof(zero));
    for (uint32_t f = 0; f < num_fats; f++) {
        uint64_t base = (uint64_t)(reserved + f * fatsz);
        for (uint32_t s = 0; s < fatsz; s++) {
            r = dev_write_sec_raw(&dev, base + s, 1,
                                  s == 0 ? (const void *)fat0
                                         : (const void *)zero);
            if (r) return r;
        }
    }
    uint8_t label11[11];
    sf_memcpy(label11, label, 11);
    uint8_t label_ent[32];
    build_sfn_entry(label_ent, label11, SKY_FAT_ATTR_VOLUME_ID, 0, 0, 0,
                    0, 0, 0);
    uint8_t root0[512];
    sf_memset(root0, 0, sizeof(root0));
    sf_memcpy(root0, label_ent, 32);
    if (fat_bits == 32) {
        uint64_t root_lba = reserved + (uint64_t)num_fats * fatsz;
        for (uint32_t i = 0; i < spc; i++) {
            r = dev_write_sec_raw(&dev, root_lba + i, 1,
                                  i == 0 ? (const void *)root0
                                         : (const void *)zero);
            if (r) return r;
        }
    } else {
        uint64_t root_lba = reserved + (uint64_t)num_fats * fatsz;
        for (uint32_t i = 0; i < root_sec; i++) {
            r = dev_write_sec_raw(&dev, root_lba + i, 1,
                                  i == 0 ? (const void *)root0
                                         : (const void *)zero);
            if (r) return r;
        }
    }
    return SK_E_OK;
}
