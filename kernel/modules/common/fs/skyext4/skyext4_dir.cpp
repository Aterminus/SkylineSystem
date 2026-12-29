// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * 目录块读写、目录项增删、新建目录、目录枚举与孤儿目录回收。
 * （按职责从 skyext4_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyext4_internal.h"


static uint8_t dir_entry_type_from_disk(SkyExt4Mount *mp, uint8_t raw_type,
                                        uint32_t ino)
{
    if (raw_type != 0 || !(mp->incompat & EXT4_INCOMPAT_FILETYPE))
        return raw_type;
    SkyInode in;
    if (inode_read(mp, ino, &in) == 0)
        return inode_type_from_mode(in.mode);
    return SKY_EXT4_DE_UNKNOWN;
}


static uint32_t dir_block_limit(SkyExt4Mount *mp)
{
    return mp->metadata_csum ? mp->block_size - 12u : mp->block_size;
}


static int dir_block_verify(SkyExt4Mount *mp, const uint8_t *buf,
                            uint32_t dir_ino, uint32_t gen)
{
    if (!mp->metadata_csum) return SK_E_OK;
    uint32_t lim = mp->block_size - 12u;
    const uint8_t *t = buf + lim;
    if (rd32(t) != 0 || rd16(t + 4) != 12u || t[6] != 0x00u ||
        t[7] != 0xDEu)
        return SK_E_IO;
    uint32_t crc = crc32c_update(inode_csum_seed(mp, dir_ino, gen), buf, lim);
    return crc == rd32(t + 8) ? SK_E_OK : SK_E_IO;
}


static void dir_block_seal(SkyExt4Mount *mp, uint8_t *buf, uint32_t dir_ino,
                           uint32_t gen)
{
    if (!mp->metadata_csum) return;
    uint32_t lim = mp->block_size - 12u;
    uint8_t *t = buf + lim;
    wr32(t, 0);
    wr16(t + 4, 12);
    t[6] = 0x00u;
    t[7] = 0xDEu;
    uint32_t crc = crc32c_update(inode_csum_seed(mp, dir_ino, gen), buf, lim);
    wr32(t + 8, crc);
}


int dir_lookup(SkyExt4Mount *mp, uint32_t dir_ino, const SkyInode *dir,
                      const char *name, size_t name_len, uint32_t *ino_out,
                      uint8_t *type_out)
{
    if (!dir || (dir->mode & S_IFMT) != S_IFDIR) return SK_E_NOTDIR;
    uint64_t blocks = (dir->size + mp->block_size - 1) / mp->block_size;
    if (blocks == 0) return SK_E_IO;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    int result = SK_E_NOENT;
    uint32_t block_seed = inode_block_seed(mp, dir_ino, dir->generation);
    uint32_t lim = dir_block_limit(mp);
    for (uint64_t bi = 0; bi < blocks; bi++) {
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, dir->flags, dir->block, bi, &phys, &unw,
                             block_seed);
        if (mr < 0) { result = -mr; break; }
        if (mr != 0 || phys == 0 || unw) continue;
        if (mb_read(mp, phys, 1, buf)) { result = SK_E_IO; break; }
        if (dir_block_verify(mp, buf, dir_ino, dir->generation)) {
            result = SK_E_IO;
            break;
        }
        uint32_t off = 0;
        while (off + 8u <= lim) {
            uint32_t eino = rd32(buf + off);
            uint16_t rec = rd16(buf + off + 4);
            uint8_t nlen = buf[off + 6];
            uint8_t ftype = buf[off + 7];
            if (rec < 8u || (rec & 3u) || off + rec > lim)
                break;
            if (eino != 0 && nlen == name_len && off + 8u + nlen <= lim &&
                sf_memcmp(buf + off + 8, name, name_len) == 0) {
                *ino_out = eino;
                if (type_out)
                    *type_out = dir_entry_type_from_disk(mp, ftype, eino);
                sf_free(buf);
                return SK_E_OK;
            }
            off += rec;
        }
    }
    sf_free(buf);
    return result;
}


