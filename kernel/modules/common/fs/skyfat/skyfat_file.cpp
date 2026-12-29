// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * 文件打开/读写/截断/定位、簇链调整与路径级元数据操作（stat/unlink/rename/attr/utime）。
 * （按职责从 skyfat_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyfat_internal.h"


static int file_cluster_at(SkyFatVol *v, SkyFatFile *f, uint32_t idx,
                           int create, uint32_t *out)
{
    if (f->first_cluster == 0) {
        if (!create) return 1;
        uint32_t nc = 0;
        int r = alloc_cluster(v, &nc);
        if (r) return r;
        f->first_cluster = nc;
    }
    uint32_t cur = f->first_cluster;
    uint32_t i = 0;
    while (i < idx) {
        uint32_t next = 0;
        int r = fat_get(v, cur, &next);
        if (r) return r;
        if (fat_is_eoc(v, next) || fat_is_bad(v, next) || next < 2 ||
            next > v->max_cluster) {
            if (!create) return 1;
            uint32_t nc = 0;
            r = alloc_cluster(v, &nc);
            if (r) return r;
            r = fat_set(v, cur, nc);
            if (r) { free_chain(v, nc); return r; }
            cur = nc;
        } else {
            cur = next;
        }
        i++;
    }
    *out = cur;
    return 0;
}


static int file_cluster_at_public(SkyFatVol *v, uint32_t idx, int create,
                                  uint32_t *first_io, uint32_t *out)
{
    SkyFatFile tmp;
    sf_memset(&tmp, 0, sizeof(tmp));
    tmp.vol = v;
    tmp.first_cluster = *first_io;
    int r = file_cluster_at(v, &tmp, idx, create, out);
    *first_io = tmp.first_cluster;
    return r;
}


static int zero_cluster_part(SkyFatVol *v, uint32_t cl, uint32_t off,
                             uint32_t len)
{
    uint8_t zeros[512];
    sf_memset(zeros, 0, sizeof(zeros));
    uint64_t base = cluster_to_byte(v, cl) + off;
    while (len > 0) {
        uint32_t chunk = len > 512u ? 512u : len;
        int r = vol_write_bytes(v, base, chunk, zeros);
        if (r) return r;
        base += chunk;
        len -= chunk;
    }
    return SK_E_OK;
}


static int zero_file_range(SkyFatVol *v, uint32_t *first_io, uint32_t from,
                           uint32_t to)
{
    uint8_t zeros[512];
    sf_memset(zeros, 0, sizeof(zeros));
    uint32_t pos = from;
    while (pos < to) {
        uint32_t ci = pos / v->cluster_bytes;
        uint32_t off = pos % v->cluster_bytes;
        uint32_t chunk = v->cluster_bytes - off;
        if (chunk > to - pos) chunk = to - pos;
        uint32_t cl = 0;
        int r = file_cluster_at_public(v, ci, 1, first_io, &cl);
        if (r) return r;
        uint64_t base = cluster_to_byte(v, cl) + off;
        uint32_t left = chunk;
        while (left > 0) {
            uint32_t w = left > 512u ? 512u : left;
            r = vol_write_bytes(v, base, w, zeros);
            if (r) return r;
            base += w;
            left -= w;
        }
        pos += chunk;
    }
    return SK_E_OK;
}


