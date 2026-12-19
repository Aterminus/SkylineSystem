//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * kernel/include/kmod/contracts/fc_nn.h —— 文件缓存策略的定点推理核（FC-NN v1）
 * ============================================================================
 * 定位：这不是"缓存算法"，是一个**纯函数推理核**。只做整数乘加、逐层重量化、
 * argmax；不做 I/O、不分配、不读写全局状态、不看锁。因此可被三处复用而不产生
 * 语义分叉：fc_idle.cpp 的策略路径、宿主测试（逐位对齐训练侧模拟器）、以及
 * 影子模式（只算不用，用来在实机上采"旧启发式 vs NN"的对照样本）。
 *
 * 两个头，各管一件事：
 *
 *   fcn_size  预算头   16 -> 32 -> 16 -> 8     1152 MAC
 *             预测"下一周期这个 CPU 的文件缓存该给多少字节"。
 *             每核每衰减周期跑一次（≥1000 tick），贵一点无所谓。
 *
 *   fcn_freq  频率头   Gate 16 -> 16 -> 8       384 MAC
 *                      Full 48 -> 64 -> 32 -> 8 5376 MAC
 *             预测"这个条目下一周期还会被访问多少次"，按档位输出。
 *             档位直接决定两件事：淘汰保护（高档不淘汰）与**配额分配**
 *             （每档拿走预算的固定份额 —— 这就是"按频率分配文件缓存"）。
 *             走级联：Gate 自信就到此为止，不自信才升级 Full。
 *
 * 为什么档位 7 叫 HFT：量化交易的行情/委托流是"极少数 key 极高频 + 长尾极冷"
 * 的分布，命中与否的代价高度不对称（漏一次热 key = 丢一笔委托）。所以
 *   1) 频率档位是几何分桶（0 / 1 / 2-3 / 4-7 / 8-15 / 16-31 / 32-63 / 64+），
 *      高频端分辨率更高；
 *   2) 配额份额随档位单调递增（Q10，和 = 1024）；
 *   3) 预算头的特征里直接带 hft_ratio（档位 6/7 的字节占比），让预算跟着
 *      高频成分的占比一起涨。
 *
 * 数值契约（必须与 tools/gen_fc_nn.c 的模拟器逐位一致）：
 *   x, w ∈ int8; acc ∈ int32 精确累加（|acc| <= 64*127*127 < 2^21）
 *   y = clamp( (acc * mul + (1 << (shift-1))) >> shift )   shift = 15
 *   mul = round(s_x * s_w / s_a * 2^15)                    每层一个（per-tensor）
 *   bias 已折算进 acc 域：b_q = round(b / (s_x * s_w))
 *   末层用 fcn_layer_final() 直接输出 raw acc（argmax 对正比例不变）
 *   ReLU 在重量化之后、clamp 之前（与训练侧一致）
 *
 * 确定性：全整数、无浮点、无表驱动分支 —— 同一组权重在任何机器上给出逐位相同
 * 的 logits。这是能挂进 selftest 的前提：file_cache_cpu_init() 用 golden 向量
 * 自检，不一致就整条 NN 路径关掉、退回旧启发式，绝不带病上线。
 *
 * 自适应（部署即学习）：离线训练出来的权重只是冷启动先验，不是要拿真机
 * trace 回去重训的终点。每个 CPU 各自维护一个 8 维 int16 的 logits 偏置向量
 * （FCN_BIAS_MAX / FCN_BIAS_STEP），推理后拿真实观测对账、delta-rule 微调
 * （fcn_bias_update / fcn_bias_apply）。权重 static const 保持逐位不变，
 * selftest 仍盯原始推理核；偏置有界，只在分布漂移时纠偏。
 * ==========================================================================*/
#ifndef _KMOD_CONTRACTS_FC_NN_H_
#define _KMOD_CONTRACTS_FC_NN_H_

#include <stdint.h>
#include <stddef.h>

