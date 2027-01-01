// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * 文件打开/读写/定位/截断/大小同步。
 * （按职责从 skyext4_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyext4_internal.h"


void file_fill_from_inode(SkyExt4File *f, SkyExt4Mount *mp,
                                 uint32_t ino, const SkyInode *in, int flags)
{
    sf_memset(f, 0, sizeof(*f));
    f->mp = mp;
    f->inode = ino;
    f->inode_generation = in->generation;
    f->open_flags = (uint32_t)flags;
    f->fsize = in->size;
    f->fpos = (flags & O_APPEND) ? in->size : 0;
    f->file_type = inode_type_from_mode(in->mode);
    f->inode_flags = in->flags;
    f->blocks512 = in->blocks512;
    sf_memcpy(f->root, in->block, 60);
}


static int file_sync_inode(SkyExt4File *f)
{
    SkyExt4Mount *mp = f->mp;
    if (!mp) return SK_E_IO;
    SkyInode in;
    int rc = inode_read(mp, f->inode, &in);
    if (rc) return rc;
    in.size = f->fsize;
    in.blocks512 = f->blocks512;
    in.flags = f->inode_flags;
    sf_memcpy(in.block, f->root, 60);
    uint64_t now = ext4_now();
    in.mtime = now;
    in.ctime = now;
    return inode_write(mp, f->inode, &in, false);
}


int inode_truncate_to(SkyExt4Mount *mp, uint32_t ino, SkyInode *in,
                             uint64_t new_size)
{
    uint64_t old_size = in->size;
    uint32_t bs = mp->block_size;
    uint32_t block_seed = inode_block_seed(mp, ino, in->generation);
    if (new_size == old_size) return SK_E_OK;
    if (new_size < old_size) {
        uint64_t keep = (new_size + bs - 1u) / bs;
        uint64_t freed = 0;
        uint32_t bper = bs / 512u;
        if (in->flags & EXT4_EXTENTS_FL) {
            if (rd16(in->block) == EXT4_EXTENT_MAGIC) {
                uint16_t depth = rd16(in->block + 6);
                if (depth > 4) return SK_E_IO;
                int empty = 0;
                int rc = extent_trim_node(mp, in->block, depth, 0, 1,
                                          (uint32_t)keep, &freed, &empty,
                                          block_seed);
                if (rc) return rc;
                if (empty) extent_root_init(in->block);
            } else {
                extent_root_init(in->block);
            }
            uint64_t drop = freed * bper;
            if (drop >= in->blocks512) in->blocks512 = 0;
            else in->blocks512 -= drop;
        } else if (new_size == 0) {
            free_classic_blocks(mp, in->block);
            extent_root_init(in->block);
            in->flags |= EXT4_EXTENTS_FL;
            in->blocks512 = 0;
        }
        if (new_size > 0 && (new_size % bs) != 0) {
            uint32_t off = (uint32_t)(new_size % bs);
            uint64_t lb = keep - 1u;
            uint64_t phys = 0;
            int unw = 0;
            int mr = map_logical(mp, in->flags, in->block, lb, &phys, &unw,
                                 block_seed);
            if (mr < 0) return -mr;
            if (mr == 0 && phys && !unw && !mp->read_only) {
                uint8_t *blk = (uint8_t *)sf_alloc(bs);
                if (!blk) return SK_E_NOMEM;
                if (mb_read(mp, phys, 1, blk) == 0) {
                    sf_memset(blk + off, 0, bs - off);
                    mb_write(mp, phys, 1, blk);
                }
                sf_free(blk);
            }
        }
    }
    in->size = new_size;
    uint64_t now = ext4_now();
    in->mtime = now;
    in->ctime = now;
    return SK_E_OK;
}


static int inode_truncate_zero(SkyExt4Mount *mp, uint32_t ino, SkyInode *in)
{
    return inode_truncate_to(mp, ino, in, 0);
}


