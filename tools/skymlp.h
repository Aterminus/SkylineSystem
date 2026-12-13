// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/skymlp.h —— 两个权重生成器（gen_fc_nn / gen_nn）共用的
 *                    MLP + 逐层量化 + C 数组文本输出
 * ============================================================================
 * 包含方必须先定义：
 *   SKYMLP_C      类别数（fc: FCN_CLASS_N，sched: SNN_CLASS_N）
 *   SKYMLP_SHIFT  重量化位移（fc: FCN_REQUANT_SHIFT，sched: SNN_REQUANT_SHIFT）
 * 并先包含 skytool.h（sky_xmalloc / sky_die / sky_buf_*）与 skyrng.h。
 *
 * 这里只放与具体契约无关的部分：网络结构、Adam、代价敏感 / 普通交叉熵、
 * 逐层量化（per-tensor Q15 重量化 + acc 域 bias）、C 数组文本输出。
 * 层结构体绑定（fcn_layer_t / snn_layer_t）与 emit 留在各自的生成器里 ——
 * 两边的层类型不同，强行共用只会多一层间接。
 *
 * 数值语义与 kernel/include/kmod/contracts/{fc_nn,sched_nn}.h 逐位一致：
 *   x, w ∈ int8；acc ∈ int32 精确累加；y = (acc*mul + 1<<(shift-1)) >> shift
 *   bias 折算进 acc 域：b_q = round(b / (s_in * s_w))
 *   末层不重量化，直接吐 raw acc（argmax 对正比例不变）
 *   舍入一律 floor(x + 0.5)，不用 banker's rounding
 * ==========================================================================*/
#ifndef _SKY_MLP_H_
#define _SKY_MLP_H_

#if !defined(SKYMLP_C) || !defined(SKYMLP_SHIFT)
#error "skymlp.h 需要包含方先定义 SKYMLP_C 与 SKYMLP_SHIFT"
#endif

#define MLP_C   SKYMLP_C
#define MLPMaxL 3

typedef struct {
    int    L;
    int    din[MLPMaxL], dout[MLPMaxL];
    float *W[MLPMaxL];      /* [din][dout] */
    float *b[MLPMaxL];
    float *mW[MLPMaxL], *vW[MLPMaxL], *mb[MLPMaxL], *vb[MLPMaxL];
} mlp_t;

static void mlp_init(mlp_t *m, const int *dims, int nd, sky_rng_t *r)
{
    memset(m, 0, sizeof *m);
    m->L = nd - 1;
    for (int i = 0; i < m->L; i++) {
        m->din[i] = dims[i];
        m->dout[i] = dims[i + 1];
        size_t n = (size_t)dims[i] * (size_t)dims[i + 1];
        m->W[i]  = (float *)sky_xmalloc(sizeof(float) * n);
        m->mW[i] = (float *)sky_xcalloc(n, sizeof(float));
        m->vW[i] = (float *)sky_xcalloc(n, sizeof(float));
        m->b[i]  = (float *)sky_xcalloc((size_t)dims[i + 1], sizeof(float));
        m->mb[i] = (float *)sky_xcalloc((size_t)dims[i + 1], sizeof(float));
        m->vb[i] = (float *)sky_xcalloc((size_t)dims[i + 1], sizeof(float));
        double sd = sqrt(2.0 / (double)dims[i]);
        for (size_t k = 0; k < n; k++)
            m->W[i][k] = (float)(sd * sky_rng_normal(r));
    }
}

static void mlp_free(mlp_t *m)
{
    for (int i = 0; i < m->L; i++) {
        free(m->W[i]); free(m->mW[i]); free(m->vW[i]);
        free(m->b[i]); free(m->mb[i]); free(m->vb[i]);
    }
}

/* C[y][p]：低估的代价（under）高于高估（over）。 */
static void cost_matrix(float *M, float under, float over)
{
    for (int y = 0; y < MLP_C; y++)
        for (int p = 0; p < MLP_C; p++) {
            if (p == y) M[y * MLP_C + p] = 0;
            else M[y * MLP_C + p] = (p > y) ? over * (float)(p - y)
                                            : under * (float)(y - p);
        }
}

