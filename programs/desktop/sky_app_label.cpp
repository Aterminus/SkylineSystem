// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT

#include "sky_app_label.h"

#include <string.h>
#include <ctype.h>

namespace skyapplabel {
namespace {

const int kMaxWords   = 16;
const int kMaxWordLen = 48;

/* 显式别名表：整串标题（小写后）→ 显示标签。新增桌面应用映射时只改这里。 */
const char* kAlias[][2] = {
    { "skyline console", "Console" },
};
const int kAliasCount = static_cast<int>(sizeof(kAlias) / sizeof(kAlias[0]));

/* 多词标题开头的通用品牌词：仅当跳过它之后仍有剩余词时才剥离。 */
const char* kBrandStop[] = {
    "skyline", "sky", "system", "os", "app", "application",
};
const int kBrandStopCount = static_cast<int>(sizeof(kBrandStop) / sizeof(kBrandStop[0]));

bool is_alpha(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool is_sep(char c) {
    return c == ' '  || c == '\t' || c == '-' || c == '_' ||
           c == '.'  || c == '/'  || c == '\\' || c == ':';
}

bool is_non_ascii(char c) {
    return static_cast<unsigned char>(c) > 127;
}

/* 安全拷贝：至多 srclen 字节，保证 NUL 终止，不越界。 */
void copy_safe(char* out, size_t outsz, const char* src, size_t srclen) {
    if (!out || outsz == 0) return;
    size_t n = srclen;
    if (n > outsz - 1) n = outsz - 1;
    for (size_t i = 0; i < n; ++i) out[i] = src[i];
    out[n] = '\0';
}

bool word_equal_ci(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower(static_cast<unsigned char>(*a)) !=
            tolower(static_cast<unsigned char>(*b))) return false;
        ++a; ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool is_brand_stop(const char* lower) {
    for (int i = 0; i < kBrandStopCount; ++i) {
        if (strcmp(lower, kBrandStop[i]) == 0) return true;
    }
    return false;
}

struct Word {
    char  text[kMaxWordLen];
    bool  ascii;   /* 不含非 ASCII / UTF-8 多字节字节 */
};

void emit_slice(const char* s, int lo, int hi, Word* words, int& n, int cap,
                bool ascii) {
    if (lo >= hi || n >= cap) return;
    size_t len = static_cast<size_t>(hi - lo);
    if (len >= kMaxWordLen) len = kMaxWordLen - 1;
    words[n].text[0] = '\0';
    copy_safe(words[n].text, kMaxWordLen, s + lo, len);
    words[n].ascii = ascii;
    ++n;
}

/* 在单个分隔符 token 内部按 camelCase / PascalCase 边界二次切词。
 * 缩写词规则：连续大写后接小写（如 HTTPClient），边界落在第二个大写字母前。 */
void emit_token(const char* s, int len, Word* words, int& n, int cap, bool ascii) {
    int start = 0;
    for (int i = 1; i < len; ++i) {
        bool split = false;
        if (is_alpha(s[i - 1]) && is_alpha(s[i])) {
            if (islower(static_cast<unsigned char>(s[i - 1])) &&
                isupper(static_cast<unsigned char>(s[i]))) {
                split = true;                      /* openFile -> open | File  */
            } else if (isupper(static_cast<unsigned char>(s[i - 1])) &&
                       islower(static_cast<unsigned char>(s[i])) &&
                       i >= 2 &&
                       isupper(static_cast<unsigned char>(s[i - 2]))) {
                split = true;                      /* HTTPClient -> HTTP | ... */
            }
        }
        if (split) {
            int br = (isupper(static_cast<unsigned char>(s[i - 1])) &&
                      islower(static_cast<unsigned char>(s[i])))
                         ? i - 1 : i;
            emit_slice(s, start, br, words, n, cap, ascii);
            start = br;
        }
    }
    emit_slice(s, start, len, words, n, cap, ascii);
}

int split_words(const char* title, Word* words, int cap) {
    if (!title) return 0;

    /* 1) 路径剥离：取最后一段。 */
    const char* p = title;
    for (const char* q = title; *q; ++q) {
        if (*q == '/' || *q == '\\') p = q + 1;
    }

    int n = 0;
    const char* tok_start = nullptr;
    bool tok_ascii = true;

    for (const char* q = p; ; ++q) {
        char c = *q;
        if (c == '\0' || is_sep(c)) {
            if (tok_start) {
                emit_token(tok_start, static_cast<int>(q - tok_start),
                           words, n, cap, tok_ascii);
                tok_start = nullptr;
            }
            if (c == '\0') break;
        } else {
            if (!tok_start) tok_start = q;
            if (is_non_ascii(c)) tok_ascii = false;
        }
    }
    return n;
}

} // namespace

void first_word(const char* title, char* out, size_t outsz,
                const char* fallback) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    if (!fallback) fallback = "?";

