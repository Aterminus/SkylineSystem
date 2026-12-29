// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * stat/unlink/rmdir/link/symlink/chmod/chown/utimens/rename 等元数据操作。
 * （按职责从 skyext4_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyext4_internal.h"


int skyext4_stat(const char *path, SkyExt4Stat *out, int follow)
{
    if (!path || !path[0] || !out) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    uint32_t ino = 0;
    SkyInode in;
    int rc;
    if (follow) {
        rc = resolve_rel(mp, rel, &ino, &in);
    } else {
        rc = lookup_nofollow(mp, path, &ino, &in);
    }
    if (rc) return rc;
    sf_memset(out, 0, sizeof(*out));
    out->inode = ino;
    out->mode = in.mode;
    out->uid = in.uid;
    out->gid = in.gid;
    out->links = in.links;
    out->size = in.size;
    out->blocks512 = in.blocks512;
    out->atime = in.atime;
    out->ctime = in.ctime;
    out->mtime = in.mtime;
    out->crtime = in.crtime;
    out->file_type = inode_type_from_mode(in.mode);
    return SK_E_OK;
}


int skyext4_truncate(const char *path, uint64_t size)
{
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
        SkyExt4TxGuard tx(mp);
    uint32_t ino = 0;
    SkyInode in;
    int rc = resolve_rel(mp, rel, &ino, &in);
    if (rc) return rc;
    if (inode_is_dir(&in)) return SK_E_ISDIR;
    if ((in.mode & S_IFMT) != S_IFREG) return SK_E_INVAL;
    rc = inode_truncate_to(mp, ino, &in, size);
    if (rc) return rc;
    return inode_write(mp, ino, &in, false);
}


int skyext4_unlink(const char *path)
{
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
        SkyExt4TxGuard tx(mp);
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, path, parent_rel, base);
    if (rc) return rc;
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc) return rc;
    if (!inode_is_dir(&parent_in)) return SK_E_NOTDIR;
    size_t blen = sf_strlen(base);
    uint32_t ino = 0;
    uint8_t ft = 0;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, blen, &ino, &ft);
    if (rc) return rc;
    SkyInode in;
    rc = inode_read(mp, ino, &in);
    if (rc) return rc;
    if (inode_is_dir(&in)) return SK_E_ISDIR;
    rc = dir_remove_entry(mp, parent_ino, &parent_in, base, blen);
    if (rc) return rc;
    return dir_unlink_orphan(mp, ino, &in, 0);
}


int skyext4_rmdir(const char *path)
{
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
        SkyExt4TxGuard tx(mp);
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, path, parent_rel, base);
    if (rc) return rc;
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc) return rc;
    if (!inode_is_dir(&parent_in)) return SK_E_NOTDIR;
    size_t blen = sf_strlen(base);
    uint32_t ino = 0;
    uint8_t ft = 0;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, blen, &ino, &ft);
    if (rc) return rc;
    SkyInode in;
    rc = inode_read(mp, ino, &in);
    if (rc) return rc;
    if (!inode_is_dir(&in)) return SK_E_NOTDIR;
    rc = dir_is_empty(mp, ino, &in);
    if (rc) return rc;
    rc = dir_remove_entry(mp, parent_ino, &parent_in, base, blen);
    if (rc) return rc;
    rc = dir_unlink_orphan(mp, ino, &in, 1);
    if (rc) return rc;
    if (parent_in.links > 0) parent_in.links--;
    parent_in.mtime = ext4_now();
    parent_in.ctime = parent_in.mtime;
    return inode_write(mp, parent_ino, &parent_in, false);
}


int skyext4_link(const char *old_path, const char *new_path)
{
    if (!old_path || !old_path[0] || !new_path || !new_path[0])
        return SK_E_INVAL;
    const char *orel = nullptr;
    const char *nrel = nullptr;
    SkyExt4Mount *mp = find_mount_path(old_path, &orel);
    SkyExt4Mount *nmp = find_mount_path(new_path, &nrel);
    if (!mp || !nmp || mp != nmp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
        SkyExt4TxGuard tx(mp);
    uint32_t oino = 0;
    SkyInode oin;
    int rc = lookup_nofollow(mp, old_path, &oino, &oin);
    if (rc) return rc;
    if (inode_is_dir(&oin)) return SK_E_PERM;
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    rc = split_parent_path(mp, new_path, parent_rel, base);
    if (rc) return rc;
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc) return rc;
    if (!inode_is_dir(&parent_in)) return SK_E_NOTDIR;
    size_t blen = sf_strlen(base);
    uint32_t ex = 0;
    uint8_t ft = 0;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, blen, &ex, &ft);
    if (rc == SK_E_OK) return SK_E_EXIST;
    if (rc != SK_E_NOENT) return rc;
    if (oin.links >= 65000u) return SK_E_NOSPC;
    oin.links++;
    oin.ctime = ext4_now();
    rc = inode_write(mp, oino, &oin, false);
    if (rc) return rc;
    rc = dir_add_entry(mp, parent_ino, &parent_in, base, blen, oino,
                       inode_type_from_mode(oin.mode));
    if (rc) {
        oin.links--;
        inode_write(mp, oino, &oin, false);
        return rc;
    }
    return SK_E_OK;
}