static void adam(float *P, float *M, float *V, const float *Gr, size_t n,
                 float lr, float bc1, float bc2)
{
    for (size_t k = 0; k < n; k++) {
        float g = Gr[k];
        M[k] = 0.9f * M[k] + 0.1f * g;
        V[k] = 0.999f * V[k] + 0.001f * g * g;
        float mh = M[k] / bc1, vh = V[k] / bc2;
        P[k] -= lr * mh / (sqrtf(vh) + 1e-8f);
    }
}

/* 前向（不缓存）：返回 logits（n×C）。 */
static void mlp_fwd(const mlp_t *m, const float *X, int n, float *out)
{
    int d0 = m->din[0];
    float *a = (float *)sky_xmalloc(sizeof(float) * (size_t)n * (size_t)d0);
    float *z = NULL;
    memcpy(a, X, sizeof(float) * (size_t)n * (size_t)d0);
    for (int l = 0; l < m->L; l++) {
        int di = m->din[l], dof = m->dout[l];
        z = (float *)sky_xmalloc(sizeof(float) * (size_t)n * (size_t)dof);
        for (int i = 0; i < n; i++) {
            const float *xi = a + (size_t)i * di;
            float *zi = z + (size_t)i * dof;
            for (int o = 0; o < dof; o++) zi[o] = m->b[l][o];
            for (int d = 0; d < di; d++) {
                float xd = xi[d];
                const float *wr = m->W[l] + (size_t)d * dof;
                for (int o = 0; o < dof; o++) zi[o] += xd * wr[o];
            }
        }
        free(a);
        if (l == m->L - 1) { a = z; break; }
        a = (float *)sky_xmalloc(sizeof(float) * (size_t)n * (size_t)dof);
        for (size_t k = 0; k < (size_t)n * (size_t)dof; k++)
            a[k] = z[k] > 0 ? z[k] : 0;
        free(z);
        z = NULL;
    }
    memcpy(out, a, sizeof(float) * (size_t)n * (size_t)m->dout[m->L - 1]);
    free(a);
}

/* cost == NULL 走普通交叉熵；非 NULL 走代价敏感梯度
 * g = p * (C[y] - E[C])，把"低估比高估贵"直接写进梯度。 */