static int adjust_file_chain(SkyFatVol *v, uint32_t *first_io,
                             uint32_t old_size, uint32_t new_size)
{
    uint32_t first = *first_io;
    uint32_t cb = v->cluster_bytes;
    if (new_size > old_size) {
        uint32_t desired = (new_size + cb - 1u) / cb;
        uint32_t have = 0;
        uint32_t last = 0;
        if (first >= 2) {
            uint32_t cur = first;
            for (;;) {
                have++;
                last = cur;
                uint32_t next = 0;
                int r = fat_get(v, cur, &next);
                if (r) return r;
                if (fat_is_eoc(v, next) || fat_is_bad(v, next) ||
                    next < 2 || next > v->max_cluster)
                    break;
                cur = next;
                if (have > v->clusters) return SK_E_IO;
            }
        }
        while (have < desired) {
            uint32_t nc = 0;
            int r = alloc_cluster(v, &nc);
            if (r) return r;
            if (first < 2) {
                first = nc;
            } else {
                r = fat_set(v, last, nc);
                if (r) { free_chain(v, nc); return r; }
            }
            last = nc;
            have++;
        }
        if (old_size == 0 && first >= 2 && new_size > 0) {
            uint32_t cl = 0;
            int r = file_cluster_at_public(v, 0, 0, &first, &cl);
            if (r == 0) {
                uint32_t len = new_size < cb ? new_size : cb;
                r = zero_cluster_part(v, cl, 0, len);
                if (r) return r;
            }
        } else if (old_size > 0 && first >= 2) {
            uint32_t idx = (old_size - 1u) / cb;
            uint32_t off = old_size % cb;
            if (off != 0) {
                uint32_t cl = 0;
                int r = file_cluster_at_public(v, idx, 0, &first, &cl);
                if (r == 0) {
                    uint32_t len = cb - off;
                    if (len > new_size - old_size) len = new_size - old_size;
                    r = zero_cluster_part(v, cl, off, len);
                    if (r) return r;
                }
            }
        }
    } else if (new_size < old_size) {
        uint32_t desired = (new_size + cb - 1u) / cb;
        if (desired == 0) {
            free_chain(v, first);
            first = 0;
        } else if (first >= 2) {
            uint32_t cur = first;
            for (uint32_t i = 1; i < desired; i++) {
                uint32_t next = 0;
                int r = fat_get(v, cur, &next);
                if (r) return r;
                if (fat_is_eoc(v, next) || fat_is_bad(v, next) ||
                    next < 2 || next > v->max_cluster)
                    break;
                cur = next;
            }
            uint32_t next = 0;
            int r = fat_get(v, cur, &next);
            if (r) return r;
            if (!fat_is_eoc(v, next) && !fat_is_bad(v, next) &&
                next >= 2 && next <= v->max_cluster) {
                r = fat_set(v, cur, fat_eoc_val(v));
                if (r) return r;
                free_chain(v, next);
            }
            uint32_t tail = new_size % cb;
            if (tail != 0) {
                r = zero_cluster_part(v, cur, tail, cb - tail);
                if (r) return r;
            }
        }
    }
    *first_io = first;
    return SK_E_OK;
}


int skyfat_open(SkyFatFile *f, const char *path, int flags)
{
    if (!f || !path) return SK_E_INVAL;
    sf_memset(f, 0, sizeof(*f));
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    int acc = flags & 3;
    if (v->read_only && (acc != O_RDONLY || (flags & (O_CREAT | O_TRUNC))))
        return SK_E_ROFS;
    char parent_rel[SKY_FAT_PATH_MAX];
    char base[SKY_FAT_NAME_MAX + 1];
    int rc = split_parent(v, path, parent_rel, base);
    if (rc) return rc;
    uint32_t pstart = 0;
    int pfixed = 0;
    rc = resolve_dir_rel(v, parent_rel, &pstart, &pfixed);
    if (rc) return rc;
    SkyFatDirEntry de;
    rc = dir_lookup(v, pstart, pfixed, base, &de);
    if (rc == SK_E_OK) {
        if (de.attr & SKY_FAT_ATTR_DIRECTORY) return SK_E_ISDIR;
        if ((flags & O_CREAT) && (flags & O_EXCL)) return SK_E_EXIST;
        if (acc != O_RDONLY && (de.attr & SKY_FAT_ATTR_READ_ONLY))
            return SK_E_ACCES;
        uint32_t fst = de.first_cluster;
        uint32_t fsz = de.size;
        uint64_t now = fat_now();
        if ((flags & O_TRUNC) && acc != O_RDONLY) {
            uint64_t nct = de.ctime;
            rc = adjust_file_chain(v, &fst, fsz, 0);
            if (rc) return rc;
            fsz = 0;
            rc = update_entry_cluster_size(v, de.slot_offset, fst, fsz);
            if (rc) return rc;
            if (now) {
                rc = update_entry_times(v, de.slot_offset, 0, 0, 1, now,
                                        1, now);
                if (rc) return rc;
            }
            (void)nct;
        } else if (now && !v->read_only) {
            update_entry_times(v, de.slot_offset, 0, 0, 0, 0, 1, now);
        }
        f->vol = v;
        f->first_cluster = fst;
        f->size = fsz;
        f->pos = (flags & O_APPEND) ? fsz : 0u;
        f->open_flags = (uint32_t)flags;
        f->parent_cluster = pstart;
        f->parent_fixed_root = (uint8_t)pfixed;
        f->slot_offset = de.slot_offset;
        f->valid = 1;
        f->is_dir = 0;
        return SK_E_OK;
    }
    if (rc != SK_E_NOENT) return rc;
    if (!(flags & O_CREAT)) return SK_E_NOENT;
    if (v->read_only) return SK_E_ROFS;
    uint64_t slot = 0;
    uint64_t now = fat_now();
    rc = dir_create_entry(v, pstart, pfixed, base, SKY_FAT_ATTR_ARCHIVE,
                          0, 0, now, now, now, &slot);
    if (rc) return rc;
    f->vol = v;
    f->first_cluster = 0;
    f->size = 0;
    f->pos = 0;
    f->open_flags = (uint32_t)flags;
    f->parent_cluster = pstart;
    f->parent_fixed_root = (uint8_t)pfixed;
    f->slot_offset = slot;
    f->valid = 1;
    f->is_dir = 0;
    return SK_E_OK;
}