int skyext4_symlink(const char *target, const char *link_path)
{
    if (!target || !target[0] || !link_path || !link_path[0])
        return SK_E_INVAL;
    size_t tlen = sf_strlen(target);
    if (tlen >= SKY_EXT4_PATH_MAX) return SK_E_NAMETOOLONG;
    const char *lrel = nullptr;
    SkyExt4Mount *mp = find_mount_path(link_path, &lrel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
        SkyExt4TxGuard tx(mp);
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, link_path, parent_rel, base);
    if (rc) return rc;
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc) return rc;
    if (!inode_is_dir(&parent_in)) return SK_E_NOTDIR;
    size_t blen = sf_strlen(base);
    uint32_t ex = 0;
    uint8_t ft = 0;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, blen, &ex, &ft);
    if (rc == SK_E_OK) return SK_E_EXIST;
    if (rc != SK_E_NOENT) return rc;
    uint64_t ino = alloc_inode(mp);
    if (!ino) return SK_E_NOSPC;
    SkyInode in;
    sf_memset(&in, 0, sizeof(in));
    uint64_t now = ext4_now();
    in.mode = (uint16_t)(S_IFLNK | 0777);
    in.uid = 0;
    in.gid = (parent_in.mode & S_ISGID) ? parent_in.gid : 0u;
    in.links = 1;
    in.generation = make_inode_generation((uint32_t)ino, now);
    in.atime = now;
    in.ctime = now;
    in.mtime = now;
    in.crtime = now;
    in.size = tlen;
    if (tlen < 60u) {
        in.flags = 0;
        sf_memcpy(in.block, target, tlen);
    } else {
        in.flags = EXT4_EXTENTS_FL;
        extent_root_init(in.block);
        uint32_t bs = mp->block_size;
        uint32_t nblocks = (uint32_t)((tlen + bs - 1u) / bs);
        uint8_t *blk = (uint8_t *)sf_alloc(bs);
        if (!blk) { free_inode(mp, ino); return SK_E_NOMEM; }
        for (uint32_t i = 0; i < nblocks; i++) {
            uint64_t nb = alloc_block(mp, 0);
            if (!nb) {
                sf_free(blk);
                inode_release_data(mp, (uint32_t)ino, &in);
                free_inode(mp, ino);
                return SK_E_NOSPC;
            }
            sf_memset(blk, 0, bs);
            size_t off = (size_t)i * bs;
            size_t chunk = tlen - off;
            if (chunk > bs) chunk = bs;
            sf_memcpy(blk, target + off, chunk);
            if (mb_write(mp, nb, 1, blk)) {
                sf_free(blk);
                free_block(mp, nb);
                inode_release_data(mp, (uint32_t)ino, &in);
                free_inode(mp, ino);
                return SK_E_IO;
            }
            uint64_t meta_added = 0;
            rc = extent_append(mp, in.block, i, nb,
                               inode_block_seed(mp, (uint32_t)ino,
                                                in.generation),
                               &meta_added);
            if (rc) {
                sf_free(blk);
                free_block(mp, nb);
                inode_release_data(mp, (uint32_t)ino, &in);
                free_inode(mp, ino);
                return rc;
            }
            in.blocks512 += (1u + meta_added) * (bs / 512u);
        }
        sf_free(blk);
    }
    rc = inode_write(mp, ino, &in, true);
    if (rc) {
        inode_release_data(mp, (uint32_t)ino, &in);
        free_inode(mp, ino);
        return rc;
    }
    rc = dir_add_entry(mp, parent_ino, &parent_in, base, blen, (uint32_t)ino,
                       SKY_EXT4_DE_SYMLINK);
    if (rc) {
        inode_release_data(mp, (uint32_t)ino, &in);
        free_inode(mp, ino);
        return rc;
    }
    return SK_E_OK;
}