/* ---- 维度（改动必须升 ABI，训练侧同步） ------------------------------ */
#define FCN_FEAT_N      16   /* 频率头当前特征维 */
#define FCN_HIST_SLOT    8   /* 历史槽数 */
#define FCN_HIST_DIM     4   /* 每槽：iat / burst / io_len / io_density */
#define FCN_TFEAT_N     (FCN_FEAT_N + FCN_HIST_SLOT * FCN_HIST_DIM)  /* 48 */
#define FCN_CLASS_N      8   /* 频率档数 */
#define FCN_GATE_H      16
#define FCN_H1          64
#define FCN_H2          32

#define FCN_SFEAT_N     16   /* 预算头特征维 */
#define FCN_S1          32
#define FCN_S2          16

#define FCN_REQUANT_SHIFT 15

#define FCN_LF_RELU   0x01u
#define FCN_LF_FINAL  0x02u

/* ---- 在线自适应层 (部署即学习, 不需要真机 trace 重训) ------------------
 * 离线训练出的 static const 权重只是**冷启动先验**, 不是终点 —— 真机负载
 * 和合成模拟器不可能同分布, 但把权重改掉代价大、风险高, 所以推理侧只留
 * 一个 8 维 int16 的 logits 偏置向量, 每核各自维护、按真实观测在线学:
 *   - 频率头: 推理时记下当期 access_freq, 下次推理时这段窗口内真实发生的
 *     访问次数归桶即 truth; pred != truth 时 bias[truth] += STEP,
 *     bias[pred] -= STEP (多类感知机的偏置版 delta-rule);
 *   - 预算头: 周期末看利用率/淘汰压力 —— 顶格还在淘汰说明偏小, 长期只用
 *     一点说明偏大, 往对应方向推偏置。
 * 权重不动, 只动偏置; 偏置有界 (|bias| <= FCN_BIAS_MAX), 权重始终是主
 * 信号, 偏置只在分布漂移时把 argmax 掰回来几档。全整数、无分配、无浮点。 */
#define FCN_BIAS_MAX   4096    /* 偏置上下限 (raw acc 单位, 与末层 logits 同域) */
#define FCN_BIAS_STEP   256    /* 每次预测落空推一步的大小 */

/* ---- 频率档位（预测的下一周期访问次数） ------------------------------ */
#define FCN_CLS_DEAD    0   /* 0 次：预读冷数据 / 已死 */
#define FCN_CLS_TRACE   1   /* 1 */
#define FCN_CLS_LOW     2   /* 2-3 */
#define FCN_CLS_MID     3   /* 4-7 */
#define FCN_CLS_HIGH    4   /* 8-15 */
#define FCN_CLS_HOT     5   /* 16-31 */
#define FCN_CLS_ULTRA   6   /* 32-63 */
#define FCN_CLS_HFT     7   /* 64+：量化交易级高频 */

/* 淘汰保护门槛：预测档位 >= HIGH 的条目不因配额/扫描被淘汰 */
#define FCN_PROTECT_CLS  FCN_CLS_HIGH

/* ---- 预算档位（乘数，Q8：256 = x1.0） -------------------------------- */
#define FCN_SIZE_MUL_Q8_0   64u    /* x0.25 */
#define FCN_SIZE_MUL_Q8_1  128u    /* x0.50 */
#define FCN_SIZE_MUL_Q8_2  192u    /* x0.75 */
#define FCN_SIZE_MUL_Q8_3  256u    /* x1.00 */
#define FCN_SIZE_MUL_Q8_4  320u    /* x1.25 */
#define FCN_SIZE_MUL_Q8_5  384u    /* x1.50 */
#define FCN_SIZE_MUL_Q8_6  512u    /* x2.00 */
#define FCN_SIZE_MUL_Q8_7  768u    /* x3.00 */
#define FCN_SIZE_BASE_Q8  256u

/* ---- 配额份额（Q10，八档和 = 1024） ----------------------------------
 * 单调递增：越热的档位拿走越多预算。这是"按频率分配文件缓存"的核心常量，
 * 与训练无关（训练只产出权重），改动不需要重训。 */
