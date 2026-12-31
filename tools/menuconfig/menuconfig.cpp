// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/menuconfig/menuconfig.cpp —— SkylineSystem 的 menuconfig 终端配置界面
 *
 * 零第三方依赖：仅 C++17 标准库 + 平台最小终端 API。
 *   Windows: _getch / 控制台模式 / VT 输出
 *   Linux  : termios / ioctl / ANSI 转义
 * 不依赖 ncurses。
 *
 * 模式:
 *   menuconfig                      交互界面（stdin 非 TTY 时优雅退出）
 *   menuconfig --config P           指定 .config（默认 .config）
 *   menuconfig --schema P           指定 schema.txt（缺省按可执行文件位置探测）
 *   menuconfig --defconfig          写默认配置到 --config（缺省 .config），- 为 stdout
 *   menuconfig --gen-header P       读取 --config 生成 autoconf 风格头文件，- 为 stdout
 *   menuconfig --selftest           非交互自测
 *   menuconfig --help
 *
 * 交互键位:
 *   ↑/↓/w/j/k          上下移动
 *   ←/→/a/h/d/l        上一/下一顶层分组
 *   Enter / Space      布尔切换；整数/字符串进入编辑；选择项选中
 *   s                  保存
 *   q                  退出（脏状态需二次确认）
 *   /                  搜索过滤
 *   ?                  显示当前项帮助
 *   Esc                退出编辑 / 关闭帮助 / 取消搜索
 * ==========================================================================*/

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <conio.h>
#include <io.h>
#include <windows.h>
#else
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

/* -------------------------------------------------------------------------- */
/* 配置模型                                                                   */
/* -------------------------------------------------------------------------- */

enum class Type { Bool, Int, String };

struct Item {
    std::string key;
    Type type = Type::Bool;
    std::string def;
    std::string label;
    std::string help;
    std::string group;
    std::string mutex;          // 所属互斥组 ID，空表示无
    int min = 0;
    int max = 0;                // 0 表示未设上界
    std::string value;
};

struct Group {
    std::string id;
    std::string title;
};

struct Schema {
    std::vector<Group> groups;
    std::vector<Item> items;
    std::map<std::string, size_t> byKey;
    std::map<std::string, std::vector<size_t>> mutexMembers;
};

static Type parseType(const std::string& s) {
    if (s == "bool") return Type::Bool;
    if (s == "int") return Type::Int;
    return Type::String;
}


static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    size_t b = s.find_last_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return s.substr(a, b - a + 1);
}

/* -------------------------------------------------------------------------- */
/* 内置兜底 schema（与 config/schema.txt 保持一致；文件缺失时使用）            */
/* -------------------------------------------------------------------------- */

static const char* kBuiltinSchema =
    "GROUP | 架构 (Architecture)\n"
    "ITEM | CONFIG_ARCH_X86_64 | bool | y | x86_64 | 64 位 x86（当前默认与唯一可引导目标）。 |\n"
    "ITEM | CONFIG_ARCH_AARCH64 | bool | n | AArch64 | 64 位 ARM；占位，工具链尚在移植。 |\n"
    "ITEM | CONFIG_ARCH_RISCV64 | bool | n | RISC-V 64 | 64 位 RISC-V；占位，工具链尚在移植。 |\n"
    "ITEM | CONFIG_ARCH_LOONGARCH64 | bool | n | LoongArch 64 | 龙芯 64 位；占位，工具链尚在移植。 |\n"
    "MUTEX | arch | CONFIG_ARCH_X86_64,CONFIG_ARCH_AARCH64,CONFIG_ARCH_RISCV64,CONFIG_ARCH_LOONGARCH64\n"
    "GROUP | 内核 (Kernel)\n"
    "ITEM | CONFIG_BUILD_DEBUG | bool | n | 调试构建 | 编入引导期自检与 demo/扩展模块，保留完整调试符号；发布保持 n。 |\n"
    "ITEM | CONFIG_KASLR | bool | y | 内核地址空间随机化 | 加载时基址随机化。 |\n"
    "ITEM | CONFIG_HOST_CPU_EXTENSIONS | bool | y | 宿主 CPU 指令集扩展 | 允许使用构建宿主支持的扩展。 |\n"
    "ITEM | CONFIG_KERNEL_X86MEM | bool | n | x86 紧凑内存模型 | x86 直拷路径。 |\n"
    "ITEM | CONFIG_MAX_CPUS | int | 16 | 最大 CPU 数 | SMP 上界。 | 1:512\n"
    "GROUP | 安全 (Security)\n"
    "ITEM | CONFIG_UID_GID | bool | y | UID/GID 凭据体系 | 进程凭据与属主判断。 |\n"
    "ITEM | CONFIG_VPERM | bool | y | vperm ECO 调用门禁 | 系统调用需求位门禁。 |\n"
    "ITEM | CONFIG_LINUX_COMPAT | bool | y | Linux 兼容层 (SSFL) | SSFL 模块 Linux ABI。 |\n"
    "GROUP | 用户态与图形 (Userland / GUI)\n"
    "ITEM | CONFIG_GUI_PROTOCOLS | bool | y | 图形协议服务 | 桌面 GUI 协议服务。 |\n"
    "GROUP | 打包 (Packaging)\n"
    "ITEM | CONFIG_PACKAGE_ISO | bool | y | 生成可引导 ISO | 产出 ISO。 |\n"
    "ITEM | CONFIG_PACKAGE_HDD | bool | n | 生成硬盘映像 | 产出 HDD。 |\n";