int dir_add_entry(SkyExt4Mount *mp, uint32_t dir_ino, SkyInode *dir,
                         const char *name, size_t name_len, uint32_t target_ino,
                         uint8_t file_type)
{
    if (name_len == 0 || name_len > SKY_EXT4_NAME_MAX) return SK_E_INVAL;
    if ((dir->mode & S_IFMT) != S_IFDIR) return SK_E_NOTDIR;
    uint32_t need = align4((uint32_t)(8u + name_len));
    uint64_t blocks = (dir->size + mp->block_size - 1) / mp->block_size;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    if (blocks == 0) blocks = 1;
    uint32_t block_seed = inode_block_seed(mp, dir_ino, dir->generation);
    uint32_t lim = dir_block_limit(mp);
    for (uint64_t bi = 0; bi < blocks; bi++) {
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, dir->flags, dir->block, (uint32_t)bi, &phys,
                             &unw, block_seed);
        if (mr < 0) { sf_free(buf); return -mr; }
        if (mr != 0 || phys == 0 || unw) continue;
        if (mb_read(mp, phys, 1, buf)) { sf_free(buf); return SK_E_IO; }
        if (dir_block_verify(mp, buf, dir_ino, dir->generation)) {
            sf_free(buf);
            return SK_E_IO;
        }
        uint32_t off = 0;
        while (off + 8u <= lim) {
            uint32_t eino = rd32(buf + off);
            uint16_t rec = rd16(buf + off + 4);
            uint8_t nlen = buf[off + 6];
            if (rec < 8u || (rec & 3u) || off + rec > lim)
                break;
            uint32_t actual = align4((uint32_t)8u + nlen);
            if (eino == 0) {
                if (rec >= need) {
                    wr32(buf + off, target_ino);
                    wr16(buf + off + 4, rec);
                    buf[off + 6] = (uint8_t)name_len;
                    buf[off + 7] = file_type;
                    sf_memcpy(buf + off + 8, name, name_len);
                    dir_block_seal(mp, buf, dir_ino, dir->generation);
                    if (mb_write(mp, phys, 1, buf)) {
                        sf_free(buf);
                        return SK_E_IO;
                    }
                    dir->flags &= ~EXT4_INDEX_FL;
                    sf_free(buf);
                    return inode_write(mp, dir_ino, dir, false);
                }
                off += rec;
                continue;
            }
            if (rec >= actual && rec - actual >= need) {
                wr16(buf + off + 4, (uint16_t)actual);
                uint32_t noff = off + actual;
                wr32(buf + noff, target_ino);
                wr16(buf + noff + 4, (uint16_t)(rec - actual));
                buf[noff + 6] = (uint8_t)name_len;
                buf[noff + 7] = file_type;
                sf_memcpy(buf + noff + 8, name, name_len);
                dir_block_seal(mp, buf, dir_ino, dir->generation);
                if (mb_write(mp, phys, 1, buf)) {
                    sf_free(buf);
                    return SK_E_IO;
                }
                dir->flags &= ~EXT4_INDEX_FL;
                sf_free(buf);
                return inode_write(mp, dir_ino, dir, false);
            }
            off += rec;
        }
    }
    /* 现有目录块没有足够空位：追加一个目录块。 */
    uint64_t new_blk = alloc_block(mp, 0);
    if (!new_blk) { sf_free(buf); return SK_E_NOSPC; }
    sf_memset(buf, 0, mp->block_size);
    wr32(buf + 0, target_ino);
    wr16(buf + 4, (uint16_t)lim);
    buf[6] = (uint8_t)name_len;
    buf[7] = file_type;
    sf_memcpy(buf + 8, name, name_len);
    dir_block_seal(mp, buf, dir_ino, dir->generation);
    int rc = mb_write(mp, new_blk, 1, buf);
    if (rc) { free_block(mp, new_blk); sf_free(buf); return rc; }
    sf_free(buf);
    uint64_t meta_added = 0;
    rc = extent_append(mp, dir->block, (uint32_t)blocks, new_blk, block_seed,
                       &meta_added);
    if (rc) { free_block(mp, new_blk); return rc; }
    dir->size = (blocks + 1u) * mp->block_size;
    dir->blocks512 += (1u + meta_added) * (mp->block_size / 512u);
    dir->flags = (dir->flags | EXT4_EXTENTS_FL) & ~EXT4_INDEX_FL;
    dir->mtime = ext4_now();
    dir->ctime = dir->mtime;
    return inode_write(mp, dir_ino, dir, false);
}


