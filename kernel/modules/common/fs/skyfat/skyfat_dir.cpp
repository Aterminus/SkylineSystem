// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * 目录迭代、目录项增删改、子目录创建、目录 API 与目录项原子更新。
 * （按职责从 skyfat_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyfat_internal.h"


void dir_iter_init(SkyFatDir *it, SkyFatVol *v, uint32_t start_cluster,
                          int fixed_root)
{
    sf_memset(it, 0, sizeof(*it));
    it->vol = v;
    it->is_fixed_root = fixed_root ? 1 : 0;
    it->start_cluster = start_cluster;
    it->cur_cluster = start_cluster;
    it->entry_idx = 0;
    if (!fixed_root && (start_cluster < 2 || start_cluster > v->max_cluster))
        it->done = 1;
}


int dir_iter_next_raw(SkyFatVol *v, SkyFatDir *it)
{
    uint32_t entries_per_cluster = v->cluster_bytes / 32u;
    for (;;) {
        if (it->done) return 1;
        uint64_t off;
        if (it->is_fixed_root) {
            if (it->entry_idx >= v->root_ent_cnt) {
                it->done = 1;
                return 1;
            }
            off = v->root_start_sec * v->bps + (uint64_t)it->entry_idx * 32u;
            it->entry_idx++;
        } else {
            if (it->cur_cluster < 2 || it->cur_cluster > v->max_cluster) {
                it->done = 1;
                return 1;
            }
            if (it->entry_idx >= entries_per_cluster) {
                uint32_t next = 0;
                int r = fat_get(v, it->cur_cluster, &next);
                if (r) return -r;
                if (fat_is_eoc(v, next) || fat_is_bad(v, next) || next < 2 ||
                    next > v->max_cluster) {
                    it->done = 1;
                    return 1;
                }
                it->cur_cluster = next;
                it->entry_idx = 0;
                continue;
            }
            off = cluster_to_byte(v, it->cur_cluster) +
                  (uint64_t)it->entry_idx * 32u;
            it->entry_idx++;
        }
        uint8_t ent[32];
        int r = vol_read_bytes(v, off, 32, ent);
        if (r) return -r;
        if (ent[0] == 0x00) {
            it->done = 1;
            return 1;
        }
        if (ent[0] == 0xE5) {
            it->lfn_active = 0;
            it->lfn_have = 0;
            it->lfn_len = 0;
            continue;
        }
        uint8_t attr = ent[11];
        if (attr == 0x0F) {
            uint8_t seq = (uint8_t)(ent[0] & 0x1Fu);
            if (seq == 0 || seq > 20) continue;
            if (ent[0] & 0x40u) {
                sf_memset(it->lfn16, 0, sizeof(it->lfn16));
                it->lfn_len = 0;
                it->lfn_active = 1;
                it->lfn_have = 1;
                it->lfn_checksum = ent[13];
            }
            if (!it->lfn_active) continue;
            if (ent[13] != it->lfn_checksum) {
                it->lfn_active = 0;
                continue;
            }
            uint16_t idxbase = (uint16_t)((seq - 1u) * 13u);
            for (int i = 0; i < 13; i++) {
                uint32_t po;
                if (i < 5) po = 1u + (uint32_t)i * 2u;
                else if (i < 11) po = 14u + (uint32_t)(i - 5) * 2u;
                else po = 28u + (uint32_t)(i - 11) * 2u;
                uint16_t cp = rd16(ent + po);
                uint16_t idx = (uint16_t)(idxbase + i);
                if (idx >= 260u) continue;
                it->lfn16[idx] = cp;
                if (cp != 0x0000u && cp != 0xFFFFu) {
                    if ((uint16_t)(idx + 1u) > it->lfn_len)
                        it->lfn_len = (uint16_t)(idx + 1u);
                }
            }
            continue;
        }
        if (attr & 0x08u) {
            it->lfn_active = 0;
            it->lfn_have = 0;
            it->lfn_len = 0;
            continue;
        }
        sf_memset(&it->de, 0, sizeof(it->de));
        format_short_name(ent, it->de.short_name);
        int use_lfn = 0;
        if (it->lfn_active && it->lfn_have &&
            it->lfn_checksum == sfn_checksum(ent)) {
            size_t n = it->lfn_len;
            if (n > 255u) n = 255u;
            size_t outn = utf16_to_utf8(it->lfn16, n, it->lfn, sizeof(it->lfn));
            if (outn > 0) {
                copy_str(it->de.name, it->lfn, sizeof(it->de.name));
                use_lfn = 1;
            }
        }
        if (!use_lfn) copy_str(it->de.name, it->de.short_name, sizeof(it->de.name));
        it->lfn_active = 0;
        it->lfn_have = 0;
        it->lfn_len = 0;
        it->de.name_length = (uint8_t)sf_strlen(it->de.name);
        it->de.attr = attr;
        uint32_t hi = (v->fat_bits == 32)
                          ? ((uint32_t)rd16(ent + 20) << 16)
                          : 0u;
        it->de.first_cluster = hi | (uint32_t)rd16(ent + 26);
        it->de.size = rd32(ent + 28);
        it->de.slot_offset = off;
        uint16_t crt_date = rd16(ent + 16);
        uint16_t crt_time = rd16(ent + 14);
        uint16_t mod_date = rd16(ent + 24);
        uint16_t mod_time = rd16(ent + 22);
        uint16_t acc_date = rd16(ent + 18);
        it->de.ctime = dos_to_unix(crt_date, crt_time);
        it->de.mtime = dos_to_unix(mod_date, mod_time);
        it->de.atime = dos_to_unix(acc_date, 0);
        return 0;
    }
}