static void mlp_fit(mlp_t *m, const float *X, const int32_t *y, int n,
                    const float *cost, int epochs, int bs, float lr,
                    sky_rng_t *r)
{
    int L = m->L;
    float *act[MLPMaxL + 1] = { 0 }, *zbuf[MLPMaxL] = { 0 }, *g[MLPMaxL] = { 0 };
    float *gw[MLPMaxL] = { 0 }, *gb[MLPMaxL] = { 0 };

    for (int l = 0; l < L; l++) {
        act[l]  = (float *)sky_xmalloc(sizeof(float) * (size_t)n * (size_t)m->din[l]);
        zbuf[l] = (float *)sky_xmalloc(sizeof(float) * (size_t)n * (size_t)m->dout[l]);
        g[l]    = (float *)sky_xmalloc(sizeof(float) * (size_t)n * (size_t)m->dout[l]);
        gw[l]   = (float *)sky_xmalloc(sizeof(float) * (size_t)m->din[l] * (size_t)m->dout[l]);
        gb[l]   = (float *)sky_xmalloc(sizeof(float) * (size_t)m->dout[l]);
    }

    int64_t *idx = (int64_t *)sky_xmalloc(sizeof(int64_t) * (size_t)n);
    for (int i = 0; i < n; i++) idx[i] = i;
    float *xb = (float *)sky_xmalloc(sizeof(float) * (size_t)bs * (size_t)m->din[0]);
    int32_t *yb = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)bs);

    int64_t t = 0;
    for (int ep = 0; ep < epochs; ep++) {
        sky_rng_shuffle(r, idx, n);
        for (int s0 = 0; s0 < n; s0 += bs) {
            int nb = (n - s0 < bs) ? (n - s0) : bs;
            for (int i = 0; i < nb; i++) {
                int64_t j = idx[s0 + i];
                memcpy(xb + (size_t)i * m->din[0],
                       X + (size_t)j * m->din[0],
                       sizeof(float) * (size_t)m->din[0]);
                yb[i] = y[j];
            }

            /* ---- 前向 ---- */
            const float *a = xb;
            for (int l = 0; l < L; l++) {
                int di = m->din[l], dof = m->dout[l];
                float *z = zbuf[l];
                for (int i = 0; i < nb; i++) {
                    const float *xi = a + (size_t)i * di;
                    float *zi = z + (size_t)i * dof;
                    for (int o = 0; o < dof; o++) zi[o] = m->b[l][o];
                    for (int d = 0; d < di; d++) {
                        float xd = xi[d];
                        const float *wr = m->W[l] + (size_t)d * dof;
                        for (int o = 0; o < dof; o++) zi[o] += xd * wr[o];
                    }
                }
                if (l < L - 1) {
                    float *a2 = act[l + 1];
                    for (size_t k = 0; k < (size_t)nb * (size_t)dof; k++)
                        a2[k] = z[k] > 0 ? z[k] : 0;
                    a = a2;
                }
            }

            /* ---- softmax ---- */
            float *zo = zbuf[L - 1];
            for (int i = 0; i < nb; i++) {
                float *zi = zo + (size_t)i * MLP_C;
                float mx = zi[0];
                for (int o = 1; o < MLP_C; o++) if (zi[o] > mx) mx = zi[o];
                float sum = 0;
                for (int o = 0; o < MLP_C; o++) { zi[o] = expf(zi[o] - mx); sum += zi[o]; }
                for (int o = 0; o < MLP_C; o++) zi[o] /= sum;
            }

            /* ---- 输出层梯度 ---- */
            float *gl = g[L - 1];
            if (!cost) {
                for (int i = 0; i < nb; i++) {
                    float *gi = gl + (size_t)i * MLP_C;
                    memcpy(gi, zo + (size_t)i * MLP_C, sizeof(float) * MLP_C);
                    gi[yb[i]] -= 1.0f;
                }
            } else {
                for (int i = 0; i < nb; i++) {
                    const float *pi = zo + (size_t)i * MLP_C;
                    float *gi = gl + (size_t)i * MLP_C;
                    const float *cm = cost + (size_t)yb[i] * MLP_C;
                    float ec = 0;
                    for (int o = 0; o < MLP_C; o++) ec += pi[o] * cm[o];
                    for (int o = 0; o < MLP_C; o++) gi[o] = pi[o] * (cm[o] - ec);
                }
            }
            for (size_t k = 0; k < (size_t)nb * MLP_C; k++) gl[k] /= (float)nb;

            /* ---- 反向 + Adam ---- */
            for (int l = L - 1; l >= 0; l--) {
                int di = m->din[l], dof = m->dout[l];
                const float *ain = (l == 0) ? xb : act[l];
                for (size_t k = 0; k < (size_t)di * (size_t)dof; k++) gw[l][k] = 0;
                for (int o = 0; o < dof; o++) gb[l][o] = 0;
                for (int i = 0; i < nb; i++) {
                    const float *xi = ain + (size_t)i * di;
                    const float *gi = g[l] + (size_t)i * dof;
                    for (int o = 0; o < dof; o++) gb[l][o] += gi[o];
                    for (int d = 0; d < di; d++) {
                        float xd = xi[d];
                        float *wrow = gw[l] + (size_t)d * dof;
                        for (int o = 0; o < dof; o++) wrow[o] += xd * gi[o];
                    }
                }
                if (l > 0) {
                    float *gp = g[l - 1];
                    const float *zp = zbuf[l - 1];
                    for (int i = 0; i < nb; i++) {
                        const float *gi = g[l] + (size_t)i * dof;
                        float *gpi = gp + (size_t)i * di;
                        for (int d = 0; d < di; d++) {
                            const float *wr = m->W[l] + (size_t)d * dof;
                            float acc = 0;
                            for (int o = 0; o < dof; o++) acc += gi[o] * wr[o];
                            gpi[d] = (zp[(size_t)i * di + d] > 0) ? acc : 0;
                        }
                    }
                }
                t++;
                float bc1 = 1.0f - (float)pow(0.9, (double)t);
                float bc2 = 1.0f - (float)pow(0.999, (double)t);
                adam(m->W[l], m->mW[l], m->vW[l], gw[l],
                     (size_t)di * (size_t)dof, lr, bc1, bc2);
                adam(m->b[l], m->mb[l], m->vb[l], gb[l],
                     (size_t)dof, lr, bc1, bc2);
            }
        }
    }

    for (int l = 0; l < L; l++) {
        free(act[l]); free(zbuf[l]); free(g[l]); free(gw[l]); free(gb[l]);
    }
    free(idx); free(xb); free(yb);
}