int dir_remove_entry(SkyExt4Mount *mp, uint32_t dir_ino, SkyInode *dir,
                            const char *name, size_t name_len)
{
    if (!dir || (dir->mode & S_IFMT) != S_IFDIR) return SK_E_NOTDIR;
    if (name_len == 0 || name_len > SKY_EXT4_NAME_MAX) return SK_E_INVAL;
    uint64_t blocks = (dir->size + mp->block_size - 1) / mp->block_size;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    uint32_t block_seed = inode_block_seed(mp, dir_ino, dir->generation);
    uint32_t lim = dir_block_limit(mp);
    for (uint64_t bi = 0; bi < blocks; bi++) {
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, dir->flags, dir->block, (uint32_t)bi, &phys,
                             &unw, block_seed);
        if (mr < 0) { sf_free(buf); return -mr; }
        if (mr != 0 || !phys || unw) continue;
        if (mb_read(mp, phys, 1, buf)) { sf_free(buf); return SK_E_IO; }
        if (dir_block_verify(mp, buf, dir_ino, dir->generation)) {
            sf_free(buf);
            return SK_E_IO;
        }
        uint32_t off = 0;
        int32_t prev_off = -1;
        while (off + 8u <= lim) {
            uint32_t eino = rd32(buf + off);
            uint16_t rec = rd16(buf + off + 4);
            uint8_t nlen = buf[off + 6];
            if (rec < 8u || (rec & 3u) || off + rec > lim) break;
            if (eino != 0 && nlen == name_len &&
                off + 8u + nlen <= lim &&
                sf_memcmp(buf + off + 8, name, name_len) == 0) {
                if (prev_off >= 0) {
                    uint16_t prec = rd16(buf + (uint32_t)prev_off + 4);
                    wr16(buf + (uint32_t)prev_off + 4,
                         (uint16_t)(prec + rec));
                } else {
                    wr32(buf + off, 0);
                }
                dir_block_seal(mp, buf, dir_ino, dir->generation);
                int rc = mb_write(mp, phys, 1, buf);
                sf_free(buf);
                if (rc) return rc;
                dir->flags &= ~EXT4_INDEX_FL;
                dir->mtime = ext4_now();
                dir->ctime = dir->mtime;
                return inode_write(mp, dir_ino, dir, false);
            }
            prev_off = (int32_t)off;
            off += rec;
        }
    }
    sf_free(buf);
    return SK_E_NOENT;
}


static int make_empty_dir_block(SkyExt4Mount *mp, uint64_t phys,
                                uint32_t self_ino, uint32_t parent_ino,
                                uint32_t self_gen)
{
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    sf_memset(buf, 0, mp->block_size);
    uint32_t lim = dir_block_limit(mp);
    wr32(buf + 0, self_ino);
    wr16(buf + 4, 12);
    buf[6] = 1;
    buf[7] = SKY_EXT4_DE_DIR;
    buf[8] = '.';
    wr32(buf + 12, parent_ino);
    wr16(buf + 16, (uint16_t)(lim - 12u));
    buf[18] = 2;
    buf[19] = SKY_EXT4_DE_DIR;
    buf[20] = '.';
    buf[21] = '.';
    dir_block_seal(mp, buf, self_ino, self_gen);
    int rc = mb_write(mp, phys, 1, buf);
    sf_free(buf);
    return rc;
}


