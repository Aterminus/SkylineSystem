/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include "boot.h"

struct blk_dev g_blk_devs[MAX_BLOCK_DEVS];
int g_blk_dev_count = 0;

static uint8_t blk_bounce[32768] __attribute__((aligned(4096)));

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

int blk_read_bytes(struct blk_dev *dev, uint64_t byte_off, uint32_t len, void *dst) {
    uint32_t bs = dev->block_size;
    if (bs == 0) return -1;
    uint8_t *out = (uint8_t *)dst;
    while (len) {
        uint64_t block = byte_off / bs;
        uint32_t in_block = (uint32_t)(byte_off % bs);
        uint32_t blocks, chunk;
        if (in_block == 0) {
            blocks = len / bs;
            if (blocks == 0) blocks = 1;
            uint32_t maxb = (uint32_t)(sizeof(blk_bounce) / bs);
            if (blocks > maxb) blocks = maxb;
            chunk = blocks * bs;
            if (chunk > len) {
                chunk = len;
                blocks = (chunk + bs - 1) / bs;
            }
        } else {
            blocks = 1;
            chunk = bs - in_block;
            if (chunk > len) chunk = len;
        }
        if (block + blocks > dev->block_count) return -1;
        if (platform_read_blocks(dev, block, blocks, blk_bounce) != 0) return -1;
        memcpy(out, blk_bounce + in_block, chunk);
        out += chunk;
        byte_off += chunk;
        len -= chunk;
    }
    return 0;
}

/* ============================ FAT12/16/32 ============================ */
static uint32_t fat_cluster_size(const struct fat_vol *f) {
    return f->bytes_per_sector * f->sectors_per_cluster;
}

static uint64_t fat_cluster_byte_off(const struct fat_vol *f, uint32_t cluster) {
    uint64_t sec = (uint64_t)f->data_start_sector + (uint64_t)(cluster - 2) * f->sectors_per_cluster;
    return f->part_offset + sec * f->bytes_per_sector;
}

static uint32_t fat_get_entry(const struct fs_vol *vol, uint32_t cluster) {
    const struct fat_vol *f = &vol->u.fat;
    uint64_t fat_start = f->part_offset + (uint64_t)f->reserved_sectors * f->bytes_per_sector;
    uint8_t tmp[8];
    if (cluster < 2) return 0x0FFFFFFF;
    if (f->fat_bits == 12) {
        uint32_t off = cluster + (cluster / 2);
        if (blk_read_bytes(vol->dev, fat_start + off, 2, tmp) != 0) return 0x0FFFFFFF;
        uint16_t v = rd16(tmp);
        return (cluster & 1) ? (v >> 4) : (v & 0xFFF);
    } else if (f->fat_bits == 16) {
        uint32_t off = cluster * 2;
        if (blk_read_bytes(vol->dev, fat_start + off, 2, tmp) != 0) return 0x0FFFFFFF;
        return rd16(tmp);
    } else {
        uint32_t off = cluster * 4;
        if (blk_read_bytes(vol->dev, fat_start + off, 4, tmp) != 0) return 0x0FFFFFFF;
        return rd32(tmp) & 0x0FFFFFFF;
    }
}

static int fat_is_eoc(const struct fat_vol *f, uint32_t c) {
    if (f->fat_bits == 12) return c >= 0xFF8;
    if (f->fat_bits == 16) return c >= 0xFFF8;
    return c >= 0x0FFFFFF8 || c == 0x0FFFFFFF;
}

