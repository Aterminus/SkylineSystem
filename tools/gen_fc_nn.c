// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/gen_fc_nn.c —— 训练 / 量化 / 导出 SkylineSystem 文件缓存策略网络
 * ============================================================================
 * 产物：kernel/include/fs/fc_nn_weights.h
 *   - 定点权重（int8 + per-tensor Q15 重量化比例 + acc 域 bias）
 *   - fcn_freq_model_v1 / fcn_size_model_v1 两个模型实例
 *   - golden 向量（输入 / 期望 logits / cls / esc），供内核启动自检逐位核对
 *
 * 与 Python 原版的差别只有一处，而且是刻意的：本文件直接
 * `#include <kmod/contracts/fc_nn.h>`，归一化（fcn_log2_q7 / fcn_ratio_q7 /
 * fcn_sratio_q7）与推理（fcn_layer_fwd / fcn_layer_final / fcn_freq_infer）
 * 全部走内核自己的实现。golden 向量就是用内核的推理核算出来的，所以
 * fc.cpp 的启动自检不可能因为"训练侧和内核侧两套实现漂移"而失败。
 *
 * 随机数换成 tools/skyrng.h（xoshiro256** + Box-Muller / Marsaglia-Tsang /
 * Knuth），与 numpy.random.default_rng 的具体数值不同 —— 合成数据只需要
 * 分布形状对，不需要逐位复现某个种子的输出。同一 seed 在任何机器上仍然
 * 产出同一份权重。
 *
 * 数据来源：合成的**量化交易风格**访问流（Zipf 热点 + Gamma 簇状突发 +
 * 微秒级到达间隔），不是真机 trace —— 权重只是**冷启动先验**，不是终点。
 * 部署到真机后由内核的在线自适应层接着学（每核 8 维 logits 偏置，按真实
 * 观测 delta-rule 微调，见 fc_nn.h 的 FCN_BIAS_* 与 fc.cpp/fc_idle.cpp 的
 * 对账逻辑），不需要拿真机 trace 回来重训。
 *
 * 用法（从仓库根）：
 *     tools/bin/gen_fc_nn [--out kernel/include/fs/fc_nn_weights.h]
 * ==========================================================================*/
#include "skytool.h"
#include "skyrng.h"

/* 用相对路径而不是 -I ../kernel/include：内核树里有自己的 errno.h / stdarg.h，
 * 一旦把 kernel/include 加进搜索路径就会盖掉宿主机的系统头。 */
#include "../kernel/include/kmod/contracts/fc_nn.h"

#define F   FCN_FEAT_N
#define HS  FCN_HIST_SLOT
#define HD  FCN_HIST_DIM
#define TT  FCN_TFEAT_N
#define C   FCN_CLASS_N
#define G   FCN_GATE_H
#define H1  FCN_H1
#define H2  FCN_H2
#define SF  FCN_SFEAT_N
#define S1  FCN_S1
#define S2  FCN_S2
#define SHIFT FCN_REQUANT_SHIFT

/* MLP / 逐层量化 / C 数组输出与 gen_nn 共用一份（tools/skymlp.h）。 */
#define SKYMLP_C     FCN_CLASS_N
#define SKYMLP_SHIFT FCN_REQUANT_SHIFT
#include "skymlp.h"

static const double SIZE_MUL[C] = { 64, 128, 192, 256, 320, 384, 512, 768 };

static const int64_t BK_LO[C] = { 0, 1, 2, 4, 8, 16, 32, 64 };
static const int64_t BK_HI[C] = { 0, 1, 3, 7, 15, 31, 63, (int64_t)1 << 30 };

/* 诊断用：mul 的 log2 直方图（桶 0 = 2^-8 … 桶 15 = 2^7）与 need/footprint 均值。 */
static int64_t g_mul_hist[16];
static double  g_need_ratio_sum;
static int64_t g_need_ratio_n;

static int bucket_of(int64_t cnt)
{
    int cls = 0;
    for (int i = 0; i < C; i++)
        if (cnt >= BK_LO[i] && cnt <= BK_HI[i]) cls = i;
    return cls;
}

/* ---- 小工具 ------------------------------------------------------------- */

/* 稳定降序：只有严格更小才往后挪。 */
static void stable_desc(int64_t *ord, int n, const int64_t *key)
{
    for (int i = 0; i < n; i++) ord[i] = i;
    for (int i = 1; i < n; i++) {
        int64_t v = ord[i];
        int j = i - 1;
        while (j >= 0 && key[ord[j]] < key[v]) { ord[j + 1] = ord[j]; j--; }
        ord[j + 1] = v;
    }
}

static int64_t floor_div8(int64_t v)
{
    return (v >= 0) ? (v / 8) : -((-v + 7) / 8);
}

/* ---- 负载模型 ----------------------------------------------------------- */

static const double PROFILE_P[5] = { 0.06, 0.12, 0.22, 0.25, 0.35 };
static const double RATE_T[5] = { 110.0, 24.0, 6.5, 1.7, 0.45 };
static const double BURST_T[5] = { 3.2, 1.4, 0.8, 0.3, 0.2 };

typedef struct {
    int     *prof;
    double  *rate;
    double  *cv;
    int64_t *dl;
    int64_t *fs;
    int     *dirty;
} keys_t;

static void keys_free(keys_t *k)
{
    free(k->prof); free(k->rate); free(k->cv);
    free(k->dl); free(k->fs); free(k->dirty);
}