int skyext4_readlink(const char *path, char *buf, size_t size,
                     size_t *out_len)
{
    if (out_len) *out_len = 0;
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    uint32_t ino = 0;
    SkyInode in;
    int rc = lookup_nofollow(mp, path, &ino, &in);
    if (rc) return rc;
    if (!inode_is_symlink(&in)) return SK_E_INVAL;
    char target[SKY_EXT4_PATH_MAX];
    size_t tlen = 0;
    rc = read_symlink_inode(mp, ino, &in, target, sizeof(target), &tlen);
    if (rc) return rc;
    if (size > 0 && !buf) return SK_E_INVAL;
    size_t n = tlen < size ? tlen : size;
    if (n) sf_memcpy(buf, target, n);
    if (out_len) *out_len = n;
    return SK_E_OK;
}


int skyext4_chmod(const char *path, uint32_t mode)
{
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
        SkyExt4TxGuard tx(mp);
    uint32_t ino = 0;
    SkyInode in;
    int rc = resolve_rel(mp, rel, &ino, &in);
    if (rc) return rc;
    in.mode = (uint16_t)((in.mode & S_IFMT) | (mode & 07777u));
    in.ctime = ext4_now();
    return inode_write(mp, ino, &in, false);
}


int skyext4_chown(const char *path, uint32_t uid, uint32_t gid)
{
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
        SkyExt4TxGuard tx(mp);
    uint32_t ino = 0;
    SkyInode in;
    int rc = resolve_rel(mp, rel, &ino, &in);
    if (rc) return rc;
    if (uid != 0xFFFFFFFFu) in.uid = uid;
    if (gid != 0xFFFFFFFFu) in.gid = gid;
    /* chown 成功后清除 setuid/setgid 位（与 Linux 一致），落盘保存。 */
    in.mode &= (uint16_t)~(S_ISUID | S_ISGID);
    in.ctime = ext4_now();
    return inode_write(mp, ino, &in, false);
}


int skyext4_utimens(const char *path, uint64_t atime, uint64_t mtime)
{
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
        SkyExt4TxGuard tx(mp);
    uint32_t ino = 0;
    SkyInode in;
    int rc = resolve_rel(mp, rel, &ino, &in);
    if (rc) return rc;
    uint64_t now = ext4_now();
    if (atime == SKY_EXT4_TIME_NOW) atime = now;
    if (mtime == SKY_EXT4_TIME_NOW) mtime = now;
    in.atime = atime;
    in.mtime = mtime;
    in.ctime = now;
    return inode_write(mp, ino, &in, false);
}


void skyext4_set_clock(uint64_t (*clock_fn)(void))
{
    g_clock_fn = clock_fn;
}


