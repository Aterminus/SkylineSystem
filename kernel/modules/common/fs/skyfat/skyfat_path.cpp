// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * 挂载点匹配、目录路径解析与目录项定位。
 * （按职责从 skyfat_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyfat_internal.h"


SkyFatVol *find_fat_mount_path(const char *path, const char **rel)
{
    if (!path || path[0] != '/') return nullptr;
    SkyFatVol *best = nullptr;
    const char *best_rel = nullptr;
    size_t best_len = 0;
    for (int i = 0; i < SKY_FAT_MAX_MOUNTS; i++) {
        SkyFatVol *v = &g_fat_mounts[i];
        if (!v->used) continue;
        size_t n = sf_strlen(v->name);
        if (n == 1 && v->name[0] == '/') {
            if (!best) { best = v; best_rel = path; best_len = 1; }
            continue;
        }
        if (sf_strlen(path) < n) continue;
        int eq = 1;
        for (size_t j = 0; j < n; j++)
            if (path[j] != v->name[j]) { eq = 0; break; }
        if (!eq) continue;
        if (path[n] != '\0' && path[n] != '/') continue;
        if (n > best_len) {
            best = v;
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


SkyFatVol *find_fat_mount_name(const char *name)
{
    char norm[64];
    if (!name) return nullptr;
    normalize_mount_name(name, norm, sizeof(norm));
    for (int i = 0; i < SKY_FAT_MAX_MOUNTS; i++) {
        if (g_fat_mounts[i].used && str_eq(g_fat_mounts[i].name, norm))
            return &g_fat_mounts[i];
    }
    return nullptr;
}


int resolve_dir_rel(SkyFatVol *v, const char *rel, uint32_t *start_out,
                           int *fixed_out)
{
    uint32_t start = root_start_cluster(v);
    int fixed = root_is_fixed(v);
    while (*rel) {
        while (*rel == '/') rel++;
        if (!*rel) break;
        const char *p = rel;
        while (*rel && *rel != '/') rel++;
        size_t len = (size_t)(rel - p);
        if (len > SKY_FAT_NAME_MAX) return SK_E_NAMETOOLONG;
        char comp[SKY_FAT_NAME_MAX + 1];
        sf_memcpy(comp, p, len);
        comp[len] = '\0';
        if (str_eq(comp, ".")) continue;
        if (str_eq(comp, "..")) {
            if (fixed) continue;
            uint32_t root = root_start_cluster(v);
            if (v->fat_bits == 32 && start == root) continue;
            SkyFatDirEntry dd;
            int r = dir_lookup(v, start, fixed, "..", &dd);
            if (r) return r;
            if (dd.first_cluster < 2) {
                if (v->fat_bits == 32) {
                    start = root;
                    fixed = 0;
                } else {
                    start = 0;
                    fixed = 1;
                }
            } else {
                start = dd.first_cluster;
                fixed = 0;
            }
            continue;
        }
        SkyFatDirEntry de;
        int r = dir_lookup(v, start, fixed, comp, &de);
        if (r) return r;
        if (!(de.attr & SKY_FAT_ATTR_DIRECTORY)) return SK_E_NOTDIR;
        start = de.first_cluster;
        fixed = 0;
        if (start < 2) return SK_E_NOENT;
    }
    if (start_out) *start_out = start;
    if (fixed_out) *fixed_out = fixed;
    return SK_E_OK;
}


int split_parent(SkyFatVol *v, const char *path,
                        char parent_rel[SKY_FAT_PATH_MAX],
                        char base[SKY_FAT_NAME_MAX + 1])
{
    const char *rel = nullptr;
    if (find_fat_mount_path(path, &rel) != v) return SK_E_INVAL;
    size_t len = sf_strlen(rel);
    while (len > 0 && rel[len - 1] == '/') len--;
    if (len == 0) return SK_E_ISDIR;
    if (len >= SKY_FAT_PATH_MAX) return SK_E_NAMETOOLONG;
    char work[SKY_FAT_PATH_MAX];
    sf_memcpy(work, rel, len);
    work[len] = '\0';
    int slash = -1;
    for (int i = (int)len - 1; i >= 0; i--)
        if (work[i] == '/') { slash = i; break; }
    const char *b = slash >= 0 ? work + slash + 1 : work;
    size_t blen = sf_strlen(b);
    if (blen == 0) return SK_E_ISDIR;
    if (blen > SKY_FAT_NAME_MAX) return SK_E_NAMETOOLONG;
    sf_memcpy(base, b, blen + 1);
    if (slash < 0) parent_rel[0] = '\0';
    else {
        sf_memcpy(parent_rel, work, (size_t)slash);
        parent_rel[slash] = '\0';
    }
    return SK_E_OK;
}


int resolve_entry(SkyFatVol *v, const char *path, uint32_t *pstart_out,
                         int *pfixed_out, char base[SKY_FAT_NAME_MAX + 1],
                         SkyFatDirEntry *de_out)
{
    char parent_rel[SKY_FAT_PATH_MAX];
    char base_tmp[SKY_FAT_NAME_MAX + 1];
    int r = split_parent(v, path, parent_rel, base_tmp);
    if (r) return r;
    uint32_t pstart = 0;
    int pfixed = 0;
    r = resolve_dir_rel(v, parent_rel, &pstart, &pfixed);
    if (r) return r;
    SkyFatDirEntry de;
    r = dir_lookup(v, pstart, pfixed, base_tmp, &de);
    if (r) return r;
    if (pstart_out) *pstart_out = pstart;
    if (pfixed_out) *pfixed_out = pfixed;
    if (base) copy_str(base, base_tmp, SKY_FAT_NAME_MAX + 1);
    if (de_out) *de_out = de;
    return SK_E_OK;
}