#define FCN_SHARE_Q10_0   16u
#define FCN_SHARE_Q10_1   40u
#define FCN_SHARE_Q10_2   72u
#define FCN_SHARE_Q10_3  112u
#define FCN_SHARE_Q10_4  160u
#define FCN_SHARE_Q10_5  192u
#define FCN_SHARE_Q10_6  208u
#define FCN_SHARE_Q10_7  224u

/* ------------------------------------------------------------------------
 * 频率头 16 维当前特征 —— 每项都有确定的 kernel 侧来源，不允许"以后再补"。
 * 归一化到 int8 [-127,127]；归一化函数见下方 fcn_log2_q7 / fcn_ratio_q7，
 * 训练侧必须调用同一套整数公式（不是 numpy 的浮点 log2）。
 *
 *   #  名称            来源（file_cache_entry_t / file_cache_cpu_t）   归一化
 *   0  log_freq        entry->access_freq                              log2/8
 *   1  log_io          entry->total_io_len                             log2/16
 *   2  recency         s->clock - entry->last_access_tick              log2/8
 *   3  age             s->clock - entry->create_tick                   log2/10
 *   4  iat             entry->iat_ewma（到达间隔 EWMA, tick）           log2/8
 *   5  burst           entry->burst_ewma（连续密集访问计数）             log2/6
 *   6  io_density      total_io_len / (access_freq * data_len)          钳 1.0
 *   7  log_fsize       entry->file_size                                log2/20
 *   8  coverage        data_len / file_size                            钳 1.0
 *   9  log_osc         entry->osc_count                                log2/6
 *  10  is_dirty        entry->is_dirty                                 0 / 127
 *  11  is_readahead    entry->access_freq == 0                         0 / 127
 *  12  pinned          entry->pin_count > 0                            0 / 127
 *  13  rel_freq        entry->access_freq / s->total_cache_freq        钳 1.0
 *  14  cpu_hit_rate    s->hits / (s->hits + s->misses)                 钳 1.0
 *  15  mem_pressure    1 - PMM::FreePages() / PMM::pmm_bitmap_pages    钳 1.0
 *
 * 历史槽（Full 独有）：每槽 4 维 = {iat, burst, io_len, io_density}，槽 0 最新；
 * 每次推理右移一格，无额外采样。
 *
 * 预算头 16 维（全部来自 file_cache_cpu_t + PMM）：
 *   #  名称            来源                                          归一化
 *   0  free_ratio      PMM::FreePages() / pmm_bitmap_pages            钳 1.0
 *   1  free_delta      (free_ratio - 上一周期 free_ratio)             钳 ±1
 *   2  cache_fill      total_cache_bytes / nn_base_soft (x1.0 基准预算) 钳 1.0
 *   3  hit_rate        Δhits / (Δhits + Δmisses) 本周期               钳 1.0
 *   4  hit_delta       (hit_rate - 上一周期 hit_rate)                 钳 ±1
 *   5  evict_rate      Δevictions / total_entries                     钳 1.0
 *   6  ra_waste        readahead_evictions / evictions                钳 1.0
 *   7  dirty_ratio     dirty_cache_bytes / total_cache_bytes          钳 1.0
 *   8  congestion      io_congestion / 100                            钳 1.0
 *   9  log_entries     total_entries                                  log2/14
 *  10  log_avg_io      avg_io_cache                                   log2/16
 *  11  log_avg_freq    avg_freq_cache                                 log2/8
 *  12  burst_index     窗口内 IO 峰均比 (峰值 / 均值)                  钳 1.0
 *  13  hft_ratio       (cls6 + cls7 字节) / total_cache_bytes         钳 1.0
 *  14  osc_pressure    total_oscillations / total_entries             钳 1.0
 *  15  log_wb_fail     total_writeback_failures                       log2/6
 * ---------------------------------------------------------------------- */

typedef struct fcn_feat {
    int8_t cur[FCN_FEAT_N];
    int8_t hist[FCN_HIST_SLOT][FCN_HIST_DIM];
} fcn_feat_t;