uint32_t root_start_cluster(SkyFatVol *v)
{
    return v->fat_bits == 32 ? v->root_cluster : 0u;
}


int root_is_fixed(SkyFatVol *v)
{
    return v->fat_bits != 32;
}


int dir_lookup(SkyFatVol *v, uint32_t start, int fixed,
                      const char *name, SkyFatDirEntry *out)
{
    SkyFatDir it;
    dir_iter_init(&it, v, start, fixed);
    for (;;) {
        int r = dir_iter_next_raw(v, &it);
        if (r < 0) return -r;
        if (r > 0) return SK_E_NOENT;
        if (name_eq_ci(it.de.name, name) ||
            name_eq_ci(it.de.short_name, name)) {
            if (out) *out = it.de;
            return SK_E_OK;
        }
    }
}


static int dir_alloc_slots(SkyFatVol *v, uint32_t start, int fixed,
                           uint32_t need, uint64_t out[21])
{
    if (need == 0 || need > 21) return SK_E_INVAL;
    uint64_t run[21];
    uint32_t got = 0;
    if (fixed) {
        for (uint32_t i = 0; i < v->root_ent_cnt; i++) {
            uint64_t off = v->root_start_sec * v->bps + (uint64_t)i * 32u;
            uint8_t b = 0;
            int r = vol_read_bytes(v, off, 1, &b);
            if (r) return r;
            if (b == 0x00 || b == 0xE5) {
                run[got++] = off;
                if (got == need) {
                    for (uint32_t k = 0; k < need; k++) out[k] = run[k];
                    return SK_E_OK;
                }
            } else {
                got = 0;
            }
        }
        return SK_E_NOSPC;
    }
    if (start < 2 || start > v->max_cluster) return SK_E_IO;
    uint32_t cl = start;
    uint32_t entries_per_cluster = v->cluster_bytes / 32u;
    uint32_t guard = 0;
    for (;;) {
        if (cl < 2 || cl > v->max_cluster || guard++ > v->clusters)
            return SK_E_IO;
        uint64_t base = cluster_to_byte(v, cl);
        for (uint32_t i = 0; i < entries_per_cluster; i++) {
            uint64_t off = base + (uint64_t)i * 32u;
            uint8_t b = 0;
            int r = vol_read_bytes(v, off, 1, &b);
            if (r) return r;
            if (b == 0x00 || b == 0xE5) {
                run[got++] = off;
                if (got == need) {
                    for (uint32_t k = 0; k < need; k++) out[k] = run[k];
                    return SK_E_OK;
                }
            } else {
                got = 0;
            }
        }
        uint32_t next = 0;
        int r = fat_get(v, cl, &next);
        if (r) return r;
        if (fat_is_eoc(v, next) || fat_is_bad(v, next) ||
            next < 2 || next > v->max_cluster) {
            if (v->read_only) return SK_E_ROFS;
            uint32_t nc = 0;
            r = alloc_cluster(v, &nc);
            if (r) return r;
            r = fat_set(v, cl, nc);
            if (r) { free_chain(v, nc); return r; }
            cl = nc;
            continue;
        }
        cl = next;
    }
}


static int write_dir_entry_at(SkyFatVol *v, uint64_t slot_off,
                              const uint8_t ent[32])
{
    return vol_write_bytes(v, slot_off, 32, ent);
}


