/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include "boot.h"

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) e--;
    *e = 0;
    return s;
}

static void copy_str(char *dst, size_t n, const char *src) {
    strncpy(dst, src, n - 1);
    dst[n - 1] = 0;
}

static void entry_defaults(struct boot_entry *e, int idx) {
    memset(e, 0, sizeof(*e));
    boot_snprintf(e->name, sizeof(e->name), "Entry %d", idx);
    e->protocol = PROTO_SKYLINE;
    e->kaslr = 1;
}

static int parse_protocol(const char *v) {
    if (!strcasecmp(v, "skyline") || !strcasecmp(v, "native") || !strcasecmp(v, "sbp"))
        return PROTO_SKYLINE;
    if (!strcasecmp(v, "multiboot") || !strcasecmp(v, "multiboot1") || !strcasecmp(v, "mb1"))
        return PROTO_MULTIBOOT1;
    if (!strcasecmp(v, "multiboot2") || !strcasecmp(v, "mb2"))
        return PROTO_MULTIBOOT2;
    return -1;
}

int cfg_parse(const char *text, size_t len, struct boot_config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->timeout = 0;
    cfg->default_index = 0;
    cfg->resolution_w = 0;
    cfg->resolution_h = 0;
    char line[512];
    int in_block = 0;
    size_t i = 0;
    while (i < len) {
        size_t start = i;
        while (i < len && text[i] != '\n') i++;
        size_t ll = i - start;
        if (i < len) i++;
        if (ll >= sizeof(line)) ll = sizeof(line) - 1;
        memcpy(line, text + start, ll);
        line[ll] = 0;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *s = trim(line);
        if (!*s) continue;
        if (*s == '}') {
            in_block = 0;
            continue;
        }
        if (!strncasecmp(s, "entry", 5) && (s[5] == 0 || s[5] == ' ' || s[5] == '\t' || s[5] == '{')) {
            if (cfg->entry_count >= MAX_BOOT_ENTRIES) return -1;
            entry_defaults(&cfg->entries[cfg->entry_count], cfg->entry_count);
            cfg->entry_count++;
            in_block = 1;
            char *brace = strchr(s, '{');
            if (brace) {
                /* allow inline key after '{' on same line? keep simple: ignore */
            }
            continue;
        }
        char *sep = strchr(s, ':');
        if (!sep) sep = strchr(s, '=');
        if (!sep) continue;
        *sep = 0;
        char *key = trim(s);
        char *val = trim(sep + 1);
        if (!in_block) {
            if (!strcasecmp(key, "timeout")) {
                cfg->timeout = (int)strtol_simple(val);
            } else if (!strcasecmp(key, "default")) {
                cfg->default_index = (int)strtol_simple(val);
            } else if (!strcasecmp(key, "resolution")) {
                char *x = strchr(val, 'x');
                if (!x) x = strchr(val, 'X');
                if (x) {
                    *x = 0;
                    cfg->resolution_w = (int)strtol_simple(val);
                    cfg->resolution_h = (int)strtol_simple(x + 1);
                }
            } else {
                /* implicit single entry for convenience */
                if (cfg->entry_count == 0) {
                    entry_defaults(&cfg->entries[0], 0);
                    cfg->entry_count = 1;
                }
                struct boot_entry *e = &cfg->entries[cfg->entry_count - 1];
                if (!strcasecmp(key, "name")) copy_str(e->name, sizeof(e->name), val);
                else if (!strcasecmp(key, "protocol")) {
                    int p = parse_protocol(val);
                    if (p < 0) return -1;
                    e->protocol = p;
                } else if (!strcasecmp(key, "kernel")) copy_str(e->kernel, sizeof(e->kernel), val);
                else if (!strcasecmp(key, "cmdline")) copy_str(e->cmdline, sizeof(e->cmdline), val);
                else if (!strcasecmp(key, "kaslr")) e->kaslr = (!strcasecmp(val, "no") || !strcmp(val, "0")) ? 0 : 1;
                else if (!strcasecmp(key, "module")) {
                    if (e->module_count >= MAX_MODULES) return -1;
                    struct boot_module_req *m = &e->modules[e->module_count++];
                    char *sp = val;
                    while (*sp && *sp != ' ' && *sp != '\t') sp++;
                    if (*sp) { *sp++ = 0; sp = trim(sp); }
                    copy_str(m->path, sizeof(m->path), val);
                    copy_str(m->args, sizeof(m->args), sp);
                }
            }
        } else {
            struct boot_entry *e = &cfg->entries[cfg->entry_count - 1];
            if (!strcasecmp(key, "name")) copy_str(e->name, sizeof(e->name), val);
            else if (!strcasecmp(key, "protocol")) {
                int p = parse_protocol(val);
                if (p < 0) return -1;
                e->protocol = p;
            } else if (!strcasecmp(key, "kernel")) copy_str(e->kernel, sizeof(e->kernel), val);
            else if (!strcasecmp(key, "cmdline")) copy_str(e->cmdline, sizeof(e->cmdline), val);
            else if (!strcasecmp(key, "kaslr")) e->kaslr = (!strcasecmp(val, "no") || !strcmp(val, "0")) ? 0 : 1;
            else if (!strcasecmp(key, "module")) {
                if (e->module_count >= MAX_MODULES) return -1;
                struct boot_module_req *m = &e->modules[e->module_count++];
                char *sp = val;
                while (*sp && *sp != ' ' && *sp != '\t') sp++;
                if (*sp) { *sp++ = 0; sp = trim(sp); }
                copy_str(m->path, sizeof(m->path), val);
                copy_str(m->args, sizeof(m->args), sp);
            }
        }
    }
    if (cfg->entry_count == 0) {
        entry_defaults(&cfg->entries[0], 0);
        copy_str(cfg->entries[0].name, sizeof(cfg->entries[0].name), "SkylineSystem");
        copy_str(cfg->entries[0].kernel, sizeof(cfg->entries[0].kernel), "/boot/kernel");
        copy_str(cfg->entries[0].modules[0].path, sizeof(cfg->entries[0].modules[0].path), "/boot/modules.saf");
        cfg->entries[0].module_count = 1;
        cfg->entry_count = 1;
    }
    if (cfg->default_index < 0 || cfg->default_index >= cfg->entry_count)
        cfg->default_index = 0;
    return 0;
}