int skyfat_read(SkyFatFile *f, void *buf, size_t size, size_t *rcnt)
{
    if (rcnt) *rcnt = 0;
    if (!f || !f->vol || !f->valid) return SK_E_INVAL;
    if (size == 0) return SK_E_OK;
    if (!buf) return SK_E_INVAL;
    SkyFatVol *v = f->vol;
    if (f->pos >= f->size) return SK_E_OK;
    uint32_t avail = f->size - f->pos;
    uint32_t want = (uint32_t)size;
    if (want > avail) want = avail;
    uint32_t done = 0;
    int err = SK_E_OK;
    while (done < want) {
        uint32_t pos = f->pos + done;
        uint32_t ci = pos / v->cluster_bytes;
        uint32_t off = pos % v->cluster_bytes;
        uint32_t chunk = v->cluster_bytes - off;
        if (chunk > want - done) chunk = want - done;
        uint32_t cl = 0;
        int r = file_cluster_at(v, f, ci, 0, &cl);
        if (r < 0) { err = -r; break; }
        if (r == 1) break;
        r = vol_read_bytes(v, cluster_to_byte(v, cl) + off, chunk,
                           (uint8_t *)buf + done);
        if (r) { err = r; break; }
        done += chunk;
    }
    f->pos += done;
    if (rcnt) *rcnt = done;
    return err;
}


int skyfat_write(SkyFatFile *f, const void *buf, size_t size, size_t *wcnt)
{
    if (wcnt) *wcnt = 0;
    if (!f || !f->vol || !f->valid) return SK_E_INVAL;
    SkyFatVol *v = f->vol;
    if (v->read_only) return SK_E_ROFS;
    if ((f->open_flags & 3) == O_RDONLY) return SK_E_ACCES;
    if (f->is_dir) return SK_E_ISDIR;
    if (size == 0) return SK_E_OK;
    if (!buf) return SK_E_INVAL;
    uint8_t attr = 0;
    int r = read_entry_attr(v, f->slot_offset, &attr);
    if (r) return r;
    if (attr & SKY_FAT_ATTR_READ_ONLY) return SK_E_ACCES;
    if (f->open_flags & O_APPEND) f->pos = f->size;
    if (f->pos > f->size) {
        r = zero_file_range(v, &f->first_cluster, f->size, f->pos);
        if (r) return r;
        f->size = f->pos;
    }
    if ((uint64_t)f->pos + (uint64_t)size > 0xFFFFFFFFULL) return SK_E_FBIG;
    uint32_t done = 0;
    int err = SK_E_OK;
    while (done < size) {
        uint32_t pos = f->pos + done;
        uint32_t ci = pos / v->cluster_bytes;
        uint32_t off = pos % v->cluster_bytes;
        uint32_t chunk = v->cluster_bytes - off;
        if (chunk > size - done) chunk = (uint32_t)(size - done);
        uint32_t cl = 0;
        r = file_cluster_at(v, f, ci, 1, &cl);
        if (r) { err = r; break; }
        r = vol_write_bytes(v, cluster_to_byte(v, cl) + off, chunk,
                            (const uint8_t *)buf + done);
        if (r) { err = r; break; }
        done += chunk;
        uint32_t end = pos + chunk;
        if (end > f->size) f->size = end;
    }
    if (done > 0) {
        f->pos += done;
        int ur = update_file_entry(v, f);
        if (ur && err == SK_E_OK) err = ur;
    }
    if (wcnt) *wcnt = done;
    return err;
}


