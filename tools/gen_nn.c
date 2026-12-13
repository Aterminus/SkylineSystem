// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/gen_nn.c —— 训练 / 量化 / 导出 SkylineSystem 调度意图分类器（NN v1）
 * ============================================================================
 * 产物：tests/sched/nn/nn_weights.h
 *   - 定点权重（int8 + per-tensor Q15 重量化比例 + acc 域 bias）
 *   - snn_model_t 实例 snn_model_v1
 *   - golden 向量（输入 / 期望 cls / esc / logits），供 C 侧验证逐位一致
 *
 * 数值契约与 kernel/include/kmod/contracts/sched_nn.h 一一对应：
 *   x_real = s_x * x_q, w_real = s_w * w_q, acc = Σ x_q w_q + b_q
 *   real_out = s_x * s_w * acc,  y_q = real_out / s_out
 *   mul = round(s_x*s_w/s_out * 2^15), b_q = round(b_real/(s_x*s_w))
 *   末层不重量化，直接输出 raw acc（argmax 对正比例不变）
 *   舍入一律 floor(x+0.5)（不用 banker's rounding）
 *
 * 归一化与推理全部走 sched_nn.h 自己的 snn_gate / snn_full / snn_margin_of /
 * snn_argmax_idx —— golden 向量就是用内核推理核算出来的，所以内核侧的启动
 * 自检不可能因为"训练侧一套实现、内核侧另一套"而漂移。
 *
 * 注意：这里用**合成分布**，只验证流水线 / 量化损失 / 级联覆盖率。绝对精度
 * 不可迁移到真机；真机精度必须用真机 trace 重训 —— QEMU/TCG 的时间是假的。
 *
 * 用法（从仓库根）：
 *     tools/bin/gen_nn [--out tests/sched/nn/nn_weights.h]
 * ==========================================================================*/
#include "skytool.h"
#include "skyrng.h"

/* 用相对路径而不是 -I ../kernel/include：内核树里有自己的 errno.h / stdarg.h，
 * 一旦把 kernel/include 加进搜索路径就会盖掉宿主机的系统头。sched_nn.h 自己
 * #include <kmod/kmod_abi.h>，那一个靠 tools/Makefile 里的 -idirafter 解决
 * （排在系统头之后，两边都不冲突）。 */
#include "../kernel/include/kmod/contracts/sched_nn.h"

#define F   SNN_FEAT_N
#define HS  SNN_HIST_SLOT
#define HD  SNN_HIST_DIM
#define TT  SNN_TFEAT_N
#define C   SNN_CLASS_N
#define G   SNN_GATE_H
#define H1  SNN_H1
#define H2  SNN_H2

#define SKYMLP_C     SNN_CLASS_N
#define SKYMLP_SHIFT SNN_REQUANT_SHIFT
#include "skymlp.h"

/* 8 个意图类：0 CURSOR / 1 AUDIO / 2 UI_EVENT / 3 GAME /
 *             4 BATCH  / 5 COMPILER / 6 SHELL / 7 KWORKER */

/* 16 维类中心（归一化 [-1,1]）：
 * wake_period sleep_ratio rq_depth lag weight
 * slice_used ipc llc yield oncpu pinned prio dispatch preempt idle wait */
static const double MU[C][F] = {
    { -0.72,  0.88, -0.92,  0.00, -0.20,  0.22, -0.40, 0.0,  0.83, -0.88, -1.0,  0.10,  0.68,  0.82,  0.52, -0.84 },
    { -0.25,  0.62, -0.72,  0.05, -0.10,  0.48, -0.05, 0.0,  0.35, -0.48, -1.0,  0.20,  0.40,  0.25,  0.30, -0.55 },
    { -0.02,  0.80, -0.62, -0.05,  0.00,  0.18, -0.28, 0.0,  0.70, -0.74, -1.0,  0.10,  0.55,  0.48,  0.40, -0.70 },
    {  0.02,  0.16, -0.50,  0.10,  0.22,  0.72,  0.42, 0.0, -0.62,  0.55, -1.0,  0.55,  0.45,  0.12, -0.15, -0.25 },
    {  0.80, -0.90,  0.05,  0.32, -0.10,  0.90,  0.65, 0.0, -0.85,  0.90, -1.0,  0.05, -0.50, -0.28, -0.60,  0.55 },
    {  0.32, -0.22,  0.50,  0.18,  0.08,  0.78,  0.42, 0.0, -0.45,  0.70, -1.0,  0.10, -0.15, -0.08, -0.35,  0.10 },
    {  0.06,  0.92, -0.85, -0.08,  0.04,  0.12, -0.55, 0.0,  0.76, -0.88, -1.0,  0.10,  0.18,  0.30,  0.55, -0.86 },
    { -0.88,  0.50, -0.80,  0.14,  0.32,  0.28,  0.08, 0.0,  0.08, -0.35,  1.0, -0.35,  0.86,  0.18,  0.28, -0.50 },
};

