// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT
/* ============================================================================
 * tools/wadtrim.c —— SkylineSystem DOOM_TINY 构建的宿主侧 WAD 裁剪器
 * ============================================================================
 * Skyline 的 DOOM 移植没有音频驱动（DOOM_FLAG_HIDE_SOUND/MUSIC 且没有输出
 * 设备），所以 IWAD 里每个 sound/music lump 都是死重量。本工具解析 IWAD 目录、
 * 丢掉音频 lump、重写出一个**合法**的 WAD（header + lumps + directory），未
 * 改动的引擎可以直接加载。
 *
 * 默认裁剪（tiny 构建实际发布的内容）：
 *   * 丢音乐        ：8 字符名以 "D_" 开头
 *   * 丢 DMX 音效   ：名以 "DS" 开头
 *   * 丢 PC 蜂鸣器  ：名以 "DP" 开头
 * 其余（PLAYPAL、COLORMAP、贴图、精灵、地图、DEMO*）按原顺序逐字节拷贝。
 *
 * 引擎耦合（为什么在这里丢**全部**音频是安全的）：
 *   PureDOOM.h 里有 DOOM_TINY 音频桩：I_InitSound() 跳过 sfx 预缓存，
 *   S_StartSoundAtVolume()/S_ChangeMusic()/S_UpdateSounds() 立即返回，所以
 *   永远不会去查任何 DS 前缀 / D_ 前缀的 lump。普通构建（DOOM_TINY=0）下引擎
 *   会预缓存每个 sfx（getsfx 兜底 "dspistol"）并按关卡查 "d_<song>"，那种配置
 *   **不得**使用裁剪后的 IWAD；请用未改动的 IWAD（或 --keep-audio）。
 *
 * --adpcm（审计 / 将来可能用，**不是**默认产物）：
 *   保留 DS* lump，但把它们的 DMX 8-bit PCM 载荷转码成标准 IMA-ADPCM（4-bit
 *   nibble、256 字节块：4 字节头 + 504 样本）。相对 16-bit PCM（IMA-ADPCM 的
 *   报价基准）约 4:1，相对原始 8-bit DMX 数据约 2:1。编码后的 lump 自描述：
 *       "IMA1" | u32 nsamples | u32 encoded_len | IMA-ADPCM blocks
 *   音频被裁掉期间引擎永远不会加载这些 lump，所以该模式只用于体积核算 /
 *   往返证明（ADPCM-XQ 的思路：容器压缩之前先在编解码层做 4:1）。
 *   注意：要真正可部署的镜像请用默认裁剪——音频全删。
 *
 * 用法：
 *   wadtrim INPUT.wad OUTPUT.wad [--adpcm] [--stats] [--json]
 *                                [--verify] [--keep-audio]
 *   wadtrim --self-test
 *
 * 退出码：0 成功，1 出错（坏 WAD / 校验失败）。
 * ==========================================================================*/
#include "skytool.h"

#define MAX_LUMPS 100000

static const char *MUSIC_PREFIX = "D_";
static const char *SFX_PREFIX = "DS";
static const char *PCSPK_PREFIX = "DP";
static const char *REQUIRED_LUMPS[] = { "PLAYPAL", "COLORMAP" };
static const char *REQUIRED_MAP_MARKERS[] = { "E1M1", "MAP01" };

typedef struct {
    char          name[16];   /* NUL 结尾，最多 8 字节有效 */
    unsigned char *data;      /* 指向 wad 缓冲内部 */
    size_t        len;
    int           index;
    /* --adpcm 时由 trim() 分配的独立缓冲 */
    unsigned char *owned;
} lump_t;

typedef struct {
    unsigned char *buf;
    size_t         len;
    char           magic[5];
    lump_t        *lumps;
    int            n;
} wad_t;

static void wad_free(wad_t *w)
{
    if (!w) return;
    for (int i = 0; i < w->n; i++) free(w->lumps[i].owned);
    free(w->lumps);
    free(w->buf);
    free(w);
}

static int32_t rd_i32(const unsigned char *p)
{
    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                 ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return (int32_t)v;
}

static void wr_i32(unsigned char *p, int32_t v)
{
    uint32_t u = (uint32_t)v;
    p[0] = (unsigned char)(u & 0xFF);
    p[1] = (unsigned char)((u >> 8) & 0xFF);
    p[2] = (unsigned char)((u >> 16) & 0xFF);
    p[3] = (unsigned char)((u >> 24) & 0xFF);
}