int skyfat_seek(SkyFatFile *f, uint64_t offset, uint32_t whence)
{
    if (!f || !f->vol) return SK_E_INVAL;
    uint64_t base = 0;
    if (whence == SKY_FAT_SEEK_SET) base = 0;
    else if (whence == SKY_FAT_SEEK_CUR) base = f->pos;
    else if (whence == SKY_FAT_SEEK_END) base = f->size;
    else return SK_E_INVAL;
    if (offset > ~(uint64_t)0 - base) return SK_E_INVAL;
    uint64_t np = base + offset;
    if (np > 0xFFFFFFFFULL) return SK_E_INVAL;
    f->pos = (uint32_t)np;
    return SK_E_OK;
}


int skyfat_close(SkyFatFile *f)
{
    if (!f) return SK_E_INVAL;
    f->valid = 0;
    f->vol = nullptr;
    return SK_E_OK;
}


uint64_t skyfat_fsize(SkyFatFile *f)
{
    return (f && f->vol) ? f->size : 0;
}


int skyfat_stat(const char *path, SkyFatStat *out)
{
    if (!path || !out) return SK_E_INVAL;
    sf_memset(out, 0, sizeof(*out));
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (!*rel) {
        out->is_dir = 1;
        out->attr = SKY_FAT_ATTR_DIRECTORY;
        out->uid = 0;
        out->gid = 0;
        out->mode = SKY_FAT_S_IFDIR | SKY_FAT_MODE_DIR;
        out->first_cluster = root_start_cluster(v);
        out->clusters = v->fat_bits == 32 ? 1u : 0u;
        if (v->fat_bits == 32) {
            uint32_t cl = v->root_cluster;
            uint32_t count = 0, guard = 0;
            while (cl >= 2 && cl <= v->max_cluster && guard++ <= v->clusters) {
                count++;
                uint32_t next = 0;
                if (fat_get(v, cl, &next)) break;
                if (fat_is_eoc(v, next) || fat_is_bad(v, next) ||
                    next < 2 || next > v->max_cluster)
                    break;
                cl = next;
            }
            out->clusters = count;
        }
        return SK_E_OK;
    }
    SkyFatDirEntry de;
    int r = resolve_entry(v, path, nullptr, nullptr, nullptr, &de);
    if (r) return r;
    out->is_dir = (de.attr & SKY_FAT_ATTR_DIRECTORY) ? 1 : 0;
    out->attr = de.attr;
    out->readonly = (de.attr & SKY_FAT_ATTR_READ_ONLY) ? 1 : 0;
    out->hidden = (de.attr & SKY_FAT_ATTR_HIDDEN) ? 1 : 0;
    out->system = (de.attr & SKY_FAT_ATTR_SYSTEM) ? 1 : 0;
    out->archive = (de.attr & SKY_FAT_ATTR_ARCHIVE) ? 1 : 0;
    out->uid = 0;
    out->gid = 0;
    out->mode = out->is_dir ? (SKY_FAT_S_IFDIR | SKY_FAT_MODE_DIR)
                           : (SKY_FAT_S_IFREG | SKY_FAT_MODE_FILE);
    out->first_cluster = de.first_cluster;
    out->size = de.size;
    out->ctime = de.ctime;
    out->mtime = de.mtime;
    out->atime = de.atime;
    uint32_t cl = de.first_cluster;
    uint32_t count = 0, guard = 0;
    while (cl >= 2 && cl <= v->max_cluster && guard++ <= v->clusters) {
        count++;
        uint32_t next = 0;
        if (fat_get(v, cl, &next)) break;
        if (fat_is_eoc(v, next) || fat_is_bad(v, next) ||
            next < 2 || next > v->max_cluster)
            break;
        cl = next;
    }
    out->clusters = count;
    return SK_E_OK;
}


int skyfat_statfs(const char *mount_point, SkyFatStats *out)
{
    if (!mount_point || !out) return SK_E_INVAL;
    SkyFatVol *v = find_fat_mount_name(mount_point);
    if (!v) return SK_E_NOENT;
    sf_memset(out, 0, sizeof(*out));
    out->fat_bits = v->fat_bits;
    out->bytes_per_sector = v->bps;
    out->sectors_per_cluster = v->spc;
    out->cluster_bytes = v->cluster_bytes;
    out->total_clusters = v->clusters;
    out->free_clusters = v->free_clusters;
    out->total_sectors = v->tot_sec;
    out->root_cluster = v->root_cluster;
    out->read_only = v->read_only ? 1u : 0u;
    out->free_bytes = (uint64_t)v->free_clusters * v->cluster_bytes;
    copy_str(out->volume_label, v->volume_label, sizeof(out->volume_label));
    return SK_E_OK;
}