static int fat_mount_at(struct fs_vol *vol, struct blk_dev *dev,
                        uint64_t part_off, uint64_t part_size) {
    uint8_t bs[512];
    if (blk_read_bytes(dev, part_off, sizeof(bs), bs) != 0) return -1;
    if (bs[510] != 0x55 || bs[511] != 0xAA) return -1;
    uint32_t bps = rd16(bs + 11);
    uint32_t spc = bs[13];
    uint32_t reserved = rd16(bs + 14);
    uint32_t nfats = bs[16];
    uint32_t root_entries = rd16(bs + 17);
    uint32_t total16 = rd16(bs + 19);
    uint32_t fatsz16 = rd16(bs + 22);
    uint32_t total32 = rd32(bs + 32);
    uint32_t fatsz32 = rd32(bs + 36);
    if (bps < 512 || bps > 4096 || (bps & (bps - 1)) || spc == 0 || (spc & (spc - 1))) return -1;
    if (reserved == 0 || nfats == 0) return -1;
    uint32_t fatsz = fatsz16 ? fatsz16 : fatsz32;
    uint32_t total = total16 ? total16 : total32;
    if (!fatsz || !total) return -1;
    uint32_t root_dir_sectors = ((root_entries * 32) + bps - 1) / bps;
    uint64_t data_start = (uint64_t)reserved + (uint64_t)nfats * fatsz + root_dir_sectors;
    if (data_start >= total) return -1;
    uint32_t clusters = (uint32_t)((total - data_start) / spc);
    if (clusters == 0) return -1;
    int bits;
    if (clusters < 4085) bits = 12;
    else if (clusters < 65525) bits = 16;
    else bits = 32;
    if (bits == 32 && fatsz16 != 0) bits = 16;
    if (bits == 32 && root_entries != 0) return -1;
    uint32_t root_cluster = (bits == 32) ? rd32(bs + 44) : 0;
    if (bits == 32 && (root_cluster < 2 || root_cluster >= clusters + 2)) return -1;
    memset(&vol->u.fat, 0, sizeof(vol->u.fat));
    struct fat_vol *f = &vol->u.fat;
    f->bytes_per_sector = bps;
    f->sectors_per_cluster = spc;
    f->reserved_sectors = reserved;
    f->num_fats = nfats;
    f->root_entry_count = root_entries;
    f->total_sectors = total;
    f->fat_size = fatsz;
    f->root_cluster = root_cluster;
    f->root_dir_sectors = root_dir_sectors;
    f->data_start_sector = (uint32_t)data_start;
    f->cluster_count = clusters;
    f->fat_bits = bits;
    f->part_offset = part_off;
    (void)part_size;
    vol->dev = dev;
    vol->type = FS_FAT;
    return 0;
}

struct fat_dir_pos {
    uint32_t cluster;        /* 0 = fixed root dir */
    uint32_t index;          /* entry index within current cluster/root */
    uint32_t cluster_size;
    uint32_t root_off;
};

static int fat_dir_first(const struct fs_vol *vol, uint32_t dir_cluster,
                         struct fat_dir_pos *pos) {
    const struct fat_vol *f = &vol->u.fat;
    memset(pos, 0, sizeof(*pos));
    pos->cluster_size = fat_cluster_size(f);
    if (f->fat_bits != 32 && dir_cluster == 0) {
        pos->cluster = 0;
        pos->root_off = (f->reserved_sectors + f->num_fats * f->fat_size) * f->bytes_per_sector;
        return 0;
    }
    pos->cluster = dir_cluster;
    return (dir_cluster >= 2) ? 0 : -1;
}

/* Returns 1 with raw 32-byte entry in ent, 0 at end, -1 on error. */
static int fat_dir_next(const struct fs_vol *vol, struct fat_dir_pos *pos, uint8_t ent[32]) {
    const struct fat_vol *f = &vol->u.fat;
    uint32_t nent;
    if (pos->cluster == 0) {
        nent = f->root_dir_sectors * f->bytes_per_sector / 32;
        if (pos->index >= nent) return 0;
        uint64_t off = f->part_offset + pos->root_off + (uint64_t)pos->index * 32;
        if (blk_read_bytes(vol->dev, off, 32, ent) != 0) return -1;
        pos->index++;
        return 1;
    }
    nent = pos->cluster_size / 32;
    while (pos->index >= nent) {
        uint32_t next = fat_get_entry(vol, pos->cluster);
        if (fat_is_eoc(f, next) || next < 2) return 0;
        pos->cluster = next;
        pos->index = 0;
    }
    uint64_t off = fat_cluster_byte_off(f, pos->cluster) + (uint64_t)pos->index * 32;
    if (blk_read_bytes(vol->dev, off, 32, ent) != 0) return -1;
    pos->index++;
    return 1;
}

static void fat_83_name(const uint8_t ent[32], char out[16]) {
    int n = 0;
    for (int i = 0; i < 8; i++) {
        char c = (char)ent[i];
        if (i == 0 && ent[i] == 0x05) c = (char)0xE5;
        if (c != ' ') out[n++] = c;
    }
    int e = 0;
    char ext[4];
    for (int i = 8; i < 11; i++) {
        if (ent[i] != ' ') ext[e++] = (char)ent[i];
    }
    if (e) {
        out[n++] = '.';
        for (int i = 0; i < e; i++) out[n++] = ext[i];
    }
    out[n] = 0;
}

