/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include "boot.h"

extern const uint8_t ap_trampoline_blob[];
extern const uint8_t ap_trampoline_blob_end[];

#define AP_TRAMPOLINE_PHYS 0x7000UL
#define AP_TRAMP_CR3_OFF   0x800
#define AP_TRAMP_TABLE_OFF 0x804
#define AP_TABLE_SIZE      (256 * 24)
#define AP_STACK_SIZE      (64 * 1024)

struct ap_table_entry {
    uint64_t mp_info;
    uint64_t stack_top;
    uint32_t alive;
    uint32_t pad;
};

static uint64_t g_pml4_phys;
static struct skyboot_mp_response *g_mp_resp;
static uint64_t *g_cpu_ptrs;
static struct skyboot_mp_info *g_mp_infos;
static uint64_t g_ap_table_phys;

static void pit_wait_count(uint16_t count) {
    uint8_t v = boot_inb(0x61);
    boot_outb(0x61, (uint8_t)((v & ~0x02) & ~0x01));
    boot_outb(0x43, 0xB0);
    boot_outb(0x42, (uint8_t)(count & 0xFF));
    boot_outb(0x42, (uint8_t)(count >> 8));
    boot_outb(0x61, (uint8_t)((v & ~0x02) | 0x01));
    for (uint64_t i = 0; i < 20000000ULL; i++) {
        if (boot_inb(0x61) & 0x20) break;
    }
}

void boot_pit_delay_us(uint32_t us) {
    while (us) {
        uint32_t chunk = us > 50000 ? 50000 : us;
        uint32_t count = (uint32_t)((chunk * 1193u) / 1000u);
        if (!count) count = 1;
        if (count > 65535) count = 65535;
        pit_wait_count((uint16_t)count);
        us -= chunk;
    }
}

int ap_init_data(uint64_t pml4_phys) {
    g_pml4_phys = pml4_phys;
    int n = g_cpu_count;
    if (n < 1) n = 1;

    uint64_t pa = boot_alloc(sizeof(struct skyboot_mp_response),
                             SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE, 0);
    if (!pa) return -1;
    g_mp_resp = (struct skyboot_mp_response *)phys_to_ptr(pa);
    memset(g_mp_resp, 0, sizeof(*g_mp_resp));

    pa = boot_alloc(sizeof(uint64_t) * MAX_CPUS,
                    SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE, 0xFFFFFFFFULL);
    if (!pa) return -1;
    g_cpu_ptrs = (uint64_t *)phys_to_ptr(pa);
    memset(g_cpu_ptrs, 0, sizeof(uint64_t) * MAX_CPUS);

    pa = boot_alloc(sizeof(struct skyboot_mp_info) * (uint64_t)n,
                    SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE, 0xFFFFFFFFULL);
    if (!pa) return -1;
    g_mp_infos = (struct skyboot_mp_info *)phys_to_ptr(pa);
    memset(g_mp_infos, 0, sizeof(struct skyboot_mp_info) * (size_t)n);

    g_ap_table_phys = boot_alloc(AP_TABLE_SIZE, SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE, 0xFFFFFFFFULL);
    if (!g_ap_table_phys) return -1;
    memset(phys_to_ptr(g_ap_table_phys), 0, AP_TABLE_SIZE);

    if (n > 1) {
        uint64_t stacks_pa = boot_alloc((uint64_t)(n - 1) * AP_STACK_SIZE,
                                        SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE, 0xFFFFFFFFULL);
        if (!stacks_pa) return -1;
        for (int i = 0; i < n; i++) {
            g_mp_infos[i].processor_id = g_cpus[i].processor_id;
            g_mp_infos[i].lapic_id = g_cpus[i].lapic_id;
            if (i > 0) {
                uint64_t top_phys = stacks_pa + (uint64_t)i * AP_STACK_SIZE;
                g_mp_infos[i].reserved = HHDM_OFFSET + top_phys;
            }
        }
    } else {
        g_mp_infos[0].processor_id = g_cpus[0].processor_id;
        g_mp_infos[0].lapic_id = g_cpus[0].lapic_id;
    }

    g_mp_resp->revision = 0;
    g_mp_resp->flags = 0;
    g_mp_resp->bsp_lapic_id = g_bsp_lapic_id;
    g_mp_resp->cpu_count = 0;
    g_mp_resp->cpus = HHDM_OFFSET + ptr_to_phys(g_cpu_ptrs);
    return 0;
}

struct skyboot_mp_response *ap_get_response(void) {
    return g_mp_resp;
}