static void make_keys(sky_rng_t *r, int n, keys_t *k)
{
    k->prof  = (int *)sky_xmalloc(sizeof(int) * (size_t)n);
    k->rate  = (double *)sky_xmalloc(sizeof(double) * (size_t)n);
    k->cv    = (double *)sky_xmalloc(sizeof(double) * (size_t)n);
    k->dl    = (int64_t *)sky_xmalloc(sizeof(int64_t) * (size_t)n);
    k->fs    = (int64_t *)sky_xmalloc(sizeof(int64_t) * (size_t)n);
    k->dirty = (int *)sky_xmalloc(sizeof(int) * (size_t)n);

    double *zipf = (double *)sky_xmalloc(sizeof(double) * (size_t)n);
    double zsum = 0;
    for (int i = 0; i < n; i++) {
        zipf[i] = 1.0 / pow((double)(i + 1), 1.05);
        zsum += zipf[i];
    }
    for (int i = 0; i < n; i++) {
        int p = sky_rng_choice(r, PROFILE_P, 5);
        k->prof[i] = p;
        double rate = RATE_T[p] * (double)n * (zipf[i] / zsum) * 3.0;
        if (rate < 0.05) rate = 0.05;
        if (rate > 180.0) rate = 180.0;
        k->rate[i] = rate;
        k->cv[i] = BURST_T[p];
        int64_t dl;
        if (p == 0) dl = sky_rng_int(r, 512, 2048);
        else if (p == 1) dl = sky_rng_int(r, 1024, 4096);
        else dl = sky_rng_int(r, 2048, 8192);
        k->dl[i] = dl;
        k->fs[i] = dl * sky_rng_int(r, 1, 64);
        k->dirty[i] = (sky_rng_uniform(r) < 0.12) ? 1 : 0;
    }
    free(zipf);
}

/* 每个 key 一个升序 tick 数组；本周期无访问时 len = 0 / ts = NULL。 */
static void draw_accesses(sky_rng_t *r, const keys_t *k, int n, int64_t ticks,
                          int32_t **ts, int32_t *len)
{
    for (int i = 0; i < n; i++) {
        int64_t kk = sky_rng_poisson(r, k->rate[i]);
        if (kk <= 0) { len[i] = 0; ts[i] = NULL; continue; }
        int32_t *t = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)kk);
        if (k->cv[i] > 0.25) {
            /* 突发性：Gamma 累加出簇状到达，再线性铺到 [0, ticks-1]。 */
            double shape = 1.0 / (k->cv[i] * k->cv[i]);
            double *pos = (double *)sky_xmalloc(sizeof(double) * (size_t)kk);
            double acc = 0;
            for (int64_t j = 0; j < kk; j++) {
                acc += sky_rng_gamma(r, shape, 1.0);
                pos[j] = acc;
            }
            double last = pos[kk - 1];
            for (int64_t j = 0; j < kk; j++) {
                double p = (last > 0) ? pos[j] / last : 0.0;
                t[j] = (int32_t)(p * (double)(ticks - 1));
            }
            free(pos);
        } else {
            for (int64_t j = 0; j < kk; j++)
                t[j] = (int32_t)sky_rng_int(r, 0, ticks);
            qsort(t, (size_t)kk, sizeof(int32_t), cmp_i32);
        }
        ts[i] = t;
        len[i] = (int32_t)kk;
    }
}

/* 与内核 fc_nn_touch_hit 同步的 iat / burst EWMA 更新。 */
static void apply_accesses(const int32_t *ts, int32_t n, int64_t tick0,
                           int64_t *last_iat, int64_t *iat_ewma,
                           int64_t *burst_ewma)
{
    for (int32_t j = 0; j < n; j++) {
        int64_t tick = tick0 + ts[j];
        int64_t d = tick - *last_iat;
        *last_iat = tick;
        *iat_ewma = floor_div8(*iat_ewma * 7 + d);
        if (d <= 4) {
            if (*burst_ewma < 0xFFFF) (*burst_ewma)++;
        } else {
            *burst_ewma >>= 1;
        }
    }
}

/* ---- 仿真 --------------------------------------------------------------- */

typedef struct {
    int8_t  *fx;      /* [nf][TT] */
    int32_t *fy;      /* [nf] */
    int64_t  nf;
    int8_t  *sx;      /* [ns][SF] */
    int32_t *sy;      /* [ns] */
    int64_t  ns;
} sim_out_t;

