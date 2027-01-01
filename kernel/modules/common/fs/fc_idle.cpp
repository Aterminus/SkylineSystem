// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
// fc_idle.cpp - 文件缓存后台维护与 fsync (拆分自 fc.cpp)
//   idle_handler / tick / 写回冲刷 / fsync / 淘汰扫描
#include <fs/fc.h>
#include <mem/heap.h>
#include <mem/pmm.h>
#include <klib/algorithm/art.h>
#include <pdef.h>
#ifdef __x86_64__
#include <arch/x86_64/pit/pit.h>
/* 冷却重试的墙钟来源: 内核 = PIT 毫秒 */
static inline uint64_t fc_wall_ms(void) { return PIT::TimeSinceBootMS(); }
#else
/* 宿主单元测试 (tests/fc 直接链 fc 源码) 无 PIT: 时间冻结,
   冷却重试在测试中不触发 (测试不模拟 30s 墙钟) */
static inline uint64_t fc_wall_ms(void) { return 0; }
#endif

#include <fs/fc_internal.h>
#include <fs/fc_nn_weights.h>

extern "C" void *__memcpy(void *d, const void *s, uint64_t n);
extern void  spinlock_lock(spinlock_t* lock);
extern void  spinlock_unlock(spinlock_t* lock);

#pragma region Fsync & Background Maintenance

int32_t file_cache_fsync(file_cache_cpu_t *s, uint64_t file_id) {
    if (unlikely(!s)) return -1;

    file_cache_entry_t **flush_list = (file_cache_entry_t**)kmalloc(sizeof(file_cache_entry_t*) * FC_FSYNC_BATCH_SIZE);
    if (unlikely(!flush_list)) return -1;

    int32_t final_rc = 0;
    const uint32_t ncpu = g_num_active_cpus;

    for (uint32_t i = 0; i < ncpu; i++) {
        file_cache_cpu_t *target_s = g_fc_cpus[i];
        if (unlikely(!target_s)) continue;

        while (true) {
            uint32_t flush_cnt = 0;

            spinlock_lock(&target_s->lock);
            file_cache_entry_t *cur = target_s->lru_head;
            while (cur && flush_cnt < FC_FSYNC_BATCH_SIZE) {
                file_cache_entry_t *next = cur->lru_next;
                if (likely(next)) PREFETCH_R(next);   // 优化
                if (cur->file_id == file_id && cur->is_dirty &&
                    cur->state == FC_STATE_CACHED && cur->pin_count == 0) {
                    cur->state = FC_STATE_FLUSHING;
                    cur->pin_count++;
                    flush_list[flush_cnt++] = cur;
                }
                cur = next;
            }
            spinlock_unlock(&target_s->lock);

            if (flush_cnt == 0) break;

            if (likely(target_s->writeback_cb)) {
                for (uint32_t j = 0; j < flush_cnt; j++) {
                    file_cache_entry_t *e = flush_list[j];
                    int32_t rc = target_s->writeback_cb(e->file_id, e->key, e->key_len, e->data, e->data_len);
                    if (likely(rc == 0)) {
                        e->writeback_retries = 0;
                        if (target_s->io_congestion > 0) target_s->io_congestion--;
                    } else {
                        e->writeback_retries++;
                        target_s->io_congestion += 10;
                        if (target_s->io_congestion > 100) target_s->io_congestion = 100;
                        target_s->total_writeback_failures++;
                        final_rc = -1;
                    }
                }
            }

            spinlock_lock(&target_s->lock);
            for (uint32_t j = 0; j < flush_cnt; j++) {
                file_cache_entry_t *e = flush_list[j];
                e->state = FC_STATE_CACHED;
                e->pin_count--;

                if (e->writeback_retries >= 5) e->state = FC_STATE_WRITEBACK_FAILED;

                if (e->writeback_retries == 0 && e->is_dirty) {
                    e->is_dirty = false;
                    target_s->dirty_cache_bytes -= e->data_len;
                }
            }
            spinlock_unlock(&target_s->lock);
        }
    }

    kfree(flush_list);
    return final_rc;
}

#pragma region FC-NN v1 预算头与档位维护

/* ---- 维护遍: 刷新过期档位 + 从零重算档位账本 --------------------------
 * 一次 LRU 走完两件事:
 *   1) 对过期条目重跑频率头 (有预算上限, 防止 idle 被吃满);
 *   2) 从零重算 nn_cls_bytes[]。
 * 账本刻意**不做增量维护** —— 条目的插入/释放散在 promote / readahead /
 * 迁移 / 淘汰 / 失效等 6 处, 任何一处漏更都会静默漂移, 而漂移的账本只会让
 * 预算头的 hft_ratio 变脏、不会报错, 这种错最难查。整条 LRU 走一遍的代价
 * 是每条目一次指针追逐 (1 万条目 ≈ 10us), 换来的是账本永远自洽。 */
