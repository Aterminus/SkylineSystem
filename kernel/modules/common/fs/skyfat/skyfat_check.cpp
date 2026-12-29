// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * 镜像一致性检查与修复（skyfat_check）。
 * （按职责从 skyfat_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyfat_internal.h"


static int seen_test(const struct FatCheckCtx *ctx, uint32_t cl)
{
    return (ctx->seen[cl >> 3] >> (cl & 7u)) & 1u;
}


static void seen_set(struct FatCheckCtx *ctx, uint32_t cl)
{
    ctx->seen[cl >> 3] |= (uint8_t)(1u << (cl & 7u));
}


static int check_mark_chain(struct FatCheckCtx *ctx, uint32_t start,
                            uint32_t *count_out)
{
    SkyFatVol *v = ctx->v;
    uint32_t cl = start;
    uint32_t count = 0;
    uint32_t guard = 0;
    while (cl >= 2 && cl <= v->max_cluster && guard++ <= v->clusters) {
        if (seen_test(ctx, cl)) {
            ctx->issues |= SKY_FAT_CHK_CROSSLINK;
            break;
        }
        seen_set(ctx, cl);
        count++;
        uint32_t next = 0;
        int r = fat_get(v, cl, &next);
        if (r) { ctx->issues |= SKY_FAT_CHK_CHAIN; break; }
        next = fat_mask_val(v, next);
        if (next == 0) {
            ctx->issues |= SKY_FAT_CHK_CHAIN;
            break;
        }
        if (fat_is_eoc(v, next)) break;
        if (fat_is_bad(v, next)) {
            ctx->issues |= SKY_FAT_CHK_BAD_CLUSTER;
            break;
        }
        if (next < 2 || next > v->max_cluster) {
            ctx->issues |= SKY_FAT_CHK_CHAIN;
            break;
        }
        cl = next;
    }
    if (guard > v->clusters) ctx->issues |= SKY_FAT_CHK_CHAIN;
    if (count_out) *count_out = count;
    return SK_E_OK;
}


static int check_walk_dir(struct FatCheckCtx *ctx, uint32_t start, int fixed,
                          int depth)
{
    SkyFatVol *v = ctx->v;
    if (depth > 48) {
        ctx->issues |= SKY_FAT_CHK_CHAIN;
        return SK_E_OK;
    }
    SkyFatDir *it = (SkyFatDir *)sf_alloc(sizeof(SkyFatDir));
    if (!it) return SK_E_NOMEM;
    dir_iter_init(it, v, start, fixed);
    for (;;) {
        int r = dir_iter_next_raw(v, it);
        if (r < 0) { ctx->issues |= SKY_FAT_CHK_CHAIN; break; }
        if (r > 0) break;
        SkyFatDirEntry *de = &it->de;
        if (str_eq(de->name, ".") || str_eq(de->name, "..")) continue;
        uint32_t cl = de->first_cluster;
        if (de->attr & SKY_FAT_ATTR_DIRECTORY) {
            if (cl < 2 || cl > v->max_cluster) {
                ctx->issues |= SKY_FAT_CHK_BAD_CLUSTER;
                continue;
            }
            if (seen_test(ctx, cl)) {
                ctx->issues |= SKY_FAT_CHK_CROSSLINK;
                continue;
            }
            check_mark_chain(ctx, cl, nullptr);
            check_walk_dir(ctx, cl, 0, depth + 1);
        } else {
            if (cl == 0) {
                if (de->size != 0) {
                    ctx->issues |= SKY_FAT_CHK_BAD_SIZE;
                    if (ctx->repair) update_entry_size_only(v, de->slot_offset, 0);
                }
                continue;
            }
            if (cl < 2 || cl > v->max_cluster) {
                ctx->issues |= SKY_FAT_CHK_BAD_CLUSTER;
                continue;
            }
            if (seen_test(ctx, cl)) {
                ctx->issues |= SKY_FAT_CHK_CROSSLINK;
            } else {
                uint32_t count = 0;
                check_mark_chain(ctx, cl, &count);
                uint64_t cap = (uint64_t)count * v->cluster_bytes;
                if ((uint64_t)de->size > cap) {
                    ctx->issues |= SKY_FAT_CHK_BAD_SIZE;
                    if (ctx->repair) {
                        uint32_t ns = cap > 0xFFFFFFFFULL ? 0xFFFFFFFFu
                                                          : (uint32_t)cap;
                        update_entry_size_only(v, de->slot_offset, ns);
                    }
                }
            }
        }
    }
    sf_free(it);
    return SK_E_OK;
}


