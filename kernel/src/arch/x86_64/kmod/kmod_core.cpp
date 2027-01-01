//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * kmod_core.cpp —— kmod 子系统引导与公共 API 门面（Tier 0）
 * ----------------------------------------------------------------------------
 * 负责：
 *   - 全局注册表/统计/锁的定义（governance/seat/syscall 共用）；
 *   - KmodInit：能力策略 -> 事务治理 -> 座位 -> syscall 契约表 的初始化顺序；
 *   - KmodBootIngest / KmodBootLoad：把 SkylineBoot module 里的 .ko 存入镜像池并
 *     按清单 KMOD_MF_BOOT 自动加载（依赖由事务层负责按拓扑序拉起）；
 *   - 观测：KmodDump / KmodStats / KmodModuleInfoAt / KmodModuleState；
 *   - epoch 公共包装（模块消费者进入/退出受治理调用区间）。
 * 真正的加载事务/热替换/卸载状态机在 governance.cpp，本文件只做门面与编排。
 * ==========================================================================*/
#include <kmod/kmod_internal.h>
#include <arch/x86_64/smp/mp_mailbox.h>

/* main.cpp 提供的最小引导模块访问接口（避免把 boot/skyboot.h 带进 kmod 层） */
extern "C" size_t GetBootModuleCount(void);
extern "C" bool GetBootModuleInfo(size_t index, const uint8_t **data,
                                  uint64_t *size, const char **path);

volatile int32_t g_kmod_lock = 0;
kmod_stats_t g_kmod_stats;
kmod_module_t g_kmod_modules[KMOD_MAX_MODULES];
uint32_t g_kmod_module_count = 0;

namespace {

bool str_endswith(const char *s, const char *suffix)
{
    if (!s || !suffix)
        return false;
    uint64_t n = 0, m = 0;
    while (s[n]) n++;
    while (suffix[m]) m++;
    if (m > n)
        return false;
    for (uint64_t i = 0; i < m; i++) {
        if (s[n - m + i] != suffix[i])
            return false;
    }
    return true;
}

void stats_reset(void)
{
    uint8_t *p = (uint8_t *)&g_kmod_stats;
    for (uint64_t i = 0; i < sizeof(g_kmod_stats); i++)
        p[i] = 0;
}

/* ---------------------------------------------------------------------------
 * 启动依赖分层规划（Kahn 层次）
 *
 * 引导期所有 boot 模块在 KmodBootLoad 内由 BSP 单线程提交（治理层为单写者
 * 事务模型，见 governance.cpp 头部注释）。这里先把整张 boot 图按 provider 依赖
 * 切成层次：同一层内的模块互不构成依赖边，是将来治理层具备 MP 安全性后可并行
 * 提交的候选集；当前提交顺序仍按层序、层内 BSP 串行，保证单写者事务与失败
 * 回滚语义不变。
 * ------------------------------------------------------------------------- */
struct boot_plan_node {
    uint32_t img;                       /* g_kmod_images 下标 */
    uint32_t level;                     /* Kahn 层次，从 1 起 */
    char dep[KMOD_MAX_MODULE_DEPS][KMOD_NAME_MAX];
    uint32_t n_dep;
};

static boot_plan_node g_boot_plan[KMOD_MAX_IMAGES];

static bool plan_str_eq(const char *a, const char *b)
{
    if (!a || !b) return a == b;
    while (*a && *a == *b) { a++; b++; }
    return *a == '\0' && *b == '\0';
}

struct plan_dep_ctx {
    boot_plan_node *nodes;
    uint32_t idx;
};

static bool plan_dep_collect(void *vctx, const char *provider)
{
    plan_dep_ctx *c = (plan_dep_ctx *)vctx;
    boot_plan_node *n = &c->nodes[c->idx];
    if (!provider || provider[0] == '\0')
        return true;
    if (n->n_dep >= KMOD_MAX_MODULE_DEPS)
        return true;
    for (uint32_t i = 0; i < n->n_dep; i++) {
        if (plan_str_eq(n->dep[i], provider))
            return true;
    }
    uint32_t k = 0;
    while (provider[k] && k + 1u < KMOD_NAME_MAX) { n->dep[n->n_dep][k] = provider[k]; k++; }
    n->dep[n->n_dep][k] = '\0';
    n->n_dep++;
    return true;
}

static int32_t plan_local_of(const boot_plan_node *nodes, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++) {
        const kmod_image_t *img = &g_kmod_images[nodes[i].img];
        if (plan_str_eq(img->name, name))
            return (int32_t)i;
    }
    return -1;
}