#define FC_NN_INFER_BUDGET  96u

static void fc_nn_maintain(file_cache_cpu_t *s)
{
    uint64_t cls_bytes[FCN_CLASS_N];
    for (uint32_t c = 0; c < FCN_CLASS_N; c++) cls_bytes[c] = 0;
    uint32_t inferred = 0;

    file_cache_entry_t *cur = s->lru_head;
    while (cur) {
        file_cache_entry_t *next = cur->lru_next;
        if (unlikely(next && fc_bad_ptr(next))) break; /* 修复(#GP): 链上垃圾指针 */
        if (likely(next)) PREFETCH_R(next);
        if (inferred < FC_NN_INFER_BUDGET)
            inferred += (uint32_t)fc_nn_infer_entry(s, cur);
        uint32_t c = (cur->nn_cls < FCN_CLASS_N) ? cur->nn_cls : 0u;
        cls_bytes[c] += cur->data_len;
        cur = next;
    }

    for (uint32_t c = 0; c < FCN_CLASS_N; c++) s->nn_cls_bytes[c] = cls_bytes[c];
}

/* ---- 预算头特征 ------------------------------------------------------
 * 归一化走 fc_nn.h 的整数公式, 与 tools/gen_fc_nn.c 一一对应。 */
static void fc_nn_build_sfeat(file_cache_cpu_t *s, int8_t x[FCN_SFEAT_N])
{
    uint64_t free_pages  = PMM::FreePages();
    uint64_t total_pages = PMM::pmm_bitmap_pages;
    uint64_t d_hits  = (s->hits      >= s->nn_prev_hits)      ? (s->hits      - s->nn_prev_hits)      : s->hits;
    uint64_t d_miss  = (s->misses    >= s->nn_prev_misses)    ? (s->misses    - s->nn_prev_misses)    : s->misses;
    uint64_t d_evict = (s->evictions >= s->nn_prev_evictions) ? (s->evictions - s->nn_prev_evictions) : s->evictions;

    uint32_t free_q10 = 0u, hit_q10 = 0u;
    if (total_pages > 0) {
        uint64_t fp = (free_pages < total_pages) ? free_pages : total_pages;
        free_q10 = (uint32_t)((fp * 1024u) / total_pages);
    }
    if (d_hits + d_miss > 0) hit_q10 = (uint32_t)((d_hits * 1024u) / (d_hits + d_miss));

    x[0]  = (int8_t)((free_q10 * 127u) / 1024u);
    x[1]  = fcn_sratio_q7((int64_t)free_q10 - (int64_t)s->nn_prev_free_q10, 1024);
    /* 分母是基准预算 nn_base_soft, 不是当前 soft_limit。训练侧模拟器里
       缓存大小恒等于 base_budget, cache_fill 就是 total_cache / base ——
       拿跟着 NN 变的 soft_limit 当分母, 一旦缩到 base/4 比值就恒饱和、
       涨到 3x 又永远偏小, 训练/推理特征对不上。 */
    x[2]  = fcn_ratio_q7(s->total_cache_bytes, s->nn_base_soft);
    x[3]  = (int8_t)((hit_q10 * 127u) / 1024u);
    x[4]  = fcn_sratio_q7((int64_t)hit_q10 - (int64_t)s->nn_prev_hit_q10, 1024);
    x[5]  = fcn_ratio_q7(d_evict, __atomic_load_n(&s->total_entries, __ATOMIC_RELAXED));
    x[6]  = fcn_ratio_q7(s->readahead_evictions, s->evictions);
    x[7]  = fcn_ratio_q7(s->dirty_cache_bytes, s->total_cache_bytes);
    x[8]  = fcn_ratio_q7(s->io_congestion, 100u);
    x[9]  = fcn_log2_q7(__atomic_load_n(&s->total_entries, __ATOMIC_RELAXED), 14u);
    x[10] = fcn_log2_q7(s->avg_io_cache, 16u);
    x[11] = fcn_log2_q7(s->avg_freq_cache, 8u);
    /* 填充突发度: 当前占用 / 平滑占用。平滑值是 1/8 EWMA, 比值 >1 说明工作集
       刚刚跳上来 —— 这是"要不要立刻扩预算"最直接的信号。 */
    x[12] = fcn_ratio_q7(s->total_cache_bytes, s->smoothed_cache_bytes);
    /* 高频成分占比: ULTRA + HFT 两档占了多少缓存。量化交易类负载下这一项
       会顶到接近 1, 预算头据此把预算往上推。 */
    x[13] = fcn_ratio_q7(s->nn_cls_bytes[FCN_CLS_ULTRA] + s->nn_cls_bytes[FCN_CLS_HFT],
                         s->total_cache_bytes);
    x[14] = fcn_ratio_q7(s->total_oscillations, __atomic_load_n(&s->total_entries, __ATOMIC_RELAXED));
    x[15] = fcn_log2_q7(s->total_writeback_failures, 6u);

    s->nn_prev_hits      = s->hits;
    s->nn_prev_misses    = s->misses;
    s->nn_prev_evictions = s->evictions;
    s->nn_prev_hit_q10   = hit_q10;
    s->nn_prev_free_q10  = free_q10;
}

