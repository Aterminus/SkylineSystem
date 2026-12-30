// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT

// tests/desktop/sky_app_label_test.cpp — sky_app_label 宿主单测。
// 纯字符串逻辑，不依赖内核 shim；最简编译命令见文件末尾注释与回报。

#include "sky_app_label.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>

static int g_fail = 0;

static void check_label(const char* what, const char* in, const char* expect) {
    char out[64];
    skyapplabel::first_word(in, out, sizeof(out));
    bool ok = std::strcmp(out, expect) == 0;
    std::printf("  [%s] first_word(%s) = \"%s\", expect \"%s\" — %s\n",
                ok ? "PASS" : "FAIL", in ? in : "(null)", out, expect, what);
    if (!ok) ++g_fail;
}

static void check_short_label(const char* what, const char* in,
                              const char* expect) {
    char out[64];
    skyapplabel::short_label(in, out, sizeof(out));
    bool ok = std::strcmp(out, expect) == 0;
    std::printf("  [%s] short_label(%s) = \"%s\", expect \"%s\" — %s\n",
                ok ? "PASS" : "FAIL", in ? in : "(null)", out, expect, what);
    if (!ok) ++g_fail;
}

static void check_str(const char* what, const char* actual, const char* expect) {
    bool ok = std::strcmp(actual, expect) == 0;
    std::printf("  [%s] %s = \"%s\", expect \"%s\"\n",
                ok ? "PASS" : "FAIL", what, actual, expect);
    if (!ok) ++g_fail;
}