static void simulate(sky_rng_t *r, int n_keys, int epochs, int64_t ticks,
                     double budget_factor, double free_ratio, sim_out_t *out)
{
    keys_t K;
    make_keys(r, n_keys, &K);
    const int64_t *dl = K.dl, *fs = K.fs;

    /* base_budget 必须跟着工作集走。仿真里 48 个 key 的 data_len 总和只有约
     * 215 KB，而 oracle 的 need（覆盖 93~97% 访问所需字节）只有约 41 KB ——
     * 负载是极度 Zipf 偏斜的，热 key 本身就小。如果 base_budget 反而从绝对值
     * 256 KB~4 MB 抽，mul = need/base 就恒远小于 0.25，标签全部塌到档 0/1，
     * 预算头除了"永远缩到最小"什么都学不到。 */
    int64_t footprint = 0;
    for (int i = 0; i < n_keys; i++) footprint += dl[i];
    int64_t base_budget = (int64_t)((double)footprint * budget_factor);
    if (base_budget < 4096) base_budget = 4096;

    /* 内存压力每周期缓慢游走。free_ratio 若整个 run 恒定, sx[1](free_delta)
     * 恒为 0, oracle 也用不上它 —— 那它就只是噪声特征。 */
    double fr = free_ratio;

    int64_t *freq      = (int64_t *)sky_xcalloc((size_t)n_keys, sizeof(int64_t));
    int64_t *io_len    = (int64_t *)sky_xcalloc((size_t)n_keys, sizeof(int64_t));
    int64_t *last_acc  = (int64_t *)sky_xcalloc((size_t)n_keys, sizeof(int64_t));
    int64_t *create    = (int64_t *)sky_xcalloc((size_t)n_keys, sizeof(int64_t));
    int64_t *iat_ewma  = (int64_t *)sky_xmalloc(sizeof(int64_t) * (size_t)n_keys);
    int64_t *burst_ewma = (int64_t *)sky_xcalloc((size_t)n_keys, sizeof(int64_t));
    int64_t *last_iat  = (int64_t *)sky_xcalloc((size_t)n_keys, sizeof(int64_t));
    int64_t *osc       = (int64_t *)sky_xcalloc((size_t)n_keys, sizeof(int64_t));
    int8_t  *hist      = (int8_t *)sky_xcalloc((size_t)n_keys * HS * HD, 1);
    for (int i = 0; i < n_keys; i++) iat_ewma[i] = 64;

    int64_t clock = 0;
    int64_t hits = 0, misses = 0, evictions = 0, ra_evict = 0;
    int64_t prev_hits = 0, prev_misses = 0, prev_evict = 0;
    int64_t total_cache_bytes = 0, smoothed = 0, dirty_bytes = 0;
    int64_t congestion = 0, wb_fail = 0;
    int64_t prev_hit_q10 = 0;
    int64_t prev_free_q10 = (int64_t)(free_ratio * 1024);
    int64_t total_osc = 0;

    /* 预抽 epochs+1 个周期：周期 e 的"下一周期"就是 acc_all[e+1]。 */
    int32_t ***acc_all = (int32_t ***)sky_xmalloc(sizeof(int32_t **) * (size_t)(epochs + 1));
    int32_t **acc_len = (int32_t **)sky_xmalloc(sizeof(int32_t *) * (size_t)(epochs + 1));
    for (int e = 0; e <= epochs; e++) {
        acc_all[e] = (int32_t **)sky_xmalloc(sizeof(int32_t *) * (size_t)n_keys);
        acc_len[e] = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)n_keys);
        draw_accesses(r, &K, n_keys, ticks, acc_all[e], acc_len[e]);
    }

    int64_t *order = (int64_t *)sky_xmalloc(sizeof(int64_t) * (size_t)n_keys);
    int     *resid = (int *)sky_xmalloc(sizeof(int) * (size_t)n_keys);
    int64_t *nxt_cnt = (int64_t *)sky_xmalloc(sizeof(int64_t) * (size_t)n_keys);
    int     *nxt_cls = (int *)sky_xmalloc(sizeof(int) * (size_t)n_keys);
    int8_t  *cur = (int8_t *)sky_xmalloc((size_t)n_keys * F);

    for (int ep = 0; ep < epochs; ep++) {
        int32_t **acc = acc_all[ep];
        int32_t *alen = acc_len[ep];
        int32_t *nlen = acc_len[ep + 1];

        /* 本周期驻留集合：按上周期热度降序装到预算为止。 */
        stable_desc(order, n_keys, freq);
        int64_t cum = 0;
        total_cache_bytes = 0;
        for (int i = 0; i < n_keys; i++) {
            int k = (int)order[i];
            cum += dl[k];
            if (cum <= base_budget) { resid[k] = 1; total_cache_bytes += dl[k]; }
            else resid[k] = 0;
        }
        smoothed = smoothed ? floor_div8(smoothed * 7 + total_cache_bytes)
                           : total_cache_bytes;

        /* 本周期访问：逐 key 更新计数。 */
        int64_t ep_hits = 0, ep_miss = 0;
        for (int i = 0; i < n_keys; i++) {
            int32_t n = alen[i];
            if (n == 0) continue;
            if (resid[i]) ep_hits += n; else ep_miss += n;
            apply_accesses(acc[i], n, clock, &last_iat[i], &iat_ewma[i],
                           &burst_ewma[i]);
            int64_t kk = n;
            int64_t h = freq[i] >> 1;
            if (h < 1) h = 1;
            freq[i] = h + kk;
            io_len[i] = (io_len[i] >> 1) + kk * dl[i];
            last_acc[i] = clock + acc[i][n - 1];
            if (create[i] == 0) create[i] = clock;
        }
        hits += ep_hits;
        misses += ep_miss;

        /* 频率头样本：特征取本周期末状态，标签 = 下一周期访问次数档。 */
        for (int i = 0; i < n_keys; i++) {
            nxt_cnt[i] = nlen[i];
            nxt_cls[i] = bucket_of(nlen[i]);
        }

        int64_t total_freq = 0, tot_io = 0;
        for (int i = 0; i < n_keys; i++) { total_freq += freq[i]; tot_io += io_len[i]; }
        if (total_freq < 1) total_freq = 1;
        if (tot_io < 1) tot_io = 1;
        int64_t hit_all = hits + misses;
        if (hit_all < 1) hit_all = 1;
        int64_t mem_p = (int64_t)((1.0 - free_ratio) * 1024);

        for (int i = 0; i < n_keys; i++) {
            int8_t *c = cur + (size_t)i * F;
            int64_t recency = clock + ticks - last_acc[i];
            int64_t age = clock + ticks - create[i];
            int64_t io_den = freq[i] * dl[i];
            c[0]  = fcn_log2_q7((uint64_t)freq[i], 8);
            c[1]  = fcn_log2_q7((uint64_t)io_len[i], 16);
            c[2]  = fcn_log2_q7((uint64_t)(recency > 0 ? recency : 0), 8);
            c[3]  = fcn_log2_q7((uint64_t)(age > 0 ? age : 0), 10);
            c[4]  = fcn_log2_q7((uint64_t)iat_ewma[i], 8);
            c[5]  = fcn_log2_q7((uint64_t)burst_ewma[i], 6);
            c[6]  = fcn_ratio_q7((uint64_t)io_len[i],
                                 (uint64_t)(io_den > 1 ? io_den : 1));
            c[7]  = fcn_log2_q7((uint64_t)fs[i], 20);
            c[8]  = fcn_ratio_q7((uint64_t)dl[i], (uint64_t)fs[i]);
            c[9]  = fcn_log2_q7((uint64_t)osc[i], 6);
            c[10] = fcn_bool_q7(K.dirty[i]);
            c[11] = fcn_bool_q7(freq[i] == 0);
            c[12] = 0;
            c[13] = fcn_ratio_q7((uint64_t)freq[i], (uint64_t)total_freq);
            c[14] = fcn_ratio_q7((uint64_t)hits, (uint64_t)hit_all);
            c[15] = fcn_ratio_q7((uint64_t)mem_p, 1024);
        }

        for (int i = 0; i < n_keys; i++) {
            int8_t *dst = out->fx + (size_t)out->nf * TT;
            memcpy(dst, cur + (size_t)i * F, F);
            memcpy(dst + F, hist + (size_t)i * HS * HD, HS * HD);
            out->fy[out->nf] = nxt_cls[i];
            out->nf++;
        }

        /* 推进历史窗口：槽 0 写本次的 {iat, burst, io_len, io_density}。 */
        for (int i = 0; i < n_keys; i++) {
            int8_t *h = hist + (size_t)i * HS * HD;
            const int8_t *c = cur + (size_t)i * F;
            memmove(h + HD, h, (size_t)(HS - 1) * HD);
            h[0] = c[4]; h[1] = c[5]; h[2] = c[1]; h[3] = c[6];
        }

        /* 预算头样本：系统级特征 + "下一周期最优预算"标签。
         * oracle：按下一周期访问次数降序累加 data_len，覆盖目标比例的访问所需
         * 字节。高频成分占比高时把覆盖目标提到 97% —— 漏一次热 key 的代价远
         * 高于多缓存几 MB，这个非对称直接写进标签。 */
        stable_desc(order, n_keys, nxt_cnt);
        int64_t tot_next = 0;
        for (int i = 0; i < n_keys; i++) tot_next += nxt_cnt[i];
        if (tot_next < 1) tot_next = 1;
        int topn = n_keys / 20;
        if (topn < 1) topn = 1;
        int64_t top_sum = 0;
        for (int i = 0; i < topn; i++) top_sum += nxt_cnt[order[i]];
        double hft_share = (double)top_sum / (double)tot_next;
        double target = (hft_share > 0.35) ? 0.97 : 0.93;

        double thresh = target * (double)tot_next;
        int cut = n_keys;
        int64_t csum = 0;
        for (int i = 0; i < n_keys; i++) {
            csum += nxt_cnt[order[i]];
            if ((double)csum >= thresh) { cut = i + 1; break; }
        }
        int64_t need = 0;
        for (int i = 0; i < cut; i++) need += dl[order[i]];
        /* 内存上限：缓存不可能涨过物理内存, 所以 free_ratio 必须进标签。
         * 仿真系统总内存取 2×工作集, 预算上限 = 可用内存的一半。少了这一步
         * sx[0] 就是纯噪声, 模型只会去拟合噪声。 */
        double want = (double)need;
        {
            double cap = 0.5 * fr * 2.0 * (double)footprint;
            if (want > cap) want = cap;
        }
        double mul = want / (double)base_budget;
        {
            double l2 = log2(mul > 1e-9 ? mul : 1e-9);
            int hb = (int)floor(l2) + 8;
            if (hb < 0) hb = 0;
            if (hb > 15) hb = 15;
            g_mul_hist[hb]++;
            g_need_ratio_sum += (double)need / (double)footprint;
            g_need_ratio_n++;
        }
        int cls = 0;
        double best = 1e300;
        for (int i = 0; i < C; i++) {
            /* SIZE_MUL 存的是 Q8 值（64=×0.25 … 768=×3.0），mul 是比值，
             * 必须先换算成乘数再比几何距离，否则 argmin 恒为档 0。 */
            double d = fabs(log(mul / (SIZE_MUL[i] / 256.0)));
            if (d < best) { best = d; cls = i; }
        }
        /* 非对称：需求超过所选档位的 15% 就往上挪一档（宁多勿少）。 */
        if (cls < C - 1 &&
            want > SIZE_MUL[cls] / 256.0 * (double)base_budget * 1.15)
            cls++;

        int64_t d_hits = hits - prev_hits;
        int64_t d_miss = misses - prev_misses;
        int64_t d_evict = evictions - prev_evict;
        int64_t dh = d_hits + d_miss;
        if (dh < 1) dh = 1;
        int64_t hit_q10 = (d_hits * 1024) / dh;
        fr += (sky_rng_uniform(r) - 0.5) * 0.06;
        if (fr < 0.04) fr = 0.04;
        if (fr > 0.96) fr = 0.96;
        int64_t free_q10 = (int64_t)(fr * 1024);

        int64_t nxt_cls_bytes[C] = { 0 };
        for (int i = 0; i < n_keys; i++) nxt_cls_bytes[nxt_cls[i]] += dl[i];

        int64_t e_n = (n_keys > 1) ? n_keys : 1;
        int64_t e_ev = (evictions > 1) ? evictions : 1;
        int64_t e_tc = (total_cache_bytes > 1) ? total_cache_bytes : 1;
        int64_t e_sm = (smoothed > 1) ? smoothed : 1;

        int8_t *sx = out->sx + (size_t)out->ns * SF;
        sx[0]  = (int8_t)((free_q10 * 127) / 1024);
        sx[1]  = fcn_sratio_q7(free_q10 - prev_free_q10, 1024);
        sx[2]  = fcn_ratio_q7((uint64_t)total_cache_bytes, (uint64_t)base_budget);
        sx[3]  = (int8_t)((hit_q10 * 127) / 1024);
        sx[4]  = fcn_sratio_q7(hit_q10 - prev_hit_q10, 1024);
        sx[5]  = fcn_ratio_q7((uint64_t)(d_evict > 0 ? d_evict : 0), (uint64_t)e_n);
        sx[6]  = fcn_ratio_q7((uint64_t)ra_evict, (uint64_t)e_ev);
        sx[7]  = fcn_ratio_q7((uint64_t)dirty_bytes, (uint64_t)e_tc);
        sx[8]  = fcn_ratio_q7((uint64_t)congestion, 100);
        sx[9]  = fcn_log2_q7((uint64_t)n_keys, 14);
        sx[10] = fcn_log2_q7((uint64_t)(tot_io / n_keys), 16);
        sx[11] = fcn_log2_q7((uint64_t)(total_freq / n_keys), 8);
        sx[12] = fcn_ratio_q7((uint64_t)total_cache_bytes, (uint64_t)e_sm);
        sx[13] = fcn_ratio_q7((uint64_t)(nxt_cls_bytes[6] + nxt_cls_bytes[7]),
                              (uint64_t)e_tc);
        sx[14] = fcn_ratio_q7((uint64_t)total_osc, (uint64_t)e_n);
        sx[15] = fcn_log2_q7((uint64_t)wb_fail, 6);
        out->sy[out->ns] = cls;
        out->ns++;

        /* 周期推进：衰减 + 淘汰统计。 */
        for (int i = 0; i < n_keys; i++) {
            int64_t f = freq[i];
            if (f > 0) {
                int64_t h2 = f >> 1;
                freq[i] = (h2 > 1) ? h2 : 1;
            } else {
                freq[i] = 0;
            }
            io_len[i] >>= 1;
        }
        int64_t evicted = total_cache_bytes - base_budget;
        if (evicted > 0) {
            int64_t e4 = evicted / 4096;
            evictions += (e4 > 1) ? e4 : 1;
            int64_t dead = 0;
            for (int i = 0; i < n_keys; i++)
                if (nxt_cls[i] == 0) dead += dl[i];
            ra_evict += dead / 4096;
        }
        dirty_bytes = 0;
        for (int i = 0; i < n_keys; i++)
            if (K.dirty[i] && resid[i]) dirty_bytes += dl[i];
        congestion = congestion ? ((congestion - 5 > 0) ? congestion - 5 : 0) : 0;
        if (ep_miss > ep_hits * 3) {
            congestion += 10;
            if (congestion > 100) congestion = 100;
        }
        total_osc = 0;
        for (int i = 0; i < n_keys; i++) total_osc += osc[i];
        for (int i = 0; i < n_keys; i++) osc[i] >>= 1;
        prev_hits = hits; prev_misses = misses; prev_evict = evictions;
        prev_hit_q10 = hit_q10; prev_free_q10 = free_q10;
        clock += ticks;
    }

    for (int e = 0; e <= epochs; e++) {
        for (int i = 0; i < n_keys; i++) free(acc_all[e][i]);
        free(acc_all[e]);
        free(acc_len[e]);
    }
    free(acc_all); free(acc_len);
    free(order); free(resid); free(nxt_cnt); free(nxt_cls); free(cur);
    free(freq); free(io_len); free(last_acc); free(create);
    free(iat_ewma); free(burst_ewma); free(last_iat); free(osc); free(hist);
    keys_free(&K);
}