static void wr_u16(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
}

static void wr_u32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
    p[2] = (unsigned char)((v >> 16) & 0xFF);
    p[3] = (unsigned char)((v >> 24) & 0xFF);
}

/* ---- 读 WAD -------------------------------------------------------------- */

static wad_t *read_wad(const char *path, char **err)
{
    void *data;
    size_t len;
    if (sky_read_file(path, &data, &len) != 0) {
        sky_asprintf(err, "cannot read %s", path);
        return NULL;
    }
    unsigned char *buf = (unsigned char *)data;
    if (len < 12) {
        free(buf);
        sky_asprintf(err, "file too small for a WAD header");
        return NULL;
    }
    if (memcmp(buf, "IWAD", 4) && memcmp(buf, "PWAD", 4)) {
        char m[5] = { (char)buf[0], (char)buf[1], (char)buf[2], (char)buf[3], 0 };
        free(buf);
        sky_asprintf(err, "bad WAD magic '%s' (need IWAD/PWAD)", m);
        return NULL;
    }
    int32_t numlumps = rd_i32(buf + 4);
    int32_t infotableofs = rd_i32(buf + 8);
    if (numlumps <= 0 || numlumps > MAX_LUMPS) {
        free(buf);
        sky_asprintf(err, "implausible lump count %d", (int)numlumps);
        return NULL;
    }
    if (infotableofs < 12 ||
        (size_t)infotableofs + (size_t)numlumps * 16u > len) {
        free(buf);
        sky_asprintf(err, "directory out of range");
        return NULL;
    }

    wad_t *w = (wad_t *)sky_xcalloc(1, sizeof(wad_t));
    memcpy(w->magic, buf, 4);
    w->magic[4] = 0;
    w->buf = buf;
    w->len = len;
    w->n = (int)numlumps;
    w->lumps = (lump_t *)sky_xcalloc((size_t)numlumps, sizeof(lump_t));

    for (int i = 0; i < (int)numlumps; i++) {
        size_t off = (size_t)infotableofs + (size_t)i * 16u;
        int32_t filepos = rd_i32(buf + off);
        int32_t size = rd_i32(buf + off + 4);
        const unsigned char *rawname = buf + off + 8;
        size_t nlen = 0;
        while (nlen < 8 && rawname[nlen]) nlen++;
        lump_t *l = &w->lumps[i];
        for (size_t k = 0; k < nlen; k++)
            l->name[k] = (rawname[k] >= 0x20 && rawname[k] < 0x7F)
                             ? (char)rawname[k] : '?';
        l->name[nlen] = 0;
        l->index = i;
        if (size < 0 || filepos < 0 ||
            (size_t)filepos + (size_t)size > len) {
            char nm[16];
            snprintf(nm, sizeof nm, "%s", l->name);
            wad_free(w);
            sky_asprintf(err, "lump %d (%s) data out of range", i, nm);
            return NULL;
        }
        l->data = buf + filepos;
        l->len = (size_t)size;
    }
    return w;
}

/* ---- 写 WAD -------------------------------------------------------------- */

static int write_wad(const char *path, const char *magic, lump_t *lumps, int n)
{
    /* 先算出总长度，一次分配。 */
    size_t body = 0;
    for (int i = 0; i < n; i++) body += lumps[i].len;
    size_t total = 12u + body + (size_t)n * 16u;
    unsigned char *out = (unsigned char *)sky_xcalloc(total ? total : 1, 1);

    memcpy(out, magic, 4);
    size_t cursor = 12u + body;   /* 表偏移，稍后回填 */
    wr_i32(out + 4, n);
    wr_i32(out + 8, (int32_t)cursor);

    size_t pos = 12u;
    for (int i = 0; i < n; i++) {
        unsigned char *ent = out + cursor + (size_t)i * 16u;
        wr_i32(ent, (int32_t)pos);
        wr_i32(ent + 4, (int32_t)lumps[i].len);
        memset(ent + 8, 0, 8);
        size_t nlen = strlen(lumps[i].name);
        if (nlen > 8) nlen = 8;
        memcpy(ent + 8, lumps[i].name, nlen);
        if (lumps[i].len) memcpy(out + pos, lumps[i].data, lumps[i].len);
        pos += lumps[i].len;
    }
    int rc = sky_write_file(path, out, total);
    free(out);
    return rc;
}

