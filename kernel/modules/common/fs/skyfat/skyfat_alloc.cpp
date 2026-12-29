// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * 簇链管理：清簇、分配簇、释放簇链。
 * （按职责从 skyfat_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyfat_internal.h"


static int zero_cluster(SkyFatVol *v, uint32_t cl)
{
    uint8_t zeros[512];
    sf_memset(zeros, 0, sizeof(zeros));
    uint64_t off = cluster_to_byte(v, cl);
    uint32_t secs = v->cluster_bytes / 512u;
    for (uint32_t i = 0; i < secs; i++) {
        int r = vol_write_secs(v, off / 512u + i, 1, zeros);
        if (r) return r;
    }
    return SK_E_OK;
}


int alloc_cluster(SkyFatVol *v, uint32_t *out)
{
    if (v->read_only) return SK_E_ROFS;
    if (v->max_cluster < 2) return SK_E_NOSPC;
    uint32_t start = v->alloc_hint;
    if (start < 2 || start > v->max_cluster) start = 2;
    for (uint32_t pass = 0; pass < 2; pass++) {
        uint32_t lo = pass == 0 ? start : 2u;
        uint32_t hi = pass == 0 ? v->max_cluster : start - 1u;
        for (uint32_t cl = lo; cl <= hi; cl++) {
            uint32_t val = 0;
            int r = fat_get(v, cl, &val);
            if (r) return r;
            if (val != 0) continue;
            uint32_t eoc = fat_eoc_val(v);
            r = fat_set(v, cl, eoc);
            if (r) return r;
            r = zero_cluster(v, cl);
            if (r) return r;
            if (v->free_clusters > 0) v->free_clusters--;
            v->alloc_hint = (cl >= v->max_cluster) ? 2u : cl + 1u;
            r = fsinfo_sync(v);
            if (r) return r;
            *out = cl;
            return SK_E_OK;
        }
    }
    return SK_E_NOSPC;
}


void free_chain(SkyFatVol *v, uint32_t start)
{
    if (start < 2 || start > v->max_cluster) return;
    uint32_t cl = start;
    uint32_t guard = 0;
    uint32_t freed = 0;
    while (cl >= 2 && cl <= v->max_cluster && guard++ <= v->clusters) {
        uint32_t next = 0;
        if (fat_get(v, cl, &next)) break;
        if (next == 0) break;
        if (fat_set(v, cl, 0)) break;
        freed++;
        if (fat_is_eoc(v, next) || fat_is_bad(v, next) || next < 2) break;
        cl = next;
    }
    if (freed) {
        v->free_clusters += freed;
        if (v->free_clusters > v->clusters) v->free_clusters = v->clusters;
        if (cl < v->alloc_hint) v->alloc_hint = cl;
        fsinfo_sync(v);
    }
}