/* 类内噪声：调大到 float 精度落在 ~0.90（真实意图分类的现实区间）。
 * llc(7) 与 pinned(10) 两维没有可用来源，噪声与潜因子都置 0。 */
static const double SIG_BASE[F] = { 0.20, 0.17, 0.18, 0.20, 0.18, 0.22, 0.22, 0.0,
                                    0.20, 0.19, 0.0, 0.14, 0.22, 0.22, 0.22, 0.22 };
#define SIG_SCALE 1.35

/* 全局潜因子：所有类沿同一方向漂移，制造"类间沿工作负载强度连续过渡"的
 * 真实重叠（纯独立高斯噪声会让 16 维任务过于可分，量化损失被淹没）。 */
static const double U_DIR[F] = { 0.30, -0.22, 0.18, 0.10, 0.05, 0.22, 0.26, 0.0,
                                 -0.24, 0.28, 0.0, 0.02, 0.16, 0.12, -0.18, 0.14 };

/* 历史槽 4 维 = {wake_period, run_len(ipc), ipc, wait}，取自当前特征的
 * 第 0 / 5 / 6 / 15 维。 */
static const int HIST_SRC[HD] = { 0, 5, 6, 15 };

/* float → int8 特征：floor(x*127+0.5) 再钳到 ±127。训练侧与内核侧共用
 * 这一个量化点，不能换成 round()（banker's rounding 在 .5 上会偏）。 */
static int8_t q8(double v)
{
    double f = floor(v * 127.0 + 0.5);
    if (f > 127.0) f = 127.0;
    if (f < -127.0) f = -127.0;
    return (int8_t)f;
}

/* 造一批样本：每类 n_per_class 个，48 维（16 当前 + 8 槽 × 4 维历史）。 */
static void gen(sky_rng_t *r, int n_per_class, float *X, int32_t *y)
{
    for (int c = 0; c < C; c++) {
        for (int i = 0; i < n_per_class; i++) {
            int row = c * n_per_class + i;
            float *x = X + (size_t)row * TT;

            double drift = sky_rng_normal_scaled(r, 0.0, 0.10);
            double u = sky_rng_normal_scaled(r, 0.0, 0.42);
            for (int d = 0; d < F; d++)
                x[d] = (float)(MU[c][d] + drift + u * U_DIR[d]
                               + sky_rng_normal(r) * (SIG_BASE[d] * SIG_SCALE));
            x[5]  += (float)(0.20 * (double)x[1]);
            x[9]  += (float)(0.18 * (1.0 - (double)x[0]));
            x[13] += (float)(0.12 * (double)x[2]);

            /* 历史槽：base 从当前 4 维出发，每槽做一次 EWMA 递推，槽 0 最新。 */
            double b[HD];
            for (int d = 0; d < HD; d++) b[d] = (double)x[HIST_SRC[d]];
            for (int s = 0; s < HS; s++) {
                for (int d = 0; d < HD; d++) {
                    double tgt = MU[c][HIST_SRC[d]]
                               + sky_rng_normal_scaled(r, 0.0, 0.34);
                    b[d] = 0.72 * b[d] + 0.28 * tgt;
                    x[F + s * HD + d] = (float)b[d];
                }
            }
            for (int s = 0; s < HS; s++)
                for (int d = 0; d < HD; d++)
                    x[F + s * HD + d] += (float)sky_rng_normal_scaled(r, 0.0, 0.10);

            y[row] = c;
        }
    }

    /* 洗牌 + clip 到 [-1,1]。clip 是逐元素的，放在洗牌前后等价。 */
    int n = C * n_per_class;
    int64_t *p = (int64_t *)sky_xmalloc(sizeof(int64_t) * (size_t)n);
    for (int i = 0; i < n; i++) p[i] = i;
    sky_rng_shuffle(r, p, n);

    float  *Xs = (float *)sky_xmalloc(sizeof(float) * (size_t)n * TT);
    int32_t *ys = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)n);
    for (int i = 0; i < n; i++) {
        memcpy(Xs + (size_t)i * TT, X + (size_t)p[i] * TT,
               sizeof(float) * TT);
        ys[i] = y[p[i]];
    }
    for (size_t k = 0; k < (size_t)n * TT; k++) {
        float v = Xs[k];
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        X[k] = v;
    }
    memcpy(y, ys, sizeof(int32_t) * (size_t)n);
    free(Xs); free(ys); free(p);
}