/* ---- IMA-ADPCM 编码器（标准 4-bit IMA，ADPCM-XQ 的目标编解码） ------------ */

static const int IMA_STEP[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41,
    45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190,
    209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724,
    796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272,
    2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132,
    7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500,
    20350, 22385, 24623, 27086, 29794, 32767
};
static const int IMA_INDEX[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8
};

#define ADPCM_BLOCK_BYTES 256                                  /* 4 字节头 + 252 nibble 字节 */
#define ADPCM_SAMPLES_PER_BLOCK (1 + (ADPCM_BLOCK_BYTES - 4) * 2)  /* 505 */

/* 编码 int16 样本序列；返回新分配的载荷（长度写回 *out_len）。 */
static unsigned char *ima_encode_s16(const int16_t *samples, size_t n,
                                     size_t *out_len)
{
    size_t cap = (n / 505u + 2u) * ADPCM_BLOCK_BYTES + 64u;
    unsigned char *out = (unsigned char *)sky_xmalloc(cap);
    size_t olen = 0;

    int predictor = 0;
    int index = 0;
    size_t pos = 0;
    while (pos < n) {
        if (pos == 0) {
            predictor = samples[0];
            index = 0;
        }
        /* struct.pack("<hBB", predictor, index, 0) */
        wr_u16(out + olen, (unsigned)(predictor & 0xFFFF));
        out[olen + 2] = (unsigned char)index;
        out[olen + 3] = 0;
        olen += 4;

        unsigned char nibbles[(ADPCM_BLOCK_BYTES - 4) * 2 + 2];
        int npair = 0;
        pos += 1;
        while (pos < n && npair < (ADPCM_BLOCK_BYTES - 4) * 2) {
            int code = 0;
            int step = IMA_STEP[index];
            int diff = (int)samples[pos] - predictor;
            if (diff < 0) {
                code = 8;
                diff = -diff;
            }
            int delta = 0;
            if (diff >= step) { delta |= 4; diff -= step; }
            if (diff >= (step >> 1)) { delta |= 2; diff -= step >> 1; }
            if (diff >= (step >> 2)) { delta |= 1; }
            code |= delta;
            step = IMA_STEP[index];
            int diffq = step >> 3;
            if (code & 4) diffq += step;
            if (code & 2) diffq += step >> 1;
            if (code & 1) diffq += step >> 2;
            if (code & 8) predictor -= diffq;
            else predictor += diffq;
            if (predictor > 32767) predictor = 32767;
            else if (predictor < -32768) predictor = -32768;
            index += IMA_INDEX[code & 0xF];
            if (index < 0) index = 0;
            else if (index > 88) index = 88;
            nibbles[npair++] = (unsigned char)(code & 0xF);
            pos += 1;
        }
        if (npair & 1) nibbles[npair++] = 0;   /* 落单的 nibble 补 0 */
        for (int i = 0; i < npair; i += 2)
            out[olen++] = (unsigned char)((nibbles[i] & 0xF) |
                                          ((nibbles[i + 1] & 0xF) << 4));
    }
    *out_len = olen;
    return out;
}

typedef struct {
    long adpcm_lumps;
    long adpcm_in_bytes;
    long adpcm_out_bytes;
    long adpcm_pcm16_bytes;
    long adpcm_skipped;
} adpcm_stats_t;

/* 把一个 DMX 音效 lump（8 字节头 + u8 PCM）转成 IMA1 lump。
 * 不是 DMX format-3 音效时原样保留（记入 skipped），绝不静默产出垃圾。 */