int dir_create_entry(SkyFatVol *v, uint32_t pstart, int pfixed,
                            const char *name, uint8_t attr, uint32_t cluster,
                            uint32_t size, uint64_t ctime, uint64_t mtime,
                            uint64_t atime, uint64_t *slot_out)
{
    if (v->read_only) return SK_E_ROFS;
    size_t nlen = sf_strlen(name);
    if (nlen == 0 || nlen > SKY_FAT_NAME_MAX) return SK_E_NAMETOOLONG;
    if (str_eq(name, ".") || str_eq(name, "..")) return SK_E_INVAL;
    uint16_t u16[256];
    size_t units = 0;
    int r = utf8_decode(name, u16, 256, &units);
    if (r) return r;
    if (units == 0 || units > 255) return SK_E_NAMETOOLONG;
    uint8_t sfn[11];
    uint8_t need_lfn = 0, ntflags = 0;
    uint8_t chk = 0;
    r = make_unique_sfn(v, pstart, pfixed, name, attr, sfn, &need_lfn);
    if (r) return r;
    if (!need_lfn) {
        /* 重新取精确短名的 NT 大小写标志。 */
        try_exact_sfn(name, sfn, &ntflags);
    }
    uint32_t lfn_entries = 0;
    if (need_lfn) lfn_entries = (uint32_t)((units + 12u) / 13u);
    if (lfn_entries > 20) return SK_E_NAMETOOLONG;
    uint32_t need = lfn_entries + 1u;
    uint64_t slots[21];
    r = dir_alloc_slots(v, pstart, pfixed, need, slots);
    if (r) return r;
    if (need_lfn) {
        chk = sfn_checksum(sfn);
        for (uint32_t k = 0; k < lfn_entries; k++) {
            uint32_t seq = lfn_entries - k;
            uint8_t ent[32];
            sf_memset(ent, 0, 32);
            ent[0] = (uint8_t)(seq | (k == 0 ? 0x40u : 0u));
            ent[11] = SKY_FAT_ATTR_LFN;
            ent[12] = 0;
            ent[13] = chk;
            ent[26] = 0;
            ent[27] = 0;
            uint32_t base = (seq - 1u) * 13u;
            for (uint32_t i = 0; i < 13; i++) {
                uint32_t idx = base + i;
                uint16_t cp;
                if (idx < units) cp = u16[idx];
                else if (idx == units) cp = 0x0000u;
                else cp = 0xFFFFu;
                uint32_t po;
                if (i < 5) po = 1u + i * 2u;
                else if (i < 11) po = 14u + (i - 5u) * 2u;
                else po = 28u + (i - 11u) * 2u;
                wr16(ent + po, cp);
            }
            r = write_dir_entry_at(v, slots[k], ent);
            if (r) return r;
        }
    }
    uint8_t ent[32];
    build_sfn_entry(ent, sfn, attr, ntflags, cluster, size, ctime, mtime, atime);
    r = write_dir_entry_at(v, slots[lfn_entries], ent);
    if (r) return r;
    if (slot_out) *slot_out = slots[lfn_entries];
    return SK_E_OK;
}


static int mark_slot_deleted(SkyFatVol *v, uint64_t off)
{
    uint8_t ent[32];
    sf_memset(ent, 0, 32);
    ent[0] = 0xE5;
    return write_dir_entry_at(v, off, ent);
}


int dir_delete_entry(SkyFatVol *v, uint32_t start, int fixed,
                            uint64_t target_off)
{
    if (v->read_only) return SK_E_ROFS;
    uint64_t pending[20];
    uint32_t pn = 0;
    uint64_t cur_off = 0;
    uint32_t cl = start;
    uint32_t idx = 0;
    uint32_t guard = 0;
    uint32_t per_cluster = v->cluster_bytes / 32u;
    for (;;) {
        int have = 0;
        if (fixed) {
            if (idx < v->root_ent_cnt) {
                cur_off = v->root_start_sec * v->bps + (uint64_t)idx * 32u;
                idx++;
                have = 1;
            }
        } else {
            if (cl < 2 || cl > v->max_cluster || guard++ > v->clusters)
                break;
            if (idx >= per_cluster) {
                uint32_t next = 0;
                if (fat_get(v, cl, &next)) break;
                if (fat_is_eoc(v, next) || fat_is_bad(v, next) ||
                    next < 2 || next > v->max_cluster)
                    break;
                cl = next;
                idx = 0;
            }
            cur_off = cluster_to_byte(v, cl) + (uint64_t)idx * 32u;
            idx++;
            have = 1;
        }
        if (!have) break;
        uint8_t ent[32];
        if (vol_read_bytes(v, cur_off, 32, ent)) return SK_E_IO;
        if (ent[0] == 0x00) break;
        if (ent[0] == 0xE5) { pn = 0; continue; }
        uint8_t attr = ent[11];
        if (attr == 0x0F) {
            if (pn < 20) pending[pn++] = cur_off;
            continue;
        }
        if (attr & 0x08u) { pn = 0; continue; }
        if (cur_off == target_off) {
            for (uint32_t i = 0; i < pn; i++) {
                int r = mark_slot_deleted(v, pending[i]);
                if (r) return r;
            }
            return mark_slot_deleted(v, target_off);
        }
        pn = 0;
    }
    return SK_E_NOENT;
}