int main() {
    std::printf("== sky_app_label host suite ==\n");

    /* --- 任务栏 / Dock 实际出现的应用名 --- */
    check_label("记事本",       "Notepad",        "Notepad");
    check_label("设置",         "Settings",       "Settings");
    check_label("文件管理器",   "Explorer",       "Explorer");
    check_label("控制台别名",   "Skyline Console", "Console");
    check_label("X11 缩写词",   "X11",            "X11");
    check_label("Wayland",      "Wayland",        "Wayland");

    /* --- camelCase / PascalCase 切词 --- */
    check_label("PascalCase 首词", "OpenFile",     "Open");
    check_label("camelCase 首词", "openFile",     "open");
    check_label("缩写词整体保留", "HTTPClient",    "HTTP");

    /* --- 分隔符 / 路径剥离 --- */
    check_label("品牌前缀剥离",   "Skyline-Notepad", "Notepad");
    check_label("可执行文件路径", "/usr/bin/notepad", "notepad");
    check_label("扩展名剥离",     "Settings.exe",    "Settings");
    check_label("下划线分隔",     "open_file",       "open");
    check_label("别名大小写不敏感", "skyline console", "Console");

    /* --- 安全回退 --- */
    check_label("空串", "", "?");
    check_label("null 指针", nullptr, "?");

    /* 非 ASCII（UTF-8 多字节，手工拼字节避免源文件编码依赖）：
       0xE4 0xB8 0xAD = 「记」，后续字节补到 6 字节。 */
    {
        char nb[7];
        nb[0] = (char)0xE4; nb[1] = (char)0xB8; nb[2] = (char)0xAD;
        nb[3] = (char)0xE5; nb[4] = (char)0xAD; nb[5] = (char)0x97;
        nb[6] = '\0';
        char out[64];
        skyapplabel::first_word(nb, out, sizeof(out));
        bool ok = std::strcmp(out, "?") == 0;
        std::printf("  [%s] first_word(non-ascii) = \"%s\", expected \"?\"\n",
                    ok ? "PASS" : "FAIL", out);
        if (!ok) ++g_fail;
    }

    /* --- short_label 紧凑缩写 --- */
    check_short_label("控制台别名",   "Skyline Console",     "Con");
    check_short_label("记事本",       "Notepad",            "Not");
    check_short_label("设置",         "Settings",           "Set");
    check_short_label("文件管理器",   "Explorer",           "Exp");
    check_short_label("斜杠被路径剥离取末段", "Installer / Setup", "Set");
    check_short_label("破折号首词",   "Installer - Setup",   "Ins");
    check_short_label("短词原样",     "DOS",                "DOS");
    check_short_label("三字母缩写",   "GCC Toolchain",      "GCC");
    check_short_label("X11 缩写词",   "X11 client",          "X11");
    check_short_label("破折号分隔",   "Wayland - wayland_demo", "Way");
    check_short_label("多词首词",     "Linux GUI Demo",      "Lin");
    check_short_label("空串回退",     "",                   "?");
    check_short_label("null 指针",    nullptr,              "?");

    /* 非 ASCII（UTF-8 多字节，与上面 first_word 用例同字节序列）。 */
    {
        char nb[7];
        nb[0] = (char)0xE4; nb[1] = (char)0xB8; nb[2] = (char)0xAD;
        nb[3] = (char)0xE5; nb[4] = (char)0xAD; nb[5] = (char)0x97;
        nb[6] = '\0';
        char out[64];
        skyapplabel::short_label(nb, out, sizeof(out));
        bool ok = std::strcmp(out, "?") == 0;
        std::printf("  [%s] short_label(non-ascii) = \"%s\", expected \"?\"\n",
                    ok ? "PASS" : "FAIL", out);
        if (!ok) ++g_fail;
    }

    /* --- short_label 极小缓冲区：outsz=1,2,3,4 不得崩溃、NUL 终止、不越界 --- */
    {
        const char* titles[] = { "Notepad", "" };
        for (size_t t = 0; t < sizeof(titles) / sizeof(titles[0]); ++t) {
            for (size_t cap = 1; cap <= 4; ++cap) {
                char tiny[4];
                for (size_t i = 0; i < sizeof(tiny); ++i) tiny[i] = 'X';
                skyapplabel::short_label(titles[t], tiny, cap);
                size_t tlen = std::strlen(tiny);
                bool ok = tiny[tlen] == '\0' && tlen <= cap - 1;
                std::printf("  [%s] short_label(%s, outsz=%zu) = \"%s\", "
                            "NUL 终止且不越界, len=%zu\n",
                            ok ? "PASS" : "FAIL",
                            titles[t] ? titles[t] : "(null)", cap, tiny,
                            tlen);
                if (!ok) ++g_fail;
            }
        }
        /* 固定容量下的前缀结果：1→NUL，2→N，3→No，4→Not。 */
        {
            char t1[1]; t1[0] = 'X';
            skyapplabel::short_label("Notepad", t1, sizeof(t1));
            check_str("short_label outsz=1", t1, "");
            char t2[2]; t2[0] = t2[1] = 'X';
            skyapplabel::short_label("Notepad", t2, sizeof(t2));
            check_str("short_label outsz=2", t2, "N");
            char t3[3]; t3[0] = t3[1] = t3[2] = 'X';
            skyapplabel::short_label("Notepad", t3, sizeof(t3));
            check_str("short_label outsz=3", t3, "No");
            char t4[4]; t4[0] = t4[1] = t4[2] = t4[3] = 'X';
            skyapplabel::short_label("Notepad", t4, sizeof(t4));
            check_str("short_label outsz=4", t4, "Not");
        }
    }

    /* --- 大小写规范化 --- */
    {
        char out[32];
        skyapplabel::capitalize("notepad", out, sizeof(out));
        check_str("capitalize(notepad)", out, "Notepad");
        skyapplabel::capitalize("x11", out, sizeof(out));
        check_str("capitalize(x11)", out, "X11");
        skyapplabel::capitalize("", out, sizeof(out));
        check_str("capitalize(empty)", out, "");
        skyapplabel::to_lower("X11", out, sizeof(out));
        check_str("to_lower(X11)", out, "x11");
    }

    /* --- 字符截断 --- */
    {
        char out[64];
        skyapplabel::truncate_chars("Notepad", 4, out, sizeof(out));
        check_str("truncate_chars Notepad/4", out, "Note...");
        skyapplabel::truncate_chars("abcdef", 10, out, sizeof(out));
        check_str("truncate_chars 不超限整串保留", out, "abcdef");
        skyapplabel::truncate_chars("Supercalifragilistic", 6, out, sizeof(out));
        check_str("truncate_chars 长词截到 6+...", out, "Superc...");
    }

    /* --- 像素宽度截断（avg_char_w 单位 px） --- */
    {
        char out[64];
        skyapplabel::truncate_pixels("Notepad", 60, 7, out, sizeof(out));
        check_str("truncate_pixels 放得下", out, "Notepad");
        skyapplabel::truncate_pixels("Notepad", 20, 7, out, sizeof(out));
        check_str("truncate_pixels 窄徽标", out, "N...");
        int w = skyapplabel::estimated_width("abc", 7);
        bool ok = w == 21;
        std::printf("  [%s] estimated_width(abc,7) = %d, expect 21\n",
                    ok ? "PASS" : "FAIL", w);
        if (!ok) ++g_fail;
    }

    /* --- 缓冲区越界保护：极小 outsz 不得崩溃、NUL 终止、写出长度不超过容量 --- */
    {
        char tiny[3];
        tiny[0] = tiny[1] = tiny[2] = 'X';
        skyapplabel::truncate_chars("abcdef", 10, tiny, sizeof(tiny));
        bool ok = tiny[2] == '\0' && std::strlen(tiny) <= 2;
        std::printf("  [%s] 极小缓冲区 truncate_chars NUL 终止且不越界, len=%zu\n",
                    ok ? "PASS" : "FAIL", std::strlen(tiny));
        if (!ok) ++g_fail;

        char tiny2[2];
        tiny2[0] = tiny2[1] = 'X';
        skyapplabel::first_word("Notepad", tiny2, sizeof(tiny2));
        ok = tiny2[1] == '\0' && std::strlen(tiny2) <= 1;
        std::printf("  [%s] 极小缓冲区 first_word NUL 终止且不越界, len=%zu\n",
                    ok ? "PASS" : "FAIL", std::strlen(tiny2));
        if (!ok) ++g_fail;
    }

    std::printf(g_fail == 0 ? "== sky_app_label: ALL PASS ==\n"
                             : "== sky_app_label: %d FAILURE(S) ==\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