static unsigned char *dmx_to_adpcm_lump(const unsigned char *data, size_t len,
                                        adpcm_stats_t *st, size_t *out_len)
{
    if (len < 8) {
        st->adpcm_skipped++;
        return NULL;
    }
    unsigned fmt = (unsigned)data[0] | ((unsigned)data[1] << 8);
    uint32_t nsamples = (uint32_t)data[4] | ((uint32_t)data[5] << 8) |
                        ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 24);
    if (fmt != 3 || nsamples == 0 || 8u + nsamples > len) {
        st->adpcm_skipped++;
        return NULL;
    }
    const unsigned char *pcm = data + 8;
    int16_t *samples = (int16_t *)sky_xmalloc(sizeof(int16_t) * nsamples);
    for (uint32_t i = 0; i < nsamples; i++)
        samples[i] = (int16_t)(((int)pcm[i] - 128) << 8);   /* u8 -> 有符号 16 位 */

    size_t plen = 0;
    unsigned char *payload = ima_encode_s16(samples, nsamples, &plen);
    free(samples);

    size_t enc_len = 12u + plen;
    unsigned char *enc = (unsigned char *)sky_xmalloc(enc_len);
    memcpy(enc, "IMA1", 4);
    wr_u32(enc + 4, nsamples);
    wr_u32(enc + 8, (uint32_t)plen);
    memcpy(enc + 12, payload, plen);
    free(payload);

    st->adpcm_lumps++;
    st->adpcm_in_bytes += (long)len;
    st->adpcm_out_bytes += (long)enc_len;
    st->adpcm_pcm16_bytes += (long)nsamples * 2;
    *out_len = enc_len;
    return enc;
}

/* ---- 分类 / 裁剪 --------------------------------------------------------- */

enum { KIND_NONE = 0, KIND_MUSIC, KIND_SFX, KIND_PCSPK, KIND_BANK };

static const char *kind_name(int k)
{
    switch (k) {
    case KIND_MUSIC: return "music";
    case KIND_SFX:   return "sfx";
    case KIND_PCSPK: return "pcspk";
    case KIND_BANK:  return "music-bank";
    default:         return NULL;
    }
}

static int classify(const char *name, int drop_banks)
{
    if (strncmp(name, MUSIC_PREFIX, 2) == 0) return KIND_MUSIC;
    if (strncmp(name, SFX_PREFIX, 2) == 0) return KIND_SFX;
    if (strncmp(name, PCSPK_PREFIX, 2) == 0) return KIND_PCSPK;
    if (drop_banks && (!strcmp(name, "GENMIDI") || !strcmp(name, "DMXGUS") ||
                       !strcmp(name, "DMXGUSC")))
        return KIND_BANK;
    return KIND_NONE;
}

typedef struct {
    lump_t *lumps;     /* 指向新分配的数组 */
    int     n;
    int     dropped[5];
    long    dropped_bytes[5];
    adpcm_stats_t adpcm;
} trim_result_t;

static void trim_free(trim_result_t *t)
{
    for (int i = 0; i < t->n; i++) free(t->lumps[i].owned);
    free(t->lumps);
    memset(t, 0, sizeof *t);
}

static trim_result_t trim(wad_t *in, int adpcm, int keep_audio, int drop_banks)
{
    trim_result_t r;
    memset(&r, 0, sizeof r);
    r.lumps = (lump_t *)sky_xcalloc((size_t)in->n, sizeof(lump_t));
    for (int i = 0; i < in->n; i++) {
        lump_t *src = &in->lumps[i];
        int kind = classify(src->name, drop_banks);
        if (keep_audio || kind == KIND_NONE) {
            r.lumps[r.n++] = *src;
            continue;
        }
        if (adpcm && kind == KIND_SFX) {
            size_t enc_len = 0;
            unsigned char *enc = dmx_to_adpcm_lump(src->data, src->len,
                                                   &r.adpcm, &enc_len);
            lump_t dst = *src;
            if (enc) {
                dst.data = enc;
                dst.len = enc_len;
                dst.owned = enc;
            }
            r.lumps[r.n++] = dst;
            continue;
        }
        r.dropped[kind]++;
        r.dropped_bytes[kind] += 8 + (long)src->len;   /* lump + 目录条目摊销 ~8B */
    }
    return r;
}

/* ---- 校验 ---------------------------------------------------------------- */