/* 取前 F 列（Gate / nohist 只吃当前特征，不看历史窗口）。 */
static void slice_f(const float *X, int n, float *out)
{
    for (int i = 0; i < n; i++)
        memcpy(out + (size_t)i * F, X + (size_t)i * TT, sizeof(float) * F);
}

static void quant_f(const float *X, int n, int dim, int8_t *out)
{
    for (size_t k = 0; k < (size_t)n * (size_t)dim; k++)
        out[k] = q8((double)X[k]);
}

/* ---- 输出 --------------------------------------------------------------- */

static snn_layer_t sn_bind(const qlayer_t *q)
{
    snn_layer_t L;
    L.w     = q->Wq;
    L.b     = q->bq;
    L.mul   = q->mul;
    L.in    = (uint32_t)q->din;
    L.out   = (uint32_t)q->dout;
    L.shift = SNN_REQUANT_SHIFT;
    L.flags = q->relu ? SNN_LF_RELU : 0u;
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
                   "static const snn_layer_t %s = { %s_w, %s_b, %d, %uu, %uu, "
                   "SNN_REQUANT_SHIFT, %s };\n",
                   name, name, name, (int)q->mul,
                   (unsigned)q->dout, (unsigned)q->din, flags);
}

/* ---- main --------------------------------------------------------------- */