static void build_dataset(int n_runs, int n_keys, int epochs, int64_t ticks,
                          uint64_t seed, sim_out_t *out)
{
    sky_rng_t r;
    sky_rng_seed(&r, seed);
    for (int i = 0; i < n_runs; i++) {
        /* base_budget = 工作集 × factor，factor 在 [0.08, 2.0] 上对数均匀：
         * 小 factor = 缓存远小于热集（该涨），大 factor = 缓存远大于热集（该缩）。
         * 两头都必须有样本，否则预算头只会单方向输出。下限取 0.08 而不是更低，
         * 是因为 need/footprint 均值约 0.35，factor 再小 mul 就全部顶到档 7。 */
        double factor = 0.08 * pow(2.0 / 0.08, sky_rng_uniform(&r));
        double free_ratio = 0.08 + (0.92 - 0.08) * sky_rng_uniform(&r);
        simulate(&r, n_keys, epochs, ticks, factor, free_ratio, out);
    }
}

/* ---- 输出（层绑定与 emit 留在本文件：fcn_layer_t 是 fc 契约独有的类型） --- */

static fcn_layer_t fc_bind(const qlayer_t *q)
{
    fcn_layer_t L;
    L.w     = q->Wq;
    L.b     = q->bq;
    L.mul   = q->mul;
    L.in    = (uint32_t)q->din;
    L.out   = (uint32_t)q->dout;
    L.shift = FCN_REQUANT_SHIFT;
    L.flags = q->relu ? FCN_LF_RELU : 0u;
    return L;
}