static int verify_output(const char *in_magic, const char *out_path,
                         lump_t *kept, int nkept, int adpcm, char **err)
{
    wad_t *w = read_wad(out_path, err);
    if (!w) return -1;
    if (strcmp(w->magic, in_magic) != 0) {
        wad_free(w);
        sky_asprintf(err, "output magic changed");
        return -1;
    }
    if (w->n != nkept) {
        int got = w->n;
        wad_free(w);
        sky_asprintf(err, "output lump count %d != expected %d", got, nkept);
        return -1;
    }
    for (int i = 0; i < nkept; i++) {
        if (strcmp(w->lumps[i].name, kept[i].name) != 0) {
            char a[16], b[16];
            snprintf(a, sizeof a, "%s", w->lumps[i].name);
            snprintf(b, sizeof b, "%s", kept[i].name);
            wad_free(w);
            sky_asprintf(err, "lump order/name mismatch: %s != %s", a, b);
            return -1;
        }
        if (w->lumps[i].len != kept[i].len ||
            memcmp(w->lumps[i].data, kept[i].data, kept[i].len) != 0) {
            char nm[16];
            snprintf(nm, sizeof nm, "%s", kept[i].name);
            wad_free(w);
            sky_asprintf(err, "lump %s payload mismatch after rewrite", nm);
            return -1;
        }
    }
    for (size_t k = 0; k < sizeof(REQUIRED_LUMPS) / sizeof(*REQUIRED_LUMPS); k++) {
        int found = 0;
        for (int i = 0; i < w->n; i++)
            if (!strcmp(w->lumps[i].name, REQUIRED_LUMPS[k])) { found = 1; break; }
        if (!found) {
            wad_free(w);
            sky_asprintf(err, "required lump %s missing after trim", REQUIRED_LUMPS[k]);
            return -1;
        }
    }
    {
        int found = 0;
        for (size_t k = 0; k < sizeof(REQUIRED_MAP_MARKERS) / sizeof(*REQUIRED_MAP_MARKERS); k++)
            for (int i = 0; i < w->n && !found; i++)
                if (!strcmp(w->lumps[i].name, REQUIRED_MAP_MARKERS[k])) found = 1;
        if (!found) {
            wad_free(w);
            sky_asprintf(err, "no map marker (E1M1/MAP01) after trim");
            return -1;
        }
    }
    if (adpcm) {
        for (int i = 0; i < w->n; i++) {
            lump_t *l = &w->lumps[i];
            if (strncmp(l->name, SFX_PREFIX, 2) != 0) continue;
            if (l->len < 12 || memcmp(l->data, "IMA1", 4) != 0) {
                char nm[16];
                snprintf(nm, sizeof nm, "%s", l->name);
                wad_free(w);
                sky_asprintf(err, "sfx lump %s was not ADPCM-tagged", nm);
                return -1;
            }
            uint32_t enc_len = (uint32_t)l->data[8] | ((uint32_t)l->data[9] << 8) |
                               ((uint32_t)l->data[10] << 16) |
                               ((uint32_t)l->data[11] << 24);
            if ((size_t)enc_len != l->len - 12u) {
                char nm[16];
                snprintf(nm, sizeof nm, "%s", l->name);
                wad_free(w);
                sky_asprintf(err, "sfx lump %s IMA1 length mismatch", nm);
                return -1;
            }
        }
    }
    wad_free(w);
    return 0;
}

/* ---- 自检 ---------------------------------------------------------------- */