int skyext4_open(SkyExt4File *f, const char *path, int flags)
{
    if (!f || !path) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
        SkyExt4TxGuard tx(mp);
    sf_memset(f, 0, sizeof(*f));
    int acc = flags & 3;
    if (acc == O_WRONLY || acc == O_RDWR) {
        if (mp->read_only) return SK_E_ROFS;
    }
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, path, parent_rel, base);
    if (rc) return rc;
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc) return rc;
    if ((parent_in.mode & S_IFMT) != S_IFDIR) return SK_E_NOTDIR;
    size_t blen = sf_strlen(base);
    uint32_t ino = 0;
    uint8_t ftype = 0;
    bool exists = false;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, blen, &ino, &ftype);
    if (rc == SK_E_OK) {
        exists = true;
    } else if (rc != SK_E_NOENT) {
        return rc;
    }
    if (exists) {
        SkyInode in;
        rc = inode_read(mp, ino, &in);
        if (rc) return rc;
        if (inode_is_symlink(&in)) {
            rc = resolve_rel(mp, rel, &ino, &in);
            if (rc) return rc;
        }
        if ((in.mode & S_IFMT) == S_IFDIR) return SK_E_ISDIR;
        if ((flags & O_CREAT) && (flags & O_EXCL)) return SK_E_EXIST;
        if ((flags & O_TRUNC) && acc != O_RDONLY) {
            rc = inode_truncate_zero(mp, ino, &in);
            if (rc) return rc;
            rc = inode_write(mp, ino, &in, false);
            if (rc) return rc;
        }
        file_fill_from_inode(f, mp, ino, &in, flags);
        return SK_E_OK;
    }
    if (!(flags & O_CREAT)) return SK_E_NOENT;
    uint64_t nino = alloc_inode(mp);
    if (!nino) return SK_E_NOSPC;
    SkyInode in;
    sf_memset(&in, 0, sizeof(in));
    in.mode = (uint16_t)(S_IFREG | 0644);
    in.uid = 0;
    /* setgid 目录：新建文件继承父目录属组（文件不继承 setgid 位）。 */
    in.gid = (parent_in.mode & S_ISGID) ? parent_in.gid : 0u;
    in.links = 1;
    in.flags = EXT4_EXTENTS_FL;
    in.size = 0;
    in.blocks512 = 0;
    uint64_t now = ext4_now();
    in.generation = make_inode_generation((uint32_t)nino, now);
    in.atime = now;
    in.ctime = now;
    in.mtime = now;
    in.crtime = now;
    extent_root_init(in.block);
    rc = inode_write(mp, nino, &in, true);
    if (rc) { free_inode(mp, nino); return rc; }
    rc = dir_add_entry(mp, parent_ino, &parent_in, base, blen, (uint32_t)nino,
                       SKY_EXT4_DE_REG_FILE);
    if (rc) {
        free_inode(mp, nino);
        return rc;
    }
    file_fill_from_inode(f, mp, (uint32_t)nino, &in, flags);
    return SK_E_OK;
}


/* 单次批量读的最大块数: 一段连续物理块合并成一次 mb_read, 减少 AHCI 命令数。
   8 块 = 32KiB 暂存, 覆盖绝大多数可连续映射的 extent。
   隔离实验: 置 1 即退回单块读 (等价原始逐块路径)。 */
#define SKY_READ_BATCH_BLKS 1