typedef struct fcn_layer {
    const int8_t  *w;        /* [out][in] 行主序 */
    const int32_t *b;        /* [out]，已折算进 acc 域 */
    int32_t        mul;      /* Q15 重量化比例 */
    uint32_t       in;
    uint32_t       out;
    uint8_t        shift;
    uint8_t        flags;
} fcn_layer_t;

typedef struct fcn_freq_model {
    fcn_layer_t gate_l1, gate_l2;          /* 16 -> 16 -> 8 */
    fcn_layer_t full_l1, full_l2, full_l3; /* 48 -> 64 -> 32 -> 8 */
    int32_t     gate_tau;                  /* top1-top2 < tau 则升级 */
    uint32_t    gate_cover_q10;            /* 标定覆盖率（诊断，不参与决策） */
} fcn_freq_model_t;

typedef struct fcn_size_model {
    fcn_layer_t l1, l2, l3;                /* 16 -> 32 -> 16 -> 8 */
} fcn_size_model_t;

typedef struct fcn_result {
    int32_t logits[FCN_CLASS_N];
    int32_t margin;      /* top1 - top2（raw acc 单位） */
    uint8_t cls;         /* 0..7 */
    uint8_t escalated;   /* 1 = 走了 Full（频率头）/ 无意义（预算头恒 0） */
} fcn_result_t;

/* 本头同时被 C（gen_fc_nn.c / fc_nn_bench.c）和 C++（fc.cpp / fc_idle.cpp）包含，
 * _Static_assert 是 C11 的写法，gcc 的 C++ 前端不认，统一走宏。 */
#if defined(__cplusplus)
#define FCN_ABI_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define FCN_ABI_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

FCN_ABI_ASSERT(sizeof(fcn_feat_t) == 48u, "fcn_feat_t ABI freeze");
FCN_ABI_ASSERT(sizeof(fcn_layer_t) == 32u, "fcn_layer_t ABI freeze");
FCN_ABI_ASSERT(sizeof(fcn_result_t) == 40u, "fcn_result_t ABI freeze");

/* ---- 归一化（整数、可逐位复现） --------------------------------------
 * 训练侧必须用同一套公式，不允许换成浮点 log2 —— 一旦换，两边的 int8 特征
 * 就会在边界值上差 1，级联升级率与 golden 向量全部对不上。 */

/* floor(log2(v)) 的 Q4 定点近似，再 /div 映射到 [-127,127]。
 * v == 0 → -127（最冷）；v == 1 → 0；v == 2^div → 127。
 *
 * 小数位取的是**尾数的线性** 4 bit，不是 log2(尾数)：v = 2^e * 1.f 时
 * q4 = e*16 + f*16，而真值是 e*16 + log2(1.f)*16。1.f∈[1,2) 上两者最多差 1
 * 个 Q4 单位 —— 这是刻意换来的纯整数实现，训练侧与推理侧共用同一个函数，
 * 所以误差不构成训练/推理错配，只是特征本身带一个已知的小量化偏差。 */
static inline int8_t fcn_log2_q7(uint64_t v, uint32_t div)
{
    if (v == 0) return (int8_t)-127;
    uint32_t e = 63u - (uint32_t)__builtin_clzll(v);   /* floor(log2 v) */
    uint64_t m = v << (63u - e);                       /* 尾数 [1,2) Q63, 前导 1 在 bit 63 */
    /* m >> 59 取到的是最高 5 bit = 前导 1 + 4 bit 尾数, 值域 16..31;
       必须把前导 1 掩掉, 否则 q4 恒多 16 (= log2 单位 +1), 所有 log 特征
       系统性偏高, 且 v == 1 映射到 16 而不是 0、饱和点提前一档。 */
    uint32_t frac = (uint32_t)(m >> 59) & 15u;         /* 4 bit 小数 0..15 */
    int32_t  q4 = (int32_t)(e * 16u + frac);           /* log2(v) in Q4 (线性尾数近似) */
    int32_t  den = (int32_t)(div * 16u);
    int32_t  r = (q4 * 127 + (den >> 1)) / den;        /* 四舍五入 */
    if (r > 127) r = 127;
    if (r < -127) r = -127;
    return (int8_t)r;
}