static inline uint64_t plan_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

/* ---------------------------------------------------------------------------
 * 阶段二（AP 并行）：只读 ELF 前置解析（prep）
 *
 * 治理事务（注册表/导出表/堆/VMA/座位/syscall）仍是 BSP 单写者串行提交，
 * AP 不触碰任何全局可变状态。这里只对镜像 blob 做只读解析（依赖名段遍历，
 * 栈上 ParseCtx，不分配堆、不取治理锁），结果写入本条目私有 prep 记录。
 * 该解析与 KmodBootLoad 规划阶段的依赖扫描同源，作为提交前的并行预热/校验。
 * ------------------------------------------------------------------------- */
struct boot_prep_ctx {
    uint32_t plan_idx;
    uint32_t cpu_id;
    uint32_t dep_count;
    int32_t  parse_rc;
    uint64_t cycles;
};
static boot_prep_ctx g_boot_prep[KMOD_MAX_IMAGES];

struct prep_dep_count_ctx {
    uint32_t count;
};

static bool prep_dep_collect(void *vctx, const char *provider)
{
    prep_dep_count_ctx *c = (prep_dep_count_ctx *)vctx;
    if (provider && provider[0] != '\0')
        c->count++;
    return true;
}

static void boot_prep_worker(uint32_t item, void *arg)
{
    boot_prep_ctx *pc = &g_boot_prep[item];
    const boot_plan_node *n = &g_boot_plan[item];
    const kmod_image_t *img = &g_kmod_images[n->img];
    uint64_t t0 = plan_rdtsc();

    prep_dep_count_ctx dc{0};
    char err[64];
    err[0] = '\0';
    int32_t rc = KmodElfForEachDep(img->data, img->size, prep_dep_collect,
                                   &dc, err, sizeof(err));
    pc->plan_idx  = item;
    pc->cpu_id    = kmod_cpu_id();
    pc->dep_count = dc.count;
    pc->parse_rc  = rc;
    pc->cycles    = plan_rdtsc() - t0;
    (void)arg;
}

} /* namespace */

extern "C" int32_t KmodInit(void)
{
    g_kmod_lock = 0;
    stats_reset();
    g_kmod_module_count = 0;
    g_kmod_image_count = 0;
    for (uint32_t i = 0; i < KMOD_MAX_MODULES; i++) {
        uint8_t *p = (uint8_t *)&g_kmod_modules[i];
        for (uint64_t k = 0; k < sizeof(g_kmod_modules[i]); k++)
            p[k] = 0;
    }

    KmodCapInit();
    int32_t rc = KmodGovInit();
    if (rc != KMOD_OK) {
        kmod_log("[kmod] init FAILED: governance rc=%d\n", (int)rc);
        return rc;
    }
    rc = KmodSeatInit();
    if (rc != KMOD_OK) {
        kmod_log("[kmod] init FAILED: seats rc=%d\n", (int)rc);
        return rc;
    }
    rc = KmodSyscallInit();
    if (rc != KMOD_OK) {
        kmod_log("[kmod] init FAILED: syscall registry rc=%d\n", (int)rc);
        return rc;
    }
    /* 统一 DynModule 层：Tier1 内建组件 + Tier2 .ko 只有一个模块类别；
     * 常驻核心服务以 resident DynModule 登记，供模块显式 inject。 */
    rc = KdllInit();
    if (rc != KMOD_OK) {
        kmod_log("[kmod] init FAILED: kdll rc=%d\n", (int)rc);
        return rc;
    }
    kmod_log("[kmod] core ready: abi=%u policy=%u tier0=fixed "
             "modules=resident+ET_REL/x86_64\n",
             (unsigned)KMOD_ABI_VERSION, (unsigned)KmodCapMode());
    return KMOD_OK;
}

extern "C" int32_t KmodBootComponents(void)
{
    return KmodBuiltinBootLoad();
}