/* 解析一行 " | " 分隔的字段 */
static std::vector<std::string> splitFields(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '|' && i + 1 < line.size() && line[i + 1] == ' ') {
            out.push_back(trim(cur));
            cur.clear();
            ++i;
        } else {
            cur.push_back(line[i]);
        }
    }
    out.push_back(trim(cur));
    return out;
}

static void parseSchemaText(const std::string& text, Schema& schema) {
    std::istringstream in(text);
    std::string line;
    std::string curGroup;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;
        std::vector<std::string> f = splitFields(t);
        if (f.empty()) continue;
        if (f[0] == "GROUP") {
            curGroup = f.size() > 1 ? f[1] : "group";
            Group g;
            g.id = "g" + std::to_string(schema.groups.size());
            g.title = curGroup;
            schema.groups.push_back(g);
        } else if (f[0] == "ITEM") {
            // ITEM | KEY | type | def | label | help | [range]
            if (f.size() < 5) continue;
            Item it;
            it.key = f[1];
            it.type = parseType(f[2]);
            it.def = f[3];
            it.label = f[4];
            it.help = f.size() > 5 ? f[5] : "";
            it.group = curGroup;
            if (it.type == Type::Int && f.size() > 6) {
                std::string r = f[6];
                size_t colon = r.find(':');
                if (colon != std::string::npos) {
                    it.min = std::atoi(r.substr(0, colon).c_str());
                    it.max = std::atoi(r.substr(colon + 1).c_str());
                }
            }
            it.value = it.def;
            schema.byKey[it.key] = schema.items.size();
            schema.items.push_back(it);
        } else if (f[0] == "MUTEX") {
            // MUTEX | id | KEY,KEY,...
            if (f.size() < 3) continue;
            std::string id = f[1];
            std::vector<std::string> keys;
            std::stringstream ks(f[2]);
            std::string k;
            while (std::getline(ks, k, ',')) {
                k = trim(k);
                if (!k.empty()) keys.push_back(k);
            }
            for (const auto& key : keys) {
                auto it = schema.byKey.find(key);
                if (it != schema.byKey.end()) {
                    schema.items[it->second].mutex = id;
                    schema.mutexMembers[id].push_back(it->second);
                }
            }
        }
    }
}

static bool readFile(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

/* -------------------------------------------------------------------------- */
/* 配置读写                                                                   */
/* -------------------------------------------------------------------------- */

/* 加载 .config；schema 内键写入 value，其余保留到 extra。返回是否读到文件。 */
static bool loadConfig(const fs::path& path, Schema& schema,
                       std::map<std::string, std::string>& extra) {
    std::string text;
    if (!readFile(path, text)) return false;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (t.empty()) continue;
        if (t.rfind("# ", 0) == 0) {
            // "# CONFIG_X is not set"
            const std::string suffix = "is not set";
            if (t.size() > suffix.size() + 2 &&
                t.substr(t.size() - suffix.size()) == suffix) {
                std::string mid = trim(t.substr(2, t.size() - 2 - suffix.size()));
                auto it = schema.byKey.find(mid);
                if (it != schema.byKey.end()) schema.items[it->second].value = "n";
                else extra[mid] = "n";
            }
            continue;
        }
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(t.substr(0, eq));
        std::string val = trim(t.substr(eq + 1));
        auto it = schema.byKey.find(key);
        if (it != schema.byKey.end()) schema.items[it->second].value = val;
        else extra[key] = val;
    }
    return true;
}

static void applyDefaults(Schema& schema) {
    for (auto& it : schema.items) it.value = it.def;
}

static bool boolValue(const Item& it) { return it.value == "y"; }

static void setBool(Item& it, bool on) { it.value = on ? "y" : "n"; }