int update_entry_cluster_size(SkyFatVol *v, uint64_t slot_off,
                                     uint32_t first_cluster, uint32_t size)
{
    uint8_t ent[32];
    int r = vol_read_bytes(v, slot_off, 32, ent);
    if (r) return r;
    wr16(ent + 20, (v->fat_bits == 32) ? (uint16_t)(first_cluster >> 16) : 0u);
    wr16(ent + 26, (uint16_t)(first_cluster & 0xFFFFu));
    wr32(ent + 28, size);
    return write_dir_entry_at(v, slot_off, ent);
}


int update_entry_size_only(SkyFatVol *v, uint64_t slot_off,
                                  uint32_t size)
{
    uint8_t ent[32];
    int r = vol_read_bytes(v, slot_off, 32, ent);
    if (r) return r;
    wr32(ent + 28, size);
    return write_dir_entry_at(v, slot_off, ent);
}


int update_entry_attrs(SkyFatVol *v, uint64_t slot_off, uint8_t attr)
{
    uint8_t ent[32];
    int r = vol_read_bytes(v, slot_off, 32, ent);
    if (r) return r;
    ent[11] = attr;
    return write_dir_entry_at(v, slot_off, ent);
}


int update_entry_times(SkyFatVol *v, uint64_t slot_off,
                              int set_ctime, uint64_t ctime,
                              int set_mtime, uint64_t mtime,
                              int set_atime, uint64_t atime)
{
    uint8_t ent[32];
    int r = vol_read_bytes(v, slot_off, 32, ent);
    if (r) return r;
    uint16_t d, t;
    if (set_ctime) {
        ent[13] = 0;
        unix_to_dos(ctime, &d, &t);
        wr16(ent + 14, t);
        wr16(ent + 16, d);
    }
    if (set_atime) {
        unix_to_dos(atime, &d, &t);
        wr16(ent + 18, d);
    }
    if (set_mtime) {
        unix_to_dos(mtime, &d, &t);
        wr16(ent + 22, t);
        wr16(ent + 24, d);
    }
    return write_dir_entry_at(v, slot_off, ent);
}


static int update_entry_cluster_only(SkyFatVol *v, uint64_t slot_off,
                                     uint32_t first_cluster)
{
    uint8_t ent[32];
    int r = vol_read_bytes(v, slot_off, 32, ent);
    if (r) return r;
    wr16(ent + 20, (v->fat_bits == 32) ? (uint16_t)(first_cluster >> 16) : 0u);
    wr16(ent + 26, (uint16_t)(first_cluster & 0xFFFFu));
    return write_dir_entry_at(v, slot_off, ent);
}


int update_file_entry(SkyFatVol *v, SkyFatFile *f)
{
    int r = update_entry_cluster_size(v, f->slot_offset, f->first_cluster,
                                      f->size);
    if (r) return r;
    uint64_t now = fat_now();
    if (now) {
        r = update_entry_times(v, f->slot_offset, 0, 0, 1, now, 1, now);
    }
    return r;
}


int read_entry_attr(SkyFatVol *v, uint64_t slot_off, uint8_t *attr)
{
    uint8_t ent[32];
    int r = vol_read_bytes(v, slot_off, 32, ent);
    if (r) return r;
    *attr = ent[11];
    return SK_E_OK;
}


int dir_is_empty(SkyFatVol *v, uint32_t cluster)
{
    SkyFatDir it;
    dir_iter_init(&it, v, cluster, 0);
    for (;;) {
        int r = dir_iter_next_raw(v, &it);
        if (r < 0) return -r;
        if (r > 0) return 1;
        if (str_eq(it.de.name, ".") || str_eq(it.de.name, "..")) continue;
        return 0;
    }
}