/* num/den 钳 [0,1] → [0,127] */
static inline int8_t fcn_ratio_q7(uint64_t num, uint64_t den)
{
    if (den == 0) return (int8_t)0;
    if (num >= den) return (int8_t)127;
    return (int8_t)((num * 127u) / den);
}

/* num/den 钳 [-1,1] → [-127,127]（向零取整，与训练侧一致） */
static inline int8_t fcn_sratio_q7(int64_t num, int64_t den)
{
    if (den == 0) return (int8_t)0;
    if (num >= den) return (int8_t)127;
    if (num <= -den) return (int8_t)-127;
    return (int8_t)((num * 127) / den);
}

static inline int8_t fcn_bool_q7(int v) { return v ? (int8_t)127 : (int8_t)0; }

/* ---- 推理核（static inline，无外部依赖） ----------------------------- */

static inline int32_t fcn_requant(int32_t acc, int32_t mul, uint32_t shift)
{
    /* |acc| <= 2^21、|mul| < 2^21 时乘积 < 2^42，无溢出。
       算术右移对负数实现为 floor（GCC/Clang，x86 sar）。 */
    int64_t t = (int64_t)acc * (int64_t)mul;
    t += (int64_t)1 << (shift - 1u);
    return (int32_t)(t >> shift);
}

static inline int8_t fcn_sat8(int32_t v)
{
    if (v > 127) return (int8_t)127;
    if (v < -127) return (int8_t)-127;
    return (int8_t)v;
}

/* 中间层：4 路累加器是必须的 —— 单累加器时 `acc += w*x` 形成 imul(3c)+add(1c)
 * 的依赖链，实测 3.2 cycles/MAC；4 路并联后压到 ~1.1 cycles/MAC（imul 吞吐
 * 1/cycle 成为上限）。见 tests/fc/nn/fc_nn_bench.c。 */
static inline void fcn_layer_fwd(const fcn_layer_t *L, const int8_t *x,
                                 uint32_t in, uint32_t out, int8_t *y)
{
    for (uint32_t o = 0; o < out; o++) {
        const int8_t *row = L->w + (size_t)o * in;
        int32_t a0 = L->b[o], a1 = 0, a2 = 0, a3 = 0;
        uint32_t i = 0;
        for (; i + 4u <= in; i += 4u) {
            a0 += (int32_t)row[i + 0u] * (int32_t)x[i + 0u];
            a1 += (int32_t)row[i + 1u] * (int32_t)x[i + 1u];
            a2 += (int32_t)row[i + 2u] * (int32_t)x[i + 2u];
            a3 += (int32_t)row[i + 3u] * (int32_t)x[i + 3u];
        }
        for (; i < in; i++)
            a0 += (int32_t)row[i] * (int32_t)x[i];
        int32_t acc = (a0 + a1) + (a2 + a3);
        int32_t t = fcn_requant(acc, L->mul, FCN_REQUANT_SHIFT);
        if (L->flags & FCN_LF_RELU)
            t = (t > 0) ? t : 0;
        y[o] = fcn_sat8(t);
    }
}

/* 末层：直接吐 int32 acc，省一次无意义的重量化 */
static inline void fcn_layer_final(const fcn_layer_t *L, const int8_t *x,
                                   uint32_t in, uint32_t out, int32_t *v)
{
    for (uint32_t o = 0; o < out; o++) {
        const int8_t *row = L->w + (size_t)o * in;
        int32_t a0 = L->b[o], a1 = 0, a2 = 0, a3 = 0;
        uint32_t i = 0;
        for (; i + 4u <= in; i += 4u) {
            a0 += (int32_t)row[i + 0u] * (int32_t)x[i + 0u];
            a1 += (int32_t)row[i + 1u] * (int32_t)x[i + 1u];
            a2 += (int32_t)row[i + 2u] * (int32_t)x[i + 2u];
            a3 += (int32_t)row[i + 3u] * (int32_t)x[i + 3u];
        }
        for (; i < in; i++)
            a0 += (int32_t)row[i] * (int32_t)x[i];
        v[o] = (a0 + a1) + (a2 + a3);
    }
}

