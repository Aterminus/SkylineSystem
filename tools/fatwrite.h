/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef FATWRITE_H
#define FATWRITE_H
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>

struct fat_dir_rec {
    char path[128];
    uint32_t cluster;
    uint64_t start_off;
    uint32_t cap;
    uint32_t next;
};

struct fat_writer {
    FILE *fp;
    uint64_t base_off;
    uint32_t total_sectors;
    uint32_t spc;
    uint32_t reserved;
    uint32_t num_fats;
    uint32_t root_entries;
    uint32_t fat_size;
    uint32_t root_dir_sectors;
    uint32_t data_start;
    uint32_t cluster_count;
    int fat_bits;
    uint32_t root_cluster;
    uint32_t cluster_size;
    uint8_t *fat_buf;
    uint32_t next_cluster;
    struct fat_dir_rec dirs[32];
    int dir_count;
    uint32_t alloc_count;
};

static void fw_wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void fw_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void fw_fat_set(struct fat_writer *fw, uint32_t cluster, uint32_t val) {
    uint8_t *b = fw->fat_buf;
    if (fw->fat_bits == 12) {
        uint32_t off = cluster + (cluster / 2);
        if (cluster & 1) {
            b[off] = (uint8_t)((b[off] & 0x0F) | ((val & 0x0F) << 4));
            b[off + 1] = (uint8_t)((val >> 4) & 0xFF);
        } else {
            b[off] = (uint8_t)(val & 0xFF);
            b[off + 1] = (uint8_t)((b[off + 1] & 0xF0) | ((val >> 8) & 0x0F));
        }
    } else if (fw->fat_bits == 16) {
        fw_wr16(b + cluster * 2, (uint16_t)val);
    } else {
        fw_wr32(b + cluster * 4, val & 0x0FFFFFFFu);
    }
}

static uint32_t fw_eoc(const struct fat_writer *fw) {
    if (fw->fat_bits == 12) return 0xFFF;
    if (fw->fat_bits == 16) return 0xFFFF;
    return 0x0FFFFFFF;
}

static uint32_t fw_alloc_cluster(struct fat_writer *fw) {
    if (fw->next_cluster >= fw->cluster_count + 2) return 0;
    uint32_t c = fw->next_cluster++;
    fw->alloc_count++;
    fw_fat_set(fw, c, fw_eoc(fw));
    return c;
}

static void fw_upper(char *dst, const char *src, size_t cap) {
    size_t i = 0;
    for (; src[i] && i + 1 < cap; i++) dst[i] = (char)toupper((unsigned char)src[i]);
    dst[i] = 0;
}

static void fw_norm_path(const char *in, char *out, size_t cap) {
    while (*in == '/' || *in == '\\') in++;
    char tmp[256];
    fw_upper(tmp, in, sizeof(tmp));
    size_t n = strlen(tmp);
    while (n > 0 && (tmp[n - 1] == '/' || tmp[n - 1] == '\\')) tmp[--n] = 0;
    snprintf(out, cap, "%s", tmp);
}

static uint64_t fw_cluster_off(const struct fat_writer *fw, uint32_t cluster) {
    return fw->base_off + (uint64_t)fw->data_start * 512ULL +
           (uint64_t)(cluster - 2) * fw->cluster_size;
}

static int fw_write_dir_entry(struct fat_writer *fw, struct fat_dir_rec *dir,
                              const char *name83, uint8_t attr,
                              uint32_t cluster, uint32_t size) {
    if (dir->next >= dir->cap) return -1;
    uint8_t ent[32];
    memset(ent, 0, sizeof(ent));
    memcpy(ent, name83, 11);
    ent[11] = attr;
    fw_wr16(ent + 20, (uint16_t)(cluster >> 16));
    fw_wr16(ent + 26, (uint16_t)(cluster & 0xFFFF));
    fw_wr32(ent + 28, size);
    uint64_t off = dir->start_off + (uint64_t)dir->next * 32;
    if (fseek(fw->fp, (long)off, SEEK_SET) != 0) return -1;
    if (fwrite(ent, 1, 32, fw->fp) != 32) return -1;
    dir->next++;
    return 0;
}