/* 互斥组联动：把同组其余项置 n */
static void applyMutex(Schema& schema, size_t idx) {
    Item& cur = schema.items[idx];
    if (cur.mutex.empty() || !boolValue(cur)) return;
    auto mit = schema.mutexMembers.find(cur.mutex);
    if (mit == schema.mutexMembers.end()) return;
    for (size_t other : mit->second) {
        if (other != idx) setBool(schema.items[other], false);
    }
}

static void writeConfig(const Schema& schema,
                        const std::map<std::string, std::string>& extra,
                        std::ostream& out) {
    out << "# SkylineSystem .config (generated by menuconfig)\n";
    std::string curGroup;
    for (const auto& it : schema.items) {
        if (it.group != curGroup) {
            curGroup = it.group;
            out << "\n#\n# " << curGroup << "\n#\n";
        }
        if (it.type == Type::Bool) {
            if (boolValue(it)) {
                out << it.key << "=y\n";
            } else {
                out << "# " << it.key << " is not set\n";
            }
        } else {
            out << it.key << "=" << it.value << "\n";
        }
    }
    for (const auto& kv : extra) {
        if (kv.second == "n") out << "# " << kv.first << " is not set\n";
        else out << kv.first << "=" << kv.second << "\n";
    }
}

/* 生成 autoconf 风格头文件 */
static void generateHeader(const Schema& schema, std::ostream& out) {
    out << "/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo\n";
    out << " * SPDX-License-Identifier: GPL-2.0-only\n";
    out << " * Generated by tools/menuconfig/menuconfig.cpp — do not edit. */\n\n";
    out << "#ifndef SKYLIN_CONFIG_H\n#define SKYLIN_CONFIG_H\n\n";
    std::string curGroup;
    for (const auto& it : schema.items) {
        if (it.group != curGroup) {
            curGroup = it.group;
            out << "/* " << curGroup << " */\n";
        }
        if (it.type == Type::Bool) {
            if (boolValue(it)) out << "#define " << it.key << " 1\n";
            else out << "/* #undef " << it.key << " */\n";
        } else {
            out << "#define " << it.key << " " << it.value << "\n";
        }
    }
    out << "\n#endif /* SKYLIN_CONFIG_H */\n";
}

/* -------------------------------------------------------------------------- */
/* 终端抽象（平台条件编译）                                                    */
/* -------------------------------------------------------------------------- */

enum class KeyCode {
    None, Up, Down, Left, Right, Enter, Space, Esc, Backspace, Tab, Char, Resize
};

struct KeyEvent {
    KeyCode code = KeyCode::None;
    char ch = 0;
};

class Terminal {
public:
    Terminal() {
#ifdef _WIN32
        hIn = GetStdHandle(STD_INPUT_HANDLE);
        hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD inModeOk = 0;
        tty = hIn != INVALID_HANDLE_VALUE && GetConsoleMode(hIn, &inModeOk) != 0;
        if (tty) inMode = inModeOk;
        if (hOut != INVALID_HANDLE_VALUE) {
            GetConsoleMode(hOut, &outMode);
            CONSOLE_SCREEN_BUFFER_INFO info;
            if (GetConsoleScreenBufferInfo(hOut, &info)) {
                cols = info.srWindow.Right - info.srWindow.Left + 1;
                rows = info.srWindow.Bottom - info.srWindow.Top + 1;
            }
        }
#else
        tty = isatty(STDIN_FILENO) != 0;
        winsize ws{};
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
            cols = ws.ws_col;
            rows = ws.ws_row;
        }
#endif
    }

    bool isTTY() const { return tty; }
    int width() const { return cols > 0 ? cols : 80; }
    int height() const { return rows > 0 ? rows : 24; }

    void enterRaw() {
        if (!tty) return;
#ifdef _WIN32
        SetConsoleMode(hIn, 0);
        SetConsoleMode(hOut, outMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
#else
        tcgetattr(STDIN_FILENO, &orig);
        termios raw = orig;
        cfmakeraw(&raw);
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
#endif
    }

    void restore() {
        if (!tty) return;
#ifdef _WIN32
        SetConsoleMode(hIn, inMode);
        SetConsoleMode(hOut, outMode);
#else
        tcsetattr(STDIN_FILENO, TCSANOW, &orig);
#endif
    }

    KeyEvent readKey() {
        if (!tty) return {KeyCode::None, 0};
#ifdef _WIN32
        int c = _getch();
        if (c == 0 || c == 0xE0) {
            int b = _getch();
            switch (b) {
                case 72: return {KeyCode::Up, 0};
                case 80: return {KeyCode::Down, 0};
                case 77: return {KeyCode::Right, 0};
                case 75: return {KeyCode::Left, 0};
                default: return {KeyCode::None, 0};
            }
        }
        if (c == '\r') return {KeyCode::Enter, 0};
        if (c == ' ') return {KeyCode::Space, 0};
        if (c == 27) return {KeyCode::Esc, 0};
        if (c == 8 || c == 127) return {KeyCode::Backspace, 0};
        if (c == '\t') return {KeyCode::Tab, 0};
        if (c >= 32 && c < 127) return {KeyCode::Char, static_cast<char>(c)};
        return {KeyCode::None, 0};
#else
        unsigned char c;
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n <= 0) return {KeyCode::None, 0};
        if (c == 27) {
            // 可能是单独 Esc 或 CSI 序列
            unsigned char seq[2];
            if (read(STDIN_FILENO, &seq[0], 1) == 1 && seq[0] == '[') {
                if (read(STDIN_FILENO, &seq[1], 1) == 1) {
                    switch (seq[1]) {
                        case 'A': return {KeyCode::Up, 0};
                        case 'B': return {KeyCode::Down, 0};
                        case 'C': return {KeyCode::Right, 0};
                        case 'D': return {KeyCode::Left, 0};
                        default: break;
                    }
                }
            }
            return {KeyCode::Esc, 0};
        }
        if (c == '\r' || c == '\n') return {KeyCode::Enter, 0};
        if (c == ' ') return {KeyCode::Space, 0};
        if (c == 8 || c == 127) return {KeyCode::Backspace, 0};
        if (c == '\t') return {KeyCode::Tab, 0};
        if (c >= 32 && c < 127) return {KeyCode::Char, static_cast<char>(c)};
        return {KeyCode::None, 0};
#endif
    }