static int dir_create_dir_cluster(SkyFatVol *v, uint32_t pstart, int pfixed,
                                  const char *name, uint32_t *new_cluster,
                                  uint64_t *slot_out)
{
    if (v->read_only) return SK_E_ROFS;
    uint32_t nc = 0;
    int r = alloc_cluster(v, &nc);
    if (r) return r;
    uint8_t dots[64];
    uint8_t n1[11], n2[11];
    sf_memset(n1, ' ', 11);
    n1[0] = '.';
    sf_memset(n2, ' ', 11);
    n2[0] = '.'; n2[1] = '.';
    uint32_t parent_cl = 0u;
    if (!pfixed && !(v->fat_bits == 32 && pstart == v->root_cluster))
        parent_cl = pstart;
    build_sfn_entry(dots, n1, SKY_FAT_ATTR_DIRECTORY, 0, nc, 0, 0, 0, 0);
    build_sfn_entry(dots + 32, n2, SKY_FAT_ATTR_DIRECTORY, 0, parent_cl, 0,
                    0, 0, 0);
    r = vol_write_bytes(v, cluster_to_byte(v, nc), 64, dots);
    if (r) { free_chain(v, nc); return r; }
    uint64_t now = fat_now();
    uint64_t slot = 0;
    r = dir_create_entry(v, pstart, pfixed, name, SKY_FAT_ATTR_DIRECTORY,
                         nc, 0, now, now, now, &slot);
    if (r) { free_chain(v, nc); return r; }
    if (new_cluster) *new_cluster = nc;
    if (slot_out) *slot_out = slot;
    return SK_E_OK;
}


int skyfat_dir_mk(const char *path)
{
    if (!path || path[0] != '/') return SK_E_INVAL;
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (v->read_only) return SK_E_ROFS;
    if (!*rel) return SK_E_OK;
    char work[SKY_FAT_PATH_MAX];
    size_t len = sf_strlen(rel);
    if (len >= sizeof(work)) return SK_E_NAMETOOLONG;
    sf_memcpy(work, rel, len + 1);
    uint32_t cur = root_start_cluster(v);
    int cur_fixed = root_is_fixed(v);
    char *p = work;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        if (*p) *p++ = '\0';
        size_t nlen = sf_strlen(start);
        if (nlen == 0) continue;
        SkyFatDirEntry de;
        int r = dir_lookup(v, cur, cur_fixed, start, &de);
        if (r == SK_E_OK) {
            if (!(de.attr & SKY_FAT_ATTR_DIRECTORY)) return SK_E_NOTDIR;
            cur = de.first_cluster;
            cur_fixed = 0;
            if (cur < 2) return SK_E_NOENT;
            continue;
        }
        if (r != SK_E_NOENT) return r;
        uint32_t nc = 0;
        r = dir_create_dir_cluster(v, cur, cur_fixed, start, &nc, nullptr);
        if (r) return r;
        cur = nc;
        cur_fixed = 0;
    }
    return SK_E_OK;
}


int skyfat_dir_open(SkyFatDir *dir, const char *path)
{
    if (!dir || !path) return SK_E_INVAL;
    sf_memset(dir, 0, sizeof(*dir));
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    uint32_t start = 0;
    int fixed = 0;
    int rc = resolve_dir_rel(v, rel, &start, &fixed);
    if (rc) return rc;
    dir_iter_init(dir, v, start, fixed);
    return SK_E_OK;
}


const SkyFatDirEntry *skyfat_dir_next(SkyFatDir *dir)
{
    if (!dir || !dir->vol) return nullptr;
    int r = dir_iter_next_raw(dir->vol, dir);
    if (r != 0) return nullptr;
    return &dir->de;
}


int skyfat_dir_close(SkyFatDir *dir)
{
    if (!dir) return SK_E_INVAL;
    dir->vol = nullptr;
    return SK_E_OK;
}


int dir_is_descendant(SkyFatVol *v, uint32_t ancestor,
                             uint32_t cand_start, int cand_fixed)
{
    if (cand_fixed) return 0;
    uint32_t cur = cand_start;
    uint32_t guard = 0;
    uint32_t root = root_start_cluster(v);
    while (cur >= 2 && cur <= v->max_cluster && guard++ <= v->clusters) {
        if (cur == ancestor) return 1;
        if (v->fat_bits == 32 && cur == root) return 0;
        SkyFatDirEntry dd;
        int r = dir_lookup(v, cur, 0, "..", &dd);
        if (r) return 0;
        uint32_t parent = dd.first_cluster;
        if (parent == cur || parent < 2) return 0;
        cur = parent;
    }
    return 0;
}


int update_dotdot(SkyFatVol *v, uint32_t dir_cluster,
                         uint32_t new_parent)
{
    SkyFatDirEntry dd;
    int r = dir_lookup(v, dir_cluster, 0, "..", &dd);
    if (r) return r;
    return update_entry_cluster_only(v, dd.slot_offset, new_parent);
}