static inline uint32_t fcn_argmax_idx(const int32_t *v)
{
    uint32_t bi = 0;
    for (uint32_t i = 1; i < FCN_CLASS_N; i++)
        if (v[i] > v[bi]) bi = i;
    return bi;
}

static inline int32_t fcn_margin_of(const int32_t *v)
{
    int32_t b1 = v[0], b2 = INT32_MIN;
    for (uint32_t i = 1; i < FCN_CLASS_N; i++) {
        if (v[i] > b1) { b2 = b1; b1 = v[i]; }
        else if (v[i] > b2) { b2 = v[i]; }
    }
    return (b2 == INT32_MIN) ? b1 : (b1 - b2);
}

/* ---- 在线自适应层的纯函数 --------------------------------------------- */

/* 窗口内真实访问次数 -> 档位。分桶与训练侧 BK_LO/BK_HI 完全一致:
   0 / 1 / 2-3 / 4-7 / 8-15 / 16-31 / 32-63 / 64+ */
static inline uint8_t fcn_cls_of_count(uint64_t cnt)
{
    if (cnt == 0u) return (uint8_t)0u;
    if (cnt == 1u) return (uint8_t)1u;
    if (cnt <= 3u) return (uint8_t)2u;
    if (cnt <= 7u) return (uint8_t)3u;
    if (cnt <= 15u) return (uint8_t)4u;
    if (cnt <= 31u) return (uint8_t)5u;
    if (cnt <= 63u) return (uint8_t)6u;
    return (uint8_t)7u;
}

/* 把在线偏置加到 logits 上并重算 margin / cls。bias 为 nullptr 或全 0
   时结果与原始 argmax 一致 (selftest 走的还是未加偏置的 fcn_*_infer)。 */
static inline void fcn_bias_apply(fcn_result_t *r, const int16_t *bias)
{
    if (!bias) return;
    int32_t v[FCN_CLASS_N];
    for (uint32_t k = 0; k < FCN_CLASS_N; k++) v[k] = r->logits[k] + (int32_t)bias[k];
    r->margin = fcn_margin_of(v);
    r->cls = (uint8_t)fcn_argmax_idx(v);
}

/* 单步 delta-rule: 预测档位 pred 与真实档位 truth 不符时, 把 truth 的
   偏置抬一步、pred 的压一步。有界, 学不飞。 */
static inline void fcn_bias_update(int16_t *bias, uint8_t pred, uint8_t truth)
{
    if (!bias || pred == truth) return;
    if (pred >= FCN_CLASS_N || truth >= FCN_CLASS_N) return;
    int32_t up = (int32_t)bias[truth] + (int32_t)FCN_BIAS_STEP;
    int32_t dn = (int32_t)bias[pred]  - (int32_t)FCN_BIAS_STEP;
    if (up > (int32_t)FCN_BIAS_MAX) up = (int32_t)FCN_BIAS_MAX;
    if (dn < -(int32_t)FCN_BIAS_MAX) dn = -(int32_t)FCN_BIAS_MAX;
    bias[truth] = (int16_t)up;
    bias[pred]  = (int16_t)dn;
}

/* ---- 频率头 ---------------------------------------------------------- */

/* Gate：16 -> 16 -> 8，384 MAC */
static inline void fcn_freq_gate(const fcn_freq_model_t *m,
                                 const int8_t cur[FCN_FEAT_N],
                                 int32_t logits[FCN_CLASS_N])
{
    int8_t h[FCN_GATE_H];
    fcn_layer_fwd(&m->gate_l1, cur, FCN_FEAT_N, FCN_GATE_H, h);
    fcn_layer_final(&m->gate_l2, h, FCN_GATE_H, FCN_CLASS_N, logits);
}