static int fw_make_83(const char *name, char out[11]) {
    char up[64];
    fw_upper(up, name, sizeof(up));
    char base[16], ext[8];
    memset(base, 0, sizeof(base)); memset(ext, 0, sizeof(ext));
    const char *dot = strchr(up, '.');
    if (dot) {
        size_t bl = (size_t)(dot - up);
        if (bl == 0 || bl > 8 || strlen(dot + 1) > 3) return -1;
        memcpy(base, up, bl);
        memcpy(ext, dot + 1, strlen(dot + 1));
    } else {
        if (strlen(up) == 0 || strlen(up) > 8) return -1;
        memcpy(base, up, strlen(up));
    }
    memset(out, ' ', 11);
    for (size_t i = 0; base[i]; i++) {
        if (base[i] == ' ' || base[i] == '.' || base[i] == '/' || base[i] == '\\') return -1;
        out[i] = base[i];
    }
    for (size_t i = 0; ext[i]; i++) {
        if (ext[i] == ' ' || ext[i] == '.' || ext[i] == ' ' || ext[i] == '/') return -1;
        out[8 + i] = ext[i];
    }
    return 0;
}

static int fw_find_dir(const struct fat_writer *fw, const char *path) {
    for (int i = 0; i < fw->dir_count; i++) {
        if (strcmp(fw->dirs[i].path, path) == 0) return i;
    }
    return -1;
}

static int fw_mkdir(struct fat_writer *fw, const char *path) {
    char norm[128];
    fw_norm_path(path, norm, sizeof(norm));
    if (!norm[0]) return 0;
    int idx = fw_find_dir(fw, norm);
    if (idx >= 0) return idx;

    char parent[128], leaf[64];
    char *slash = strrchr(norm, '/');
    if (slash) {
        size_t pl = (size_t)(slash - norm);
        if (pl >= sizeof(parent)) return -1;
        memcpy(parent, norm, pl); parent[pl] = 0;
        snprintf(leaf, sizeof(leaf), "%s", slash + 1);
    } else {
        parent[0] = 0;
        snprintf(leaf, sizeof(leaf), "%s", norm);
    }
    int pidx = fw_mkdir(fw, parent);
    if (pidx < 0) return -1;

    char name83[11];
    if (fw_make_83(leaf, name83) != 0) {
        fprintf(stderr, "fatwrite: name not 8.3: %s\n", leaf);
        return -1;
    }
    uint32_t cl = fw_alloc_cluster(fw);
    if (!cl) return -1;
    /* zero the new directory cluster */
    uint8_t *zeros = calloc(1, fw->cluster_size);
    if (!zeros) return -1;
    if (fseek(fw->fp, (long)fw_cluster_off(fw, cl), SEEK_SET) != 0 ||
        fwrite(zeros, 1, fw->cluster_size, fw->fp) != fw->cluster_size) {
        free(zeros); return -1;
    }
    free(zeros);
    if (fw_write_dir_entry(fw, &fw->dirs[pidx], name83, 0x10, cl, 0) != 0) return -1;
    if (fw->dir_count >= 32) return -1;
    struct fat_dir_rec *d = &fw->dirs[fw->dir_count];
    memset(d, 0, sizeof(*d));
    snprintf(d->path, sizeof(d->path), "%s", norm);
    d->cluster = cl;
    d->start_off = fw_cluster_off(fw, cl);
    d->cap = fw->cluster_size / 32;
    d->next = 0;
    int newidx = fw->dir_count++;
    return newidx;
}

static int fw_add_file_mem(struct fat_writer *fw, const char *dest, const uint8_t *data, uint32_t size) {
    char norm[128];
    fw_norm_path(dest, norm, sizeof(norm));
    char parent[128], leaf[64];
    char *slash = strrchr(norm, '/');
    if (slash) {
        size_t pl = (size_t)(slash - norm);
        if (pl >= sizeof(parent)) return -1;
        memcpy(parent, norm, pl); parent[pl] = 0;
        snprintf(leaf, sizeof(leaf), "%s", slash + 1);
    } else {
        parent[0] = 0; snprintf(leaf, sizeof(leaf), "%s", norm);
    }
    int pidx = fw_mkdir(fw, parent);
    if (pidx < 0) return -1;
    char name83[11];
    if (fw_make_83(leaf, name83) != 0) {
        fprintf(stderr, "fatwrite: name not 8.3: %s\n", leaf);
        return -1;
    }
    uint32_t first = 0, prev = 0;
    uint64_t written = 0;
    uint8_t *pad = calloc(1, fw->cluster_size);
    if (!pad) return -1;
    while (written < size) {
        uint32_t cl = fw_alloc_cluster(fw);
        if (!cl) { free(pad); return -1; }
        if (!first) first = cl;
        if (prev) fw_fat_set(fw, prev, cl);
        prev = cl;
        uint32_t chunk = (uint32_t)(size - written);
        if (chunk > fw->cluster_size) chunk = fw->cluster_size;
        if (fseek(fw->fp, (long)fw_cluster_off(fw, cl), SEEK_SET) != 0) { free(pad); return -1; }
        if (chunk && fwrite(data + written, 1, chunk, fw->fp) != chunk) { free(pad); return -1; }
        if (chunk < fw->cluster_size &&
            fwrite(pad, 1, fw->cluster_size - chunk, fw->fp) != fw->cluster_size - chunk) {
            free(pad); return -1;
        }
        written += chunk;
    }
    free(pad);
    if (prev) fw_fat_set(fw, prev, fw_eoc(fw));
    if (fw_write_dir_entry(fw, &fw->dirs[pidx], name83, 0x20, first, size) != 0) return -1;
    return 0;
}

