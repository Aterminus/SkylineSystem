/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include "boot.h"

struct cpu_info g_cpus[MAX_CPUS];
int g_cpu_count = 0;
uint32_t g_bsp_lapic_id = 0;
uint32_t g_bsp_processor_id = 0;

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static int acpi_checksum(const uint8_t *p, int len) {
    uint8_t sum = 0;
    for (int i = 0; i < len; i++) sum = (uint8_t)(sum + p[i]);
    return sum == 0;
}

int acpi_discover_cpus(uint64_t rsdp_phys) {
    g_cpu_count = 0;
    g_bsp_lapic_id = boot_get_apic_id();
    g_bsp_processor_id = g_bsp_lapic_id;

    const uint8_t *rsdp = (const uint8_t *)(uintptr_t)rsdp_phys;
    const uint8_t *madt = NULL;
    if (rsdp && memcmp(rsdp, "RSD PTR ", 8) == 0 && acpi_checksum(rsdp, 20)) {
        uint8_t rev = rsdp[15];
        const uint8_t *root = NULL;
        uint64_t root_phys = 0;
        int use_xsdt = 0;
        if (rev >= 2 && rd32(rsdp + 20) >= 36) {
            uint64_t x = rd64(rsdp + 24);
            if (x && acpi_checksum(rsdp, 36)) {
                root_phys = x;
                use_xsdt = 1;
            }
        }
        if (!root_phys) root_phys = rd32(rsdp + 16);
        if (root_phys) {
            root = (const uint8_t *)(uintptr_t)root_phys;
            if (memcmp(root, "RSDT", 4) != 0 && memcmp(root, "XSDT", 4) != 0) root = NULL;
        }
        if (root) {
            uint32_t root_len = rd32(root + 4);
            if (root_len > 36 && root_len < 1024 * 1024) {
                int entsz = use_xsdt ? 8 : 4;
                int n = (root_len - 36) / entsz;
                for (int i = 0; i < n; i++) {
                    uint64_t tphys = use_xsdt ? rd64(root + 36 + i * 8) : rd32(root + 36 + i * 4);
                    if (!tphys) continue;
                    const uint8_t *tbl = (const uint8_t *)(uintptr_t)tphys;
                    if (memcmp(tbl, "APIC", 4) == 0) {
                        madt = tbl;
                        break;
                    }
                }
            }
        }
    }
    if (!madt) {
        boot_log("acpi: no MADT found, falling back to BSP-only CPU list\n");
        g_cpus[0].processor_id = g_bsp_processor_id;
        g_cpus[0].lapic_id = g_bsp_lapic_id;
        g_cpu_count = 1;
        return 0;
    }
    uint32_t madt_len = rd32(madt + 4);
    if (madt_len < 44 || madt_len > 1024 * 1024) {
        g_cpus[0].processor_id = g_bsp_processor_id;
        g_cpus[0].lapic_id = g_bsp_lapic_id;
        g_cpu_count = 1;
        return 0;
    }
    int bsp_index = -1;
    for (uint32_t off = 44; off + 2 <= madt_len; ) {
        const uint8_t *e = madt + off;
        uint8_t type = e[0];
        uint8_t len = e[1];
        if (len < 2 || off + len > madt_len) break;
        if (type == 0 && len >= 8) {
            uint32_t uid = e[2];
            uint32_t lapic_id = e[3];
            uint32_t flags = rd32(e + 4);
            if (flags & 1 || flags == 0) {
                if (lapic_id == g_bsp_lapic_id) {
                    g_bsp_processor_id = uid;
                    bsp_index = 0; /* mark seen */
                }
                if (lapic_id < 256 && g_cpu_count < MAX_CPUS) {
                    g_cpus[g_cpu_count].processor_id = uid;
                    g_cpus[g_cpu_count].lapic_id = lapic_id;
                    g_cpu_count++;
                }
            }
        } else if (type == 9 && len >= 16) {
            uint32_t lapic_id = rd32(e + 4);
            uint32_t flags = rd32(e + 8);
            uint32_t uid = rd32(e + 12);
            if (flags & 1) {
                if (lapic_id == g_bsp_lapic_id) {
                    g_bsp_processor_id = uid;
                    bsp_index = 0;
                }
                if (lapic_id < 256 && g_cpu_count < MAX_CPUS) {
                    g_cpus[g_cpu_count].processor_id = uid;
                    g_cpus[g_cpu_count].lapic_id = lapic_id;
                    g_cpu_count++;
                }
            }
        }
        off += len;
    }
    if (g_cpu_count == 0) {
        g_cpus[0].processor_id = g_bsp_processor_id;
        g_cpus[0].lapic_id = g_bsp_lapic_id;
        g_cpu_count = 1;
        return 0;
    }
    /* Move BSP to slot 0, deduplicate. */
    struct cpu_info tmp[MAX_CPUS];
    int out = 0;
    tmp[out].processor_id = g_bsp_processor_id;
    tmp[out].lapic_id = g_bsp_lapic_id;
    out++;
    for (int i = 0; i < g_cpu_count; i++) {
        if (g_cpus[i].lapic_id == g_bsp_lapic_id) continue;
        int dup = 0;
        for (int j = 0; j < out; j++) {
            if (tmp[j].lapic_id == g_cpus[i].lapic_id) { dup = 1; break; }
        }
        if (!dup && out < MAX_CPUS) tmp[out++] = g_cpus[i];
    }
    memcpy(g_cpus, tmp, (size_t)out * sizeof(struct cpu_info));
    g_cpu_count = out;
    (void)bsp_index;
    boot_log("acpi: discovered %d CPU(s), BSP lapic=%u\n", g_cpu_count, g_bsp_lapic_id);
    return 0;
}