private:
    bool tty = false;
    int cols = 80, rows = 24;
#ifdef _WIN32
    HANDLE hIn = INVALID_HANDLE_VALUE, hOut = INVALID_HANDLE_VALUE;
    DWORD inMode = 0, outMode = 0;
#else
    termios orig{};
#endif
};

/* -------------------------------------------------------------------------- */
/* 交互界面                                                                   */
/* -------------------------------------------------------------------------- */

struct Ui {
    Schema& schema;
    Terminal& term;
    fs::path cfgPath;
    std::map<std::string, std::string> extra;
    std::vector<size_t> visible;
    size_t cursor = 0;
    bool dirty = false;
    bool quit = false;
    bool searchOn = false;
    std::string search;
    bool helpOn = false;
    bool editing = false;
    std::string editBuf;
    std::string status;
    bool confirmQuit = false;

    Ui(Schema& s, Terminal& t) : schema(s), term(t) {}

    void rebuildVisible() {
        visible.clear();
        for (size_t i = 0; i < schema.items.size(); ++i) {
            const Item& it = schema.items[i];
            if (searchOn && !search.empty()) {
                std::string hay = it.key + " " + it.label;
                std::transform(hay.begin(), hay.end(), hay.begin(), ::tolower);
                std::string needle = search;
                std::transform(needle.begin(), needle.end(), needle.begin(), ::tolower);
                if (hay.find(needle) == std::string::npos) continue;
            }
            visible.push_back(i);
        }
        if (cursor >= visible.size()) cursor = visible.empty() ? 0 : visible.size() - 1;
    }