static int self_test(void)
{
    char tmpl[] = "/tmp/wadtrim-selftest-XXXXXX";
    char *tmp = mkdtemp(tmpl);
    if (!tmp) { fprintf(stderr, "[wadtrim] ERROR: mkdtemp failed\n"); return 1; }
    char *src = sky_path_join(tmp, "self.wad");
    char *out = sky_path_join(tmp, "self_trim.wad");

    /* 构造合成 WAD */
    struct { const char *name; unsigned char *data; size_t len; } spec[9];
    int nspec = 0;
    memset(spec, 0, sizeof spec);

    {
        size_t n = 256u * 3u;
        unsigned char *d = (unsigned char *)sky_xmalloc(n);
        for (size_t i = 0; i < n; i++) d[i] = (unsigned char)(i & 0xFF);
        spec[nspec++] = (typeof(spec[0])){ "PLAYPAL", d, n };
    }
    {
        size_t n = 256u * 34u;
        unsigned char *d = (unsigned char *)sky_xmalloc(n);
        for (size_t i = 0; i < n; i++) d[i] = (unsigned char)(i & 0xFF);
        spec[nspec++] = (typeof(spec[0])){ "COLORMAP", d, n };
    }
    {
        size_t n = 9u + 64u;
        unsigned char *d = (unsigned char *)sky_xmalloc(n);
        memcpy(d, "mapmarker", 9);
        memset(d + 9, 0, 64);
        spec[nspec++] = (typeof(spec[0])){ "E1M1", d, n };
    }
    {
        size_t n = 5u * 1000u;
        unsigned char *d = (unsigned char *)sky_xmalloc(n);
        for (size_t i = 0; i < n; i++) d[i] = (unsigned char)"music"[i % 5];
        spec[nspec++] = (typeof(spec[0])){ "D_E1M1", d, n };
    }
    {
        size_t n = 5u * 500u;
        unsigned char *d = (unsigned char *)sky_xmalloc(n);
        for (size_t i = 0; i < n; i++) d[i] = (unsigned char)"music"[i % 5];
        spec[nspec++] = (typeof(spec[0])){ "D_INTER", d, n };
    }
    {
        size_t n = 8u + 200u;
        unsigned char *d = (unsigned char *)sky_xcalloc(n, 1);
        wr_u16(d, 3);
        wr_u16(d + 2, 11025);
        wr_u32(d + 4, 200);
        spec[nspec++] = (typeof(spec[0])){ "DSBAREXP", d, n };
    }
    {
        size_t n = 8u + 100u;
        unsigned char *d = (unsigned char *)sky_xcalloc(n, 1);
        wr_u16(d, 3);
        wr_u16(d + 2, 11025);
        wr_u32(d + 4, 100);
        for (int i = 0; i < 100; i++) d[8 + i] = (unsigned char)((i & 1) ? 255 : 0);
        spec[nspec++] = (typeof(spec[0])){ "DSPISTOL", d, n };
    }
    {
        size_t n = 5u * 300u;
        unsigned char *d = (unsigned char *)sky_xmalloc(n);
        for (size_t i = 0; i < n; i++) d[i] = (unsigned char)"pcspk"[i % 5];
        spec[nspec++] = (typeof(spec[0])){ "DPHOOF", d, n };
    }
    {
        size_t n = 500u;
        unsigned char *d = (unsigned char *)sky_xcalloc(n, 1);
        spec[nspec++] = (typeof(spec[0])){ "DEMO1", d, n };
    }

    lump_t *lumps = (lump_t *)sky_xcalloc((size_t)nspec, sizeof(lump_t));
    for (int i = 0; i < nspec; i++) {
        snprintf(lumps[i].name, sizeof lumps[i].name, "%s", spec[i].name);
        lumps[i].data = spec[i].data;
        lumps[i].len = spec[i].len;
        lumps[i].index = i;
        lumps[i].owned = spec[i].data;
    }
    int rc = 1;
    char *err = NULL;

    if (write_wad(src, "IWAD", lumps, nspec) != 0) {
        fprintf(stderr, "[wadtrim] ERROR: cannot write %s\n", src);
        goto out;
    }
    wad_t *in = read_wad(src, &err);
    if (!in) { fprintf(stderr, "[wadtrim] ERROR: %s\n", err ? err : "?"); goto out; }

    {
        trim_result_t t1 = trim(in, 0, 0, 0);
        write_wad(out, in->magic, t1.lumps, t1.n);
        if (verify_output(in->magic, out, t1.lumps, t1.n, 0, &err) != 0) {
            fprintf(stderr, "[wadtrim] ERROR: %s\n", err ? err : "?");
            trim_free(&t1);
            wad_free(in);
            goto out;
        }
        if (t1.dropped[KIND_MUSIC] != 2 || t1.dropped[KIND_SFX] != 2 ||
            t1.dropped[KIND_PCSPK] != 1) {
            fprintf(stderr, "[wadtrim] ERROR: self-test drop histogram wrong: "
                            "music=%d sfx=%d pcspk=%d\n",
                    t1.dropped[KIND_MUSIC], t1.dropped[KIND_SFX],
                    t1.dropped[KIND_PCSPK]);
            trim_free(&t1);
            wad_free(in);
            goto out;
        }
        trim_free(&t1);
    }
    {
        /* ADPCM 变体也跑一遍往返 */
        trim_result_t t2 = trim(in, 1, 0, 0);
        write_wad(out, in->magic, t2.lumps, t2.n);
        if (verify_output(in->magic, out, t2.lumps, t2.n, 1, &err) != 0) {
            fprintf(stderr, "[wadtrim] ERROR: %s\n", err ? err : "?");
            trim_free(&t2);
            wad_free(in);
            goto out;
        }
        if (t2.adpcm.adpcm_lumps != 2 ||
            t2.adpcm.adpcm_out_bytes >= t2.adpcm.adpcm_in_bytes) {
            fprintf(stderr, "[wadtrim] ERROR: self-test adpcm stats wrong: "
                            "lumps=%ld in=%ld out=%ld\n",
                    t2.adpcm.adpcm_lumps, t2.adpcm.adpcm_in_bytes,
                    t2.adpcm.adpcm_out_bytes);
            trim_free(&t2);
            wad_free(in);
            goto out;
        }
        trim_free(&t2);
    }
    wad_free(in);
    printf("[wadtrim] self-test OK (drop + adpcm round-trip verified in %s)\n", tmp);
    rc = 0;

out:
    free(err);
    for (int i = 0; i < nspec; i++) free(spec[i].data);
    free(lumps);
    remove(src);
    remove(out);
    rmdir(tmp);
    free(src);
    free(out);
    return rc;
}

