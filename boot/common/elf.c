/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include "boot.h"

struct __attribute__((packed)) elf64_ehdr {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct __attribute__((packed)) elf64_phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

struct __attribute__((packed)) elf64_dyn {
    int64_t tag;
    uint64_t val;
};

struct __attribute__((packed)) elf64_rela {
    uint64_t offset, info;
    int64_t addend;
};

struct __attribute__((packed)) elf32_ehdr {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version, entry, phoff, shoff, flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct __attribute__((packed)) elf32_phdr {
    uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

static uint64_t align_down(uint64_t v, uint64_t a) { return v & ~(a - 1); }
static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

/* 启动期 KASLR 熵源：RDTSC、CPUID 与 CMOS/UEFI 时间；CPUID 报告
 * RDRAND 时再混入硬件随机数。不依赖 libc 或内核 RNG。 */
static uint64_t boot_entropy64(void) {
    uint64_t v = platform_get_boot_time() * 0x9E3779B97F4A7C15ULL;
    uint32_t lo = 0, hi = 0;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    v ^= ((uint64_t)hi << 32) | lo;

    uint32_t eax = 1, ebx = 0, ecx = 0, edx = 0;
    __asm__ __volatile__("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) :: "memory");
    v ^= ((uint64_t)ebx << 32) ^ ((uint64_t)ecx << 16) ^ edx;
    if (ecx & (1u << 30)) {
        for (int i = 0; i < 8; i++) {
            uint64_t r = 0;
            uint8_t ok = 0;
            __asm__ __volatile__("rdrand %0\n\tsetc %1" : "=r"(r), "=qm"(ok) :: "cc");
            if (ok) { v ^= r; break; }
        }
    }
    v ^= v >> 30;
    v *= 0xBF58476D1CE4E5B9ULL;
    v ^= v >> 27;
    v *= 0x94D049BB133111EBULL;
    v ^= v >> 31;
    return v;
}

static int read_exact(struct fs_file *f, uint64_t off, uint64_t len, void *dst) {
    if (off > f->size || len > f->size - off) return -1;
    if (!len) return 0;
    return fs_read_at(f, off, (uint32_t)len, dst);
}

int elf64_load_native(struct fs_file *file, int kaslr, struct loaded_kernel *out) {
    struct elf64_ehdr eh;
    if (read_exact(file, 0, sizeof(eh), &eh) != 0) {
        boot_log("elf: cannot read ELF header\n");
        return -1;
    }
    if (eh.ident[0] != 0x7F || eh.ident[1] != 'E' || eh.ident[2] != 'L' || eh.ident[3] != 'F' ||
        eh.ident[4] != 2 || eh.ident[5] != 1) {
        boot_log("elf: not a little-endian ELF64 file\n");
        return -1;
    }
    if (eh.machine != 62 || (eh.type != 2 && eh.type != 3)) {
        boot_log("elf: unsupported type=%u machine=%u\n", eh.type, eh.machine);
        return -1;
    }
    if (eh.phentsize != sizeof(struct elf64_phdr) || eh.phnum == 0 || eh.phnum > 32) {
        boot_log("elf: bad program header table\n");
        return -1;
    }
    struct elf64_phdr ph[32];
    if (read_exact(file, eh.phoff, (uint64_t)eh.phnum * sizeof(struct elf64_phdr), ph) != 0) {
        boot_log("elf: cannot read program headers\n");
        return -1;
    }

    uint64_t link_base = ~0ULL;
    int load_count = 0;
    for (int i = 0; i < eh.phnum; i++) {
        if (ph[i].type != 1) continue;
        if (ph[i].memsz == 0) continue;
        uint64_t b = align_down(ph[i].vaddr, PAGE_SIZE);
        if (b < link_base) link_base = b;
        load_count++;
    }
    if (!load_count) {
        boot_log("elf: no PT_LOAD segments\n");
        return -1;
    }

    uint64_t image_size = 0;
    for (int i = 0; i < eh.phnum; i++) {
        if (ph[i].type != 1 || ph[i].memsz == 0) continue;
        if (ph[i].vaddr < link_base) goto bad;
        uint64_t end = ph[i].vaddr - link_base + ph[i].memsz;
        uint64_t aligned = align_up(end, PAGE_SIZE);
        if (aligned > image_size) image_size = aligned;
        if (ph[i].filesz > ph[i].memsz) goto bad;
        if (ph[i].offset > file->size || ph[i].filesz > file->size - ph[i].offset) goto bad;
    }

    uint64_t slide = 0;
    int is_dyn = (eh.type == 3);
    if (is_dyn && kaslr) {
        /* 内核虚拟窗口 0xffffffff80000000..0xffffffffc0000000 内随机放置。
         * 2 MiB 对齐满足大页约定，也留出 256 个槽位。 */
        const uint64_t kaslr_align = 0x200000ULL;
        const uint64_t kaslr_slots = 256ULL;
        if (image_size > 0x20000000ULL - kaslr_align) {
            slide = 0;
        } else {
            slide = (boot_entropy64() % kaslr_slots) * kaslr_align;
            if (slide == 0) slide = kaslr_align;
        }
    }

    uint64_t phys_base = boot_alloc(image_size, SKYBOOT_MEMMAP_KERNEL_AND_MODULES, 0);
    if (!phys_base) {
        boot_log("elf: failed to allocate %lu bytes for kernel image\n", (unsigned long)image_size);
        return -1;
    }
    memset(phys_to_ptr(phys_base), 0, (size_t)image_size);

    for (int i = 0; i < eh.phnum; i++) {
        if (ph[i].type != 1 || ph[i].memsz == 0) continue;
        uint64_t dst_phys = phys_base + (ph[i].vaddr - link_base);
        if (ph[i].filesz) {
            if (read_exact(file, ph[i].offset, ph[i].filesz, phys_to_ptr(dst_phys)) != 0) {
                boot_log("elf: segment read failed\n");
                return -1;
            }
        }
    }

    if (is_dyn) {
        struct elf64_phdr *dynph = NULL;
        for (int i = 0; i < eh.phnum; i++) {
            if (ph[i].type == 2) { dynph = &ph[i]; break; }
        }
        if (dynph) {
            uint64_t rela_vaddr = 0, rela_sz = 0, rela_ent = sizeof(struct elf64_rela);
            int have_rela = 0;
            /* dynamic table lives inside a loaded segment; read via phys image */
            uint64_t dyn_off = (dynph->vaddr >= link_base) ? (dynph->vaddr - link_base) : 0;
            uint64_t dyn_phys = phys_base + dyn_off;
            struct elf64_dyn *dyn = (struct elf64_dyn *)phys_to_ptr(dyn_phys);
            for (uint64_t k = 0; k < dynph->memsz / sizeof(struct elf64_dyn); k++) {
                if (dyn[k].tag == 0) break;
                if (dyn[k].tag == 7) { rela_vaddr = dyn[k].val; have_rela = 1; }
                else if (dyn[k].tag == 8) rela_sz = dyn[k].val;
                else if (dyn[k].tag == 9) rela_ent = dyn[k].val;
            }
            if (have_rela && rela_sz) {
                if (rela_ent != sizeof(struct elf64_rela)) {
                    boot_log("elf: unexpected RELA entry size %lu\n", (unsigned long)rela_ent);
                    return -1;
                }
                if (rela_vaddr < link_base || rela_vaddr - link_base + rela_sz > image_size) {
                    boot_log("elf: RELA table outside image\n");
                    return -1;
                }
                uint64_t rela_phys = phys_base + (rela_vaddr - link_base);
                struct elf64_rela *ra = (struct elf64_rela *)phys_to_ptr(rela_phys);
                uint64_t cnt = rela_sz / sizeof(struct elf64_rela);
                for (uint64_t k = 0; k < cnt; k++) {
                    uint32_t type = (uint32_t)(ra[k].info & 0xffffffffu);
                    uint32_t sym = (uint32_t)(ra[k].info >> 32);
                    if (type == 8 || type == 1 || type == 6) {
                        /* GNU ld -pie -Bsymbolic：本地符号常用 RELATIVE(8)，
                         * 64 位绝对槽位用 R_X86_64_64(1)（sym=0 + addend），
                         * GLOB_DAT(6) 同样是 sym=0。均按基址 + addend 处理。 */
                        if (sym != 0) {
                            boot_log("elf: WARNING: unhandled symbol reloc type %u sym %u\n",
                                     type, sym);
                            continue;
                        }
                        if (ra[k].offset < link_base || ra[k].offset - link_base + 8 > image_size) {
                            boot_log("elf: reloc out of range\n");
                            return -1;
                        }
                        uint64_t *slot = (uint64_t *)phys_to_ptr(phys_base + (ra[k].offset - link_base));
                        *slot = (uint64_t)ra[k].addend + slide;
                    } else {
                        boot_log("elf: WARNING: unhandled reloc type %u at %p\n",
                                 type, (void *)(uintptr_t)ra[k].offset);
                    }
                }
            }
        }
    }

    out->entry = eh.entry + slide;
    out->virt_base = link_base + slide;
    out->phys_base = phys_base;
    out->image_size = image_size;
    out->slide = slide;
    out->is_dyn = is_dyn;
    return 0;
bad:
    boot_log("elf: malformed PT_LOAD segment\n");
    return -1;
}

int elf32_parse(const uint8_t *buf, uint64_t size, struct elf32_image *out) {
    memset(out, 0, sizeof(*out));
    if (size < sizeof(struct elf32_ehdr)) return -1;
    const struct elf32_ehdr *eh = (const struct elf32_ehdr *)buf;
    if (eh->ident[0] != 0x7F || eh->ident[1] != 'E' || eh->ident[2] != 'L' || eh->ident[3] != 'F' ||
        eh->ident[4] != 1 || eh->ident[5] != 1) {
        boot_log("mb: kernel is not a little-endian ELF32 file\n");
        return -1;
    }
    if (eh->type != 2 && eh->type != 3) {
        boot_log("mb: kernel ELF type %u unsupported (need EXEC)\n", eh->type);
        return -1;
    }
    if (eh->machine != 3) {
        boot_log("mb: kernel ELF machine %u is not i386\n", eh->machine);
        return -1;
    }
    if (eh->phentsize != sizeof(struct elf32_phdr) || eh->phnum == 0 || eh->phnum > 32) {
        boot_log("mb: bad ELF32 program headers\n");
        return -1;
    }
    uint64_t ph_bytes = (uint64_t)eh->phnum * sizeof(struct elf32_phdr);
    if (eh->phoff > size || ph_bytes > size - eh->phoff) return -1;
    const struct elf32_phdr *ph = (const struct elf32_phdr *)(buf + eh->phoff);
    out->entry = eh->entry;
    uint64_t highest = 0;
    for (int i = 0; i < eh->phnum; i++) {
        if (ph[i].type != 1 || ph[i].memsz == 0) continue;
        if (out->seg_count >= 16) return -1;
        if (ph[i].offset > size || ph[i].filesz > size - ph[i].offset) return -1;
        if (ph[i].filesz > ph[i].memsz) return -1;
        uint32_t paddr = ph[i].paddr ? ph[i].paddr : ph[i].vaddr;
        if ((uint64_t)paddr + ph[i].memsz > 0x100000000ULL) return -1;
        struct elf32_segment *s = &out->segs[out->seg_count++];
        s->paddr = paddr;
        s->vaddr = ph[i].vaddr;
        s->filesz = ph[i].filesz;
        s->memsz = ph[i].memsz;
        s->offset = ph[i].offset;
        uint64_t top = (uint64_t)paddr + ph[i].memsz;
        if (top > highest) highest = top;
    }
    out->highest = highest;
    if (out->seg_count == 0) return -1;
    /* reserve target ranges against our own allocator / final map */
    for (int i = 0; i < out->seg_count; i++) {
        boot_reserve(out->segs[i].paddr,
                     ((uint64_t)out->segs[i].memsz + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1),
                     SKYBOOT_MEMMAP_KERNEL_AND_MODULES);
    }
    return 0;
}

int elf32_place(const struct elf32_image *img, const uint8_t *buf, uint64_t size) {
    for (int i = 0; i < img->seg_count; i++) {
        const struct elf32_segment *s = &img->segs[i];
        if (s->offset > size || s->filesz > size - s->offset) return -1;
        /* may overlap the source buffer: memmove is safe if dest is before source */
        if (s->paddr < ptr_to_phys(buf) &&
            (uint64_t)s->paddr + s->memsz > ptr_to_phys(buf)) {
            boot_log("mb: WARNING: segment %p overlaps file buffer %p\n",
                     (void *)(uintptr_t)s->paddr, (const void *)buf);
        }
        memmove(phys_to_ptr(s->paddr), buf + s->offset, s->filesz);
        if (s->memsz > s->filesz) {
            memset(phys_to_ptr((uint64_t)s->paddr + s->filesz), 0, s->memsz - s->filesz);
        }
    }
    return 0;
}