static inline void fcn_freq_pack(const fcn_feat_t *f, int8_t t[FCN_TFEAT_N])
{
    for (uint32_t i = 0; i < FCN_FEAT_N; i++) t[i] = f->cur[i];
    for (uint32_t s = 0; s < FCN_HIST_SLOT; s++)
        for (uint32_t d = 0; d < FCN_HIST_DIM; d++)
            t[FCN_FEAT_N + s * FCN_HIST_DIM + d] = f->hist[s][d];
}

/* Full：48 -> 64 -> 32 -> 8，5376 MAC */
static inline void fcn_freq_full(const fcn_freq_model_t *m, const fcn_feat_t *f,
                                 int32_t logits[FCN_CLASS_N])
{
    int8_t t[FCN_TFEAT_N], h1[FCN_H1], h2[FCN_H2];
    fcn_freq_pack(f, t);
    fcn_layer_fwd(&m->full_l1, t, FCN_TFEAT_N, FCN_H1, h1);
    fcn_layer_fwd(&m->full_l2, h1, FCN_H1, FCN_H2, h2);
    fcn_layer_final(&m->full_l3, h2, FCN_H2, FCN_CLASS_N, logits);
}

/* 级联：Gate 自信就用 Gate，否则升级 Full。cls 恒为 0..7。 */
static inline void fcn_freq_infer(const fcn_freq_model_t *m, const fcn_feat_t *f,
                                  fcn_result_t *out)
{
    fcn_freq_gate(m, f->cur, out->logits);
    out->margin = fcn_margin_of(out->logits);
    out->cls = (uint8_t)fcn_argmax_idx(out->logits);
    out->escalated = 0u;

    if (out->margin < m->gate_tau) {
        fcn_freq_full(m, f, out->logits);
        out->margin = fcn_margin_of(out->logits);
        out->cls = (uint8_t)fcn_argmax_idx(out->logits);
        out->escalated = 1u;
    }
}

/* ---- 预算头 ---------------------------------------------------------- */

/* 16 -> 32 -> 16 -> 8，1152 MAC。escalated 恒 0（无级联）。 */
static inline void fcn_size_infer(const fcn_size_model_t *m,
                                  const int8_t x[FCN_SFEAT_N],
                                  fcn_result_t *out)
{
    int8_t h1[FCN_S1], h2[FCN_S2];
    fcn_layer_fwd(&m->l1, x, FCN_SFEAT_N, FCN_S1, h1);
    fcn_layer_fwd(&m->l2, h1, FCN_S1, FCN_S2, h2);
    fcn_layer_final(&m->l3, h2, FCN_S2, FCN_CLASS_N, out->logits);
    out->margin = fcn_margin_of(out->logits);
    out->cls = (uint8_t)fcn_argmax_idx(out->logits);
    out->escalated = 0u;
}

/* ---- 档位查表 -------------------------------------------------------- */

static inline uint32_t fcn_size_mul_q8(uint32_t cls)
{
    static const uint16_t t[FCN_CLASS_N] = {
        FCN_SIZE_MUL_Q8_0, FCN_SIZE_MUL_Q8_1, FCN_SIZE_MUL_Q8_2, FCN_SIZE_MUL_Q8_3,
        FCN_SIZE_MUL_Q8_4, FCN_SIZE_MUL_Q8_5, FCN_SIZE_MUL_Q8_6, FCN_SIZE_MUL_Q8_7
    };
    return (cls < FCN_CLASS_N) ? (uint32_t)t[cls] : FCN_SIZE_BASE_Q8;
}

static inline uint32_t fcn_share_q10(uint32_t cls)
{
    static const uint16_t t[FCN_CLASS_N] = {
        FCN_SHARE_Q10_0, FCN_SHARE_Q10_1, FCN_SHARE_Q10_2, FCN_SHARE_Q10_3,
        FCN_SHARE_Q10_4, FCN_SHARE_Q10_5, FCN_SHARE_Q10_6, FCN_SHARE_Q10_7
    };
    return (cls < FCN_CLASS_N) ? (uint32_t)t[cls] : FCN_SHARE_Q10_3;
}

#endif /* _KMOD_CONTRACTS_FC_NN_H_ */