static int create_dir_in_parent(SkyExt4Mount *mp, uint32_t parent_ino,
                                SkyInode *parent, const char *name,
                                size_t name_len, uint32_t *new_ino_out)
{
    uint64_t ino = alloc_inode(mp);
    if (!ino) return SK_E_NOSPC;
    uint64_t datablk = alloc_block(mp, 0);
    if (!datablk) { free_inode(mp, ino); return SK_E_NOSPC; }
    uint64_t now = ext4_now();
    uint32_t ngen = make_inode_generation((uint32_t)ino, now);
    int rc = make_empty_dir_block(mp, datablk, (uint32_t)ino, parent_ino,
                                  ngen);
    if (rc) {
        free_block(mp, datablk);
        free_inode(mp, ino);
        return rc;
    }
    SkyInode nd;
    sf_memset(&nd, 0, sizeof(nd));
    nd.mode = (uint16_t)(S_IFDIR | 0755);
    /* setgid 目录：子目录继承父目录属组与 setgid 位。 */
    nd.uid = 0;
    nd.gid = (parent->mode & S_ISGID) ? parent->gid : 0u;
    if (parent->mode & S_ISGID) nd.mode |= (uint16_t)S_ISGID;
    nd.links = 2;
    nd.flags = EXT4_EXTENTS_FL;
    nd.generation = ngen;
    nd.size = mp->block_size;
    nd.blocks512 = mp->block_size / 512u;
    nd.atime = now;
    nd.ctime = now;
    nd.mtime = now;
    nd.crtime = now;
    extent_root_init(nd.block);
    wr16(nd.block + 2, 1);
    extent_entry_set(nd.block + 12, 0, datablk, 1);
    rc = inode_write(mp, ino, &nd, true);
    if (rc) {
        free_block(mp, datablk);
        free_inode(mp, ino);
        return rc;
    }
    rc = dir_add_entry(mp, parent_ino, parent, name, name_len,
                       (uint32_t)ino, SKY_EXT4_DE_DIR);
    if (rc) {
        free_block(mp, datablk);
        free_inode(mp, ino);
        return rc;
    }
    parent->links++;
    parent->mtime = now;
    parent->ctime = now;
    inode_write(mp, parent_ino, parent, false);
    uint32_t g = (uint32_t)((ino - 1) / mp->inodes_per_group);
    gd_set_used_dirs(mp, g, gd_used_dirs(mp, g) + 1);
    sync_gdt(mp);
    if (new_ino_out) *new_ino_out = (uint32_t)ino;
    return SK_E_OK;
}


int skyext4_dir_mk(const char *path)
{
    if (!path || path[0] != '/') return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
        SkyExt4TxGuard tx(mp);
    if (!rel || !*rel || (rel[0] == '/' && rel[1] == '\0')) return SK_E_OK;
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, path, parent_rel, base);
    if (rc == SK_E_ISDIR) return SK_E_OK;
    if (rc) return rc;
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc == SK_E_NOENT) {
        /* mkdir -p 语义：递归创建缺失的父目录。 */
        char parent_abs[SKY_EXT4_PATH_MAX];
        size_t mplen = sf_strlen(mp->name);
        size_t prlen = sf_strlen(parent_rel);
        if (2u + mplen + prlen >= sizeof(parent_abs)) return SK_E_NAMETOOLONG;
        size_t pos = 0;
        sf_memcpy(parent_abs, mp->name, mplen);
        pos = mplen;
        if (prlen) {
            if (pos == 0 || parent_abs[pos - 1] != '/') parent_abs[pos++] = '/';
            if (parent_rel[0] == '/') {
                sf_memcpy(parent_abs + pos, parent_rel + 1, prlen);
                pos += prlen - 1u;
            } else {
                sf_memcpy(parent_abs + pos, parent_rel, prlen);
                pos += prlen;
            }
        }
        parent_abs[pos] = '\0';
        rc = skyext4_dir_mk(parent_abs);
        if (rc) return rc;
        rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    }
    if (rc) return rc;
    if (!inode_is_dir(&parent_in)) return SK_E_NOTDIR;
    size_t blen = sf_strlen(base);
    uint32_t child = 0;
    uint8_t ctype = 0;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, blen, &child, &ctype);
    if (rc == SK_E_OK) {
        SkyInode child_in;
        rc = inode_read(mp, child, &child_in);
        if (rc) return rc;
        return inode_is_dir(&child_in) ? SK_E_OK : SK_E_NOTDIR;
    }
    if (rc != SK_E_NOENT) return rc;
    rc = create_dir_in_parent(mp, parent_ino, &parent_in, base, blen, &child);
    return rc;
}