int skyfat_truncate(const char *path, uint32_t size)
{
    if (!path) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (v->read_only) return SK_E_ROFS;
    SkyFatDirEntry de;
    int r = resolve_entry(v, path, nullptr, nullptr, nullptr, &de);
    if (r) return r;
    if (de.attr & SKY_FAT_ATTR_DIRECTORY) return SK_E_ISDIR;
    if (de.attr & SKY_FAT_ATTR_READ_ONLY) return SK_E_ACCES;
    uint32_t old_size = de.size;
    uint32_t first = de.first_cluster;
    r = adjust_file_chain(v, &first, old_size, size);
    if (r) return r;
    r = update_entry_cluster_size(v, de.slot_offset, first, size);
    if (r) return r;
    uint64_t now = fat_now();
    if (now) update_entry_times(v, de.slot_offset, 0, 0, 1, now, 1, now);
    return SK_E_OK;
}


int skyfat_unlink(const char *path)
{
    if (!path) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (v->read_only) return SK_E_ROFS;
    if (!*rel) return SK_E_ISDIR;
    SkyFatDirEntry de;
    uint32_t pstart = 0;
    int pfixed = 0;
    int r = resolve_entry(v, path, &pstart, &pfixed, nullptr, &de);
    if (r) return r;
    if (de.attr & SKY_FAT_ATTR_DIRECTORY) return SK_E_ISDIR;
    if (de.attr & SKY_FAT_ATTR_READ_ONLY) return SK_E_ACCES;
    r = dir_delete_entry(v, pstart, pfixed, de.slot_offset);
    if (r) return r;
    if (de.first_cluster >= 2) free_chain(v, de.first_cluster);
    return SK_E_OK;
}


int skyfat_rmdir(const char *path)
{
    if (!path) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (v->read_only) return SK_E_ROFS;
    if (!*rel) return SK_E_BUSY;
    SkyFatDirEntry de;
    uint32_t pstart = 0;
    int pfixed = 0;
    int r = resolve_entry(v, path, &pstart, &pfixed, nullptr, &de);
    if (r) return r;
    if (!(de.attr & SKY_FAT_ATTR_DIRECTORY)) return SK_E_NOTDIR;
    if (de.attr & SKY_FAT_ATTR_READ_ONLY) return SK_E_ACCES;
    int empty = dir_is_empty(v, de.first_cluster);
    if (empty < 0) return -empty;
    if (!empty) return SK_E_NOTEMPTY;
    r = dir_delete_entry(v, pstart, pfixed, de.slot_offset);
    if (r) return r;
    if (de.first_cluster >= 2) free_chain(v, de.first_cluster);
    return SK_E_OK;
}


