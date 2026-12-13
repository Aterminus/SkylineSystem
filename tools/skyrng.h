// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/skyrng.h —— xoshiro256** + 常用分布（替代 numpy.random）
 * ============================================================================
 * 训练侧生成器原本用 numpy.random.default_rng。这里换成自带实现：
 *   uniform / normal / poisson / gamma / 整数 / 加权抽样 / 洗牌
 * 分布形状与 numpy 的同名函数一致（gamma 用 Marsaglia-Tsang，shape<1 时走
 * Ahrens-Dieter 的幂次提升），但**具体数值不会逐位相同** —— 训练数据本来就是
 * 合成的，关键在于分布形状而不是某个种子的输出。
 *
 * 种子是确定性的：同一 seed 在任何机器上产出同一序列，生成器可复现。
 * ==========================================================================*/
#ifndef _SKY_RNG_H_
#define _SKY_RNG_H_

#include <math.h>
#include <stdint.h>

typedef struct {
    uint64_t s[4];
} sky_rng_t;

/* splitmix64：把一个整数种子展开成 xoshiro 的 256 bit 状态。 */
static uint64_t sky_splitmix64(uint64_t *x)
{
    uint64_t z = (*x += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

void sky_rng_seed(sky_rng_t *r, uint64_t seed)
{
    uint64_t x = seed;
    for (int i = 0; i < 4; i++) r->s[i] = sky_splitmix64(&x);
}

static uint64_t sky_rotl64(uint64_t x, int k)
{
    return (x << k) | (x >> (64 - k));
}

uint64_t sky_rng_next(sky_rng_t *r)
{
    uint64_t result = sky_rotl64(r->s[1] * 5u, 7) * 9u;
    uint64_t t = r->s[1] << 17;
    r->s[2] ^= r->s[0];
    r->s[3] ^= r->s[1];
    r->s[1] ^= r->s[2];
    r->s[0] ^= r->s[3];
    r->s[2] ^= t;
    r->s[3] = sky_rotl64(r->s[3], 45);
    return result;
}

/* [0,1) 均匀，53 bit 精度。 */
double sky_rng_uniform(sky_rng_t *r)
{
    return (double)(sky_rng_next(r) >> 11) * (1.0 / 9007199254740992.0);
}

/* [lo, hi) 均匀整数。 */
int64_t sky_rng_int(sky_rng_t *r, int64_t lo, int64_t hi)
{
    if (hi <= lo) return lo;
    uint64_t span = (uint64_t)(hi - lo);
    return lo + (int64_t)(sky_rng_next(r) % span);
}

/* 标准正态（Box-Muller）。 */
double sky_rng_normal(sky_rng_t *r)
{
    double u1, u2;
    do { u1 = sky_rng_uniform(r); } while (u1 < 1e-300);
    u2 = sky_rng_uniform(r);
    return sqrt(-2.0 * log(u1)) * cos(6.283185307179586 * u2);
}

double sky_rng_normal_scaled(sky_rng_t *r, double mu, double sigma)
{
    return mu + sigma * sky_rng_normal(r);
}

/* Gamma(shape, scale)。shape >= 1 用 Marsaglia-Tsang；shape < 1 用
 * Gamma(shape+1) * U^(1/shape) 的提升。 */
double sky_rng_gamma(sky_rng_t *r, double shape, double scale)
{
    if (shape <= 0) return 0;
    if (shape < 1.0) {
        double u = sky_rng_uniform(r);
        if (u < 1e-300) u = 1e-300;
        return sky_rng_gamma(r, shape + 1.0, scale) * pow(u, 1.0 / shape);
    }
    double d = shape - 1.0 / 3.0;
    double c = 1.0 / sqrt(9.0 * d);
    for (;;) {
        double x, v;
        do {
            x = sky_rng_normal(r);
            v = 1.0 + c * x;
        } while (v <= 0);
        v = v * v * v;
        double u = sky_rng_uniform(r);
        if (u < 1e-300) u = 1e-300;
        double x2 = x * x;
        if (u < 1.0 - 0.0331 * x2 * x2) return d * v * scale;
        if (log(u) < 0.5 * x2 + d * (1.0 - v + log(v))) return d * v * scale;
    }
}

/* Poisson(lambda)。lambda <= 12 用 Knuth 累乘；更大时用正态近似
 * （带连续性修正）—— 合成负载只需要形状对，不需要精确尾概率。 */
int64_t sky_rng_poisson(sky_rng_t *r, double lambda)
{
    if (lambda <= 0) return 0;
    if (lambda <= 12.0) {
        double L = exp(-lambda);
        int64_t k = 0;
        double p = 1.0;
        do {
            k++;
            p *= sky_rng_uniform(r);
        } while (p > L);
        return k - 1;
    }
    double v = lambda + sqrt(lambda) * sky_rng_normal(r) + 0.5;
    if (v < 0) return 0;
    return (int64_t)floor(v);
}

/* 按权重抽一个下标（weights 会被原地归一化）。 */
int sky_rng_choice(sky_rng_t *r, const double *w, int n)
{
    double sum = 0;
    for (int i = 0; i < n; i++) sum += w[i];
    if (sum <= 0) return (int)sky_rng_int(r, 0, n);
    double x = sky_rng_uniform(r) * sum;
    double acc = 0;
    for (int i = 0; i < n; i++) {
        acc += w[i];
        if (x < acc) return i;
    }
    return n - 1;
}

/* Fisher-Yates 洗牌。 */
void sky_rng_shuffle(sky_rng_t *r, int64_t *v, int64_t n)
{
    for (int64_t i = n - 1; i > 0; i--) {
        int64_t j = sky_rng_int(r, 0, i + 1);
        int64_t t = v[i]; v[i] = v[j]; v[j] = t;
    }
}

/* 不放回抽 k 个下标（k <= n），结果写 out。 */
void sky_rng_sample(sky_rng_t *r, int64_t n, int64_t k, int64_t *out)
{
    int64_t *pool = (int64_t *)sky_xmalloc(sizeof(int64_t) * (size_t)n);
    for (int64_t i = 0; i < n; i++) pool[i] = i;
    for (int64_t i = 0; i < k && i < n; i++) {
        int64_t j = i + sky_rng_int(r, 0, n - i);
        int64_t t = pool[i]; pool[i] = pool[j]; pool[j] = t;
        out[i] = pool[i];
    }
    free(pool);
}

#endif /* _SKY_RNG_H_ */