int skyext4_rename(const char *old_path, const char *new_path)
{
    if (!old_path || !old_path[0] || !new_path || !new_path[0])
        return SK_E_INVAL;
    const char *orel = nullptr;
    const char *nrel = nullptr;
    SkyExt4Mount *mp = find_mount_path(old_path, &orel);
    SkyExt4Mount *nmp = find_mount_path(new_path, &nrel);
    if (!mp || !nmp || mp != nmp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
        SkyExt4TxGuard tx(mp);
    char old_parent_rel[SKY_EXT4_PATH_MAX];
    char old_base[SKY_EXT4_NAME_MAX + 1];
    char new_parent_rel[SKY_EXT4_PATH_MAX];
    char new_base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, old_path, old_parent_rel, old_base);
    if (rc) return rc;
    rc = split_parent_path(mp, new_path, new_parent_rel, new_base);
    if (rc) return rc;
    uint32_t old_parent_ino = 2, new_parent_ino = 2;
    SkyInode old_parent_in, new_parent_in;
    rc = resolve_rel(mp, old_parent_rel, &old_parent_ino, &old_parent_in);
    if (rc) return rc;
    rc = resolve_rel(mp, new_parent_rel, &new_parent_ino, &new_parent_in);
    if (rc) return rc;
    if (!inode_is_dir(&old_parent_in) || !inode_is_dir(&new_parent_in))
        return SK_E_NOTDIR;
    size_t old_blen = sf_strlen(old_base);
    size_t new_blen = sf_strlen(new_base);
    uint32_t old_ino = 0, target_ino = 0;
    uint8_t ft = 0;
    rc = dir_lookup(mp, old_parent_ino, &old_parent_in, old_base, old_blen,
                    &old_ino, &ft);
    if (rc) return rc;
    SkyInode old_in;
    rc = inode_read(mp, old_ino, &old_in);
    if (rc) return rc;
    int old_is_dir = inode_is_dir(&old_in);
    rc = dir_lookup(mp, new_parent_ino, &new_parent_in, new_base, new_blen,
                    &target_ino, &ft);
    int has_target = 0;
    SkyInode target_in;
    if (rc == SK_E_OK) {
        has_target = 1;
        if (target_ino == old_ino) return SK_E_OK;
        rc = inode_read(mp, target_ino, &target_in);
        if (rc) return rc;
        if (inode_is_dir(&target_in)) {
            if (!old_is_dir) return SK_E_ISDIR;
            rc = dir_is_empty(mp, target_ino, &target_in);
            if (rc) return rc;
        } else if (old_is_dir) {
            return SK_E_NOTDIR;
        }
    } else if (rc != SK_E_NOENT) {
        return rc;
    }
    if (old_is_dir &&
        dir_contains_ancestor(mp, old_ino, new_parent_ino))
        return SK_E_INVAL;
    int same_parent = (old_parent_ino == new_parent_ino);
    int old_dir_delta = old_is_dir ? -1 : 0;
    int new_dir_delta = (has_target && inode_is_dir(&target_in) ? -1 : 0) +
                        (old_is_dir ? 1 : 0);
    rc = dir_remove_entry(mp, old_parent_ino, &old_parent_in, old_base,
                          old_blen);
    if (rc) return rc;
    if (has_target) {
        rc = dir_remove_entry(mp, new_parent_ino, &new_parent_in, new_base,
                              new_blen);
        if (rc) {
            SkyInode op;
            if (inode_read(mp, old_parent_ino, &op) == 0)
                dir_add_entry(mp, old_parent_ino, &op, old_base, old_blen,
                              old_ino, inode_type_from_mode(old_in.mode));
            return rc;
        }
    }
    rc = dir_add_entry(mp, new_parent_ino, &new_parent_in, new_base, new_blen,
                       old_ino, inode_type_from_mode(old_in.mode));
    if (rc) {
        SkyInode op;
        if (inode_read(mp, old_parent_ino, &op) == 0)
            dir_add_entry(mp, old_parent_ino, &op, old_base, old_blen, old_ino,
                          inode_type_from_mode(old_in.mode));
        return rc;
    }
    if (old_is_dir && !same_parent) {
        rc = dir_set_dotdot(mp, old_ino, &old_in, new_parent_ino);
        if (rc) return rc;
    }
    if (has_target) {
        rc = dir_unlink_orphan(mp, target_ino, &target_in, 0);
        if (rc) return rc;
    }
    if (same_parent) {
        SkyInode p;
        if (inode_read(mp, old_parent_ino, &p) == 0) {
            int delta = old_dir_delta + new_dir_delta;
            if (delta < 0) {
                int d = -delta;
                if ((int)p.links > d) p.links = (uint16_t)(p.links - d);
                else p.links = 1;
            } else {
                p.links = (uint16_t)(p.links + delta);
            }
            uint64_t now = ext4_now();
            p.mtime = now;
            p.ctime = now;
            inode_write(mp, old_parent_ino, &p, false);
        }
    } else {
        SkyInode op, np;
        if (inode_read(mp, old_parent_ino, &op) == 0) {
            if (old_dir_delta < 0 && op.links > 0) op.links--;
            uint64_t now = ext4_now();
            op.mtime = now;
            op.ctime = now;
            inode_write(mp, old_parent_ino, &op, false);
        }
        if (inode_read(mp, new_parent_ino, &np) == 0) {
            int delta = new_dir_delta;
            if (delta < 0) {
                if (np.links > 0) np.links--;
            } else {
                np.links = (uint16_t)(np.links + delta);
            }
            uint64_t now = ext4_now();
            np.mtime = now;
            np.ctime = now;
            inode_write(mp, new_parent_ino, &np, false);
        }
    }
    if (!old_is_dir) {
        old_in.ctime = ext4_now();
        inode_write(mp, old_ino, &old_in, false);
    } else {
        old_in.ctime = ext4_now();
        old_in.mtime = old_in.ctime;
        inode_write(mp, old_ino, &old_in, false);
    }
    return SK_E_OK;
}