static int fw_add_file(struct fat_writer *fw, const char *dest, const char *srcpath) {
    FILE *f = fopen(srcpath, "rb");
    if (!f) { fprintf(stderr, "fatwrite: cannot open %s\n", srcpath); return -1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return -1; }
    uint8_t *buf = malloc(sz > 0 ? (size_t)sz : 1);
    if (!buf) { fclose(f); return -1; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return -1; }
    fclose(f);
    int r = fw_add_file_mem(fw, dest, buf, (uint32_t)sz);
    free(buf);
    return r;
}

static int fw_finish(struct fat_writer *fw) {
    /* write FAT copies */
    for (uint32_t i = 0; i < fw->num_fats; i++) {
        uint64_t off = fw->base_off + (uint64_t)(fw->reserved + i * fw->fat_size) * 512ULL;
        if (fseek(fw->fp, (long)off, SEEK_SET) != 0) return -1;
        if (fwrite(fw->fat_buf, 1, (size_t)fw->fat_size * 512, fw->fp) != (size_t)fw->fat_size * 512)
            return -1;
    }
    if (fw->fat_bits == 32) {
        uint8_t fsi[512];
        memset(fsi, 0, sizeof(fsi));
        fw_wr32(fsi + 0, 0x41615252u);
        fw_wr32(fsi + 484, 0x61417272u);
        fw_wr32(fsi + 488, fw->cluster_count - fw->alloc_count);
        fw_wr32(fsi + 492, fw->next_cluster);
        fw_wr32(fsi + 508, 0xAA550000u);
        if (fseek(fw->fp, (long)(fw->base_off + 512), SEEK_SET) != 0) return -1;
        if (fwrite(fsi, 1, 512, fw->fp) != 512) return -1;
        if (fseek(fw->fp, (long)(fw->base_off + 7 * 512), SEEK_SET) != 0) return -1;
        if (fwrite(fsi, 1, 512, fw->fp) != 512) return -1;
    }
    fflush(fw->fp);
    free(fw->fat_buf);
    fw->fat_buf = NULL;
    return 0;
}