int dir_is_empty(SkyExt4Mount *mp, uint32_t dir_ino,
                        const SkyInode *dir)
{
    uint64_t blocks = (dir->size + mp->block_size - 1u) / mp->block_size;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    uint32_t block_seed = inode_block_seed(mp, dir_ino, dir->generation);
    uint32_t lim = dir_block_limit(mp);
    for (uint64_t bi = 0; bi < blocks; bi++) {
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, dir->flags, dir->block, bi, &phys, &unw,
                             block_seed);
        if (mr < 0) { sf_free(buf); return -mr; }
        if (mr != 0 || !phys || unw) continue;
        if (mb_read(mp, phys, 1, buf)) { sf_free(buf); return SK_E_IO; }
        if (dir_block_verify(mp, buf, dir_ino, dir->generation)) {
            sf_free(buf);
            return SK_E_IO;
        }
        uint32_t off = 0;
        while (off + 8u <= lim) {
            uint32_t eino = rd32(buf + off);
            uint16_t rec = rd16(buf + off + 4);
            uint8_t nlen = buf[off + 6];
            if (rec < 8u || (rec & 3u) || off + rec > lim) break;
            if (eino != 0 && nlen > 0) {
                const uint8_t *nm = buf + off + 8;
                int dot = (nlen == 1 && nm[0] == '.');
                int dotdot = (nlen == 2 && nm[0] == '.' && nm[1] == '.');
                if (!dot && !dotdot) {
                    sf_free(buf);
                    return SK_E_NOTEMPTY;
                }
            }
            off += rec;
        }
    }
    sf_free(buf);
    return SK_E_OK;
}


int dir_set_dotdot(SkyExt4Mount *mp, uint32_t dir_ino, SkyInode *dir,
                          uint32_t new_parent)
{
    uint64_t phys = 0;
    int unw = 0;
    int mr = map_logical(mp, dir->flags, dir->block, 0, &phys, &unw,
                         inode_block_seed(mp, dir_ino, dir->generation));
    if (mr < 0) return -mr;
    if (mr != 0 || !phys || unw) return SK_E_IO;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    if (mb_read(mp, phys, 1, buf)) { sf_free(buf); return SK_E_IO; }
    if (dir_block_verify(mp, buf, dir_ino, dir->generation)) {
        sf_free(buf);
        return SK_E_IO;
    }
    if (rd16(buf + 4) < 12u) { sf_free(buf); return SK_E_IO; }
    uint32_t e2 = rd32(buf + 12);
    uint16_t r2 = rd16(buf + 16);
    uint8_t n2 = buf[18];
    if (e2 != 0 && r2 >= 12u && n2 == 2 && buf[20] == '.' &&
        buf[21] == '.') {
        wr32(buf + 12, new_parent);
    } else {
        wr32(buf + 12, new_parent);
    }
    dir_block_seal(mp, buf, dir_ino, dir->generation);
    int rc = mb_write(mp, phys, 1, buf);
    sf_free(buf);
    return rc;
}


int dir_contains_ancestor(SkyExt4Mount *mp, uint32_t old_dir_ino,
                                 uint32_t start_parent_ino)
{
    uint32_t cur = start_parent_ino;
    for (int depth = 0; depth < 1024; depth++) {
        if (cur == old_dir_ino) return 1;
        if (cur == 2) return 0;
        SkyInode ci;
        if (inode_read(mp, cur, &ci)) return 0;
        if (!inode_is_dir(&ci)) return 0;
        uint32_t up = 0;
        uint8_t ft = 0;
        if (dir_lookup(mp, cur, &ci, "..", 2, &up, &ft)) return 0;
        if (up == cur || up == 0) return 0;
        cur = up;
    }
    return 0;
}