static void lapic_wait_icr(void) {
    volatile uint32_t *lapic = (volatile uint32_t *)(uintptr_t)0xFEE00000;
    for (int i = 0; i < 1000000; i++) {
        if (!(lapic[0x300 / 4] & (1u << 12))) return;
    }
}

static void lapic_send_init(uint32_t apic_id) {
    volatile uint32_t *lapic = (volatile uint32_t *)(uintptr_t)0xFEE00000;
    lapic_wait_icr();
    lapic[0x310 / 4] = apic_id << 24;
    lapic[0x300 / 4] = 0x00004500u; /* INIT, level assert */
    lapic_wait_icr();
    boot_pit_delay_us(10000);
}

static void lapic_send_sipi(uint32_t apic_id, uint32_t vector) {
    volatile uint32_t *lapic = (volatile uint32_t *)(uintptr_t)0xFEE00000;
    lapic_wait_icr();
    lapic[0x310 / 4] = apic_id << 24;
    lapic[0x300 / 4] = 0x00004600u | (vector & 0xFF);
    lapic_wait_icr();
}

int ap_start_all(void) {
    if (!g_mp_resp) return 0;

    /* copy trampoline to low page and patch parameters */
    uint64_t blob_sz = (uint64_t)(ap_trampoline_blob_end - ap_trampoline_blob);
    if (blob_sz != 4096) {
        boot_log("ap: WARNING: trampoline blob size %lu != 4096\n", (unsigned long)blob_sz);
    }
    memcpy(phys_to_ptr(AP_TRAMPOLINE_PHYS), ap_trampoline_blob, 4096);
    *(volatile uint32_t *)(uintptr_t)(AP_TRAMPOLINE_PHYS + AP_TRAMP_CR3_OFF) = (uint32_t)g_pml4_phys;
    *(volatile uint32_t *)(uintptr_t)(AP_TRAMPOLINE_PHYS + AP_TRAMP_TABLE_OFF) = (uint32_t)g_ap_table_phys;

    struct ap_table_entry *table = (struct ap_table_entry *)phys_to_ptr(g_ap_table_phys);
    for (int i = 0; i < g_cpu_count; i++) {
        uint32_t id = g_cpus[i].lapic_id;
        if (id >= 256) continue;
        table[id].mp_info = HHDM_OFFSET + ptr_to_phys(&g_mp_infos[i]);
        table[id].stack_top = g_mp_infos[i].reserved;
        table[id].alive = 0;
    }
    /* BSP is always CPU 0 */
    table[g_bsp_lapic_id].alive = 1;

    /* enable xAPIC on the BSP */
    uint64_t apic_base = boot_rdmsr(0x1B);
    if (apic_base & (1ULL << 10)) {
        apic_base &= ~(1ULL << 10); /* disable x2APIC if firmware left it on */
    }
    apic_base |= (1ULL << 11);
    boot_wrmsr(0x1B, apic_base);

    volatile uint32_t *lapic = (volatile uint32_t *)(uintptr_t)0xFEE00000;
    lapic[0xF0 / 4] = 0x000001FFu; /* SVR: enable, spurious vector 0xFF */

    g_mp_resp->cpu_count = 1;
    g_mp_resp->cpus = HHDM_OFFSET + ptr_to_phys(g_cpu_ptrs);
    g_cpu_ptrs[0] = HHDM_OFFSET + ptr_to_phys(&g_mp_infos[0]);
    g_mp_resp->bsp_lapic_id = g_bsp_lapic_id;
    g_mp_infos[0].goto_address = 0;

    for (int i = 1; i < g_cpu_count; i++) {
        uint32_t id = g_cpus[i].lapic_id;
        if (id >= 256) {
            boot_log("ap: skipping CPU with xAPIC id %u\n", id);
            continue;
        }
        lapic_send_init(id);
        lapic_send_sipi(id, 0x07);
        boot_pit_delay_us(200);
        lapic_send_sipi(id, 0x07);

        int alive = 0;
        for (int t = 0; t < 50; t++) {
            if (table[id].alive) { alive = 1; break; }
            boot_pit_delay_us(2000);
        }
        if (alive) {
            uint64_t idx = g_mp_resp->cpu_count;
            g_cpu_ptrs[idx] = HHDM_OFFSET + ptr_to_phys(&g_mp_infos[i]);
            g_mp_resp->cpu_count = idx + 1;
            boot_log("ap: lapic %u online\n", id);
        } else {
            boot_log("ap: lapic %u did not respond, excluding\n", id);
        }
    }
    boot_log("ap: %llu CPU(s) ready\n", (unsigned long long)g_mp_resp->cpu_count);
    return (int)g_mp_resp->cpu_count;
}