/* ---- 预算头应用 ------------------------------------------------------
 * argmax 在相邻档之间来回跳会让 soft_limit 每周期抖动, 所以加滞回: 连续
 * FC_NN_SIZE_HYST 个周期给出同方向变化才真的改档。 */

/* ---- 空闲页护栏 --------------------------------------------------------
 * soft 上限放开到 base*3 之后, 4 个核全顶格的账面数字是 soft 3x、hard 6x
 * 基准预算 —— 2GB 档无所谓, 64MB 档光缓存就能把 55MiB 可用内存吃空。
 * 所以乘数算出来的 want 还要按**实时空闲页**过一道闸:
 *   - 保留水位 reserve = 总物理页的 1/8, 缓存不许吃到这里以下;
 *   - 本核天花板 = 当前占用 + (空闲页 - reserve)/(2*ncpu), 可正可负:
 *     空闲在线上 = 本核允许涨这么多; 在线下 = 按同一比例往回缩;
 *   - soft 和 hard 都不许超过天花板。hard 也得钳 —— 机器满载时 idle 跑不到,
 *     限位是冻结的, 只有把"冻结时全核一起顶到 hard"的最坏情况也计入,
 *     "空闲不跌破保留水位"才成立 (各核还能涨的量合计 <= 剩余空闲的一半)。
 * 空闲充裕时天花板远大于 base*3, 3 倍预算原样生效; 紧的时候自动收。 */
static uint64_t fc_nn_mem_ceiling(file_cache_cpu_t *s)
{
    int64_t total_pg = (int64_t)PMM::pmm_bitmap_pages;
    if (unlikely(total_pg <= 0)) return UINT64_MAX;   /* 宿主桩无物理内存模型 */

    int64_t free_pg   = (int64_t)PMM::FreePages();
    int64_t ncpu      = (int64_t)(g_num_active_cpus ? g_num_active_cpus : 1u);
    int64_t reserve_pg = total_pg >> 3;
    int64_t share      = ((free_pg - reserve_pg) * 4096) / (2 * ncpu);
    int64_t ceil       = (int64_t)s->total_cache_bytes + share;
    if (ceil < (int64_t)s->nn_min_soft) ceil = (int64_t)s->nn_min_soft;
    return (uint64_t)ceil;
}

/* ---- 预算头在线对账 (部署即学习) --------------------------------------
 * 真机负载和合成模拟器不可能同分布, 所以不要求"拿真机 trace 回去重训" ——
 * 权重 static const 不动, 每核在 nn_size_bias 上在线学: 看上一周期给出的
 * 预算到位没有。
 *   - 预算顶满 (used >= hard*15/16) 还在淘汰 → 给少了, 把偏置往上一档推;
 *   - 预算用了不到 1/4 且一次淘汰都没有    → 给多了, 往下一档推。
 * 护栏/硬上限把 want 压得比档位本身还小时不算"预测偏小"(那是内存不够,
 * 不是头学错了), 不产生反馈。每周期最多一步, 有界 (FCN_BIAS_MAX)。 */
static void fc_nn_size_feedback(file_cache_cpu_t *s)
{
    if (s->nn_epoch == 0u) return;

    uint64_t d_ev = (s->evictions >= s->nn_prev_epoch_evictions)
                    ? (s->evictions - s->nn_prev_epoch_evictions) : s->evictions;
    s->nn_prev_epoch_evictions = s->evictions;
    if (s->total_entries == 0u) return;

    const uint64_t used = s->total_cache_bytes;
    const uint64_t soft = s->soft_limit;
    const uint64_t hard = s->hard_limit;
    const uint32_t cur  = s->nn_size_cls;

    uint64_t raw = (s->nn_base_soft * (uint64_t)fcn_size_mul_q8(cur)) / (uint64_t)FCN_SIZE_BASE_Q8;
    if (raw < s->nn_min_soft) raw = s->nn_min_soft;
    if (raw > s->nn_max_soft) raw = s->nn_max_soft;

    int32_t dir = 0;
    if (hard > 0 && hard >= raw && used >= hard - (hard >> 4) && d_ev > 0u)
        dir = 1;                              /* 顶格了还被淘汰, 且不是护栏掐的 */
    else if (soft > 0 && used < (soft >> 2) && d_ev == 0u)
        dir = -1;                             /* 长期只用四分之一, 给多了 */

    uint32_t tgt = cur;
    if (dir > 0 && cur + 1u < FCN_CLASS_N) tgt = cur + 1u;
    if (dir < 0 && cur > 0u)               tgt = cur - 1u;
    if (tgt != cur) fcn_bias_update(s->nn_size_bias, (uint8_t)cur, (uint8_t)tgt);
}