extern "C" uint32_t KmodComponentCount(void)
{
    uint32_t n = KmodBuiltinCount();
    uint32_t declared = 0;
    for (uint32_t i = 0; i < n; i++) {
        const kmod_builtin_raw_t *raw = KmodBuiltinAt(i);
        if (raw && raw->magic == KMOD_BUILTIN_MAGIC)
            declared++;
    }
    return declared;
}

extern "C" int32_t KmodBootIngest(void)
{
    size_t total = GetBootModuleCount();
    uint32_t ok = 0, bad = 0;
    for (size_t i = 0; i < total; i++) {
        const uint8_t *data = nullptr;
        uint64_t size = 0;
        const char *path = nullptr;
        if (!GetBootModuleInfo(i, &data, &size, &path))
            continue;
        if (str_endswith(path, ".saf")) {
            /* 单一 SAF 归档：里面是内核启动依赖的全部 .ko。 */
            int32_t src = KmodSafIngest(data, size);
            if (src != KMOD_OK) {
                bad++;
                kmod_log("[kmod] ingest SAF FAILED %s rc=%d\n",
                         path ? path : "?", (int)src);
            }
            continue;
        }
        if (!str_endswith(path, ".ko"))
            continue;
        int32_t rc = KmodPoolAdd(data, size, false);
        if (rc >= 0) {
            ok++;
        } else if (rc == KMOD_ERR_EXISTS) {
            /* 重复登记不是错误（同版本多份镜像按忽略处理） */
        } else {
            bad++;
            kmod_log("[kmod] ingest FAILED %s rc=%d (%s)\n", path ? path : "?",
                     (int)rc, KmodElfErrorString(rc));
        }
    }
    kmod_log("[kmod] boot ingest: %u image(s) accepted, %u rejected (pool=%u)\n",
             ok, bad, g_kmod_image_count);
    return KMOD_OK;
}