static int fw_init(struct fat_writer *fw, FILE *fp, uint64_t base_off,
                   uint32_t total_sectors, int fat_bits) {
    memset(fw, 0, sizeof(*fw));
    fw->fp = fp; fw->base_off = base_off; fw->total_sectors = total_sectors;
    fw->fat_bits = fat_bits;
    if (fat_bits == 12) { fw->spc = 2; fw->reserved = 1; fw->root_entries = 224; }
    else if (fat_bits == 16) { fw->spc = 1; fw->reserved = 1; fw->root_entries = 512; }
    else { fw->spc = 1; fw->reserved = 32; fw->root_entries = 0; fw->root_cluster = 2; }
    fw->num_fats = 2;
    fw->cluster_size = fw->spc * 512;
    fw->root_dir_sectors = ((fw->root_entries * 32) + 511) / 512;
    uint32_t fatsz = 1;
    uint32_t clusters = 0;
    for (int it = 0; it < 64; it++) {
        uint32_t ds = fw->reserved + fw->num_fats * fatsz + fw->root_dir_sectors;
        if (ds >= total_sectors) return -1;
        clusters = (total_sectors - ds) / fw->spc;
        uint64_t need_bytes;
        if (fat_bits == 12) need_bytes = ((uint64_t)(clusters + 2) * 3 + 1) / 2;
        else if (fat_bits == 16) need_bytes = (uint64_t)(clusters + 2) * 2;
        else need_bytes = (uint64_t)(clusters + 2) * 4;
        uint32_t need_sec = (uint32_t)((need_bytes + 511) / 512);
        if (need_sec <= fatsz) break;
        fatsz = need_sec;
    }
    fw->fat_size = fatsz;
    fw->data_start = fw->reserved + fw->num_fats * fatsz + fw->root_dir_sectors;
    if (fw->data_start >= total_sectors) return -1;
    fw->cluster_count = (total_sectors - fw->data_start) / fw->spc;
    if (fat_bits == 12 && fw->cluster_count >= 4085) {
        fprintf(stderr, "fatwrite: FAT12 cluster count too high (%u)\n", fw->cluster_count);
        return -1;
    }
    if (fat_bits == 16 && (fw->cluster_count < 4085 || fw->cluster_count >= 65525)) return -1;
    if (fat_bits == 32 && fw->cluster_count < 65525) return -1;

    fw->fat_buf = calloc(1, (size_t)fw->fat_size * 512);
    if (!fw->fat_buf) return -1;
    if (fat_bits == 12) { fw_fat_set(fw, 0, 0xFF8); fw_fat_set(fw, 1, 0xFFF); }
    else if (fat_bits == 16) { fw_fat_set(fw, 0, 0xFFF8); fw_fat_set(fw, 1, 0xFFFF); }
    else { fw_fat_set(fw, 0, 0x0FFFFFF8); fw_fat_set(fw, 1, 0x0FFFFFFF); fw_fat_set(fw, 2, 0x0FFFFFFF); }
    fw->next_cluster = (fat_bits == 32) ? 3 : 2;

    uint8_t bs[512];
    memset(bs, 0, sizeof(bs));
    bs[0] = 0xEB; bs[1] = 0x3C; bs[2] = 0x90;
    memcpy(bs + 3, "SKYFAT  ", 8);
    fw_wr16(bs + 11, 512);
    bs[13] = (uint8_t)fw->spc;
    fw_wr16(bs + 14, (uint16_t)fw->reserved);
    bs[16] = (uint8_t)fw->num_fats;
    fw_wr16(bs + 17, (uint16_t)fw->root_entries);
    if (fat_bits == 32) {
        fw_wr16(bs + 19, 0);
        bs[21] = 0xF8;
        fw_wr16(bs + 22, 0);
        fw_wr32(bs + 32, total_sectors);
        fw_wr32(bs + 36, fatsz);
        fw_wr16(bs + 40, 0);
        fw_wr16(bs + 42, 0);
        fw_wr32(bs + 44, 2);
        fw_wr16(bs + 48, 1);
        fw_wr16(bs + 50, 6);
        bs[64] = 0x80;
        bs[66] = 0x29;
        fw_wr32(bs + 67, 0x534B5931u);
        memcpy(bs + 71, "SKYLINE    ", 11);
        memcpy(bs + 82, "FAT32   ", 8);
    } else {
        if (total_sectors < 65536) fw_wr16(bs + 19, (uint16_t)total_sectors);
        else fw_wr16(bs + 19, 0);
        bs[21] = 0xF8;
        fw_wr16(bs + 22, (uint16_t)fatsz);
        fw_wr32(bs + 32, total_sectors >= 65536 ? total_sectors : 0);
        bs[36] = 0x80;
        bs[38] = 0x29;
        fw_wr32(bs + 39, 0x534B5931u);
        memcpy(bs + 43, "SKYLINE    ", 11);
        memcpy(bs + 54, fat_bits == 12 ? "FAT12   " : "FAT16   ", 8);
    }
    bs[510] = 0x55; bs[511] = 0xAA;
    if (fseek(fp, (long)base_off, SEEK_SET) != 0 || fwrite(bs, 1, 512, fp) != 512) return -1;
    if (fat_bits == 32) {
        if (fseek(fp, (long)(base_off + 6 * 512), SEEK_SET) != 0 || fwrite(bs, 1, 512, fp) != 512) return -1;
    }
    struct fat_dir_rec *root = &fw->dirs[0];
    memset(root, 0, sizeof(*root));
    root->path[0] = 0;
    root->cluster = fw->root_cluster;
    if (fat_bits == 32) {
        root->start_off = fw_cluster_off(fw, fw->root_cluster);
        root->cap = fw->cluster_size / 32;
    } else {
        root->start_off = base_off + (uint64_t)(fw->reserved + fw->num_fats * fatsz) * 512ULL;
        root->cap = fw->root_entries;
    }
    root->next = 0;
    fw->dir_count = 1;
    return 0;
}

#endif