/* ---- 量化 --------------------------------------------------------------- */

typedef struct {
    int8_t  *Wq;      /* [dout][din] */
    int32_t *bq;      /* [dout]，已折算进 acc 域 */
    int32_t  mul;
    int      din, dout, relu;
} qlayer_t;

typedef struct {
    qlayer_t l[MLPMaxL];
    int      L;
} qchain_t;

static void qchain_free(qchain_t *q)
{
    for (int l = 0; l < q->L; l++) { free(q->l[l].Wq); free(q->l[l].bq); }
}

/* X 是 int8 特征（n×din0）。逐层量化并推进到末层，得到 per-tensor 的
 * mul 与 acc 域 bias —— 与契约头的推理语义逐位一致。 */
static void quantize_chain(const int8_t *X, int n, int din0, const mlp_t *m,
                           const int *relus, qchain_t *q)
{
    q->L = m->L;
    double s_in = 1.0 / 127.0;

    int32_t *xq = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)n * (size_t)din0);
    for (size_t k = 0; k < (size_t)n * (size_t)din0; k++) xq[k] = X[k];

    for (int l = 0; l < m->L; l++) {
        int di = m->din[l], dof = m->dout[l];
        qlayer_t *ql = &q->l[l];
        ql->din = di; ql->dout = dof; ql->relu = relus[l];

        double mx = 0;
        for (size_t k = 0; k < (size_t)di * (size_t)dof; k++) {
            double v = fabs((double)m->W[l][k]);
            if (v > mx) mx = v;
        }
        double s_w = mx / 127.0;
        if (s_w < 1e-9) s_w = 1e-9;

        ql->Wq = (int8_t *)sky_xmalloc((size_t)di * (size_t)dof);
        ql->bq = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)dof);
        for (int o = 0; o < dof; o++) {
            for (int d = 0; d < di; d++) {
                double w = (double)m->W[l][(size_t)d * dof + o] / s_w;
                long v = (long)floor(w + 0.5);
                if (v > 127) v = 127;
                if (v < -127) v = -127;
                ql->Wq[(size_t)o * di + d] = (int8_t)v;
            }
            double bb = floor((double)m->b[l][o] / (s_in * s_w) + 0.5);
            if (bb > 1048576.0 || bb < -1048576.0)
                sky_die("quantize: bias out of acc range (%.0f)", bb);
            ql->bq[o] = (int32_t)bb;
        }

        int32_t *acc = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)n * (size_t)dof);
        for (int i = 0; i < n; i++) {
            const int32_t *xi = xq + (size_t)i * di;
            int32_t *ai = acc + (size_t)i * dof;
            for (int o = 0; o < dof; o++) {
                const int8_t *row = ql->Wq + (size_t)o * di;
                int32_t s = ql->bq[o];
                for (int d = 0; d < di; d++) s += xi[d] * (int32_t)row[d];
                ai[o] = s;
            }
        }

        if (l == m->L - 1) {
            ql->mul = 1;       /* 末层不重量化，直接吐 raw acc */
            free(acc);
            free(xq);
            return;
        }

        double mo = 0;
        for (size_t k = 0; k < (size_t)n * (size_t)dof; k++) {
            double real = (double)acc[k] * (s_in * s_w);
            double pos = relus[l] ? (real > 0 ? real : 0) : real;
            if (fabs(pos) > mo) mo = fabs(pos);
        }
        double s_out = mo / 127.0;
        if (s_out < 1e-9) s_out = 1e-9;
        long mul = (long)floor(s_in * s_w / s_out * (double)(1 << SKYMLP_SHIFT) + 0.5);
        if (mul < 1) mul = 1;
        if (mul > (1L << 20)) mul = 1L << 20;
        ql->mul = (int32_t)mul;

        int32_t *nx = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)n * (size_t)dof);
        for (size_t k = 0; k < (size_t)n * (size_t)dof; k++) {
            int64_t t2 = (int64_t)acc[k] * (int64_t)mul;
            t2 += (int64_t)1 << (SKYMLP_SHIFT - 1);
            int32_t y = (int32_t)(t2 >> SKYMLP_SHIFT);
            if (relus[l] && y < 0) y = 0;
            if (y > 127) y = 127;
            if (y < -127) y = -127;
            nx[k] = y;
        }
        free(acc);
        free(xq);
        xq = nx;
        s_in = s_out;
    }
    free(xq);
}