extern "C" int32_t KmodBootLoad(void)
{
    /* ---- 1. 收集 boot 镜像到规划表 ---- */
    uint32_t n_plan = 0;
    for (uint32_t i = 0; i < g_kmod_image_count; i++) {
        const kmod_image_t *img = &g_kmod_images[i];
        if (img->parse_ret == KMOD_OK && (img->flags & KMOD_MF_BOOT)) {
            boot_plan_node *n = &g_boot_plan[n_plan];
            n->img = i;
            n->level = 1;
            n->n_dep = 0;
            plan_dep_ctx ctx;
            ctx.nodes = g_boot_plan;
            ctx.idx = n_plan;
            char err[96];
            err[0] = '\0';
            KmodElfForEachDep(img->data, img->size, plan_dep_collect, &ctx,
                              err, sizeof(err));
            n_plan++;
        }
    }
    const uint32_t attempted = n_plan;

    /* ---- 2. Kahn 层次：level[node] = 1 + max(level[provider in pool]) ----
       不在池内的 provider（内核内置 / 已驻留 / kernel 导出）视为就绪，不向上推层。 */
    bool changed = true;
    for (uint32_t it = 0; it < n_plan && changed; it++) {
        changed = false;
        for (uint32_t i = 0; i < n_plan; i++) {
            boot_plan_node *n = &g_boot_plan[i];
            uint32_t lv = 1;
            for (uint32_t d = 0; d < n->n_dep; d++) {
                int32_t j = plan_local_of(g_boot_plan, n_plan, n->dep[d]);
                if (j >= 0) {
                    uint32_t p = g_boot_plan[j].level + 1u;
                    if (p > lv) lv = p;
                }
            }
            if (lv > n->level) { n->level = lv; changed = true; }
        }
    }

    uint32_t max_level = 1;
    for (uint32_t i = 0; i < n_plan; i++)
        if (g_boot_plan[i].level > max_level) max_level = g_boot_plan[i].level;

    /* 层内稳定排序：按 (level, 原索引) 生成提交顺序。 */
    uint32_t order[KMOD_MAX_IMAGES];
    for (uint32_t i = 0; i < n_plan; i++) order[i] = i;
    for (uint32_t a = 1; a < n_plan; a++) {
        uint32_t o = order[a];
        uint32_t b = a;
        while (b > 0) {
            uint32_t p = order[b - 1];
            if (g_boot_plan[p].level > g_boot_plan[o].level) {
                order[b] = p;
                b--;
            } else break;
        }
        order[b] = o;
    }

    /* 分层摘要：层内模块互不依赖，是治理层 MP 化后可并行提交的候选集。 */
    for (uint32_t lv = 1; lv <= max_level; lv++) {
        uint32_t cnt = 0;
        for (uint32_t i = 0; i < n_plan; i++)
            if (g_boot_plan[i].level == lv) cnt++;
        kmod_log("[kmod] boot layer %u: %u module(s)\n", lv, cnt);
        for (uint32_t i = 0; i < n_plan; i++) {
            if (g_boot_plan[i].level != lv) continue;
            const kmod_image_t *img = &g_kmod_images[g_boot_plan[i].img];
            kmod_log("[kmod]   L%u  %s\n", lv, img->name);
        }
    }

    /* ---- 3. 两段式按层提交 -----------------------------------------------
     * 阶段一（BSP 串行）：治理事务 prepare/commit/绑定/导出发布/init 回调，
     *   注册表/导出表/堆/VMA/座位/syscall 仍是单写者，必须由 BSP 串行提交。
     * 阶段二（AP 并行 prep）：arch.smp 把 AP 拉起之后，同层内尚未提交的模块
     *   先由 AP mailbox worker 并发做只读 ELF 前置解析（依赖名段遍历，栈上
     *   ParseCtx，不分配堆、不取治理锁），结果记入本条目私有 prep 记录；BSP
     *   随后仍串行完成治理提交。AP 未上线时 mp_mbox_run_parallel 自动退化为
     *   BSP 串行，语义等价。
     * --------------------------------------------------------------------- */
    uint64_t boot_load_t0 = plan_rdtsc();
    for (uint32_t i = 0; i < n_plan; i++)
        g_boot_prep[i] = boot_prep_ctx{};

    uint32_t loaded = 0;
    for (uint32_t lv = 1; lv <= max_level; lv++) {
        uint32_t layer_items[KMOD_MAX_IMAGES];
        uint32_t layer_n = 0;
        for (uint32_t k = 0; k < n_plan; k++) {
            uint32_t i = order[k];
            if (g_boot_plan[i].level != lv) continue;
            layer_items[layer_n++] = i;
        }
        if (layer_n == 0)
            continue;

        /* 阶段二：同层只读 prep 并发投递到在线 AP（无 AP 时串行兜底）。 */
        uint64_t prep_t0 = plan_rdtsc();
        mp_mbox_run_parallel(layer_n, boot_prep_worker, nullptr);
        uint64_t prep_cycles = plan_rdtsc() - prep_t0;
        uint32_t aps = mp_mbox_online_aps();

        for (uint32_t j = 0; j < layer_n; j++) {
            uint32_t i = layer_items[j];
            const boot_prep_ctx *pc = &g_boot_prep[i];
            const kmod_image_t *img = &g_kmod_images[g_boot_plan[i].img];
            /* WARN 子串，安静模式白名单保留，便于门禁核对多核并发。 */
            kmod_log("[kmod] WARN par-prep cpu=%u mod=%s deps=%u rc=%d t=%llu cyc\n",
                    (unsigned)pc->cpu_id, img->name, (unsigned)pc->dep_count,
                    (int)pc->parse_rc, (unsigned long long)pc->cycles);
        }
        kmod_log("[kmod] boot layer %u: prep ap=%u items=%u t=%llu cyc\n",
                 lv, (unsigned)aps, (unsigned)layer_n,
                 (unsigned long long)prep_cycles);

        /* 阶段一：BSP 串行治理提交（依赖先序由 Kahn 层间顺序保证）。 */
        for (uint32_t j = 0; j < layer_n; j++) {
            uint32_t i = layer_items[j];
            boot_plan_node *n = &g_boot_plan[i];
            kmod_image_t *img = &g_kmod_images[n->img];
            if (KmodModuleFind(img->name) != nullptr)
                continue;
            KmodGovLoad(img->name, nullptr, KMOD_LOAD_NORMAL);
        }
    }
    uint64_t boot_load_cycles = plan_rdtsc() - boot_load_t0;
    kmod_log("[kmod] boot load phases: total=%llu cyc ap=%u\n",
             (unsigned long long)boot_load_cycles, (unsigned)mp_mbox_online_aps());

    /* ---- 4. 兜底重试：解析后置 provider（如 ssfl_linux ← syscall_proc）。
       沿用原有多轮语义，直到全部就绪或某轮无进展。 */
    uint32_t prev_loaded = 0;
    for (uint32_t pass = 0; pass <= attempted; pass++) {
        uint32_t pass_loaded = 0;
        for (uint32_t i = 0; i < g_kmod_image_count; i++) {
            kmod_image_t *img = &g_kmod_images[i];
            if (img->parse_ret != KMOD_OK || !(img->flags & KMOD_MF_BOOT))
                continue;
            if (KmodModuleFind(img->name) != nullptr) {
                pass_loaded++;
                continue;
            }
            KmodGovLoad(img->name, nullptr, KMOD_LOAD_NORMAL);
            if (KmodModuleFind(img->name) != nullptr)
                pass_loaded++;
        }
        loaded = pass_loaded;
        if (loaded >= attempted) break;
        if (pass > 0u && loaded <= prev_loaded) break;
        prev_loaded = loaded;
    }

    uint32_t failed = 0;
    for (uint32_t i = 0; i < g_kmod_image_count; i++) {
        kmod_image_t *img = &g_kmod_images[i];
        if (img->parse_ret != KMOD_OK || !(img->flags & KMOD_MF_BOOT))
            continue;
        if (KmodModuleFind(img->name) == nullptr) {
            failed++;
            kmod_log("[kmod] boot load FAILED %s@%s rc=%d (unresolved)\n",
                     img->name, img->version, (int)KMOD_ERR_UNRESOLVED);
        }
    }
    kmod_log("[kmod] boot load: %u requested, %u ready, %u failed\n",
             attempted, attempted - failed, failed);
    return KMOD_OK;
}