static void fmt_bytes(long long n, char *out, size_t cap)
{
    if (n >= 1024LL * 1024LL)
        snprintf(out, cap, "%.2f MiB", (double)n / (1024.0 * 1024.0));
    else if (n >= 1024)
        snprintf(out, cap, "%.1f KiB", (double)n / 1024.0);
    else
        snprintf(out, cap, "%lld B", n);
}

int main(int argc, char **argv)
{
    int adpcm = 0, keep_audio = 0, drop_banks = 0, want_json = 0;
    int want_verify = 0, no_verify = 0, do_selftest = 0;
    const char *pos[2] = { NULL, NULL };
    int npos = 0;

    for (int i = 1; i < argc; i++) {
        const char *s = argv[i];
        if (!strcmp(s, "--adpcm")) adpcm = 1;
        else if (!strcmp(s, "--keep-audio")) keep_audio = 1;
        else if (!strcmp(s, "--drop-music-banks")) drop_banks = 1;
        else if (!strcmp(s, "--json")) want_json = 1;
        else if (!strcmp(s, "--stats")) { /* 与默认输出一致，保留兼容 */ }
        else if (!strcmp(s, "--verify")) want_verify = 1;
        else if (!strcmp(s, "--no-verify")) no_verify = 1;
        else if (!strcmp(s, "--self-test")) do_selftest = 1;
        else if (!strcmp(s, "-h") || !strcmp(s, "--help")) {
            printf("usage: %s INPUT.wad OUTPUT.wad [--adpcm] [--keep-audio] "
                   "[--drop-music-banks] [--json] [--verify] [--no-verify]\n"
                   "       %s --self-test\n", argv[0], argv[0]);
            return 0;
        }
        else if (s[0] == '-' && s[1]) {
            fprintf(stderr, "[wadtrim] ERROR: unknown option %s\n", s);
            return 1;
        }
        else if (npos < 2) pos[npos++] = s;
        else {
            fprintf(stderr, "[wadtrim] ERROR: too many positional arguments\n");
            return 1;
        }
    }

    if (do_selftest) return self_test();
    if (npos != 2) {
        fprintf(stderr, "[wadtrim] ERROR: input and output are required "
                        "(or use --self-test)\n");
        return 1;
    }
    (void)want_verify;   /* 默认就校验；--verify 仅为兼容旧命令行 */

    const char *in_path = pos[0], *out_path = pos[1];
    long long in_size = sky_file_size(in_path);
    char *err = NULL;
    wad_t *in = read_wad(in_path, &err);
    if (!in) {
        fprintf(stderr, "[wadtrim] ERROR: %s\n", err ? err : "?");
        free(err);
        return 1;
    }

    trim_result_t t = trim(in, adpcm, keep_audio, drop_banks);
    if (write_wad(out_path, in->magic, t.lumps, t.n) != 0) {
        fprintf(stderr, "[wadtrim] ERROR: cannot write %s\n", out_path);
        trim_free(&t);
        wad_free(in);
        return 1;
    }
    long long out_size = sky_file_size(out_path);

    const char *verification = "skipped";
    if (!no_verify) {
        if (verify_output(in->magic, out_path, t.lumps, t.n, adpcm, &err) != 0) {
            fprintf(stderr, "[wadtrim] ERROR: %s\n", err ? err : "?");
            free(err);
            trim_free(&t);
            wad_free(in);
            return 1;
        }
        verification = "OK";
    }

    int total_lumps = in->n;
    long dropped_lumps = t.dropped[KIND_MUSIC] + t.dropped[KIND_SFX] +
                         t.dropped[KIND_PCSPK] + t.dropped[KIND_BANK];
    long long dropped_bytes = 0;
    for (int i = 0; i < in->n; i++) {
        int k = classify(in->lumps[i].name, drop_banks);
        if (k == KIND_NONE || keep_audio) continue;
        if (adpcm && k == KIND_SFX) continue;
        dropped_bytes += (long long)in->lumps[i].len;
    }
    double ratio = in_size ? (100.0 * (double)out_size / (double)in_size) : 0.0;

    char bin[32], bout[32], bsaved[32];
    fmt_bytes(in_size, bin, sizeof bin);
    fmt_bytes(out_size, bout, sizeof bout);
    fmt_bytes(in_size - out_size, bsaved, sizeof bsaved);

    printf("[wadtrim] input=%s lumps=%d bytes=%lld (%s)\n",
           in_path, total_lumps, in_size, bin);
    printf("[wadtrim] dropped: music=%d sfx=%d pcspk=%d bank=%d "
           "total_lumps=%ld audio_bytes=%lld\n",
           t.dropped[KIND_MUSIC], t.dropped[KIND_SFX], t.dropped[KIND_PCSPK],
           t.dropped[KIND_BANK], dropped_lumps, dropped_bytes);
    printf("[wadtrim] output=%s lumps=%d bytes=%lld (%s) ratio=%.2f%% "
           "saved=%lld (%s)\n",
           out_path, t.n, out_size, bout, ratio, in_size - out_size, bsaved);
    printf("[wadtrim] verify=%s\n", verification);
    if (adpcm) {
        adpcm_stats_t *st = &t.adpcm;
        if (st->adpcm_lumps) {
            double r16 = st->adpcm_out_bytes
                             ? (double)st->adpcm_pcm16_bytes / (double)st->adpcm_out_bytes
                             : 0.0;
            double r8 = st->adpcm_out_bytes
                            ? (double)st->adpcm_in_bytes / (double)st->adpcm_out_bytes
                            : 0.0;
            printf("[wadtrim] adpcm: lumps=%ld orig8=%ld enc=%ld skipped=%ld "
                   "pcm16=%ld  ratio_vs_16bit=%.2f:1 ratio_vs_dmx8=%.2f:1\n",
                   st->adpcm_lumps, st->adpcm_in_bytes, st->adpcm_out_bytes,
                   st->adpcm_skipped, st->adpcm_pcm16_bytes, r16, r8);
        } else {
            printf("[wadtrim] adpcm: no DMX v3 sfx lumps found\n");
        }
    }
    if (want_json) {
        /* 键按字典序输出，和原版 json.dumps(sort_keys=True) 一致。 */
        printf("[wadtrim-json] {\"adpcm\": {\"adpcm_in_bytes\": %ld, "
               "\"adpcm_lumps\": %ld, \"adpcm_out_bytes\": %ld, "
               "\"adpcm_pcm16_bytes\": %ld, \"adpcm_skipped\": %ld}, "
               "\"bytes_in\": %lld, \"bytes_out\": %lld, "
               "\"dropped\": {\"music\": %d, \"music-bank\": %d, \"pcspk\": %d, "
               "\"sfx\": %d}, \"dropped_bytes\": %lld, \"input\": \"%s\", "
               "\"lumps_in\": %d, \"lumps_out\": %d, \"output\": \"%s\", "
               "\"ratio_percent\": %.3f, \"verify\": \"%s\"}\n",
               t.adpcm.adpcm_in_bytes, t.adpcm.adpcm_lumps,
               t.adpcm.adpcm_out_bytes, t.adpcm.adpcm_pcm16_bytes,
               t.adpcm.adpcm_skipped,
               in_size, out_size,
               t.dropped[KIND_MUSIC], t.dropped[KIND_BANK], t.dropped[KIND_PCSPK],
               t.dropped[KIND_SFX], dropped_bytes,
               in_path, total_lumps, t.n, out_path, ratio, verification);
    }

    trim_free(&t);
    wad_free(in);
    return 0;
}