    static int glyphWidth(unsigned cp) {
        if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) ||
            (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
            (cp >= 0xFE30 && cp <= 0xFE4F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
            (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x20000 && cp <= 0x3FFFD))
            return 2;
        return 1;
    }
    static size_t utf8Step(const std::string& s, size_t i, unsigned& cp) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        cp = c;
        size_t n = 1;
        if (c >= 0xF0) { n = 4; cp = c & 0x07; }
        else if (c >= 0xE0) { n = 3; cp = c & 0x0F; }
        else if (c >= 0xC0) { n = 2; cp = c & 0x1F; }
        for (size_t k = 1; k < n && i + k < s.size(); ++k)
            cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        return n;
    }
    static int textWidth(const std::string& s) {
        int w = 0;
        for (size_t i = 0; i < s.size();) {
            unsigned cp = 0;
            size_t n = utf8Step(s, i, cp);
            i += n;
            w += glyphWidth(cp);
        }
        return w;
    }
    static std::string clipToWidth(const std::string& s, int maxw) {
        int w = 0;
        size_t i = 0;
        while (i < s.size()) {
            unsigned cp = 0;
            size_t n = utf8Step(s, i, cp);
            int cw = glyphWidth(cp);
            if (w + cw > maxw) break;
            w += cw;
            i += n;
        }
        return s.substr(0, i);
    }
    static std::string pad(const std::string& s, int w) {
        int n = textWidth(s);
        if (n >= w) return s;
        return s + std::string(w - n, ' ');
    }

    void renderValue(const Item& it, std::string& left, std::string& val) const {
        switch (it.type) {
            case Type::Bool:
                val = boolValue(it) ? "[*]" : "[ ]";
                if (!it.mutex.empty()) val = boolValue(it) ? "(x)" : "( )";
                left = it.label;
                break;
            case Type::Int:
                val = "(" + it.value + ")";
                left = it.label;
                break;
            case Type::String:
                val = "\"" + it.value + "\"";
                left = it.label;
                break;
        }
    }

    void draw() {
        int w = term.width();
        std::ostringstream out;
        out << "\x1b[H\x1b[2J";
        out << "\x1b[1m" << pad("SkylineSystem menuconfig", w) << "\x1b[0m\n";

        std::string curGroup;
        for (size_t vi = 0; vi < visible.size(); ++vi) {
            size_t idx = visible[vi];
            const Item& it = schema.items[idx];
            if (it.group != curGroup) {
                curGroup = it.group;
                out << "\x1b[1;36m-- " << curGroup << " --\x1b[0m\n";
            }
            std::string left, val;
            renderValue(it, left, val);
            bool sel = vi == cursor;
            if (sel) out << "\x1b[7m";
            int keyw = textWidth(it.key);
            int labelw = w - 9 - keyw;
            if (labelw < 8) labelw = 8;
            out << " " << pad(val, 6) << " " <<
                pad(clipToWidth(left, labelw), labelw) << " " << it.key;
            if (sel) out << "\x1b[0m";
            out << "\n";
        }

        // 帮助面板
        out << "\x1b[36m";
        if (helpOn && !visible.empty()) {
            const Item& it = schema.items[visible[cursor]];
            out << "-- 帮助: " << it.label << " --\n" << it.help << "\n";
        } else if (searchOn) {
            out << "-- 搜索: " << search << " (Enter/Esc 退出) --\n";
        }
        out << "\x1b[0m";

        // 状态栏
        out << "\x1b[1;33m";
        if (editing) {
            out << "编辑 [" << schema.items[visible[cursor]].key << "]: " << editBuf << "_\n";
        } else if (confirmQuit) {
            out << "配置未保存。退出? (y=退出 / n=继续 / Esc=取消)\n";
        } else {
            out << "↑↓/jk 移动  Enter/Space 选择  s 保存  q 退出  / 搜索  ? 帮助"
                << (dirty ? "  [未保存]" : "  [已保存]") << "\n";
        }
        out << "\x1b[0m";
        if (!status.empty()) out << status << "\n";

        std::cout << out.str();
        std::cout.flush();
    }

    void toggleCurrent() {
        if (visible.empty()) return;
        Item& it = schema.items[visible[cursor]];
        if (it.type == Type::Bool) {
            setBool(it, !boolValue(it));
            applyMutex(schema, visible[cursor]);
            dirty = true;
        } else {
            editing = true;
            editBuf = it.value;
        }
    }

    void acceptEdit() {
        if (visible.empty()) return;
        Item& it = schema.items[visible[cursor]];
        if (it.type == Type::Int) {
            int v = std::atoi(editBuf.c_str());
            if (it.max > 0 && v > it.max) v = it.max;
            if (v < it.min) v = it.min;
            it.value = std::to_string(v);
        } else {
            it.value = editBuf;
        }
        editing = false;
        dirty = true;
    }

    void handle(const KeyEvent& k) {
        if (editing) {
            if (k.code == KeyCode::Enter) { acceptEdit(); return; }
            if (k.code == KeyCode::Esc) { editing = false; return; }
            if (k.code == KeyCode::Backspace) {
                if (!editBuf.empty()) editBuf.pop_back();
                return;
            }
            if (k.code == KeyCode::Char) {
                if (schema.items[visible[cursor]].type == Type::Int) {
                    if (!std::isdigit(static_cast<unsigned char>(k.ch))) return;
                }
                editBuf.push_back(k.ch);
            }
            return;
        }

        if (searchOn) {
            if (k.code == KeyCode::Enter || k.code == KeyCode::Esc) {
                searchOn = false;
                rebuildVisible();
                return;
            }
            if (k.code == KeyCode::Backspace) {
                if (!search.empty()) search.pop_back();
            } else if (k.code == KeyCode::Char) {
                search.push_back(k.ch);
            }
            rebuildVisible();
            return;
        }

        switch (k.code) {
            case KeyCode::Up: moveUp(); return;
            case KeyCode::Down: moveDown(); return;
            case KeyCode::Left: moveGroup(-1); return;
            case KeyCode::Right: moveGroup(1); return;
            case KeyCode::Enter:
            case KeyCode::Space:
                confirmQuit = false;
                toggleCurrent();
                return;
            case KeyCode::Char: handleChar(k.ch); return;
            case KeyCode::Esc:
                helpOn = false;
                confirmQuit = false;
                return;
            default: return;
        }
    }

    void moveUp() {
        if (!visible.empty()) cursor = (cursor + visible.size() - 1) % visible.size();
    }

    void moveDown() {
        if (!visible.empty()) cursor = (cursor + 1) % visible.size();
    }

    void handleChar(char c) {
        switch (c) {
            case 'k': case 'w': moveUp(); return;
            case 'j': moveDown(); return;
            case 'a': case 'h': moveGroup(-1); return;
            case 'd': case 'l': moveGroup(1); return;
            case 's': saveCurrent(); return;
            case 'q':
                if (dirty) confirmQuit = true;
                else quit = true;
                return;
            case '/': searchOn = true; search.clear(); rebuildVisible(); return;
            case '?': helpOn = !helpOn; return;
            default: return;
        }
    }

    void moveGroup(int dir) {
        if (visible.empty()) return;
        const Item& cur = schema.items[visible[cursor]];
        for (size_t i = 0; i < visible.size(); ++i) {
            size_t vi = (cursor + dir + i * visible.size()) % visible.size();
            if (schema.items[visible[vi]].group != cur.group) { cursor = vi; return; }
        }
    }

    void saveCurrent() {
        std::ofstream f(cfgPath);
        if (!f) { status = "无法写入: " + cfgPath.string(); return; }
        writeConfig(schema, extra, f);
        dirty = false;
        status = "已保存: " + cfgPath.string();
    }
};