static void lfn_put(uint16_t slots[20][13], const uint8_t ent[32]) {
    int seq = ent[0] & 0x1F;
    if (seq < 1 || seq > 20) return;
    int idx = (seq - 1);
    const int offs[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    for (int i = 0; i < 13; i++) {
        slots[idx][i] = rd16(ent + offs[i]);
    }
}

static void lfn_build(uint16_t slots[20][13], int max_seq, char *out, int outsz) {
    int n = 0;
    for (int s = 0; s < max_seq && n < outsz - 1; s++) {
        for (int i = 0; i < 13 && n < outsz - 1; i++) {
            uint16_t ch = slots[s][i];
            if (ch == 0x0000 || ch == 0xFFFF) { out[n] = 0; return; }
            out[n++] = (ch < 0x80) ? (char)ch : '?';
        }
    }
    out[n] = 0;
}

/* Find a path component inside a FAT directory.
 * Returns 0 if found (fills ent_out, is_dir, cluster, size), -1 if not found. */
static int fat_find_in_dir(const struct fs_vol *vol, uint32_t dir_cluster,
                           const char *name, uint8_t ent_out[32],
                           int *is_dir, uint32_t *cluster, uint32_t *size) {
    struct fat_dir_pos pos;
    if (fat_dir_first(vol, dir_cluster, &pos) != 0) return -1;
    uint16_t lfn[20][13];
    int lfn_max = 0;
    int have_lfn = 0;
    char lfn_name[260];
    uint8_t ent[32];
    int r;
    while ((r = fat_dir_next(vol, &pos, ent)) > 0) {
        if (ent[0] == 0x00) break;
        if (ent[0] == 0xE5) { have_lfn = 0; lfn_max = 0; continue; }
        uint8_t attr = ent[11];
        if (attr == 0x0F) {
            int seq = ent[0] & 0x1F;
            if (ent[0] & 0x40) { memset(lfn, 0, sizeof(lfn)); lfn_max = 0; }
            lfn_put(lfn, ent);
            if (seq > lfn_max) lfn_max = seq;
            have_lfn = 1;
            continue;
        }
        if (attr & 0x08) { have_lfn = 0; lfn_max = 0; continue; }
        char short_name[16];
        fat_83_name(ent, short_name);
        int match = (strcasecmp(short_name, name) == 0);
        if (!match && have_lfn && lfn_max > 0) {
            lfn_build(lfn, lfn_max, lfn_name, sizeof(lfn_name));
            match = (strcasecmp(lfn_name, name) == 0);
        }
        have_lfn = 0; lfn_max = 0;
        if (!match) continue;
        *is_dir = (attr & 0x10) ? 1 : 0;
        *cluster = ((uint32_t)rd16(ent + 20) << 16) | rd16(ent + 26);
        *size = rd32(ent + 28);
        memcpy(ent_out, ent, 32);
        return 0;
    }
    return -1;
}

static int fat_open(struct fs_vol *vol, const char *path, struct fs_file *out) {
    const struct fat_vol *f = &vol->u.fat;
    uint32_t dir_cluster = (f->fat_bits == 32) ? f->root_cluster : 0;
    char comp[64];
    const char *p = path;
    while (*p == '/' || *p == '\\') p++;
    int first = 1;
    for (;;) {
        int n = 0;
        while (*p && *p != '/' && *p != '\\' && n < 63) comp[n++] = *p++;
        comp[n] = 0;
        if (n == 0) return -1;
        while (*p == '/' || *p == '\\') p++;
        int last = (*p == 0);
        uint8_t ent[32];
        int is_dir = 0;
        uint32_t cluster = 0, size = 0;
        if (fat_find_in_dir(vol, dir_cluster, comp, ent, &is_dir, &cluster, &size) != 0)
            return -1;
        if (last) {
            out->vol = vol;
            out->size = is_dir ? 0 : size;
            out->fat_first_cluster = cluster;
            out->iso_extent = 0;
            out->is_dir = is_dir;
            return 0;
        }
        if (!is_dir) return -1;
        dir_cluster = cluster;
        first = 0;
    }
    (void)first;
}

static int fat_read_at(struct fs_file *file, uint64_t offset, uint32_t len, void *buf) {
    struct fs_vol *vol = file->vol;
    const struct fat_vol *f = &vol->u.fat;
    if (file->is_dir || offset >= file->size) return 0;
    if (offset + len > file->size) len = (uint32_t)(file->size - offset);
    uint32_t csize = fat_cluster_size(f);
    uint32_t cluster = file->fat_first_cluster;
    uint64_t skip = offset / csize;
    while (skip && cluster >= 2 && !fat_is_eoc(f, cluster)) {
        cluster = fat_get_entry(vol, cluster);
        skip--;
    }
    if (cluster < 2 || fat_is_eoc(f, cluster)) return -1;
    uint32_t within = (uint32_t)(offset % csize);
    uint8_t *out = (uint8_t *)buf;
    while (len) {
        uint32_t chunk = csize - within;
        if (chunk > len) chunk = len;
        uint64_t off = fat_cluster_byte_off(f, cluster) + within;
        if (blk_read_bytes(vol->dev, off, chunk, out) != 0) return -1;
        out += chunk;
        len -= chunk;
        within = 0;
        if (!len) break;
        uint32_t next = fat_get_entry(vol, cluster);
        if (fat_is_eoc(f, next) || next < 2) break;
        cluster = next;
    }
    return 0;
}

/* ============================ ISO9660 ============================ */
static int iso_find_in_dir(const struct fs_vol *vol, uint32_t dir_extent, uint32_t dir_size,
                           const char *name, uint32_t *extent_out, uint32_t *size_out,
                           int *is_dir_out) {
    uint8_t sec[2048];
    for (uint32_t off = 0; off < dir_size; off += 2048) {
        uint32_t to_read = dir_size - off;
        if (to_read > 2048) to_read = 2048;
        if (blk_read_bytes(vol->dev, (uint64_t)dir_extent * 2048 + off, to_read, sec) != 0) return -1;
        uint32_t p = 0;
        while (p + 33 <= to_read) {
            uint8_t rlen = sec[p];
            if (rlen == 0) break;
            if (p + rlen > to_read) break;
            const uint8_t *rec = sec + p;
            uint8_t nlen = rec[32];
            if (nlen >= 1 && !(nlen == 1 && (rec[33] == 0 || rec[33] == 1))) {
                char iso_name[64];
                int n = nlen < 63 ? nlen : 63;
                int i = 0;
                for (; i < n; i++) {
                    char c = (char)rec[33 + i];
                    if (c == ';') break;
                    iso_name[i] = c;
                }
                if (i > 0 && iso_name[i - 1] == '.') i--;
                iso_name[i] = 0;
                if (strcasecmp(iso_name, name) == 0) {
                    *extent_out = rd32(rec + 2);
                    *size_out = rd32(rec + 10);
                    *is_dir_out = (rec[25] & 0x02) ? 1 : 0;
                    return 0;
                }
            }
            p += rlen;
        }
    }
    return -1;
}

static int iso_open(struct fs_vol *vol, const char *path, struct fs_file *out) {
    const struct iso_vol *iso = &vol->u.iso;
    uint32_t dir_extent = iso->root_extent;
    uint32_t dir_size = iso->root_size;
    const char *p = path;
    while (*p == '/' || *p == '\\') p++;
    for (;;) {
        char comp[64];
        int n = 0;
        while (*p && *p != '/' && *p != '\\' && n < 63) comp[n++] = *p++;
        comp[n] = 0;
        if (n == 0) return -1;
        while (*p == '/' || *p == '\\') p++;
        int last = (*p == 0);
        uint32_t ext = 0, sz = 0; int isdir = 0;
        if (iso_find_in_dir(vol, dir_extent, dir_size, comp, &ext, &sz, &isdir) != 0)
            return -1;
        if (last) {
            out->vol = vol;
            out->size = isdir ? 0 : sz;
            out->iso_extent = ext;
            out->fat_first_cluster = 0;
            out->is_dir = isdir;
            return 0;
        }
        if (!isdir) return -1;
        dir_extent = ext;
        dir_size = sz;
    }
}

static int iso_read_at(struct fs_file *file, uint64_t offset, uint32_t len, void *buf) {
    if (file->is_dir || offset >= file->size) return 0;
    if (offset + len > file->size) len = (uint32_t)(file->size - offset);
    return blk_read_bytes(file->vol->dev, (uint64_t)file->iso_extent * 2048 + offset, len, buf);
}

/* ============================ mount / open ============================ */
static int try_fat_offsets(struct fs_vol *vol, struct blk_dev *dev) {
    uint8_t sec[512];
    if (blk_read_bytes(dev, 0, 512, sec) != 0) return -1;
    /* superfloppy only if the sector starts with a plausible x86 jump */
    if (sec[0] == 0xEB || sec[0] == 0xE9) {
        if (fat_mount_at(vol, dev, 0, dev->block_count * dev->block_size) == 0) return 0;
    }
    if (sec[510] != 0x55 || sec[511] != 0xAA) return -1;
    int is_gpt = 0;
    for (int i = 0; i < 4; i++) {
        if (sec[446 + i * 16 + 4] == 0xEE) is_gpt = 1;
    }
    if (is_gpt) {
        uint8_t hdr[512];
        if (blk_read_bytes(dev, 512, 512, hdr) != 0) return -1;
        if (memcmp(hdr, "EFI PART", 8) != 0) return -1;
        uint64_t entry_lba = rd64(hdr + 72);
        uint32_t num = rd32(hdr + 80);
        uint32_t esize = rd32(hdr + 84);
        if (num > 128) num = 128;
        if (esize < 128 || esize > 512) return -1;
        for (uint32_t i = 0; i < num; i++) {
            uint8_t ent[128];
            if (blk_read_bytes(dev, entry_lba * 512 + (uint64_t)i * esize, 128, ent) != 0) break;
            int all_zero = 1;
            for (int j = 0; j < 16; j++) if (ent[j]) { all_zero = 0; break; }
            if (all_zero) continue;
            uint64_t first = rd64(ent + 32);
            uint64_t last = rd64(ent + 40);
            if (last < first) continue;
            uint64_t off = first * 512;
            uint64_t sz = (last - first + 1) * 512;
            if (fat_mount_at(vol, dev, off, sz) == 0) return 0;
        }
        return -1;
    }
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = sec + 446 + i * 16;
        uint8_t type = e[4];
        if (type == 0) continue;
        uint32_t lba = rd32(e + 8);
        uint32_t cnt = rd32(e + 12);
        if (!lba || !cnt) continue;
        if (fat_mount_at(vol, dev, (uint64_t)lba * 512, (uint64_t)cnt * 512) == 0) return 0;
    }
    return -1;
}