static struct fs_vol cfg_vol;
static struct fs_file cfg_file;
static char cfg_text[8192];

int cfg_load(struct boot_config *cfg) {
    for (int i = 0; i < g_blk_dev_count; i++) {
        if (fs_mount(&cfg_vol, &g_blk_devs[i]) != 0) continue;
        if (fs_open(&cfg_vol, "/boot/skyboot.cfg", &cfg_file) != 0) continue;
        uint64_t sz = cfg_file.size;
        if (sz == 0 || sz >= sizeof(cfg_text)) sz = sizeof(cfg_text) - 1;
        if (fs_read_at(&cfg_file, 0, (uint32_t)sz, cfg_text) != 0) continue;
        cfg_text[sz] = 0;
        if (cfg_parse(cfg_text, (size_t)sz, cfg) != 0) {
            boot_log("boot: failed to parse /boot/skyboot.cfg on %s\n", g_blk_devs[i].name);
            return -1;
        }
        boot_log("boot: config loaded from %s\n", g_blk_devs[i].name);
        return 0;
    }
    boot_log("boot: no /boot/skyboot.cfg found, using defaults\n");
    memset(cfg, 0, sizeof(*cfg));
    cfg->timeout = 0;
    cfg->entry_count = 1;
    entry_defaults(&cfg->entries[0], 0);
    copy_str(cfg->entries[0].name, sizeof(cfg->entries[0].name), "SkylineSystem");
    copy_str(cfg->entries[0].kernel, sizeof(cfg->entries[0].kernel), "/boot/kernel");
    copy_str(cfg->entries[0].modules[0].path, sizeof(cfg->entries[0].modules[0].path), "/boot/modules.saf");
    cfg->entries[0].module_count = 1;
    return 0;
}