static void fc_nn_apply_sizing(file_cache_cpu_t *s)
{
    if (unlikely(!s->nn_enabled) || s->nn_base_soft == 0) return;

    fc_nn_size_feedback(s);

    int8_t x[FCN_SFEAT_N];
    fc_nn_build_sfeat(s, x);

    fcn_result_t r;
    fcn_size_infer(&fcn_size_model_v1, x, &r);
    fcn_bias_apply(&r, s->nn_size_bias);     /* 权重不变, 只叠在线偏置 */

    if ((uint32_t)r.cls != s->nn_size_cls) {
        int32_t dir = ((int32_t)r.cls > (int32_t)s->nn_size_cls) ? 1 : -1;
        if (s->nn_size_dir != 0 && dir != s->nn_size_dir) s->nn_size_streak = 0;
        s->nn_size_dir = dir;
        s->nn_size_streak++;
        if (s->nn_size_streak >= FC_NN_SIZE_HYST) {
            s->nn_size_cls    = (uint32_t)r.cls;
            s->nn_size_streak = 0;
            s->nn_size_dir    = 0;
        }
    } else {
        s->nn_size_streak = 0;
        s->nn_size_dir    = 0;
    }

    uint64_t want = (s->nn_base_soft * (uint64_t)fcn_size_mul_q8(s->nn_size_cls))
                    / (uint64_t)FCN_SIZE_BASE_Q8;
    if (want < s->nn_min_soft) want = s->nn_min_soft;
    if (want > s->nn_max_soft) want = s->nn_max_soft;

    /* 空闲页护栏 (见上): ceil >= nn_min_soft, 所以钳完不会掉到下限之下 */
    uint64_t ceil = fc_nn_mem_ceiling(s);
    if (want > ceil) want = ceil;

    s->soft_limit = want;
    uint64_t hard = want * 2u;
    if (hard > ceil) hard = ceil;
    s->hard_limit = hard;
    s->nn_epoch++;
}

#pragma endregion

/* ---- FC-NN 观测口 ----------------------------------------------------
 * file_cache_nn_report() 此前全内核没有任何调用点, 真机上等于没有遥测 —— 预算头
 * 在跑, 但没人看得见。这里补一个**硬上限**的观测口。
 * 注意 file_cache_idle_handler 是 sched_idle() 每次空闲循环调的, 频率极高;
 * 按 nn_epoch 打印会直接把串口刷爆, 就是本轮修掉的那个刷屏 bug。所以用两张
 * per-CPU 静态表限流: 两次打印之间至少隔 FC_NN_REPORT_GAP 次调用, 且每核一生
 * 最多 FC_NN_REPORT_MAX 条。要看长期趋势就调大这两个常量, 别改成无条件打印。 */
#define FC_NN_REPORT_GAP   128u
#define FC_NN_REPORT_MAX   24u

static uint32_t g_fc_nn_report_gap[FC_MAX_CPUS];
static uint32_t g_fc_nn_report_cnt[FC_MAX_CPUS];
static uint8_t  g_fc_nn_probe_done[FC_MAX_CPUS];