int fs_mount(struct fs_vol *vol, struct blk_dev *dev) {
    memset(vol, 0, sizeof(*vol));
    /* ISO9660 primary volume descriptor at byte 32768 */
    uint8_t pvd[2048];
    if (dev->block_size >= 512 && blk_read_bytes(dev, 32768, 2048, pvd) == 0) {
        if (pvd[0] == 1 && memcmp(pvd + 1, "CD001", 5) == 0) {
            uint32_t lbs = rd16(pvd + 128); /* both-endian 16-bit logical block size */
            if (lbs == 2048) {
                vol->dev = dev;
                vol->type = FS_ISO9660;
                vol->u.iso.block_size = lbs;
                vol->u.iso.root_extent = rd32(pvd + 156 + 2);
                vol->u.iso.root_size = rd32(pvd + 156 + 10);
                vol->u.iso.part_offset = 0;
                return 0;
            }
        }
    }
    if (try_fat_offsets(vol, dev) == 0) return 0;
    vol->type = FS_NONE;
    return -1;
}

int fs_open(struct fs_vol *vol, const char *path, struct fs_file *out) {
    if (!vol || !vol->dev) return -1;
    if (vol->type == FS_ISO9660) return iso_open(vol, path, out);
    if (vol->type == FS_FAT) return fat_open(vol, path, out);
    return -1;
}

int fs_read_at(struct fs_file *f, uint64_t offset, uint32_t len, void *buf) {
    if (!f || !f->vol) return -1;
    if (f->vol->type == FS_ISO9660) return iso_read_at(f, offset, len, buf);
    if (f->vol->type == FS_FAT) return fat_read_at(f, offset, len, buf);
    return -1;
}