extern "C" int32_t KmodLoad(const char *name, uint32_t flags)
{
    return KmodGovLoad(name, nullptr, flags);
}

extern "C" int32_t KmodLoadVersion(const char *name, const char *version, uint32_t flags)
{
    return KmodGovLoad(name, version, flags);
}

extern "C" int32_t KmodUnload(const char *name)
{
    return KmodGovUnload(name, 0);
}

extern "C" int32_t KmodHotReplace(const char *name, const char *new_version)
{
    return KmodGovHotReplace(name, new_version, 0);
}

extern "C" int32_t KmodEpochEnter(const char *name)
{
    return KmodEpochEnterInternal(name);
}

extern "C" void KmodEpochExit(const char *name)
{
    KmodEpochExitInternal(name);
}

extern "C" const kmod_stats_t *KmodStats(void)
{
    return &g_kmod_stats;
}

extern "C" uint32_t KmodModuleCount(void)
{
    return g_kmod_module_count;
}

extern "C" int32_t KmodModuleInfoAt(uint32_t index, kmod_module_info_t *out)
{
    if (!out)
        return KMOD_ERR_INVAL;
    uint64_t flags = kmod_lock_acquire(&g_kmod_lock);
    int32_t rc = KMOD_ERR_NOTFOUND;
    if (index < g_kmod_module_count &&
        g_kmod_modules[index].state != KMOD_STATE_EMPTY &&
        g_kmod_modules[index].state != KMOD_STATE_REMOVED) {
        kmod_module_t *m = &g_kmod_modules[index];
        for (uint64_t i = 0; i < sizeof(*out); i++)
            ((uint8_t *)out)[i] = 0;
        for (uint32_t i = 0; i + 1 < KMOD_NAME_MAX && m->name[i]; i++)
            out->name[i] = m->name[i];
        for (uint32_t i = 0; i + 1 < KMOD_VERSION_MAX && m->version[i]; i++)
            out->version[i] = m->version[i];
        out->tier = m->tier;
        out->state = m->state;
        out->flags = m->flags;
        out->caps_granted = m->caps_granted;
        out->caps_denied = m->caps_denied;
        out->refcount = m->refcount;
        out->epoch_active = __atomic_load_n(&m->epoch_active, __ATOMIC_RELAXED);
        out->n_imports = m->n_imports;
        out->n_exports = m->n_exports;
        out->n_deps = m->n_deps;
        out->n_consumers = m->n_consumers;
        out->image_size = m->img.size > 0xffffffffull ? 0xffffffffu
                                                      : (uint32_t)m->img.size;
        out->generation = m->generation;
        rc = KMOD_OK;
    }
    kmod_lock_release(&g_kmod_lock, flags);
    return rc;
}