/* ---- 统计与输出 --------------------------------------------------------- */

static int cmp_i32(const void *a, const void *b)
{
    int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;
    return (x > y) - (x < y);
}

/* numpy.quantile(linear) 的等价：线性插值后截断成整数。 */
static int32_t quantile_tau(const int32_t *marg, int n, double qfrac)
{
    int32_t *s = (int32_t *)sky_xmalloc(sizeof(int32_t) * (size_t)n);
    memcpy(s, marg, sizeof(int32_t) * (size_t)n);
    qsort(s, (size_t)n, sizeof(int32_t), cmp_i32);
    double pos = qfrac * (double)(n - 1);
    int i = (int)floor(pos);
    double fr = pos - (double)i;
    double v = (i + 1 < n) ? ((double)s[i] + fr * ((double)s[i + 1] - (double)s[i]))
                          : (double)s[n - 1];
    free(s);
    return (int32_t)v;
}

static void carr_i8(sky_buf_t *b, const char *name, const int8_t *v, size_t n)
{
    sky_buf_printf(b, "static const int8_t %s[%zu] = {\n", name, n);
    for (size_t i = 0; i < n; ) {
        sky_buf_puts(b, "   ");
        for (int k = 0; k < 24 && i < n; k++, i++)
            sky_buf_printf(b, " %d,", (int)v[i]);
        sky_buf_putc(b, '\n');
    }
    sky_buf_puts(b, "};\n");
}

static void carr_i32(sky_buf_t *b, const char *name, const int32_t *v, size_t n)
{
    sky_buf_printf(b, "static const int32_t %s[%zu] = {\n", name, n);
    for (size_t i = 0; i < n; ) {
        sky_buf_puts(b, "   ");
        for (int k = 0; k < 24 && i < n; k++, i++)
            sky_buf_printf(b, " %d,", (int)v[i]);
        sky_buf_putc(b, '\n');
    }
    sky_buf_puts(b, "};\n");
}

/* 二维数组。ctype 由调用方给（int8_t / int32_t），值从 int32 缓冲取。 */
static void carr2_i32(sky_buf_t *b, const char *name, const char *ctype,
                      const int32_t *v, size_t rows, size_t cols)
{
    sky_buf_printf(b, "static const %s %s[%zu][%zu] = {\n", ctype, name, rows, cols);
    for (size_t i = 0; i < rows; i++) {
        sky_buf_puts(b, "   {");
        for (size_t j = 0; j < cols; j++)
            sky_buf_printf(b, "%s%d", j ? "," : "", (int)v[i * cols + j]);
        sky_buf_puts(b, "},\n");
    }
    sky_buf_puts(b, "};\n");
}

#endif /* _SKY_MLP_H_ */