/* -------------------------------------------------------------------------- */
/* 路径探测                                                                   */
/* -------------------------------------------------------------------------- */

static fs::path exeDir(char** argv) {
    std::string a = argv[0] ? argv[0] : "";
    if (a.empty()) return fs::current_path();
    fs::path p(a);
    return p.parent_path();
}

static fs::path resolveSchema(const std::string& cli, char** argv) {
    if (!cli.empty()) return fs::path(cli);
    const char* env = std::getenv("SKYLINE_SCHEMA");
    if (env && *env) return fs::path(env);
    fs::path base = exeDir(argv);
    std::vector<fs::path> cands = {
        base / "config" / "schema.txt",
        base / ".." / "config" / "schema.txt",
        base / ".." / ".." / "config" / "schema.txt",
        fs::current_path() / "config" / "schema.txt",
    };
    for (const auto& c : cands) {
        if (fs::exists(c)) return c;
    }
    return fs::path();
}

/* -------------------------------------------------------------------------- */
/* 自测                                                                       */
/* -------------------------------------------------------------------------- */

static int g_failures = 0;
static int g_checks = 0;

static void check(bool cond, const std::string& msg) {
    ++g_checks;
    if (cond) {
        std::cout << "  [ok] " << msg << "\n";
    } else {
        ++g_failures;
        std::cout << "  [FAIL] " << msg << "\n";
    }
}