int skyext4_read(SkyExt4File *f, void *buf, size_t size, size_t *rcnt)
{
    if (rcnt) *rcnt = 0;
    if (!f || !f->mp) return SK_E_INVAL;
    if (size == 0) return SK_E_OK;
    if (!buf) return SK_E_INVAL;
    if (f->file_type != SKY_EXT4_DE_REG_FILE) return SK_E_ISDIR;
    SkyExt4Mount *mp = f->mp;
        SkyExt4TxGuard tx(mp);
    if (f->fpos >= f->fsize) return SK_E_OK;
    uint64_t avail = f->fsize - f->fpos;
    size_t want = size;
    if ((uint64_t)want > avail) want = (size_t)avail;

    const uint32_t BS = mp->block_size;
    const uint32_t seed = inode_block_seed(mp, f->inode, f->inode_generation);
    uint8_t *batch = (uint8_t *)sf_alloc((uint64_t)SKY_READ_BATCH_BLKS * BS);
    if (!batch) return SK_E_NOMEM;

    size_t done = 0;
    int err = SK_E_OK;
    while (done < want) {
        uint64_t pos = f->fpos + done;
        uint64_t lb0 = pos / BS;
        uint32_t off = (uint32_t)(pos % BS);

        uint64_t phys0 = 0;
        int unw0 = 0;
        int mr = map_logical(mp, f->inode_flags, f->root, lb0, &phys0, &unw0, seed);
        if (mr < 0) { err = -mr; break; }

        /* 空洞 / 未写块: 当前块内偏移 off 起的部分清零。 */
        if (mr != 0 || phys0 == 0 || unw0) {
            size_t chunk = BS - off;
            if (chunk > want - done) chunk = want - done;
            sf_memset((uint8_t *)buf + done, 0, chunk);
            done += chunk;
            continue;
        }

        /* 向后探测连续段: 逻辑块连续且物理块连续 (phys0+r), 未越 EOF。 */
        uint32_t run = 1;
        while (run < SKY_READ_BATCH_BLKS) {
            uint64_t nlb = lb0 + run;
            uint64_t nphys = 0;
            int nunw = 0;
            int nmr = map_logical(mp, f->inode_flags, f->root, nlb, &nphys, &nunw, seed);
            if (nmr < 0) { err = -nmr; goto read_done; }
            if (nmr != 0 || nphys == 0 || nunw) break;
            if (nphys != phys0 + run) break;
            if (nlb * BS >= f->fsize) break;
            run++;
        }

        /* 一段连续物理块一次 mb_read 读入暂存区 (batch[0] = 块 lb0 的块首)。
           调用方从块内偏移 off 开始取: batch[off + j] 对应 f->fpos+done+j。
           能拷多少 = min(run*BS - off, want - done)。 */
        if (mb_read(mp, phys0, run, batch)) { err = SK_E_IO; goto read_done; }

        size_t span = (size_t)run * BS - off;
        size_t chunk = span;
        if (chunk > want - done) chunk = want - done;
        sf_memcpy((uint8_t *)buf + done, batch + off, chunk);
        done += chunk;
    }

read_done:
    sf_free(batch);
    if (done > 0) {
        f->fpos += done;
        if (rcnt) *rcnt = done;
        if (!mp->read_only) {
            SkyInode in;
            if (inode_read(mp, f->inode, &in) == 0) {
                uint64_t now = ext4_now();
                if (in.atime != now) {
                    in.atime = now;
                    inode_write(mp, f->inode, &in, false);
                }
            }
        }
        return SK_E_OK;
    }
    return err;
}