void file_cache_idle_handler(file_cache_cpu_t *s) {
    if (unlikely(!s)) return;

    /* idle 上下文也推进衰减：机器长时间没有文件 I/O 时不会永远不老化。 */
    file_cache_maybe_decay(s);

    // phase 0: 离群统计与拥塞控制
    spinlock_lock(&s->lock);
    fc_stats_ctx_t stats_ctx = {0, 0, 0};
    art_iter(&s->oscillate_tree, fc_collect_stats_cb, &stats_ctx);
    if (stats_ctx.count > 0) {
        uint64_t mean_freq = stats_ctx.sum_freq / stats_ctx.count;
        uint64_t mean_io = stats_ctx.sum_io / stats_ctx.count;
        s->avg_freq_cache = mean_freq + (mean_freq >> 2);
        s->avg_io_cache = mean_io + (mean_io >> 2);
    } else {
        s->avg_freq_cache = 2;
        s->avg_io_cache = 4096;
    }

    if (s->io_congestion > 0) s->io_congestion = (s->io_congestion > 5) ? (s->io_congestion - 5) : 0;

    fc_update_averages_internal(s);

    /* FC-NN: 刷新过期档位 + 重算档位账本 + 应用预算头。
       放在 phase 0 的同一临界区里 —— 三者都要读写 s 的统计字段, 分开加锁
       只会拿到互相矛盾的快照。 */
    if (s->nn_enabled) {
        fc_nn_maintain(s);
        fc_nn_apply_sizing(s);
    }
    spinlock_unlock(&s->lock);

    /* FC-NN 遥测。放在解锁之后: report 要读 s 的一堆统计字段, 持自旋锁打串口
       既拖长临界区又可能和 PIT 中断里的 file_cache_tick 撞上。限流见上面的
       FC_NN_REPORT_GAP / FC_NN_REPORT_MAX。 */
    if (s->cpu_id < FC_MAX_CPUS) {
        /* 一次性上线探针 (每核一条): 自检结果和预算基准都不打日志, 而 nn_enabled
           是 0 还是 1 决定了整条 NN 路径开没开 —— 没这条线, 真机上出问题只能猜。 */
        if (!g_fc_nn_probe_done[s->cpu_id]) {
            g_fc_nn_probe_done[s->cpu_id] = 1;
            /* 启动安静期: 每核一条的上线探针也一并静默 (自检失败不影响功能路径,
             * 日志层放开后可重新观察)。 */
            if (!klog_quiet_active())
                printf_("[fc-nn] online cpu=%u en=%u selftest_rc=%d base_soft=%lluK "
                        "min=%lluK max=%lluK\n",
                        s->cpu_id, s->nn_enabled, fc_nn_selftest(),
                        (unsigned long long)(s->nn_base_soft >> 10),
                        (unsigned long long)(s->nn_min_soft >> 10),
                        (unsigned long long)(s->nn_max_soft >> 10));
        }
        if (s->nn_enabled && ++g_fc_nn_report_gap[s->cpu_id] >= FC_NN_REPORT_GAP) {
            g_fc_nn_report_gap[s->cpu_id] = 0;
            if (g_fc_nn_report_cnt[s->cpu_id] < FC_NN_REPORT_MAX) {
                g_fc_nn_report_cnt[s->cpu_id]++;
                file_cache_nn_report(s);
            }
        }
    }

    uint32_t dyn_flush_batch = __atomic_load_n(&s->total_entries, __ATOMIC_RELAXED) / 4;
    if (dyn_flush_batch < 16) dyn_flush_batch = 16;
    if (dyn_flush_batch > 64) dyn_flush_batch = 64;

    file_cache_entry_t **victims = (file_cache_entry_t**)kmalloc(sizeof(file_cache_entry_t*) * dyn_flush_batch * 2);
    if (unlikely(!victims)) return;
    int vic_cnt = 0;

    // phase 1: 回收孤儿节点
    spinlock_lock(&s->lock);
    file_cache_entry_t *cur = s->lru_head;
    while (cur && (uint32_t)vic_cnt < dyn_flush_batch) { /* 修复: 符号比较 */
        file_cache_entry_t *next = cur->lru_next;
        if (unlikely(next && fc_bad_ptr(next))) break; /* 修复(#GP): 链上垃圾指针, 停止 */
        if (likely(next)) PREFETCH_R(next);   // 优化
        if (unlikely(cur->pending_reclaim && cur->pin_count == 0)) {
            void *art_val = art_delete(&s->index, cur->key, cur->key_len);
            if (likely(art_val)) {
                fc_lru_remove(s, cur);
                s->total_cache_bytes -= cur->data_len;
                if (cur->data_len < FC_TINY_FILE_THRESHOLD) s->tiny_cache_bytes -= cur->data_len;
                if (cur->is_dirty) s->dirty_cache_bytes -= cur->data_len;
                s->total_cache_io    -= cur->total_io_len;
                s->total_cache_freq  -= cur->access_freq;
                __atomic_fetch_sub(&s->total_entries, 1, __ATOMIC_RELAXED);
                if (cur->access_freq == 0) s->readahead_evictions++;
                victims[vic_cnt++] = cur;
            }
        }
        cur = next;
    }
    spinlock_unlock(&s->lock);
    for (int i = 0; i < vic_cnt; i++) fc_entry_free(victims[i]);
    vic_cnt = 0;

    // phase 2: 刷脏页
    uint32_t max_flush = dyn_flush_batch;
    if (s->io_congestion >= 90) max_flush = 0;
    else if (s->io_congestion >= 70) max_flush = 1;
    else if (s->io_congestion >= 30) max_flush = dyn_flush_batch / 4;

    file_cache_entry_t **flush_list = NULL;
    uint32_t flush_cnt = 0;

    if (likely(max_flush > 0)) {  
        flush_list = (file_cache_entry_t**)kmalloc(sizeof(file_cache_entry_t*) * max_flush);
        if (unlikely(!flush_list)) { kfree(victims); return; }

        spinlock_lock(&s->lock);
        cur = s->lru_head;
        uint64_t now_tick = fc_wall_ms();   /* 冷却重试时间戳 */
        while (cur && flush_cnt < max_flush) {
            file_cache_entry_t *next = cur->lru_next;
            if (likely(next)) PREFETCH_R(next);   // 优化
            /* WRITEBACK_FAILED 条目按冷却期重试 —— 原过滤条件
               writeback_retries<5 让 FAILED 条目永久不再尝试 (条目滞留
               且脏数据永远写不回)。30s 冷却后重试, 成功即清零重试计数。 */
            bool failed_retry = (cur->state == FC_STATE_WRITEBACK_FAILED &&
                                 cur->is_dirty && cur->pin_count == 0 &&
                                 now_tick - cur->last_access_tick > 30000);
            if (cur->is_dirty && cur->pin_count == 0 &&
                ((cur->state == FC_STATE_CACHED && cur->writeback_retries < 5) ||
                 failed_retry)) {
                cur->state = FC_STATE_FLUSHING;
                cur->pin_count++;
                flush_list[flush_cnt++] = cur;
            }
            cur = next;
        }
        spinlock_unlock(&s->lock);

        if (likely(s->writeback_cb && flush_cnt > 0)) {
            for (uint32_t i = 0; i < flush_cnt; i++) {
                file_cache_entry_t *e = flush_list[i];
                int32_t rc = s->writeback_cb(e->file_id, e->key, e->key_len, e->data, e->data_len);
                if (likely(rc == 0)) {
                    e->writeback_retries = 0;
                    if (s->io_congestion > 0) s->io_congestion--;
                } else {
                    e->writeback_retries++;
                    s->io_congestion += 10;
                    if (s->io_congestion > 100) s->io_congestion = 100;
                    s->total_writeback_failures++;
                }
            }
        }

        spinlock_lock(&s->lock);
        for (uint32_t i = 0; i < flush_cnt; i++) {
            file_cache_entry_t *e = flush_list[i];
            e->pin_count--;
            e->state = (e->writeback_retries >= 5) ? FC_STATE_WRITEBACK_FAILED : FC_STATE_CACHED;
            if (e->writeback_retries == 0 && e->is_dirty) {
                e->is_dirty = false;
                s->dirty_cache_bytes -= e->data_len;
            }
        }
        spinlock_unlock(&s->lock);
    }

    /* phase 3.5: FC-NN 档位配额裁剪 —— 这就是"按频率分配文件缓存"的执行点。
       每个频率档拿走预算的固定份额 (fcn_share_q10, 八档和 = 1024, 单调递增),
       从最冷端往热端扫: 某档已保住 kept[c] 再放不下就淘汰, 放得下就记账。
       因为是从冷端扫起, 被削掉的永远是该档里最冷的条目。

       替代掉原来的"每文件配额 = smoothed * file_size / max_file_size" ——
       那个按文件大小分, 等于"最大的文件拿最多的缓存", 与访问热度无关;
       而且它要临时建一棵 ART 存每文件统计, QEMU 实测抓到过树里读出
       value=0x3 被丢进 kfree, 在**持文件缓存锁**的临界区里 panic, 其余核
       永久自旋 = 整机假死。档位账本只是一个栈上的 8 元素数组, 没有这个问题。 */
    spinlock_lock(&s->lock);
    if (s->nn_enabled) {
        uint64_t budget = (s->soft_limit > 0) ? s->soft_limit : s->smoothed_cache_bytes;
        uint64_t quota[FCN_CLASS_N], kept[FCN_CLASS_N];
        for (uint32_t c = 0; c < FCN_CLASS_N; c++) {
            quota[c] = (budget / 1024u) * (uint64_t)fcn_share_q10(c);
            kept[c]  = 0;
        }

        file_cache_entry_t *e_quota = s->lru_tail;
        uint32_t quota_scan_cnt = 0;
        uint32_t dyn_quota_batch = __atomic_load_n(&s->total_entries, __ATOMIC_RELAXED) / 2;
        if (dyn_quota_batch < 64) dyn_quota_batch = 64;
        if (dyn_quota_batch > 512) dyn_quota_batch = 512;

        while (e_quota && quota_scan_cnt < dyn_quota_batch && (uint32_t)vic_cnt < dyn_flush_batch) {
            if (unlikely(fc_bad_ptr(e_quota))) break; /* 修复(#GP): lru_tail/链上垃圾指针 */
            file_cache_entry_t *prev = e_quota->lru_prev;
            if (likely(prev)) PREFETCH_R(prev);   // 优化: 从尾向头扫描预取前驱
            if (e_quota->pin_count == 0 && e_quota->state == FC_STATE_CACHED && !e_quota->is_dirty) {
                uint32_t c = (e_quota->nn_cls < FCN_CLASS_N) ? e_quota->nn_cls : 0u;
                if (kept[c] + e_quota->data_len > quota[c]) {
                    void *art_val = art_delete(&s->index, e_quota->key, e_quota->key_len);
                    if (likely(art_val)) {
                        fc_lru_remove(s, e_quota);
                        s->total_cache_bytes -= e_quota->data_len;
                        if (e_quota->data_len < FC_TINY_FILE_THRESHOLD) s->tiny_cache_bytes -= e_quota->data_len;
                        s->total_cache_io -= e_quota->total_io_len;
                        s->total_cache_freq -= e_quota->access_freq;
                        __atomic_fetch_sub(&s->total_entries, 1, __ATOMIC_RELAXED);
                        s->evictions++;
                        if (e_quota->access_freq == 0) s->readahead_evictions++;
                        fc_update_oscillate(s, e_quota);
                        victims[vic_cnt++] = e_quota;
                    } else e_quota->pending_reclaim = true;
                } else {
                    kept[c] += e_quota->data_len;
                }
            }
            e_quota = prev;
            quota_scan_cnt++;
        }
    }
    spinlock_unlock(&s->lock);
    for (int i = 0; i < vic_cnt; i++) fc_entry_free(victims[i]);
    vic_cnt = 0;

    // phase 3: 动态由最冷端向最热端判断
    spinlock_lock(&s->lock);
    cur = s->lru_head;
    int32_t scan_cnt = 0;
    uint64_t batch_max_size = 0;
    uint32_t dyn_reverse_scan = __atomic_load_n(&s->total_entries, __ATOMIC_RELAXED) / 4;
    if (dyn_reverse_scan < 32) dyn_reverse_scan = 32;

    while (cur && (uint32_t)scan_cnt < dyn_reverse_scan && (uint32_t)vic_cnt < dyn_flush_batch) {
        file_cache_entry_t *next = cur->lru_next;
        if (unlikely(next && fc_bad_ptr(next))) break; /* 修复(#GP): 链上垃圾指针, 停止 */
        if (likely(next)) PREFETCH_R(next);   // 优化
        if (cur->file_size > batch_max_size) batch_max_size = cur->file_size;
        if (cur->pin_count == 0 && cur->state == FC_STATE_CACHED && !cur->is_dirty) {
            if (file_cache_should_evict(s, cur)) {
                void *art_val = art_delete(&s->index, cur->key, cur->key_len);
                if (likely(art_val)) {
                    fc_lru_remove(s, cur);
                    s->total_cache_bytes -= cur->data_len;
                    if (cur->data_len < FC_TINY_FILE_THRESHOLD) s->tiny_cache_bytes -= cur->data_len;
                    s->total_cache_io    -= cur->total_io_len;
                    s->total_cache_freq  -= cur->access_freq;
                    __atomic_fetch_sub(&s->total_entries, 1, __ATOMIC_RELAXED);
                    s->evictions++;
                    if (cur->access_freq == 0) s->readahead_evictions++;
                    fc_update_oscillate(s, cur);
                    victims[vic_cnt++] = cur;
                } else cur->pending_reclaim = true;
            }
        }
        cur = next;
        scan_cnt++;
    }

    if (batch_max_size > 0) s->max_file_size = (s->max_file_size * 7 + batch_max_size) / 8;

    /* [重建部分] 自适应扫描窗口反馈 (原代码计数器只收不用):
       持续 miss 说明当前窗口内的候选都不满足淘汰条件 → 扩大下轮窗口深挖;
       连续命中则回落到统计基线 (phase 0 已重算)。 */
    if (unlikely(s->evict_miss_count >= 3)) {
        s->evict_scan_window += s->evict_scan_window / 2;
        if (s->evict_scan_window > 512) s->evict_scan_window = 512;
        s->evict_miss_count = 0;
    }

    spinlock_unlock(&s->lock);
    for (int i = 0; i < vic_cnt; i++) fc_entry_free(victims[i]);
    kfree(victims);

    if (flush_list) kfree(flush_list);
}

