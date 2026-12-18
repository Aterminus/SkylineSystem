// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tests/fc/nn/fc_nn_bench.c —— FC-NN v1 宿主验证 + 基准
 * ----------------------------------------------------------------------------
 * 三件事:
 *   1) golden 向量逐位核对 (与 gen_fc_nn.c 的模拟器对齐) —— 内核启动自检
 *      fc_nn_selftest() 跑的就是这一套;
 *   2) 归一化函数查表核对 —— fcn_log2_q7 / fcn_ratio_q7 / fcn_sratio_q7 是
 *      纯整数, 但"看起来对"和"逐位对"是两回事, 边界值必须钉死;
 *   3) 周期基准 —— -fno-tree-vectorize 是刻意的: 内核 KMOD_CXXFLAGS 是
 *      -mno-sse 标量整数, 让宿主 GCC 向量化的话这里测出来的周期数不可信。
 * ==========================================================================*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

#include <kmod/contracts/fc_nn.h>
#include <fs/fc_nn_weights.h>

static int failures = 0;

#define CHECK(cond, fmt, ...)                                                   \
    do {                                                                        \
        if (!(cond)) {                                                          \
            printf("  FAIL %s:%d  " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
            failures++;                                                         \
        }                                                                       \
    } while (0)

/* ---- 1) golden 核对 ---------------------------------------------------- */
static void check_golden_freq(void)
{
    int bad = 0;
    for (uint32_t i = 0; i < FCN_GOLDEN_N; i++) {
        fcn_feat_t f;
        for (uint32_t k = 0; k < FCN_FEAT_N; k++)
            f.cur[k] = (int8_t)fcn_golden_x[i][k];
        for (uint32_t s = 0; s < FCN_HIST_SLOT; s++)
            for (uint32_t d = 0; d < FCN_HIST_DIM; d++)
                f.hist[s][d] = (int8_t)fcn_golden_x[i][FCN_FEAT_N + s * FCN_HIST_DIM + d];

        fcn_result_t r;
        fcn_freq_infer(&fcn_freq_model_v1, &f, &r);

        if (r.cls != (uint8_t)fcn_golden_cls[i]) {
            printf("  FAIL freq[%u] cls=%u want=%d\n", i, r.cls, fcn_golden_cls[i]);
            bad++;
        }
        if (r.escalated != (uint8_t)fcn_golden_esc[i]) {
            printf("  FAIL freq[%u] esc=%u want=%d\n", i, r.escalated, fcn_golden_esc[i]);
            bad++;
        }
        for (uint32_t k = 0; k < FCN_CLASS_N; k++) {
            if (r.logits[k] != fcn_golden_lg[i][k]) {
                printf("  FAIL freq[%u] logit[%u]=%d want=%d\n",
                       i, k, r.logits[k], fcn_golden_lg[i][k]);
                bad++;
                break;
            }
        }
    }
    printf("[golden/freq] %u 条, %d 处不一致\n", FCN_GOLDEN_N, bad);
    failures += bad;
}

static void check_golden_size(void)
{
    int bad = 0;
    for (uint32_t i = 0; i < FCN_SGOLDEN_N; i++) {
        int8_t x[FCN_SFEAT_N];
        for (uint32_t k = 0; k < FCN_SFEAT_N; k++) x[k] = (int8_t)fcn_sgolden_x[i][k];

        fcn_result_t r;
        fcn_size_infer(&fcn_size_model_v1, x, &r);

        if (r.cls != (uint8_t)fcn_sgolden_cls[i]) {
            printf("  FAIL size[%u] cls=%u want=%d\n", i, r.cls, fcn_sgolden_cls[i]);
            bad++;
        }
        for (uint32_t k = 0; k < FCN_CLASS_N; k++) {
            if (r.logits[k] != fcn_sgolden_lg[i][k]) {
                printf("  FAIL size[%u] logit[%u]=%d want=%d\n",
                       i, k, r.logits[k], fcn_sgolden_lg[i][k]);
                bad++;
                break;
            }
        }
    }
    printf("[golden/size] %u 条, %d 处不一致\n", FCN_SGOLDEN_N, bad);
    failures += bad;
}

/* ---- 2) 归一化查表 ----------------------------------------------------
 * 期望值由 fcn_log2_q7 的实现公式逐步推演得出 (e = floor(log2 v),
 * frac = (v << (63-e)) >> 59 & 15, q4 = e*16 + frac, r = (q4*127 + den/2)/den,
 * den = div*16, 最后钳到 [-127,127])。覆盖: 0 / 1 / 2 的幂 / 2 的幂减一 /
 * 极大值 / 钳位。
 * 注意 v=3 那条: 真值 log2(3)*16 = 25.4, 实现给 24 —— 小数位取的是尾数的线性
 * 4 bit 而不是 log2(尾数), 这是刻意的纯整数近似 (见 fc_nn.h 的注释)。 */
static void check_norm(void)
{
    struct { uint64_t v; uint32_t div; int want; } lt[] = {
        {0ull,          8,  -127},   /* 早退 */
        {1ull,          8,     0},   /* e=0  frac=0  q4=0   */
        {2ull,          8,    16},   /* e=1  frac=0  q4=16  */
        {3ull,          8,    24},   /* e=1  frac=8  q4=24  (真值 25, 线性尾数近似) */
        {4ull,          8,    32},   /* e=2  frac=0  q4=32  */
        {255ull,        8,   126},   /* e=7  frac=15 q4=127 → 126, 尚未钳 */
        {256ull,        8,   127},   /* e=8  frac=0  q4=128 → 127, 恰好到顶 */
        {1024ull,      16,    79},   /* e=10 frac=0  q4=160 → 79 */
        {0x100000ull,  20,   127},   /* e=20 frac=0  q4=320 → 127 */
        {0xFFFFFFFFull, 20,  127},   /* q4=511 → 203, 钳到 127 */
    };
    for (unsigned i = 0; i < sizeof(lt) / sizeof(lt[0]); i++) {
        int got = fcn_log2_q7(lt[i].v, lt[i].div);
        CHECK(got == lt[i].want, "log2_q7(%llu,%u)=%d want=%d",
              (unsigned long long)lt[i].v, lt[i].div, got, lt[i].want);
    }

    struct { uint64_t n, d; int want; } rt[] = {
        {0, 0, 0}, {0, 100, 0}, {50, 100, 63}, {100, 100, 127},
        {200, 100, 127}, {1, 1024, 0},
    };
    for (unsigned i = 0; i < sizeof(rt) / sizeof(rt[0]); i++) {
        int got = fcn_ratio_q7(rt[i].n, rt[i].d);
        CHECK(got == rt[i].want, "ratio_q7(%llu,%llu)=%d want=%d",
              (unsigned long long)rt[i].n, (unsigned long long)rt[i].d, got, rt[i].want);
    }

    struct { int64_t n, d; int want; } st[] = {
        {0, 0, 0}, {0, 1024, 0}, {512, 1024, 63}, {-512, 1024, -63},
        {1024, 1024, 127}, {-1024, 1024, -127}, {5000, 1024, 127},
        {-5000, 1024, -127}, {-1, 1024, 0},   /* 向零取整, 不是 floor */
    };
    for (unsigned i = 0; i < sizeof(st) / sizeof(st[0]); i++) {
        int got = fcn_sratio_q7(st[i].n, st[i].d);
        CHECK(got == st[i].want, "sratio_q7(%lld,%lld)=%d want=%d",
              (long long)st[i].n, (long long)st[i].d, got, st[i].want);
    }

    /* 配额份额必须和 = 1024, 单调递增 —— 改常量时这里会先炸。 */
    uint32_t sum = 0;
    for (uint32_t c = 0; c < FCN_CLASS_N; c++) sum += fcn_share_q10(c);
    CHECK(sum == 1024u, "share sum=%u want 1024", sum);
    for (uint32_t c = 1; c < FCN_CLASS_N; c++)
        CHECK(fcn_share_q10(c) >= fcn_share_q10(c - 1u), "share not monotone at %u", c);

    /* 预算档乘数必须以 x1.0 为锚, 且单调递增。 */
    CHECK(fcn_size_mul_q8(3) == FCN_SIZE_BASE_Q8, "size mul[3] != x1.0");
    for (uint32_t c = 1; c < FCN_CLASS_N; c++)
        CHECK(fcn_size_mul_q8(c) > fcn_size_mul_q8(c - 1u), "size mul not monotone at %u", c);

    printf("[norm] 查表 + 常量自洽完成\n");
}

/* ---- 2.5) 在线自适应层 -------------------------------------------------
 * 偏置层必须是"零偏置 = 原推理核"的恒等扩展, 且 delta-rule 有界。 */
static void check_adaptive(void)
{
    struct { uint64_t cnt; uint8_t want; } ct[] = {
        {0, 0}, {1, 1}, {2, 2}, {3, 2}, {4, 3}, {7, 3}, {8, 4}, {15, 4},
        {16, 5}, {31, 5}, {32, 6}, {63, 6}, {64, 7}, {1ull << 40, 7},
    };
    for (unsigned i = 0; i < sizeof(ct) / sizeof(ct[0]); i++) {
        uint8_t got = fcn_cls_of_count(ct[i].cnt);
        CHECK(got == ct[i].want, "cls_of_count(%llu)=%u want=%u",
              (unsigned long long)ct[i].cnt, (unsigned)got, (unsigned)ct[i].want);
    }

    /* 零偏置: 与原推理核逐位一致 */
    fcn_feat_t f;
    for (uint32_t k = 0; k < FCN_FEAT_N; k++) f.cur[k] = (int8_t)fcn_golden_x[0][k];
    for (uint32_t s = 0; s < FCN_HIST_SLOT; s++)
        for (uint32_t d = 0; d < FCN_HIST_DIM; d++)
            f.hist[s][d] = (int8_t)fcn_golden_x[0][FCN_FEAT_N + s * FCN_HIST_DIM + d];
    fcn_result_t r0, r1;
    fcn_freq_infer(&fcn_freq_model_v1, &f, &r0);
    r1 = r0;
    int16_t zero_bias[FCN_CLASS_N] = {0};
    fcn_bias_apply(&r1, zero_bias);
    CHECK(r1.cls == r0.cls && r1.margin == r0.margin, "zero-bias changed result");

    /* delta-rule: pred!=truth 推一步, 方向对, 并且有界 */
    int16_t b[FCN_CLASS_N] = {0};
    fcn_bias_update(b, 2, 5);
    CHECK(b[5] == (int16_t)FCN_BIAS_STEP && b[2] == -(int16_t)FCN_BIAS_STEP,
          "bias_update step wrong: b[5]=%d b[2]=%d", (int)b[5], (int)b[2]);
    fcn_bias_update(b, 2, 2);   /* pred==truth 不动 */
    CHECK(b[5] == (int16_t)FCN_BIAS_STEP, "bias_update changed on correct pred");
    for (int i = 0; i < 128; i++) fcn_bias_update(b, 2, 5);
    CHECK(b[5] == (int16_t)FCN_BIAS_MAX && b[2] == -(int16_t)FCN_BIAS_MAX,
          "bias_update not clamped: b[5]=%d b[2]=%d", (int)b[5], (int)b[2]);

    /* 偏置真能把 argmax 掰到另一档 (golden[0] 原始 argmax=2, 掰到 0) */
    fcn_result_t r = r0;
    int16_t flip[FCN_CLASS_N] = {0};
    flip[0] = (int16_t)FCN_BIAS_MAX;
    flip[2] = -(int16_t)FCN_BIAS_MAX;
    fcn_bias_apply(&r, flip);
    CHECK(r0.cls == 2u && r.cls == 0u, "bias_apply flip failed: r0.cls=%u r.cls=%u",
          (unsigned)r0.cls, (unsigned)r.cls);

    printf("[adaptive] 分桶 / 零偏置恒等 / delta-rule 有界 / 翻转 检查完成\n");
}

/* ---- 3) 周期基准 ------------------------------------------------------ */
static inline uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint32_t xorshift(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return *s = x;
}

static void bench(void)
{
    enum { N = 20000 };
    static fcn_feat_t feats[N];
    static int8_t sfeat[N][FCN_SFEAT_N];
    uint32_t seed = 12345;
    for (int i = 0; i < N; i++) {
        for (uint32_t k = 0; k < FCN_FEAT_N; k++)
            feats[i].cur[k] = (int8_t)((int)(xorshift(&seed) % 255) - 127);
        for (uint32_t s = 0; s < FCN_HIST_SLOT; s++)
            for (uint32_t d = 0; d < FCN_HIST_DIM; d++)
                feats[i].hist[s][d] = (int8_t)((int)(xorshift(&seed) % 255) - 127);
        for (uint32_t k = 0; k < FCN_SFEAT_N; k++)
            sfeat[i][k] = (int8_t)((int)(xorshift(&seed) % 255) - 127);
    }

    int32_t sink = 0;
    fcn_result_t r;

    uint64_t t0 = now_ns();
    for (int i = 0; i < N; i++) {
        int32_t lg[FCN_CLASS_N];
        fcn_freq_gate(&fcn_freq_model_v1, feats[i].cur, lg);
        sink += lg[fcn_argmax_idx(lg)];
    }
    uint64_t t1 = now_ns();
    double ns_gate = (double)(t1 - t0) / N;

    t0 = now_ns();
    for (int i = 0; i < N; i++) {
        int32_t lg[FCN_CLASS_N];
        fcn_freq_full(&fcn_freq_model_v1, &feats[i], lg);
        sink += lg[fcn_argmax_idx(lg)];
    }
    t1 = now_ns();
    double ns_full = (double)(t1 - t0) / N;

    t0 = now_ns();
    for (int i = 0; i < N; i++) {
        fcn_size_infer(&fcn_size_model_v1, sfeat[i], &r);
        sink += r.cls;
    }
    t1 = now_ns();
    double ns_size = (double)(t1 - t0) / N;

    t0 = now_ns();
    for (int i = 0; i < N; i++) {
        fcn_freq_infer(&fcn_freq_model_v1, &feats[i], &r);
        sink += r.cls;
    }
    t1 = now_ns();
    double ns_cas = (double)(t1 - t0) / N;

    const double mac_g = (double)(FCN_FEAT_N * FCN_GATE_H + FCN_GATE_H * FCN_CLASS_N);
    const double mac_f = (double)(FCN_TFEAT_N * FCN_H1 + FCN_H1 * FCN_H2 + FCN_H2 * FCN_CLASS_N);
    const double mac_s = (double)(FCN_SFEAT_N * FCN_S1 + FCN_S1 * FCN_S2 + FCN_S2 * FCN_CLASS_N);

    printf("[bench] %d 次/项 (sink=%d)\n", N, sink);
    printf("  Gate  %7.0f MAC  %8.1f ns  %5.2f ns/MAC\n", mac_g, ns_gate, ns_gate / mac_g);
    printf("  Full  %7.0f MAC  %8.1f ns  %5.2f ns/MAC\n", mac_f, ns_full, ns_full / mac_f);
    printf("  Size  %7.0f MAC  %8.1f ns  %5.2f ns/MAC\n", mac_s, ns_size, ns_size / mac_s);
    printf("  级联  平均       %8.1f ns  (Gate + 升级率 x Full)\n", ns_cas);
    printf("  模型体积: freq %zu B, size %zu B\n",
           sizeof(fcn_freq_model_v1), sizeof(fcn_size_model_v1));
}

int main(void)
{
    printf("FC-NN v1 宿主验证\n");
    check_norm();
    check_golden_freq();
    check_golden_size();
    check_adaptive();
    bench();
    printf("\n%s  failures=%d\n", failures ? "*** FAILED ***" : "OK", failures);
    return failures ? 1 : 0;
}