int dir_unlink_orphan(SkyExt4Mount *mp, uint32_t ino, SkyInode *in,
                             int free_dir_always)
{
    if (inode_is_dir(in)) {
        inode_release_data(mp, ino, in);
        SkyInode z;
        sf_memset(&z, 0, sizeof(z));
        inode_write(mp, ino, &z, true);
        free_inode(mp, ino);
        uint32_t g = (uint32_t)((ino - 1u) / mp->inodes_per_group);
        uint32_t ud = gd_used_dirs(mp, g);
        if (ud > 0) {
            gd_set_used_dirs(mp, g, ud - 1u);
            sync_gdt(mp);
        }
        in->links = 0;
        in->size = 0;
        return SK_E_OK;
    }
    if (free_dir_always) return SK_E_OK;
    uint16_t links = in->links;
    if (links > 1) {
        in->links = (uint16_t)(links - 1u);
        in->ctime = ext4_now();
        return inode_write(mp, ino, in, false);
    }
    int rc = inode_release_data(mp, ino, in);
    if (rc) return rc;
    SkyInode z;
    sf_memset(&z, 0, sizeof(z));
    inode_write(mp, ino, &z, true);
    free_inode(mp, ino);
    in->links = 0;
    in->size = 0;
    return SK_E_OK;
}


int skyext4_dir_open(SkyExt4Dir *dir, const char *path)
{
    if (!dir || !path) return SK_E_INVAL;
    sf_memset(dir, 0, sizeof(*dir));
    SkyExt4Mount *mp = find_mount_path(path, nullptr);
    if (!mp) return SK_E_INVAL;
    uint32_t ino = 0;
    SkyInode in;
    const char *rel = nullptr;
    find_mount_path(path, &rel);
    int rc = resolve_rel(mp, rel, &ino, &in);
    if (rc) return rc;
    if ((in.mode & S_IFMT) != S_IFDIR) return SK_E_NOTDIR;
    file_fill_from_inode(&dir->f, mp, ino, &in, O_RDONLY);
    dir->f.file_type = SKY_EXT4_DE_DIR;
    dir->next_off = 0;
    return SK_E_OK;
}


const SkyExt4DirEntry *skyext4_dir_next(SkyExt4Dir *dir)
{
    if (!dir || !dir->f.mp) return nullptr;
    SkyExt4Mount *mp = dir->f.mp;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return nullptr;
    uint32_t block_seed = inode_block_seed(mp, dir->f.inode,
                                           dir->f.inode_generation);
    uint32_t lim = dir_block_limit(mp);
    while (dir->next_off < dir->f.fsize) {
        uint64_t bi = dir->next_off / mp->block_size;
        uint32_t off = (uint32_t)(dir->next_off % mp->block_size);
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, dir->f.inode_flags, dir->f.root, bi, &phys,
                             &unw, block_seed);
        if (mr < 0) break;
        if (mr != 0 || phys == 0 || unw) {
            dir->next_off = (bi + 1u) * mp->block_size;
            continue;
        }
        if (mb_read(mp, phys, 1, buf)) break;
        if (dir_block_verify(mp, buf, dir->f.inode,
                             dir->f.inode_generation) != SK_E_OK)
            break;
        bool progressed = false;
        while (off + 8u <= lim) {
            uint32_t eino = rd32(buf + off);
            uint16_t rec = rd16(buf + off + 4);
            uint8_t nlen = buf[off + 6];
            uint8_t ftype = buf[off + 7];
            if (rec < 8u || (rec & 3u) || off + rec > lim)
                break;
            progressed = true;
            uint32_t eoff = off;
            dir->next_off = bi * mp->block_size + off + rec;
            off += rec;
            if (eino == 0 || nlen == 0) continue;
            sf_memset(&dir->de, 0, sizeof(dir->de));
            dir->de.inode = eino;
            dir->de.entry_length = rec;
            dir->de.name_length = nlen;
            dir->de.inode_type = dir_entry_type_from_disk(mp, ftype, eino);
            sf_memcpy(dir->de.name, buf + eoff + 8, nlen);
            dir->de.name[nlen] = '\0';
            sf_free(buf);
            return &dir->de;
        }
        if (!progressed || dir->next_off < bi * mp->block_size ||
            dir->next_off >= bi * mp->block_size + lim) {
            dir->next_off = (bi + 1u) * mp->block_size;
        }
    }
    sf_free(buf);
    return nullptr;
}


int skyext4_dir_close(SkyExt4Dir *dir)
{
    if (!dir) return SK_E_INVAL;
    dir->f.mp = nullptr;
    return SK_E_OK;
}