/* ==================== osc 树衰减 ==================== */
#define FC_OSC_DECAY_MAX_DEL 128   // 修复: 256→128, ctx 约 1.5KB, 控制中断上下文栈深

typedef struct {
    file_cache_cpu_t *s;
    const uint8_t* del_keys[FC_OSC_DECAY_MAX_DEL];
    uint32_t del_lens[FC_OSC_DECAY_MAX_DEL];
    uint32_t del_cnt;
} fc_osc_decay_ctx;

static int fc_osc_decay_cb(void *data, const uint8_t *key, uint32_t key_len, void *value) {
    fc_osc_decay_ctx *ctx = (fc_osc_decay_ctx *)data;
    fc_oscillate_t *osc = (fc_oscillate_t *)value;
    if (unlikely(!osc)) return 0;

    uint64_t old_osc = osc->osc_count;
    osc->osc_count >>= 1;
    ctx->s->total_oscillations -= (old_osc - osc->osc_count);   // 原版账目, 正确保留

    osc->freq >>= 1;
    osc->io_len >>= 1;

    if (unlikely(osc->osc_count == 0 && osc->freq == 0)) {
        if (likely(ctx->del_cnt < FC_OSC_DECAY_MAX_DEL)) {
            ctx->del_keys[ctx->del_cnt] = key;
            ctx->del_lens[ctx->del_cnt] = key_len;
            ctx->del_cnt++;
        }
    }
    /* 修复: 移除 ctx->batch >= 256 → return 1 的扫描上限 ——
       art_iter 每轮从最左叶子起步, 上限导致键序 257+ 的节点
       在前排名热不死时永远不被衰减, freq 只增不减;
       而 stats 回调无上限全树遍历, 均值被未衰减节点污染。 */
    return 0;
}

