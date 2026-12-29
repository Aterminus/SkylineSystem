// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * 挂载点匹配、路径拆分与符号链接逐级解析。
 * （按职责从 skyext4_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyext4_internal.h"

#ifdef SKYFS_HOST_TEST
#include <string.h>
int strcmp_n(const char *a, const char *b)
{
    return strcmp(a, b);
}
#else
int strcmp_n(const char *a, const char *b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
#endif



void normalize_mount_name(const char *src, char *dst, size_t cap)
{
    size_t n = sf_strlen(src);
    while (n > 1 && src[n - 1] == '/') n--;
    if (n >= cap) n = cap - 1;
    sf_memcpy(dst, src, n);
    dst[n] = '\0';
}


SkyExt4Mount *find_mount_path(const char *path, const char **rel)
{
    if (!path || path[0] != '/') return nullptr;
    SkyExt4Mount *best = nullptr;
    const char *best_rel = nullptr;
    size_t best_len = 0;
    for (int i = 0; i < SKY_EXT4_MAX_MOUNTS; i++) {
        SkyExt4Mount *mp = &g_mounts[i];
        if (!mp->used) continue;
        size_t n = sf_strlen(mp->name);
        if (n == 1 && mp->name[0] == '/') {
            if (!best) { best = mp; best_rel = path; best_len = 1; }
            continue;
        }
        if (sf_strlen(path) < n) continue;
        int eq = 1;
        for (size_t j = 0; j < n; j++)
            if (path[j] != mp->name[j]) { eq = 0; break; }
        if (!eq) continue;
        if (path[n] != '\0' && path[n] != '/') continue;
        if (n > best_len) {
            best = mp;
            best_rel = path + n;
            best_len = n;
        }
    }
    if (best && rel) {
        const char *p = best_rel ? best_rel : path;
        while (*p == '/') p++;
        *rel = p;
    }
    return best;
}


SkyExt4Mount *find_mount_name(const char *name)
{
    char norm[64];
    normalize_mount_name(name, norm, sizeof(norm));
    for (int i = 0; i < SKY_EXT4_MAX_MOUNTS; i++) {
        if (!g_mounts[i].used) continue;
        if (!strcmp_n(g_mounts[i].name, norm)) return &g_mounts[i];
    }
    return nullptr;
}


int read_symlink_inode(SkyExt4Mount *mp, uint32_t ino,
                              const SkyInode *in, char *buf, size_t cap,
                              size_t *out_len)
{
    if (!in || !buf || cap == 0 || !inode_is_symlink(in)) return SK_E_INVAL;
    uint64_t sz = in->size;
    if (sz >= cap) return SK_E_NAMETOOLONG;
    if (sz < 60u && !(in->flags & EXT4_EXTENTS_FL)) {
        if (sz) sf_memcpy(buf, in->block, (size_t)sz);
        buf[sz] = '\0';
        if (out_len) *out_len = (size_t)sz;
        return SK_E_OK;
    }
    uint8_t *blk = (uint8_t *)sf_alloc(mp->block_size);
    if (!blk) return SK_E_NOMEM;
    size_t done = 0;
    int err = SK_E_OK;
    while (done < sz) {
        uint64_t lb = done / mp->block_size;
        uint32_t off = (uint32_t)(done % mp->block_size);
        size_t chunk = mp->block_size - off;
        if (chunk > sz - done) chunk = (size_t)(sz - done);
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, in->flags, in->block, lb, &phys, &unw,
                             inode_block_seed(mp, ino, in->generation));
        if (mr < 0) { err = -mr; break; }
        if (mr != 0 || !phys || unw) {
            sf_memset(buf + done, 0, chunk);
        } else {
            if (mb_read(mp, phys, 1, blk)) { err = SK_E_IO; break; }
            sf_memcpy(buf + done, blk + off, chunk);
        }
        done += chunk;
    }
    sf_free(blk);
    if (err) return err;
    buf[sz] = '\0';
    if (out_len) *out_len = (size_t)sz;
    return SK_E_OK;
}


