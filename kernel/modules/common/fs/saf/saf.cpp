// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * 扁平 v2 SAF 归档读取器（VFS 挂载侧）。无目录树、无路径递归；按文件名经
 * FNV-1a 哈希 + 开放寻址桶表定位条目。布局契约见 res/saf/saf2.h。
 * 内核 freestanding：不引用 host 核心，字符串/内存走 klib 提供的例程。
 * ==========================================================================*/
#include <fs/saf/saf.h>
#include <mem/pmm.h>
#include <klib/klib.h>
#include <klib/str.h>

#include <stdint.h>
#include <stddef.h>

namespace SAF
{
namespace {

struct saf_image
{
    const uint8_t *base;
    size_t len;
    uint64_t file_count;
    uint64_t files_off;
    uint64_t hash_off;
    uint64_t hash_count;
    uint64_t str_off;
    uint64_t str_size;
};

static inline uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t rd_u64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static uint64_t fnv1a(const uint8_t *s, size_t len)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)s[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static bool span_ok(uint64_t off, uint64_t len, uint64_t total)
{
    return off <= total && len <= total - off;
}

static bool power_of_two(uint64_t v)
{
    return v != 0 && (v & (v - 1u)) == 0;
}

/* 取记录名字到 buf（buf 至少 S2_MAX_NAME+1）。返回是否越界。 */
static bool record_name(const saf_image *img, uint64_t rec_off, char *buf)
{
    uint32_t name_off = rd_u32(img->base + rec_off + 0);
    uint64_t abs = img->str_off + name_off;
    if (!span_ok(abs, 1u, img->len)) return false;
    uint64_t avail = img->str_off + img->str_size - abs;
    size_t i = 0;
    while (i < avail && i + 1u <= S2_MAX_NAME) {
        buf[i] = (char)img->base[abs + i];
        if (buf[i] == '\0') break;
        i++;
    }
    buf[S2_MAX_NAME] = '\0';
    return i < avail;
}

/* 按名查找记录偏移；未命中返回 UINT64_MAX。 */
static uint64_t find_record(const saf_image *img, const char *name)
{
    size_t nl = strlen(name);
    if (nl == 0 || nl > S2_MAX_NAME) return UINT64_MAX;
    uint64_t hash = fnv1a((const uint8_t *)name, nl);
    uint64_t mask = img->hash_count - 1u;
    for (uint64_t i = 0; i < img->hash_count; i++) {
        uint64_t bucket = (hash + i) & mask;
        uint32_t v = rd_u32(img->base + img->hash_off + bucket * 4u);
        if (v == 0u) return UINT64_MAX;
        uint64_t idx = v - 1u;
        uint64_t off = img->files_off + idx * S2_RECORD_SIZE;
        if (rd_u64(img->base + off + 8) != hash) continue;
        char nm[S2_MAX_NAME + 1u];
        if (!record_name(img, off, nm)) return UINT64_MAX;
        if (!strcmp(nm, name)) return off;
    }
    return UINT64_MAX;
}

static saf_image *parse_image(const void *blob)
{
    if (!blob) return nullptr;
    const uint8_t *b = (const uint8_t *)blob;

    saf_image *img = (saf_image *)PMM::Request(1);
    if (!img) return nullptr;
    _memset(img, 0, sizeof(*img));
    img->base = b;

    if (rd_u64(b + 0) != S2_MAGIC_NUMBER) return img;
    if (rd_u32(b + 8) != S2_VERSION) return img;
    if (rd_u32(b + 12) != 0u) return img;

    img->len = (size_t)rd_u64(b + 16); /* 归档总长度（头记录）。 */
    img->file_count  = rd_u64(b + 24);
    img->files_off   = rd_u64(b + 32);
    img->hash_off    = rd_u64(b + 40);
    img->hash_count  = rd_u64(b + 48);
    img->str_off     = rd_u64(b + 56);
    img->str_size    = rd_u64(b + 64);

    if (!power_of_two(img->hash_count)) { img->file_count = 0; }
    return img;
}

} /* namespace */

initrdMount* initrd_mount(void* saf_image)
{
    initrdMount* mount = (initrdMount*) PMM::Request(1);
    if (!mount) return nullptr;
    _memset(mount, 0, sizeof(*mount));

    mount->driver_specific_data = parse_image(saf_image);

    mount->open = initrd_open;
    mount->close = initrd_close;
    mount->read = initrd_read;
    mount->dir_at = initrd_dir_at;
    return mount;
}

file_t* initrd_open(initrdMount* mount, const char* path, int /*flags*/)
{
    if (!mount || !mount->driver_specific_data || !path) return nullptr;
    saf_image *img = (saf_image *)mount->driver_specific_data;

    uint64_t off = find_record(img, path);
    if (off == UINT64_MAX) return nullptr;

    file_t* f = (file_t*) PMM::Request(1);
    if (!f) return nullptr;
    _memset(f, 0, sizeof(*f));
    f->mount = mount;
    f->size = (size_t)rd_u64(img->base + off + 24);
    uint64_t addr = rd_u64(img->base + off + 16);
    f->driver_specific_data = (void*)(img->base + addr);
    f->isFolder = false;

    char nm[S2_MAX_NAME + 1u];
    if (record_name(img, off, nm)) {
        size_t nl = strlen(nm);
        if (nl >= sizeof(f->name)) nl = sizeof(f->name) - 1u;
        __memcpy(f->name, nm, nl);
        f->name[nl] = '\0';
    }
    return f;
}

void initrd_close(initrdMount* /*mount*/, file_t* f)
{
    PMM::Free(f, 1);
}

void initrd_read(initrdMount* /*mount*/, file_t* f, void* buffer, size_t size, size_t offset)
{
    if (!f || !f->driver_specific_data) return;
    __memcpy((uint8_t *)buffer,
             (const uint8_t *)f->driver_specific_data + offset, size);
}

dir_t initrd_dir_at(initrdMount* mount, int idx, const char* /*path*/)
{
    dir_t none;
    _memset(&none, 0, sizeof(none));
    none.is_none = true;

    if (!mount || !mount->driver_specific_data) return none;
    saf_image *img = (saf_image *)mount->driver_specific_data;
    if (idx < 0 || (uint64_t)idx >= img->file_count) return none;

    uint64_t off = img->files_off + (uint64_t)idx * S2_RECORD_SIZE;
    char nm[S2_MAX_NAME + 1u];
    if (!record_name(img, off, nm)) return none;

    dir_t dir;
    _memset(&dir, 0, sizeof(dir));
    size_t nl = strlen(nm);
    if (nl >= sizeof(dir.name)) nl = sizeof(dir.name) - 1u;
    __memcpy(dir.name, nm, nl);
    dir.name[nl] = '\0';
    dir.idx = idx;
    dir.is_none = false;
    dir.type = ENTRY_FILE;
    return dir;
}
}