    /* 4) 显式别名优先：整串标题大小写不敏感命中。 */
    if (title && *title) {
        for (int i = 0; i < kAliasCount; ++i) {
            if (word_equal_ci(title, kAlias[i][0])) {
                copy_safe(out, outsz, kAlias[i][1], strlen(kAlias[i][1]));
                return;
            }
        }
    }

    Word words[kMaxWords];
    int nw = split_words(title, words, kMaxWords);
    if (nw == 0) {
        copy_safe(out, outsz, fallback, strlen(fallback));
        return;
    }

    /* 5) 品牌前缀剥离：多词且首词是品牌词时跳到第二个词；首词非 ASCII 时
     *    跳过它，取第一个 ASCII 词。 */
    int pick = -1;
    for (int i = 0; i < nw; ++i) {
        if (!words[i].ascii) continue;
        if (i == 0) { pick = i; continue; }   /* 先记录首词，再判定品牌剥离 */
        if (i == 1 && words[0].ascii) {
            char low[kMaxWordLen];
            copy_safe(low, sizeof(low), words[0].text,
                      strlen(words[0].text));
            for (char* q = low; *q; ++q) {
                *q = static_cast<char>(
                    tolower(static_cast<unsigned char>(*q)));
            }
            pick = is_brand_stop(low) ? i : 0;
            break;
        }
        pick = i;
        break;
    }

    if (pick < 0 || !words[pick].ascii) {
        copy_safe(out, outsz, fallback, strlen(fallback));
        return;
    }
    copy_safe(out, outsz, words[pick].text, strlen(words[pick].text));
}

void short_label(const char* title, char* out, size_t outsz,
                 const char* fallback) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    if (!fallback) fallback = "?";

    char word[kMaxWordLen];
    first_word(title, word, sizeof(word), fallback);

    /* 无效 / 非 ASCII：首词即 fallback，原样输出 fallback。 */
    if (strcmp(word, fallback) == 0) {
        copy_safe(out, outsz, fallback, strlen(fallback));
        return;
    }

    size_t wlen = strlen(word);
    /* 首词本身 ≤3 字符：原样返回，不截断。 */
    if (wlen <= 3) {
        copy_safe(out, outsz, word, wlen);
        return;
    }

    /* 取前 3 个 ASCII 字母数字字符（保留原大小写），不补省略号。 */
    char abbr[4];
    size_t j = 0;
    for (const char* q = word; *q && j < 3; ++q) {
        unsigned char c = static_cast<unsigned char>(*q);
        if (isalnum(c)) abbr[j++] = static_cast<char>(c);
    }
    if (j == 0) {
        copy_safe(out, outsz, fallback, strlen(fallback));
        return;
    }
    copy_safe(out, outsz, abbr, j);
}

void capitalize(const char* in, char* out, size_t outsz) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    if (!in) return;
    bool first_alpha = true;
    size_t j = 0;
    for (const char* q = in; *q && j < outsz - 1; ++q) {
        char c = *q;
        if (first_alpha && is_alpha(c)) {
            c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
            first_alpha = false;
        }
        out[j++] = c;
    }
    out[j] = '\0';
}

void to_lower(const char* in, char* out, size_t outsz) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    if (!in) return;
    size_t j = 0;
    for (const char* q = in; *q && j < outsz - 1; ++q) {
        char c = *q;
        if (is_alpha(c)) {
            c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        }
        out[j++] = c;
    }
    out[j] = '\0';
}

void truncate_chars(const char* in, int max_chars, char* out, size_t outsz) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    if (!in) return;
    if (max_chars < 1) max_chars = 1;

    size_t n = strlen(in);
    if (static_cast<int>(n) <= max_chars) {
        copy_safe(out, outsz, in, n);
        return;
    }

    /* 截断：保留最多 max_chars 个源字符，末尾补 "..."。 */
    size_t keep = static_cast<size_t>(max_chars);
    if (keep > outsz - 1) keep = outsz - 1;

    size_t i = 0;
    for (; i < keep; ++i) out[i] = in[i];
    if (outsz >= i + 4) {
        out[i]     = '.';
        out[i + 1] = '.';
        out[i + 2] = '.';
        out[i + 3] = '\0';
    } else {
        out[i] = '\0';
    }
}

void truncate_pixels(const char* in, int max_pixels, int avg_char_w,
                     char* out, size_t outsz) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    if (!in) return;
    if (avg_char_w <= 0) avg_char_w = 1;
    if (max_pixels <= 0) return;

    int n = static_cast<int>(strlen(in));
    if (n * avg_char_w <= max_pixels) {
        copy_safe(out, outsz, in, static_cast<size_t>(n));
        return;
    }

    /* 为 3 字符省略号预留宽度；最少保留 1 个字符。 */
    int keep = max_pixels / avg_char_w - 3;
    if (keep < 1) keep = 1;
    truncate_chars(in, keep, out, outsz);
}

int estimated_width(const char* in, int avg_char_w) {
    if (!in || avg_char_w <= 0) return 0;
    return static_cast<int>(strlen(in)) * avg_char_w;
}

} // namespace skyapplabel