extern "C" int32_t KmodModuleState(const char *name)
{
    if (!name)
        return KMOD_ERR_INVAL;
    uint64_t flags = kmod_lock_acquire(&g_kmod_lock);
    int32_t rc = KMOD_ERR_NOTFOUND;
    for (uint32_t i = 0; i < g_kmod_module_count; i++) {
        kmod_module_t *m = &g_kmod_modules[i];
        const char *a = m->name;
        const char *b = name;
        while (*a && *a == *b) { a++; b++; }
        if (*a == '\0' && *b == '\0') {
            rc = m->state;
            break;
        }
    }
    kmod_lock_release(&g_kmod_lock, flags);
    return rc;
}

extern "C" int32_t KmodDump(void)
{
    uint64_t flags = kmod_lock_acquire(&g_kmod_lock);
    kmod_log("[kmod] ---- module table (%u) ----\n", g_kmod_module_count);
    for (uint32_t i = 0; i < g_kmod_module_count; i++) {
        kmod_module_t *m = &g_kmod_modules[i];
        kmod_log("[kmod] #%u %s@%s state=%s tier=%u flags=0x%x caps=g:0x%llx d:0x%llx\n",
                 i, m->name, m->version, KmodStateName(m->state),
                 (unsigned)m->tier, (unsigned)m->flags,
                 (unsigned long long)m->caps_granted,
                 (unsigned long long)m->caps_denied);
        kmod_log("[kmod]    img=%lluB gen=%u seq=%llu refcount=%u epoch=%u "
                 "imports=%u exports=%u deps=%u consumers=%u\n",
                 (unsigned long long)m->img.size, m->generation,
                 (unsigned long long)m->load_seq, m->refcount,
                 __atomic_load_n(&m->epoch_active, __ATOMIC_RELAXED),
                 m->n_imports, m->n_exports, m->n_deps, m->n_consumers);
        for (uint32_t d = 0; d < m->n_deps; d++) {
            uint32_t pi = m->deps[d];
            if (pi < g_kmod_module_count)
                kmod_log("[kmod]    edge %s -> %s\n",
                         g_kmod_modules[pi].name, m->name);
        }
    }
    kmod_log("[kmod] ---- stats: load=%llu/%llu unload=%llu/%llu hotswap=%llu/%llu "
             "rollback=%llu cap=%llu cycle=%llu ver=%llu fmt=%llu reloc=%llu "
             "name=%llu policy=%llu busy=%llu seat=%llu sc=%llu/%llu epochwait=%llu "
             "budget=%llu st=%llu/%llu ----\n",
             (unsigned long long)g_kmod_stats.loads_ok,
             (unsigned long long)g_kmod_stats.loads_fail,
             (unsigned long long)g_kmod_stats.unloads_ok,
             (unsigned long long)g_kmod_stats.unloads_fail,
             (unsigned long long)g_kmod_stats.hotswaps_ok,
             (unsigned long long)g_kmod_stats.hotswaps_fail,
             (unsigned long long)g_kmod_stats.rollbacks,
             (unsigned long long)g_kmod_stats.reject_cap,
             (unsigned long long)g_kmod_stats.reject_cycle,
             (unsigned long long)g_kmod_stats.reject_version,
             (unsigned long long)g_kmod_stats.reject_format,
             (unsigned long long)g_kmod_stats.reject_reloc,
             (unsigned long long)g_kmod_stats.reject_name,
             (unsigned long long)g_kmod_stats.reject_policy,
             (unsigned long long)g_kmod_stats.reject_busy,
             (unsigned long long)g_kmod_stats.seat_swaps,
             (unsigned long long)g_kmod_stats.syscall_binds,
             (unsigned long long)g_kmod_stats.syscall_overrides,
             (unsigned long long)g_kmod_stats.epoch_waits,
             (unsigned long long)g_kmod_stats.budget_exceeded,
             (unsigned long long)g_kmod_stats.selftest_pass,
             (unsigned long long)g_kmod_stats.selftest_fail);
    kmod_lock_release(&g_kmod_lock, flags);
    (void)KdllDump();
    return KMOD_OK;
}