static int resolve_from(SkyExt4Mount *mp, uint32_t base_ino, const char *rel,
                        int follow_last, uint32_t *ino_out,
                        SkyInode *inode_out)
{
    char work[SKY_EXT4_PATH_MAX * 2u];
    size_t rlen = sf_strlen(rel ? rel : "");
    if (rlen >= SKY_EXT4_PATH_MAX) return SK_E_NAMETOOLONG;
    if (rlen) sf_memcpy(work, rel, rlen);
    work[rlen] = '\0';
    uint32_t cur = base_ino;
    SkyInode cur_in;
    int rc = inode_read(mp, cur, &cur_in);
    if (rc) return rc;
    int links = 0;
    char *cursor = work;
    for (;;) {
        char *p = cursor;
        while (*p == '/') p++;
        if (!*p) break;
        if (!inode_is_dir(&cur_in)) return SK_E_NOTDIR;
        char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len > SKY_EXT4_NAME_MAX) return SK_E_NAMETOOLONG;
        while (*p == '/') p++;
        int last = (*p == '\0');
        cursor = p;
        uint32_t next = 0;
        uint8_t ntype = 0;
        rc = dir_lookup(mp, cur, &cur_in, start, len, &next, &ntype);
        if (rc) return rc;
        SkyInode next_in;
        rc = inode_read(mp, next, &next_in);
        if (rc) return rc;
        if (inode_is_symlink(&next_in) && (!last || follow_last)) {
            if (++links > 8) return SK_E_LOOP;
            char target[SKY_EXT4_PATH_MAX];
            size_t tlen = 0;
            rc = read_symlink_inode(mp, next, &next_in, target, sizeof(target),
                                    &tlen);
            if (rc) return rc;
            if (tlen == 0) return SK_E_NOENT;
            uint32_t next_base = cur;
            const char *tgt = target;
            size_t mplen = sf_strlen(mp->name);
            if (tgt[0] == '/') {
                next_base = 2;
                if (mplen > 0 && sf_strlen(tgt) >= mplen &&
                    sf_memcmp(tgt, mp->name, mplen) == 0 &&
                    (tgt[mplen] == '\0' || tgt[mplen] == '/')) {
                    tgt += mplen;
                }
                while (*tgt == '/') tgt++;
            }
            size_t tl = sf_strlen(tgt);
            size_t rest_len = sf_strlen(cursor);
            if (tl + (rest_len ? 1u + rest_len : 0u) >= sizeof(work))
                return SK_E_NAMETOOLONG;
            char rebuilt[SKY_EXT4_PATH_MAX * 2u];
            size_t pos = 0;
            if (tl) { sf_memcpy(rebuilt + pos, tgt, tl); pos += tl; }
            if (rest_len) {
                if (pos) rebuilt[pos++] = '/';
                sf_memcpy(rebuilt + pos, cursor, rest_len);
                pos += rest_len;
            }
            rebuilt[pos] = '\0';
            sf_memcpy(work, rebuilt, pos + 1u);
            cursor = work;
            cur = next_base;
            rc = inode_read(mp, cur, &cur_in);
            if (rc) return rc;
            continue;
        }
        cur = next;
        cur_in = next_in;
        if (last) break;
    }
    if (ino_out) *ino_out = cur;
    if (inode_out) *inode_out = cur_in;
    return SK_E_OK;
}


int resolve_rel(SkyExt4Mount *mp, const char *rel, uint32_t *ino_out,
                       SkyInode *inode_out)
{
    return resolve_from(mp, 2, rel, 1, ino_out, inode_out);
}


int lookup_nofollow(SkyExt4Mount *mp, const char *path,
                           uint32_t *ino_out, SkyInode *inode_out)
{
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, path, parent_rel, base);
    if (rc) {
        if (rc == SK_E_ISDIR && path && path[0] == '/') {
            const char *rel = nullptr;
            find_mount_path(path, &rel);
            if (rel && (!*rel || (rel[0] == '/' && rel[1] == '\0'))) {
                if (ino_out) *ino_out = 2;
                return inode_out ? inode_read(mp, 2, inode_out) : SK_E_OK;
            }
        }
        return rc;
    }
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc) return rc;
    if (!inode_is_dir(&parent_in)) return SK_E_NOTDIR;
    uint32_t ino = 0;
    uint8_t ftype = 0;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, sf_strlen(base), &ino,
                    &ftype);
    if (rc) return rc;
    if (ino_out) *ino_out = ino;
    if (inode_out) return inode_read(mp, ino, inode_out);
    return SK_E_OK;
}


int split_parent_path(SkyExt4Mount *mp, const char *path,
                             char parent_rel[SKY_EXT4_PATH_MAX],
                             char base[SKY_EXT4_NAME_MAX + 1])
{
    const char *rel = nullptr;
    if (find_mount_path(path, &rel) != mp) return SK_E_INVAL;
    size_t len = sf_strlen(rel);
    while (len > 0 && rel[len - 1] == '/') len--;
    if (len == 0) return SK_E_ISDIR;
    if (len >= SKY_EXT4_PATH_MAX) return SK_E_NAMETOOLONG;
    char work[SKY_EXT4_PATH_MAX];
    sf_memcpy(work, rel, len);
    work[len] = '\0';
    int slash = -1;
    for (int i = (int)len - 1; i >= 0; i--)
        if (work[i] == '/') { slash = i; break; }
    const char *b = slash >= 0 ? work + slash + 1 : work;
    size_t blen = sf_strlen(b);
    if (blen == 0) return SK_E_ISDIR;
    if (blen > SKY_EXT4_NAME_MAX) return SK_E_NAMETOOLONG;
    sf_memcpy(base, b, blen + 1);
    if (slash < 0) {
        parent_rel[0] = '\0';
    } else {
        size_t plen = (size_t)slash;
        sf_memcpy(parent_rel, work, plen);
        parent_rel[plen] = '\0';
    }
    return SK_E_OK;
}