static void emit_layer(sky_buf_t *b, const char *name, const qlayer_t *q,
                       const char *flags)
{
    char buf[128];
    snprintf(buf, sizeof buf, "%s_w", name);
    carr_i8(b, buf, q->Wq, (size_t)q->din * (size_t)q->dout);
    snprintf(buf, sizeof buf, "%s_b", name);
    carr_i32(b, buf, q->bq, (size_t)q->dout);
    sky_buf_printf(b,
                   "static const fcn_layer_t %s = { %s_w, %s_b, %d, %uu, %uu, "
                   "FCN_REQUANT_SHIFT, %s };\n",
                   name, name, name, (int)q->mul,
                   (unsigned)q->dout, (unsigned)q->din, flags);
}

/* ---- main --------------------------------------------------------------- */

int main(int argc, char **argv)
{
    sky_args_t a;
    sky_args_init(&a);
    char *out_arg = NULL;
    int data_only = 0;
    sky_args_opt(&a, "--out", &out_arg, NULL);
    sky_args_opt(&a, "--data-only", NULL, &data_only);
    sky_args_parse(&a, argc, argv);
    const char *out_path = out_arg ? out_arg
                                   : "kernel/include/fs/fc_nn_weights.h";

    const int N_RUNS_TR = 110, N_RUNS_TE = 30;
    const int N_KEYS = 48, EPOCHS = 32;
    const int64_t TICKS = 1000;

    sim_out_t tr, te;
    memset(&tr, 0, sizeof tr);
    memset(&te, 0, sizeof te);
    tr.fx = (int8_t *)sky_xmalloc((size_t)N_RUNS_TR * EPOCHS * N_KEYS * TT);
    tr.fy = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)N_RUNS_TR * EPOCHS * N_KEYS);
    tr.sx = (int8_t *)sky_xmalloc((size_t)N_RUNS_TR * EPOCHS * SF);
    tr.sy = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)N_RUNS_TR * EPOCHS);
    te.fx = (int8_t *)sky_xmalloc((size_t)N_RUNS_TE * EPOCHS * N_KEYS * TT);
    te.fy = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)N_RUNS_TE * EPOCHS * N_KEYS);
    te.sx = (int8_t *)sky_xmalloc((size_t)N_RUNS_TE * EPOCHS * SF);
    te.sy = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)N_RUNS_TE * EPOCHS);

    fprintf(stderr, "[gen_fc_nn] 生成数据 ...\n");
    build_dataset(N_RUNS_TR, N_KEYS, EPOCHS, TICKS, 20261211, &tr);
    build_dataset(N_RUNS_TE, N_KEYS, EPOCHS, TICKS, 777, &te);
    fprintf(stderr, "[gen_fc_nn]   freq: train=%lld test=%lld\n",
            (long long)tr.nf, (long long)te.nf);
    fprintf(stderr, "[gen_fc_nn]   size: train=%lld test=%lld\n",
            (long long)tr.ns, (long long)te.ns);

    /* 档位分布：标签塌缩（某一档吃掉绝大多数样本）时模型只会输出那一档，
     * 光看准确率发现不了，所以先把分布打出来。 */
    {
        long long fb[C] = { 0 }, sb[C] = { 0 };
        for (int64_t i = 0; i < tr.nf; i++) fb[tr.fy[i]]++;
        for (int64_t i = 0; i < tr.ns; i++) sb[tr.sy[i]]++;
        fprintf(stderr, "[gen_fc_nn]   freq 档分布:");
        for (int i = 0; i < C; i++) fprintf(stderr, " %lld", fb[i]);
        fprintf(stderr, "\n[gen_fc_nn]   size 档分布:");
        for (int i = 0; i < C; i++) fprintf(stderr, " %lld", sb[i]);
        fprintf(stderr, "\n");
        long long smax = 0;
        for (int i = 0; i < C; i++) if (sb[i] > smax) smax = sb[i];
        fprintf(stderr, "[gen_fc_nn]   size 最大档占比: %.1f%%\n",
                100.0 * (double)smax / (double)tr.ns);
        fprintf(stderr, "[gen_fc_nn]   need/footprint 均值: %.4f\n",
                g_need_ratio_n ? g_need_ratio_sum / (double)g_need_ratio_n : 0.0);
        fprintf(stderr, "[gen_fc_nn]   mul 直方图 (2^-8..2^7):");
        for (int i = 0; i < 16; i++)
            fprintf(stderr, " %lld", (long long)g_mul_hist[i]);
        fprintf(stderr, "\n");
    }
    if (data_only) return 0;

    /* 特征是 int8，喂给 MLP 时按 s_x = 1/127 还原成实数。 */
    int ntr = (int)tr.nf, nte = (int)te.nf;
    float *Xf_tr = (float *)sky_xmalloc(sizeof(float) * (size_t)ntr * TT);
    float *Xf_te = (float *)sky_xmalloc(sizeof(float) * (size_t)nte * TT);
    float *Xg_tr = (float *)sky_xmalloc(sizeof(float) * (size_t)ntr * F);
    float *Xg_te = (float *)sky_xmalloc(sizeof(float) * (size_t)nte * F);
    for (int i = 0; i < ntr; i++) {
        for (int k = 0; k < TT; k++)
            Xf_tr[(size_t)i * TT + k] = (float)tr.fx[(size_t)i * TT + k] / 127.0f;
        for (int k = 0; k < F; k++)
            Xg_tr[(size_t)i * F + k] = Xf_tr[(size_t)i * TT + k];
    }
    for (int i = 0; i < nte; i++) {
        for (int k = 0; k < TT; k++)
            Xf_te[(size_t)i * TT + k] = (float)te.fx[(size_t)i * TT + k] / 127.0f;
        for (int k = 0; k < F; k++)
            Xg_te[(size_t)i * F + k] = Xf_te[(size_t)i * TT + k];
    }
    int nstr = (int)tr.ns, nste = (int)te.ns;
    float *Xs_tr = (float *)sky_xmalloc(sizeof(float) * (size_t)nstr * SF);
    float *Xs_te = (float *)sky_xmalloc(sizeof(float) * (size_t)nste * SF);
    for (int i = 0; i < nstr; i++)
        for (int k = 0; k < SF; k++)
            Xs_tr[(size_t)i * SF + k] = (float)tr.sx[(size_t)i * SF + k] / 127.0f;
    for (int i = 0; i < nste; i++)
        for (int k = 0; k < SF; k++)
            Xs_te[(size_t)i * SF + k] = (float)te.sx[(size_t)i * SF + k] / 127.0f;

    sky_rng_t rng;
    sky_rng_seed(&rng, 4242);
    float C_freq[C * C], C_size[C * C];
    cost_matrix(C_freq, 1.8f, 1.0f);
    cost_matrix(C_size, 2.6f, 1.0f);

    int d_gate[3] = { F, G, C };
    int d_full[4] = { TT, H1, H2, C };
    int d_size[4] = { SF, S1, S2, C };
    mlp_t gate, full, size;
    mlp_init(&gate, d_gate, 3, &rng);
    mlp_init(&full, d_full, 4, &rng);
    mlp_init(&size, d_size, 4, &rng);

    fprintf(stderr, "[gen_fc_nn] 训练 gate ...\n");
    mlp_fit(&gate, Xg_tr, tr.fy, ntr, C_freq, 110, 256, 3e-3f, &rng);
    fprintf(stderr, "[gen_fc_nn] 训练 full ...\n");
    mlp_fit(&full, Xf_tr, tr.fy, ntr, C_freq, 130, 256, 3e-3f, &rng);
    fprintf(stderr, "[gen_fc_nn] 训练 size ...\n");
    mlp_fit(&size, Xs_tr, tr.sy, nstr, C_size, 160, 256, 3e-3f, &rng);

    /* ---- 浮点精度（诊断） ---- */
    {
        float *og = (float *)sky_xmalloc(sizeof(float) * (size_t)nte * C);
        float *of = (float *)sky_xmalloc(sizeof(float) * (size_t)nte * C);
        float *os = (float *)sky_xmalloc(sizeof(float) * (size_t)nste * C);
        mlp_fwd(&gate, Xg_te, nte, og);
        mlp_fwd(&full, Xf_te, nte, of);
        mlp_fwd(&size, Xs_te, nste, os);
        int64_t ag = 0, af = 0, as = 0;
        for (int i = 0; i < nte; i++) {
            int bg = 0, bf = 0;
            for (int o = 1; o < C; o++) {
                if (og[(size_t)i * C + o] > og[(size_t)i * C + bg]) bg = o;
                if (of[(size_t)i * C + o] > of[(size_t)i * C + bf]) bf = o;
            }
            if (bg == te.fy[i]) ag++;
            if (bf == te.fy[i]) af++;
        }
        for (int i = 0; i < nste; i++) {
            int bs = 0;
            for (int o = 1; o < C; o++)
                if (os[(size_t)i * C + o] > os[(size_t)i * C + bs]) bs = o;
            if (bs == te.sy[i]) as++;
        }
        fprintf(stderr, "[gen_fc_nn] float acc: gate=%.4f full=%.4f size=%.4f\n",
                (double)ag / nte, (double)af / nte, (double)as / nste);

        /* 预算头光看准确率不够：代价敏感训练会主动往上偏一档, 准确率低于多数类
         * 基线也不代表没用。把预测分布 / 真实分布 / 平均代价一起打出来, 和
         * "恒选多数类"的基线比 —— 代价低于基线才算真的学到了东西。 */
        {
            long long pred[C] = { 0 }, truth[C] = { 0 };
            int major = 0;
            double cost_model = 0.0, cost_major = 0.0;
            for (int i = 0; i < nste; i++) truth[te.sy[i]]++;
            for (int o = 1; o < C; o++) if (truth[o] > truth[major]) major = o;
            for (int i = 0; i < nste; i++) {
                int bs = 0;
                for (int o = 1; o < C; o++)
                    if (os[(size_t)i * C + o] > os[(size_t)i * C + bs]) bs = o;
                pred[bs]++;
                cost_model += C_size[(size_t)te.sy[i] * C + bs];
                cost_major += C_size[(size_t)te.sy[i] * C + major];
            }
            fprintf(stderr, "[gen_fc_nn] size 真实档:");
            for (int o = 0; o < C; o++) fprintf(stderr, " %lld", truth[o]);
            fprintf(stderr, "\n[gen_fc_nn] size 预测档:");
            for (int o = 0; o < C; o++) fprintf(stderr, " %lld", pred[o]);
            fprintf(stderr, "\n[gen_fc_nn] size 平均代价: 模型=%.4f 恒选档%d=%.4f\n",
                    cost_model / nste, major, cost_major / nste);
        }
        free(og); free(of); free(os);
    }

    /* ---- 量化 ---- */
    fprintf(stderr, "[gen_fc_nn] 量化 ...\n");
    /* Gate 只吃前 16 列，量化统计要用训练集（与 Python 原版一致）。 */
    int8_t *tr_f16 = (int8_t *)sky_xmalloc((size_t)ntr * F);
    for (int i = 0; i < ntr; i++)
        memcpy(tr_f16 + (size_t)i * F, tr.fx + (size_t)i * TT, F);

    qchain_t gq, fq, sq;
    const int rel_g[MLPMaxL] = { 1, 0, 0 };
    const int rel_f[MLPMaxL] = { 1, 1, 0 };
    const int rel_s[MLPMaxL] = { 1, 1, 0 };
    quantize_chain(tr_f16, ntr, F, &gate, rel_g, &gq);
    quantize_chain(tr.fx, ntr, TT, &full, rel_f, &fq);
    quantize_chain(tr.sx, nstr, SF, &size, rel_s, &sq);
    free(tr_f16);

    fcn_freq_model_t fm;
    fm.gate_l1 = fc_bind(&gq.l[0]); fm.gate_l2 = fc_bind(&gq.l[1]);
    fm.full_l1 = fc_bind(&fq.l[0]); fm.full_l2 = fc_bind(&fq.l[1]); fm.full_l3 = fc_bind(&fq.l[2]);
    fm.gate_tau = 0;
    fm.gate_cover_q10 = 0;
    fcn_size_model_t sm;
    sm.l1 = fc_bind(&sq.l[0]); sm.l2 = fc_bind(&sq.l[1]); sm.l3 = fc_bind(&sq.l[2]);

    /* ---- 级联阈值：让 78% 的样本由 Gate 终结 ---- */
    int32_t *marg = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)nte);
    int32_t *gcls = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)nte);
    for (int i = 0; i < nte; i++) {
        fcn_feat_t f;
        for (int k = 0; k < F; k++) f.cur[k] = te.fx[(size_t)i * TT + k];
        for (int s = 0; s < HS; s++)
            for (int d = 0; d < HD; d++)
                f.hist[s][d] = te.fx[(size_t)i * TT + F + s * HD + d];
        int32_t lg[C];
        fcn_freq_gate(&fm, f.cur, lg);
        marg[i] = fcn_margin_of(lg);
        gcls[i] = (int32_t)fcn_argmax_idx(lg);
    }
    int32_t tau = quantile_tau(marg, nte, 0.22);
    int64_t nesc = 0;
    for (int i = 0; i < nte; i++) if (marg[i] < tau) nesc++;
    double cover = 1.0 - (double)nesc / (double)nte;
    fm.gate_tau = tau;
    fm.gate_cover_q10 = (uint32_t)(cover * 1024.0);

    /* ---- 整条级联在测试集上的准确率 ---- */
    int64_t ok_gate = 0, ok_full = 0, ok_cas = 0, ok_size = 0;
    for (int i = 0; i < nte; i++) {
        fcn_feat_t f;
        for (int k = 0; k < F; k++) f.cur[k] = te.fx[(size_t)i * TT + k];
        for (int s = 0; s < HS; s++)
            for (int d = 0; d < HD; d++)
                f.hist[s][d] = te.fx[(size_t)i * TT + F + s * HD + d];
        fcn_result_t r;
        fcn_freq_infer(&fm, &f, &r);
        if (gcls[i] == te.fy[i]) ok_gate++;
        if ((int32_t)r.cls == te.fy[i]) ok_cas++;
        int32_t lg[C];
        fcn_freq_full(&fm, &f, lg);
        if ((int32_t)fcn_argmax_idx(lg) == te.fy[i]) ok_full++;
    }
    for (int i = 0; i < nste; i++) {
        fcn_result_t r;
        fcn_size_infer(&sm, &te.sx[(size_t)i * SF], &r);
        if ((int32_t)r.cls == te.sy[i]) ok_size++;
    }
    fprintf(stderr,
            "[gen_fc_nn] int8 acc: gate=%.4f full=%.4f cascade=%.4f size=%.4f\n",
            (double)ok_gate / nte, (double)ok_full / nte,
            (double)ok_cas / nte, (double)ok_size / nste);
    fprintf(stderr, "[gen_fc_nn] cascade: tau=%d cover=%.3f\n", (int)tau, cover);

    long mac_g = (long)F * G + (long)G * C;
    long mac_f = (long)TT * H1 + (long)H1 * H2 + (long)H2 * C;
    long mac_s = (long)SF * S1 + (long)S1 * S2 + (long)S2 * C;
    fprintf(stderr, "[gen_fc_nn] MAC: gate=%ld full=%ld size=%ld expected=%.0f\n",
            mac_g, mac_f, mac_s,
            (double)mac_g + (double)nesc / (double)nte * (double)mac_f);

    /* ---- 产出头文件 ---- */
    sky_buf_t b;
    sky_buf_init(&b);
    sky_buf_puts(&b,
        "// SPDX-FileCopyrightText: 2026 Yo-yo-ooo\n"
        "// SPDX-License-Identifier: GPL-2.0-only\n"
        "// 由 tools/gen_fc_nn.c 生成, 勿手改。\n"
        "// 合成数据训练 (量化交易风格访问流), 只作冷启动先验。\n"
        "// 运行时由内核在线自适应: 每核 8 维 logits 偏置按真实观测 delta-rule 微调,\n"
        "// 不需要拿真机 trace 重训 (见 fc_nn.h 的 FCN_BIAS_* 与 fc.cpp/fc_idle.cpp)。\n"
        "#ifndef _SKY_FC_NN_WEIGHTS_H_\n"
        "#define _SKY_FC_NN_WEIGHTS_H_\n"
        "\n"
        "#include <kmod/contracts/fc_nn.h>\n"
        "\n"
        "/* 权重是 static const: fc.cpp 与 fc_idle.cpp 都会 include 本头,\n"
        "   各自拿到一份副本。刻意不做成 extern 单例 —— 两个编译单元共用一份\n"
        "   常量表反而要额外的 .cpp 定义, 而 selftest 本来就要求两边看到完全\n"
        "   相同的字节。 */\n"
        "\n");

    emit_layer(&b, "fcn_g_l1", &gq.l[0], "FCN_LF_RELU");
    emit_layer(&b, "fcn_g_l2", &gq.l[1], "0u");
    emit_layer(&b, "fcn_f_l1", &fq.l[0], "FCN_LF_RELU");
    emit_layer(&b, "fcn_f_l2", &fq.l[1], "FCN_LF_RELU");
    emit_layer(&b, "fcn_f_l3", &fq.l[2], "0u");
    emit_layer(&b, "fcn_s_l1", &sq.l[0], "FCN_LF_RELU");
    emit_layer(&b, "fcn_s_l2", &sq.l[1], "FCN_LF_RELU");
    emit_layer(&b, "fcn_s_l3", &sq.l[2], "0u");

    sky_buf_printf(&b,
        "static const fcn_freq_model_t fcn_freq_model_v1 = {\n"
        "    fcn_g_l1, fcn_g_l2, fcn_f_l1, fcn_f_l2, fcn_f_l3, %d, %uu\n};\n",
        (int)tau, (unsigned)fm.gate_cover_q10);
    sky_buf_puts(&b,
        "static const fcn_size_model_t fcn_size_model_v1 = {\n"
        "    fcn_s_l1, fcn_s_l2, fcn_s_l3\n};\n");

    /* golden 向量：直接用内核推理核算，selftest 不可能失配。 */
    int64_t gi[16], si[16];
    sky_rng_sample(&rng, nte, 16, gi);
    sky_rng_sample(&rng, nste, 16, si);

    int32_t gx[16 * TT], gcls_v[16], gesc[16], glg[16 * C];
    for (int i = 0; i < 16; i++) {
        int j = (int)gi[i];
        for (int k = 0; k < TT; k++) gx[i * TT + k] = te.fx[(size_t)j * TT + k];
        fcn_feat_t f;
        for (int k = 0; k < F; k++) f.cur[k] = (int8_t)gx[i * TT + k];
        for (int s = 0; s < HS; s++)
            for (int d = 0; d < HD; d++)
                f.hist[s][d] = (int8_t)gx[i * TT + F + s * HD + d];
        fcn_result_t r;
        fcn_freq_infer(&fm, &f, &r);
        gcls_v[i] = (int32_t)r.cls;
        gesc[i] = (int32_t)r.escalated;
        for (int k = 0; k < C; k++) glg[i * C + k] = r.logits[k];
    }
    sky_buf_puts(&b, "#define FCN_GOLDEN_N 16\n");
    carr2_i32(&b, "fcn_golden_x", "int8_t", gx, 16, TT);
    carr_i32(&b, "fcn_golden_cls", gcls_v, 16);
    carr_i32(&b, "fcn_golden_esc", gesc, 16);
    carr2_i32(&b, "fcn_golden_lg", "int32_t", glg, 16, C);

    int32_t sxv[16 * SF], scls_v[16], slg[16 * C];
    for (int i = 0; i < 16; i++) {
        int j = (int)si[i];
        for (int k = 0; k < SF; k++) sxv[i * SF + k] = te.sx[(size_t)j * SF + k];
        fcn_result_t r;
        fcn_size_infer(&sm, &te.sx[(size_t)j * SF], &r);
        scls_v[i] = (int32_t)r.cls;
        for (int k = 0; k < C; k++) slg[i * C + k] = r.logits[k];
    }
    sky_buf_puts(&b, "#define FCN_SGOLDEN_N 16\n");
    carr2_i32(&b, "fcn_sgolden_x", "int8_t", sxv, 16, SF);
    carr_i32(&b, "fcn_sgolden_cls", scls_v, 16);
    carr2_i32(&b, "fcn_sgolden_lg", "int32_t", slg, 16, C);

    sky_buf_puts(&b, "\n#endif /* _SKY_FC_NN_WEIGHTS_H_ */\n");

    if (sky_write_file(out_path, b.p, b.len) != 0)
        sky_die("写 %s 失败", out_path);
    fprintf(stderr, "[gen_fc_nn] wrote %s (%zu bytes)\n", out_path, b.len);

    sky_buf_free(&b);
    qchain_free(&gq); qchain_free(&fq); qchain_free(&sq);
    mlp_free(&gate); mlp_free(&full); mlp_free(&size);
    free(Xf_tr); free(Xf_te); free(Xg_tr); free(Xg_te);
    free(Xs_tr); free(Xs_te);
    free(marg); free(gcls);
    free(tr.fx); free(tr.fy); free(tr.sx); free(tr.sy);
    free(te.fx); free(te.fy); free(te.sx); free(te.sy);
    return 0;
}