/* IRQ 上下文（PIT tick）：只做无锁计数与均值更新。
   绝不能在中断里拿 s->lock —— PIT IRQ 可能打断 idle 上下文里已经持有
   该锁的 file_cache_idle_handler，同核自旋等自己 = 必然 STALL。
   代价高的 LRU/ART 衰减移到进程上下文的 file_cache_maybe_decay()。 */
void file_cache_tick(file_cache_cpu_t *s) {
    if (unlikely(!s)) return;
    __atomic_add_fetch(&s->clock, 1, __ATOMIC_RELAXED);
    fc_update_averages_internal(s);
}

/* 进程上下文（get/put/idle）：到点才做衰减，避免中断里做重活。 */
void file_cache_maybe_decay(file_cache_cpu_t *s) {
    if (unlikely(!s)) return;

    /* 快路径：无锁读计数，未到期直接返回（get/put 的热路径只多两次读）。 */
    uint64_t entries = __atomic_load_n(&s->total_entries, __ATOMIC_RELAXED);
    uint64_t period = (entries > 10000u) ? 500u : 1000u;
    if (__atomic_load_n(&s->clock, __ATOMIC_RELAXED) -
        __atomic_load_n(&s->last_decay_tick, __ATOMIC_RELAXED) < period)
        return;

    spinlock_lock(&s->lock);
    entries = __atomic_load_n(&s->total_entries, __ATOMIC_RELAXED);
    period = (entries > 10000u) ? 500u : 1000u;
    if (s->clock - s->last_decay_tick < period) {
        spinlock_unlock(&s->lock);
        return;
    }
    s->last_decay_tick = s->clock;

    {
        uint32_t batch = 0;
        uint32_t nn_done = 0;
        uint32_t dyn_cache_decay_batch = __atomic_load_n(&s->total_entries, __ATOMIC_RELAXED) / 8;
        if (dyn_cache_decay_batch < 32) dyn_cache_decay_batch = 32;
        if (dyn_cache_decay_batch > 256) dyn_cache_decay_batch = 256;

        if (unlikely(!s->decay_cursor)) s->decay_cursor = s->lru_head;
        if (likely(s->decay_cursor)) PREFETCH_RH(s->decay_cursor);   // 优化
        while (likely(s->decay_cursor && batch < dyn_cache_decay_batch)) {
            file_cache_entry_t *e = s->decay_cursor;
            s->decay_cursor = e->lru_next;
            if (likely(s->decay_cursor)) PREFETCH_R(s->decay_cursor);   // 优化

            s->total_cache_io    -= e->total_io_len;
            s->total_cache_freq  -= e->access_freq;
            /* 修复: 衰减下限钳 1 —— freq==1 时 >>= 变 0 会与预读冷数据标记混淆,
               且击穿 should_evict 的震荡保护 (freq==0 分支在保护检查之前) */
            if (likely(e->access_freq > 1)) e->access_freq >>= 1;
            e->total_io_len >>= 1;
            s->total_cache_io    += e->total_io_len;
            s->total_cache_freq  += e->access_freq;
            batch++;

            /* FC-NN: 衰减之后立刻重算档位 —— 光衰减不重算, 条目会带着过期的
               高档位被永久保护 (过期档位 = 乐观偏差, 冷条目永远淘汰不掉)。
               游标覆盖整条 LRU, 每次衰减周期扫一段, 几轮下来全覆盖。 */
            if (nn_done < FC_NN_INFER_BUDGET)
                nn_done += (uint32_t)fc_nn_infer_entry(s, e);
        }

        fc_osc_decay_ctx ctx = {s, {0}, {0}, 0};   // 字段顺序随结构体调整更新
        art_iter(&s->oscillate_tree, fc_osc_decay_cb, &ctx);

        /* 原版账目自洽: 删除条件含 osc_count==0, 此处无需再扣 total_oscillations */
        for (uint32_t i = 0; i < ctx.del_cnt; i++) {
            void *val = art_delete(&s->oscillate_tree, ctx.del_keys[i], ctx.del_lens[i]);
            if (likely(val)) fc_oscillate_free(s, (fc_oscillate_t*)val);
        }
    }
    spinlock_unlock(&s->lock);
}


#pragma endregion