int skyfat_check(const char *mount_point, int repair, uint32_t *issues)
{
    if (issues) *issues = 0;
    if (!mount_point) return SK_E_INVAL;
    SkyFatVol *v = find_fat_mount_name(mount_point);
    if (!v) return SK_E_NOENT;
    if (repair && v->read_only) return SK_E_ROFS;
    uint32_t nbytes = (v->max_cluster + 8u) / 8u + 1u;
    if (nbytes == 0) nbytes = 1;
    uint8_t *seen = (uint8_t *)sf_alloc(nbytes);
    if (!seen) return SK_E_NOMEM;
    sf_memset(seen, 0, nbytes);
    struct FatCheckCtx ctx;
    ctx.v = v;
    ctx.seen = seen;
    ctx.issues = 0;
    ctx.repair = repair ? 1 : 0;
    uint32_t root = root_start_cluster(v);
    int root_fixed = root_is_fixed(v);
    if (!root_fixed) {
        if (root < 2 || root > v->max_cluster) {
            ctx.issues |= SKY_FAT_CHK_BAD_CLUSTER;
        } else {
            check_mark_chain(&ctx, root, nullptr);
            check_walk_dir(&ctx, root, 0, 0);
        }
    } else {
        check_walk_dir(&ctx, 0, 1, 0);
    }
    uint32_t actual_free = 0;
    uint32_t first_free = 0;
    for (uint32_t cl = 2; cl <= v->max_cluster; cl++) {
        uint32_t val = 0;
        int r = fat_get(v, cl, &val);
        if (r) { ctx.issues |= SKY_FAT_CHK_CHAIN; break; }
        val = fat_mask_val(v, val);
        if (val == 0) {
            actual_free++;
            if (first_free == 0) first_free = cl;
            continue;
        }
        if (fat_is_bad(v, val)) continue;
        if (!seen_test(&ctx, cl)) {
            ctx.issues |= SKY_FAT_CHK_ORPHAN;
            if (repair) {
                if (fat_set(v, cl, 0) == 0) {
                    actual_free++;
                    if (first_free == 0) first_free = cl;
                }
            }
        }
    }
    if (v->free_clusters != actual_free) {
        ctx.issues |= SKY_FAT_CHK_FREE_COUNT;
        if (repair) {
            v->free_clusters = actual_free;
            if (first_free) v->alloc_hint = first_free;
        }
    }
    if (v->fat_bits == 32) {
        if (!v->fsinfo_sec || v->fsinfo_sec >= v->reserved) {
            ctx.issues |= SKY_FAT_CHK_FSINFO;
            if (repair) {
                v->fsinfo_sec = 1;
                if (!v->backup_boot_sec) v->backup_boot_sec = 6;
            }
        } else {
            uint8_t sec[512];
            if (vol_read_secs(v, v->fsinfo_sec, 1, sec) == 0) {
                uint32_t ff = 0, fn = 0;
                if (!fsinfo_check_sec(sec, &ff, &fn) ||
                    ff != actual_free) {
                    ctx.issues |= SKY_FAT_CHK_FSINFO;
                }
            } else {
                ctx.issues |= SKY_FAT_CHK_FSINFO;
            }
        }
        if (repair) fsinfo_sync(v);
    }
    if (issues) *issues = ctx.issues;
    sf_free(seen);
    return SK_E_OK;
}