int skyfat_rename(const char *old_path, const char *new_path)
{
    if (!old_path || !new_path) return SK_E_INVAL;
    const char *orel = nullptr, *nrel = nullptr;
    SkyFatVol *v = find_fat_mount_path(old_path, &orel);
    if (!v) return SK_E_INVAL;
    SkyFatVol *nv = find_fat_mount_path(new_path, &nrel);
    if (!nv) return SK_E_INVAL;
    if (nv != v) return SK_E_XDEV;
    if (v->read_only) return SK_E_ROFS;
    if (!*orel || !*nrel) return SK_E_BUSY;
    SkyFatDirEntry ode;
    uint32_t ost = 0;
    int ofx = 0;
    char obase[SKY_FAT_NAME_MAX + 1];
    char nbase[SKY_FAT_NAME_MAX + 1];
    char nparent_rel[SKY_FAT_PATH_MAX];
    int r = resolve_entry(v, old_path, &ost, &ofx, obase, &ode);
    if (r) return r;
    r = split_parent(v, new_path, nparent_rel, nbase);
    if (r) return r;
    if (str_eq(nbase, ".") || str_eq(nbase, "..")) return SK_E_INVAL;
    uint32_t nst = 0;
    int nfx = 0;
    r = resolve_dir_rel(v, nparent_rel, &nst, &nfx);
    if (r) return r;
    int same_parent = ((ost == nst) && (ofx == nfx));
    if (same_parent && str_eq(obase, nbase)) return SK_E_OK;
    SkyFatDirEntry nde;
    int tr = dir_lookup(v, nst, nfx, nbase, &nde);
    if (tr != SK_E_OK && tr != SK_E_NOENT) return tr;
    int same_entry = (tr == SK_E_OK && nde.slot_offset == ode.slot_offset);
    if (tr == SK_E_OK && !same_entry) {
        if (ode.attr & SKY_FAT_ATTR_DIRECTORY) {
            if (!(nde.attr & SKY_FAT_ATTR_DIRECTORY)) return SK_E_NOTDIR;
            int empty = dir_is_empty(v, nde.first_cluster);
            if (empty < 0) return -empty;
            if (!empty) return SK_E_NOTEMPTY;
        } else if (nde.attr & SKY_FAT_ATTR_DIRECTORY) {
            return SK_E_ISDIR;
        }
    }
    if (ode.attr & SKY_FAT_ATTR_DIRECTORY) {
        if (dir_is_descendant(v, ode.first_cluster, nst, nfx))
            return SK_E_INVAL;
    }
    uint8_t old_attr = ode.attr;
    uint32_t old_cluster = ode.first_cluster;
    uint32_t old_size = ode.size;
    uint64_t oct = ode.ctime, omt = ode.mtime, oat = ode.atime;
    if (tr == SK_E_OK && !same_entry) {
        r = dir_delete_entry(v, nst, nfx, nde.slot_offset);
        if (r) return r;
        if (nde.first_cluster >= 2) free_chain(v, nde.first_cluster);
    }
    if (same_entry) {
        r = dir_delete_entry(v, ost, ofx, ode.slot_offset);
        if (r) return r;
        r = dir_create_entry(v, nst, nfx, nbase, old_attr, old_cluster,
                             old_size, oct, omt, oat, nullptr);
        if (r) {
            dir_create_entry(v, ost, ofx, obase, old_attr, old_cluster,
                             old_size, oct, omt, oat, nullptr);
            return r;
        }
    } else {
        uint64_t newslot = 0;
        r = dir_create_entry(v, nst, nfx, nbase, old_attr, old_cluster,
                             old_size, oct, omt, oat, &newslot);
        if (r) return r;
        r = dir_delete_entry(v, ost, ofx, ode.slot_offset);
        if (r) return r;
    }
    if (old_attr & SKY_FAT_ATTR_DIRECTORY) {
        uint32_t want_parent = 0u;
        if (!nfx && !(v->fat_bits == 32 && nst == v->root_cluster))
            want_parent = nst;
        r = update_dotdot(v, old_cluster, want_parent);
        if (r) return r;
    }
    return SK_E_OK;
}


int skyfat_set_attr(const char *path, uint8_t attr)
{
    if (!path) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (v->read_only) return SK_E_ROFS;
    if (!*rel) return SK_E_INVAL;
    if (attr & (uint8_t)(0xC0u | SKY_FAT_ATTR_VOLUME_ID)) return SK_E_INVAL;
    if (attr & SKY_FAT_ATTR_DIRECTORY) return SK_E_INVAL;
    SkyFatDirEntry de;
    int r = resolve_entry(v, path, nullptr, nullptr, nullptr, &de);
    if (r) return r;
    uint8_t nv = (uint8_t)(de.attr & SKY_FAT_ATTR_DIRECTORY);
    nv |= (uint8_t)(attr & (SKY_FAT_ATTR_READ_ONLY | SKY_FAT_ATTR_HIDDEN |
                            SKY_FAT_ATTR_SYSTEM | SKY_FAT_ATTR_ARCHIVE));
    return update_entry_attrs(v, de.slot_offset, nv);
}


int skyfat_utime(const char *path, uint64_t atime, uint64_t mtime)
{
    if (!path) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (v->read_only) return SK_E_ROFS;
    if (!*rel) return SK_E_INVAL;
    SkyFatDirEntry de;
    int r = resolve_entry(v, path, nullptr, nullptr, nullptr, &de);
    if (r) return r;
    uint64_t now = fat_now();
    if (atime == SKY_FAT_TIME_NOW) atime = now;
    if (mtime == SKY_FAT_TIME_NOW) mtime = now;
    return update_entry_times(v, de.slot_offset, 0, 0, 1, mtime, 1, atime);
}