static int selftest() {
    std::cout << "== menuconfig --selftest ==\n";

    Schema schema;
    parseSchemaText(kBuiltinSchema, schema);
    check(schema.items.size() == 15, "内置 schema 包含 15 个键（实际 " +
                                    std::to_string(schema.items.size()) + "）");

    // 契约默认值
    applyDefaults(schema);
    auto val = [&](const char* k) -> std::string {
        auto it = schema.byKey.find(k);
        return it == schema.byKey.end() ? "<missing>" : schema.items[it->second].value;
    };
    check(val("CONFIG_ARCH_X86_64") == "y", "默认 x86_64=y");
    check(val("CONFIG_ARCH_AARCH64") == "n", "默认 AArch64=n");
    check(val("CONFIG_ARCH_RISCV64") == "n", "默认 RISC-V64=n");
    check(val("CONFIG_ARCH_LOONGARCH64") == "n", "默认 LoongArch64=n");
    check(val("CONFIG_KASLR") == "y", "默认 KASLR=y");
    check(val("CONFIG_HOST_CPU_EXTENSIONS") == "y", "默认 HOST_CPU_EXTENSIONS=y");
    check(val("CONFIG_UID_GID") == "y", "默认 UID_GID=y");
    check(val("CONFIG_VPERM") == "y", "默认 VPERM=y");
    check(val("CONFIG_LINUX_COMPAT") == "y", "默认 LINUX_COMPAT=y");
    check(val("CONFIG_GUI_PROTOCOLS") == "y", "默认 GUI_PROTOCOLS=y");
    check(val("CONFIG_PACKAGE_ISO") == "y", "默认 PACKAGE_ISO=y");
    check(val("CONFIG_PACKAGE_HDD") == "n", "默认 PACKAGE_HDD=n");
    check(val("CONFIG_MAX_CPUS") == "16", "默认 MAX_CPUS=16");

    // 互斥联动
    {
        size_t aarch = schema.byKey["CONFIG_ARCH_AARCH64"];
        size_t x86 = schema.byKey["CONFIG_ARCH_X86_64"];
        setBool(schema.items[aarch], true);
        applyMutex(schema, aarch);
        check(schema.items[x86].value == "n", "选 AArch64 后 x86_64 自动 n");
        setBool(schema.items[x86], true);
        applyMutex(schema, x86);
        check(schema.items[aarch].value == "n", "选回 x86_64 后 AArch64 自动 n");
    }

    // 轮询：保存 -> 读回 -> 比较
    std::error_code ec;
    fs::path tmp = fs::temp_directory_path(ec) / "menuconfig_selftest";
    if (ec || !fs::create_directories(tmp, ec)) {
        tmp = fs::current_path() / "menuconfig_selftest_tmp";
        fs::create_directories(tmp, ec);
    }
    fs::path cfg = tmp / ".config";
    {
        applyDefaults(schema);
        schema.items[schema.byKey["CONFIG_MAX_CPUS"]].value = "32";
        setBool(schema.items[schema.byKey["CONFIG_PACKAGE_HDD"]], true);
        setBool(schema.items[schema.byKey["CONFIG_BUILD_DEBUG"]], true);
        std::map<std::string, std::string> extra;
        std::ofstream f(cfg);
        writeConfig(schema, extra, f);
        f.close();
    }
    Schema loaded;
    parseSchemaText(kBuiltinSchema, loaded);
    std::map<std::string, std::string> extra;
    check(loadConfig(cfg, loaded, extra), "轮询: .config 读回成功");
    check(loaded.items[loaded.byKey["CONFIG_MAX_CPUS"]].value == "32", "轮询: MAX_CPUS=32");
    check(loaded.items[loaded.byKey["CONFIG_PACKAGE_HDD"]].value == "y", "轮询: HDD=y");
    check(loaded.items[loaded.byKey["CONFIG_BUILD_DEBUG"]].value == "y", "轮询: DEBUG=y");
    check(loaded.items[loaded.byKey["CONFIG_ARCH_X86_64"]].value == "y", "轮询: x86_64 保留");

    // 头文件生成
    fs::path hdr = tmp / "skylin_config.h";
    {
        std::ofstream f(hdr);
        generateHeader(loaded, f);
        f.close();
    }
    std::string hdrText;
    readFile(hdr, hdrText);
    check(hdrText.find("#define CONFIG_KASLR 1") != std::string::npos, "头文件: y → #define ... 1");
    check(hdrText.find("/* #undef CONFIG_PACKAGE_HDD */") == std::string::npos,
          "头文件: HDD=y 不产生 #undef");
    check(hdrText.find("#define CONFIG_MAX_CPUS 32") != std::string::npos, "头文件: 整数原样写入");
    check(hdrText.find("#ifndef SKYLIN_CONFIG_H") != std::string::npos, "头文件: 守卫宏存在");

    // 默认态下关闭项应产生 #undef
    {
        Schema def;
        parseSchemaText(kBuiltinSchema, def);
        applyDefaults(def);
        std::ostringstream os;
        generateHeader(def, os);
        check(os.str().find("/* #undef CONFIG_PACKAGE_HDD */") != std::string::npos,
              "头文件: n → /* #undef ... */");
    }

    // "# KEY is not set" 解析
    {
        fs::path ncfg = tmp / "n.config";
        std::ofstream f(ncfg);
        f << "# CONFIG_UID_GID is not set\nCONFIG_MAX_CPUS=8\n";
        f.close();
        Schema s2;
        parseSchemaText(kBuiltinSchema, s2);
        std::map<std::string, std::string> ex;
        loadConfig(ncfg, s2, ex);
        check(s2.items[s2.byKey["CONFIG_UID_GID"]].value == "n", "解析: '# KEY is not set' → n");
        check(s2.items[s2.byKey["CONFIG_MAX_CPUS"]].value == "8", "解析: 整数读回");
    }

    fs::remove_all(tmp, ec);

    std::cout << "== 自测完成: " << g_checks << " 项, 失败 " << g_failures << " ==\n";
    return g_failures == 0 ? 0 : 1;
}

/* -------------------------------------------------------------------------- */
/* CLI                                                                        */
/* -------------------------------------------------------------------------- */