int skyext4_write(SkyExt4File *f, const void *buf, size_t size, size_t *wcnt)
{
    if (wcnt) *wcnt = 0;
    if (!f || !f->mp) return SK_E_INVAL;
    if (size == 0) return SK_E_OK;
    if (!buf) return SK_E_INVAL;
    SkyExt4Mount *mp = f->mp;
    if (mp->read_only) return SK_E_ROFS;
        SkyExt4TxGuard tx(mp);
    int acc = (int)(f->open_flags & 3);
    if (acc == O_RDONLY) return SK_E_ACCES;
    if (f->file_type != SKY_EXT4_DE_REG_FILE) return SK_E_ISDIR;
    if (f->open_flags & O_APPEND) f->fpos = f->fsize;
    uint8_t *blk = (uint8_t *)sf_alloc(mp->block_size);
    if (!blk) return SK_E_NOMEM;
    size_t done = 0;
    int err = SK_E_OK;
    while (done < size) {
        uint64_t pos = f->fpos + done;
        uint64_t lb = pos / mp->block_size;
        uint32_t off = (uint32_t)(pos % mp->block_size);
        size_t chunk = mp->block_size - off;
        if (chunk > size - done) chunk = size - done;
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, f->inode_flags, f->root, lb, &phys, &unw,
                             inode_block_seed(mp, f->inode,
                                              f->inode_generation));
        if (mr < 0) { err = -mr; break; }
        int new_block = 0;
        if (mr != 0 || phys == 0 || unw) {
            if (!(f->inode_flags & EXT4_EXTENTS_FL))
                extent_root_init(f->root);
            uint64_t nb = alloc_block(mp, 0);
            if (!nb) { err = SK_E_NOSPC; break; }
            uint64_t meta_added = 0;
            int ar = extent_append(mp, f->root, (uint32_t)lb, nb,
                                   inode_block_seed(mp, f->inode,
                                                    f->inode_generation),
                                   &meta_added);
            if (ar) {
                free_block(mp, nb);
                err = ar;
                break;
            }
            f->inode_flags |= EXT4_EXTENTS_FL;
            f->blocks512 += (1u + meta_added) * (mp->block_size / 512u);
            phys = nb;
            new_block = 1;
        }
        if (off == 0 && chunk == mp->block_size) {
            if (mb_write_data(mp, phys, 1, (const uint8_t *)buf + done)) {
                err = SK_E_IO;
                break;
            }
        } else {
            if (new_block) {
                sf_memset(blk, 0, mp->block_size);
            } else if (unw) {
                sf_memset(blk, 0, mp->block_size);
            } else {
                if (mb_read(mp, phys, 1, blk)) { err = SK_E_IO; break; }
            }
            sf_memcpy(blk + off, (const uint8_t *)buf + done, chunk);
            if (mb_write_data(mp, phys, 1, blk)) { err = SK_E_IO; break; }
        }
        done += chunk;
        uint64_t end = pos + chunk;
        if (end > f->fsize) f->fsize = end;
        if (end > f->fpos) { /* fpos 在循环末尾统一推进 */ }
    }
    sf_free(blk);
    if (done > 0) {
        f->fpos += done;
        int sr = file_sync_inode(f);
        if (sr && err == SK_E_OK) err = sr;
    }
    if (wcnt) *wcnt = done;
    return err;
}


int skyext4_seek(SkyExt4File *f, uint64_t offset, uint32_t whence)
{
    if (!f || !f->mp) return SK_E_INVAL;
    uint64_t base = 0;
    if (whence == SKY_EXT4_SEEK_SET) base = 0;
    else if (whence == SKY_EXT4_SEEK_CUR) base = f->fpos;
    else if (whence == SKY_EXT4_SEEK_END) base = f->fsize;
    else return SK_E_INVAL;
    if (offset > ~(uint64_t)0 - base) return SK_E_INVAL;
    uint64_t np = base + offset;
    f->fpos = np;
    return SK_E_OK;
}


int skyext4_close(SkyExt4File *f)
{
    if (!f) return SK_E_INVAL;
    f->mp = nullptr;
    return SK_E_OK;
}


uint64_t skyext4_fsize(SkyExt4File *f)
{
    return f ? f->fsize : 0;
}


int inode_release_data(SkyExt4Mount *mp, uint32_t ino, SkyInode *in)
{
    if (inode_is_symlink(in) && in->size < 60u &&
        !(in->flags & EXT4_EXTENTS_FL)) {
        in->blocks512 = 0;
        in->size = 0;
        extent_root_init(in->block);
        in->flags |= EXT4_EXTENTS_FL;
        return SK_E_OK;
    }
    if (in->flags & EXT4_EXTENTS_FL) {
        if (rd16(in->block) == EXT4_EXTENT_MAGIC) {
            uint16_t depth = rd16(in->block + 6);
            if (depth <= 4) {
                uint64_t freed = 0;
                int empty = 0;
                int rc = extent_trim_node(mp, in->block, depth, 0, 1, 0,
                                          &freed, &empty,
                                          inode_block_seed(mp, ino,
                                                           in->generation));
                if (rc) return rc;
            }
        }
    } else {
        free_classic_blocks(mp, in->block);
    }
    extent_root_init(in->block);
    in->flags |= EXT4_EXTENTS_FL;
    in->size = 0;
    in->blocks512 = 0;
    return SK_E_OK;
}