int main(int argc, char **argv)
{
    sky_args_t a;
    sky_args_init(&a);
    char *out_arg = NULL;
    sky_args_opt(&a, "--out", &out_arg, NULL);
    sky_args_parse(&a, argc, argv);
    const char *out_path = out_arg ? out_arg : "tests/sched/nn/nn_weights.h";

    sky_rng_t rng;
    sky_rng_seed(&rng, 20261211);

    const int ntr = C * 4200, nte = C * 1200;
    fprintf(stderr, "[gen_nn] 生成数据 ...\n");

    float  *Xtr = (float *)sky_xmalloc(sizeof(float) * (size_t)ntr * TT);
    int32_t *ytr = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)ntr);
    float  *Xte = (float *)sky_xmalloc(sizeof(float) * (size_t)nte * TT);
    int32_t *yte = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)nte);
    gen(&rng, 4200, Xtr, ytr);
    gen(&rng, 1200, Xte, yte);
    fprintf(stderr, "[gen_nn]   train=%d×%d test=%d×%d\n", ntr, TT, nte, TT);

    float *Xg_tr = (float *)sky_xmalloc(sizeof(float) * (size_t)ntr * F);
    float *Xg_te = (float *)sky_xmalloc(sizeof(float) * (size_t)nte * F);
    slice_f(Xtr, ntr, Xg_tr);
    slice_f(Xte, nte, Xg_te);

    /* ---- 训练 ---- */
    mlp_t gate, full, nohist;
    const int d_gate[3]   = { F, G, C };
    const int d_full[4]   = { TT, H1, H2, C };
    const int d_nohist[4] = { F, H1, H2, C };
    mlp_init(&gate,   d_gate,   3, &rng);
    mlp_init(&full,   d_full,   4, &rng);
    mlp_init(&nohist, d_nohist, 4, &rng);

    fprintf(stderr, "[gen_nn] 训练 gate ...\n");
    mlp_fit(&gate, Xg_tr, ytr, ntr, NULL, 130, 256, 3e-3f, &rng);
    fprintf(stderr, "[gen_nn] 训练 full ...\n");
    mlp_fit(&full, Xtr, ytr, ntr, NULL, 150, 256, 3e-3f, &rng);
    /* 对照：同样的 16-64-32-8 深度，但**不给历史窗口** —— 用来把"更强"
     * 归因到信息（历史）而不是参数量。 */
    fprintf(stderr, "[gen_nn] 训练 nohist ...\n");
    mlp_fit(&nohist, Xg_tr, ytr, ntr, NULL, 150, 256, 3e-3f, &rng);

    /* ---- 浮点精度（诊断） ---- */
    double acc_gate_f, acc_full_f, acc_noh_f;
    {
        float *og = (float *)sky_xmalloc(sizeof(float) * (size_t)nte * C);
        float *of = (float *)sky_xmalloc(sizeof(float) * (size_t)nte * C);
        float *on = (float *)sky_xmalloc(sizeof(float) * (size_t)nte * C);
        mlp_fwd(&gate,   Xg_te, nte, og);
        mlp_fwd(&full,   Xte,   nte, of);
        mlp_fwd(&nohist, Xg_te, nte, on);
        int64_t ag = 0, af = 0, an = 0;
        for (int i = 0; i < nte; i++) {
            int bg = 0, bf = 0, bn = 0;
            for (int o = 1; o < C; o++) {
                if (og[(size_t)i * C + o] > og[(size_t)i * C + bg]) bg = o;
                if (of[(size_t)i * C + o] > of[(size_t)i * C + bf]) bf = o;
                if (on[(size_t)i * C + o] > on[(size_t)i * C + bn]) bn = o;
            }
            if (bg == yte[i]) ag++;
            if (bf == yte[i]) af++;
            if (bn == yte[i]) an++;
        }
        acc_gate_f = (double)ag / nte;
        acc_full_f = (double)af / nte;
        acc_noh_f  = (double)an / nte;
        fprintf(stderr, "[gen_nn] float acc: gate=%.4f nohist=%.4f full=%.4f\n",
                acc_gate_f, acc_noh_f, acc_full_f);
        free(og); free(of); free(on);
    }

    /* ---- 量化（统计用训练集，与 Python 原版一致） ---- */
    fprintf(stderr, "[gen_nn] 量化 ...\n");
    int8_t *Xg_tr_q = (int8_t *)sky_xmalloc((size_t)ntr * F);
    int8_t *Xf_tr_q = (int8_t *)sky_xmalloc((size_t)ntr * TT);
    int8_t *Xg_te_q = (int8_t *)sky_xmalloc((size_t)nte * F);
    int8_t *Xf_te_q = (int8_t *)sky_xmalloc((size_t)nte * TT);
    quant_f(Xg_tr, ntr, F,  Xg_tr_q);
    quant_f(Xtr,   ntr, TT, Xf_tr_q);
    quant_f(Xg_te, nte, F,  Xg_te_q);
    quant_f(Xte,   nte, TT, Xf_te_q);

    qchain_t gq, fq;
    const int rel_g[MLPMaxL] = { 1, 0, 0 };
    const int rel_f[MLPMaxL] = { 1, 1, 0 };
    quantize_chain(Xg_tr_q, ntr, F,  &gate, rel_g, &gq);
    quantize_chain(Xf_tr_q, ntr, TT, &full, rel_f, &fq);

    snn_model_t fm;
    fm.gate_l1 = sn_bind(&gq.l[0]); fm.gate_l2 = sn_bind(&gq.l[1]);
    fm.full_l1 = sn_bind(&fq.l[0]); fm.full_l2 = sn_bind(&fq.l[1]);
    fm.full_l3 = sn_bind(&fq.l[2]);
    fm.gate_tau = 0;
    fm.gate_cover_q10 = 0;

    /* ---- int8 精度 + 级联阈值：让 78% 的样本由 Gate 终结 ---- */
    int32_t *glg = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)nte * C);
    int32_t *flg = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)nte * C);
    int32_t *marg = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)nte);
    int32_t *gcls = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)nte);
    int32_t *fcls = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)nte);
    int32_t *pcls = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)nte);
    for (int i = 0; i < nte; i++) {
        snn_feat_t f;
        memcpy(&f, Xf_te_q + (size_t)i * TT, TT);   /* cur[16] + hist[8][4] 连续 */
        int32_t *lg = glg + (size_t)i * C;
        int32_t *lf = flg + (size_t)i * C;
        snn_gate(&fm, f.cur, lg);
        snn_full(&fm, &f, lf);
        marg[i] = snn_margin_of(lg);
        gcls[i] = (int32_t)snn_argmax_idx(lg);
        fcls[i] = (int32_t)snn_argmax_idx(lf);
    }
    int32_t tau = quantile_tau(marg, nte, 0.22);
    int64_t nesc = 0;
    for (int i = 0; i < nte; i++) if (marg[i] < tau) nesc++;
    double cover = 1.0 - (double)nesc / (double)nte;
    fm.gate_tau = tau;
    fm.gate_cover_q10 = (uint32_t)(cover * 1024.0);

    int64_t ok_gate = 0, ok_full = 0, ok_cas = 0;
    for (int i = 0; i < nte; i++) {
        if (gcls[i] == yte[i]) ok_gate++;
        if (fcls[i] == yte[i]) ok_full++;
        pcls[i] = (marg[i] < tau) ? fcls[i] : gcls[i];
        if (pcls[i] == yte[i]) ok_cas++;
    }
    double acc_gate_q = (double)ok_gate / nte;
    double acc_full_q = (double)ok_full / nte;
    double acc_cas    = (double)ok_cas / nte;
    fprintf(stderr, "[gen_nn] int8 acc : gate=%.4f full=%.4f\n",
            acc_gate_q, acc_full_q);
    fprintf(stderr, "[gen_nn] cascade  : tau=%d cover=%.3f acc=%.4f\n",
            tau, cover, acc_cas);

    /* ---- MAC ---- */
    int mac_g = F * G + G * C;
    int mac_f = TT * H1 + H1 * H2 + H2 * C;
    double esc_rate = (double)nesc / (double)nte;
    fprintf(stderr, "[gen_nn] MAC: gate=%d full=%d expected=%.0f\n",
            mac_g, mac_f, (double)mac_g + esc_rate * (double)mac_f);

    /* ---- 输出 ---- */
    sky_buf_t b;
    sky_buf_init(&b);
    sky_buf_puts(&b, "// SPDX-FileCopyrightText: 2026 Yo-yo-ooo\n");
    sky_buf_puts(&b, "// SPDX-License-Identifier: GPL-2.0-only\n");
    sky_buf_puts(&b, "// 由 tools/bin/gen_nn 生成, 勿手改\n");
    sky_buf_puts(&b, "// 合成数据训练; 真机部署前必须用真机 trace 重训。\n");
    sky_buf_puts(&b, "#ifndef _SKY_NN_WEIGHTS_H_\n");
    sky_buf_puts(&b, "#define _SKY_NN_WEIGHTS_H_\n");
    sky_buf_puts(&b, "#include \"kmod/contracts/sched_nn.h\"\n\n");

    emit_layer(&b, "g_l1", &gq.l[0], "SNN_LF_RELU");
    emit_layer(&b, "g_l2", &gq.l[1], "0u");
    emit_layer(&b, "f_l1", &fq.l[0], "SNN_LF_RELU");
    emit_layer(&b, "f_l2", &fq.l[1], "SNN_LF_RELU");
    emit_layer(&b, "f_l3", &fq.l[2], "0u");
    sky_buf_printf(&b,
                   "static const snn_model_t snn_model_v1 = {\n"
                   "    g_l1, g_l2, f_l1, f_l2, f_l3, %d, %uu\n};\n\n",
                   tau, (unsigned)(cover * 1024.0));

    /* golden：16 条，覆盖两种路径（Gate 终结 / 升级 Full）。logits 取实际走的
     * 那条路径，与 snn_infer 的语义一致。 */
    int64_t *gi = (int64_t *)sky_xmalloc(sizeof(int64_t) * 16);
    sky_rng_sample(&rng, nte, 16, gi);
    sky_buf_puts(&b, "#define SNN_GOLDEN_N 16\n");
    {
        int8_t  *gx = (int8_t *)sky_xmalloc((size_t)16 * TT);
        int32_t *gc = (int32_t *)sky_xmalloc(sizeof(int32_t) * 16);
        int32_t *ge = (int32_t *)sky_xmalloc(sizeof(int32_t) * 16);
        int32_t *gl = (int32_t *)sky_xmalloc(sizeof(int32_t) * 16 * C);
        for (int i = 0; i < 16; i++) {
            int64_t s = gi[i];
            memcpy(gx + (size_t)i * TT, Xf_te_q + (size_t)s * TT, TT);
            gc[i] = pcls[s];
            ge[i] = (marg[s] < tau) ? 1 : 0;
            const int32_t *src = ge[i] ? (flg + (size_t)s * C) : (glg + (size_t)s * C);
            memcpy(gl + (size_t)i * C, src, sizeof(int32_t) * C);
        }
        /* 扁平 1D，和原来的头一致（nn_bench 按 [i*48 + k] 取）。 */
        carr_i8(&b, "snn_golden_x", gx, (size_t)16 * TT);
        carr_i32(&b, "snn_golden_cls", gc, 16);
        carr_i32(&b, "snn_golden_esc", ge, 16);
        carr_i32(&b, "snn_golden_lg", gl, (size_t)16 * C);
        free(gx); free(gc); free(ge); free(gl);
    }

    /* pool：512 条，只存输入与 esc，给 nn_bench 做吞吐 / 覆盖率基准。 */
    int64_t *pi = (int64_t *)sky_xmalloc(sizeof(int64_t) * 512);
    sky_rng_sample(&rng, nte, 512, pi);
    sky_buf_puts(&b, "\n#define SNN_POOL_N 512\n");
    {
        int8_t  *px = (int8_t *)sky_xmalloc((size_t)512 * TT);
        int32_t *pe = (int32_t *)sky_xmalloc(sizeof(int32_t) * 512);
        for (int i = 0; i < 512; i++) {
            int64_t s = pi[i];
            memcpy(px + (size_t)i * TT, Xf_te_q + (size_t)s * TT, TT);
            pe[i] = (marg[s] < tau) ? 1 : 0;
        }
        carr_i8(&b, "snn_pool_x", px, (size_t)512 * TT);
        carr_i32(&b, "snn_pool_esc", pe, 512);
        free(px); free(pe);
    }
    sky_buf_puts(&b, "\n#endif\n");

    if (sky_write_file(out_path, b.p, b.len) != 0)
        sky_die("写 %s 失败", out_path);
    fprintf(stderr, "[gen_nn] wrote %s (%zu bytes)\n", out_path, b.len);

    printf("{\"acc_float\": {\"gate\": %.4f, \"full\": %.4f}, "
           "\"acc_int8\": {\"gate\": %.4f, \"full\": %.4f, \"cascade\": %.4f}, "
           "\"cover\": %.4f, \"tau\": %d, "
           "\"mac\": {\"gate\": %d, \"full\": %d}}\n",
           acc_gate_f, acc_full_f, acc_gate_q, acc_full_q, acc_cas,
           cover, tau, mac_g, mac_f);

    sky_buf_free(&b);
    free(gi); free(pi);
    free(glg); free(flg); free(marg); free(gcls); free(fcls); free(pcls);
    free(Xg_tr_q); free(Xf_tr_q); free(Xg_te_q); free(Xf_te_q);
    qchain_free(&gq); qchain_free(&fq);
    mlp_free(&gate); mlp_free(&full); mlp_free(&nohist);
    free(Xg_tr); free(Xg_te); free(Xtr); free(ytr); free(Xte); free(yte);
    sky_args_free(&a);
    return 0;
}