static void usage() {
    std::cout <<
        "menuconfig — SkylineSystem 终端配置工具（无第三方依赖）\n"
        "\n"
        "用法:\n"
        "  menuconfig [--config PATH] [--schema PATH]          交互配置\n"
        "  menuconfig --defconfig [--config PATH]              生成默认配置\n"
        "  menuconfig --gen-header PATH [--config PATH]        生成 autoconf 头\n"
        "  menuconfig --selftest                               非交互自测\n"
        "  menuconfig --help\n"
        "\n"
        "交互键位: ↑↓/ws/jk 移动, ←→/ha/l 分组, Enter/Space 选择/编辑,\n"
        "          s 保存, q 退出, / 搜索, ? 帮助, Esc 取消。\n";
}

static Terminal* g_term = nullptr;
#ifndef _WIN32
static void onSignal(int) {
    if (g_term) g_term->restore();
    _exit(130);
}
#endif

int main(int argc, char** argv) {
    std::string configPath, schemaPath, genHeader;
    bool defconfig = false, doSelftest = false, wantHelp = false;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--config" && i + 1 < argc) configPath = argv[++i];
        else if (a == "--schema" && i + 1 < argc) schemaPath = argv[++i];
        else if (a == "--gen-header" && i + 1 < argc) genHeader = argv[++i];
        else if (a == "--defconfig") defconfig = true;
        else if (a == "--selftest") doSelftest = true;
        else if (a == "--help" || a == "-h") wantHelp = true;
        else {
            std::cerr << "未知参数: " << a << "\n";
            usage();
            return 2;
        }
    }

    if (wantHelp) { usage(); return 0; }
    if (doSelftest) return selftest();

    Schema schema;
    fs::path schemaFile = resolveSchema(schemaPath, argv);
    std::string schemaText;
    if (!schemaFile.empty() && readFile(schemaFile, schemaText)) {
        parseSchemaText(schemaText, schema);
    } else {
        parseSchemaText(kBuiltinSchema, schema);
    }
    if (schema.items.empty()) {
        std::cerr << "schema 为空，无法继续\n";
        return 1;
    }

    fs::path cfg = configPath.empty() ? fs::path(".config") : fs::path(configPath);

    if (defconfig) {
        applyDefaults(schema);
        if (cfg.string() == "-") {
            std::map<std::string, std::string> extra;
            writeConfig(schema, extra, std::cout);
        } else {
            std::ofstream f(cfg);
            if (!f) { std::cerr << "无法写入 " << cfg << "\n"; return 1; }
            std::map<std::string, std::string> extra;
            writeConfig(schema, extra, f);
            std::cout << "默认配置已写入: " << cfg << "\n";
        }
        return 0;
    }

    if (!genHeader.empty()) {
        std::map<std::string, std::string> extra;
        if (fs::exists(cfg)) loadConfig(cfg, schema, extra);
        else applyDefaults(schema);
        if (genHeader == "-") {
            generateHeader(schema, std::cout);
        } else {
            std::ofstream f(genHeader);
            if (!f) { std::cerr << "无法写入 " << genHeader << "\n"; return 1; }
            generateHeader(schema, f);
            std::cout << "头文件已生成: " << genHeader << "\n";
        }
        return 0;
    }

    // 交互模式
    Terminal term;
    if (!term.isTTY()) {
        std::cerr << "stdin 不是 TTY，交互模式不可用（非交互用途请用 --defconfig / "
                     "--gen-header / --selftest）。\n";
        return 2;
    }

    std::map<std::string, std::string> extra;
    bool existed = loadConfig(cfg, schema, extra);
    if (!existed) applyDefaults(schema);

    Ui ui(schema, term);
    ui.cfgPath = cfg;
    ui.extra = extra;
    ui.rebuildVisible();

    term.enterRaw();
    g_term = &term;
#ifndef _WIN32
    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);
#endif

    std::cout << "\x1b[?25l";
    while (!ui.quit) {
        ui.draw();
        KeyEvent k = term.readKey();
        ui.handle(k);
        if (ui.confirmQuit) {
            // 二次确认：等待 y/n/Esc
            KeyEvent c = term.readKey();
            if (c.code == KeyCode::Char && (c.ch == 'y' || c.ch == 'q')) ui.quit = true;
            else if (c.code == KeyCode::Esc || (c.code == KeyCode::Char && c.ch == 'n'))
                ui.confirmQuit = false;
        }
    }
    std::cout << "\x1b[?25h";
    term.restore();

    if (ui.dirty) {
        std::cout << "配置未保存。退出。\n";
    }
    return 0;
}
