<!-- SPDX-FileCopyrightText: 2026 Yo-yo-ooo -->
<!-- SPDX-License-Identifier: MIT -->
# menuconfig — SkylineSystem 终端配置工具

Linux menuconfig 风格的终端配置界面。**零第三方依赖**：仅 C++17 标准库 + 平台最小终端 API，
不链接 ncurses。Windows 控制台走 `_getch` / 控制台模式 / VT 输出；Linux 终端走 `termios` /
`ioctl` / ANSI 转义，两套路径由条件编译分离。

## 文件

| 文件 | 说明 |
|---|---|
| `tools/menuconfig/menuconfig.cpp` | 工具全部源码（单文件） |
| `config/schema.txt` | 配置模式表：分组、键、类型、默认值、范围、帮助文本、互斥组 |
| `config/default.config` | 默认 `.config`（与 schema 默认值一致） |

## 独立编译

无需任何头文件或第三方库：

```
g++ -std=c++17 -O2 tools/menuconfig/menuconfig.cpp -o menuconfig
```

Windows（MSYS2/MinGW）与 WSL Ubuntu-24.04 命令相同；建议附加 `-Wall -Wextra`，当前源码零告警。

## 命令行

```
menuconfig                                  交互配置（stdin 非 TTY 时退出码 2）
menuconfig --config PATH                    指定 .config（缺省当前目录 .config）
menuconfig --schema PATH                    指定 schema.txt（缺省按可执行文件位置探测）
menuconfig --defconfig [--config PATH]      用默认值生成配置；`-` 输出到 stdout
menuconfig --gen-header PATH [--config PATH] 读取配置生成 autoconf 风格头；`-` 输出到 stdout
menuconfig --selftest                       非交互自测（不要求 TTY）
menuconfig --help
```

schema 探测顺序：`--schema` 参数 → 环境变量 `SKYLINE_SCHEMA` → 可执行文件同级
`config/schema.txt`、`../config/schema.txt`、`../../config/schema.txt` → 当前目录
`config/schema.txt` → 源码内置兜底 schema。

## 交互键位

| 按键 | 动作 |
|---|---|
| `↑` `↓` / `j` `k` / `w` | 上下移动（`s` 保留为保存，不做下移） |
| `←` `→` / `a` `h` / `d` `l` | 跳到上一/下一分组 |
| `Enter` / `Space` | 布尔切换；整数/字符串进入行内编辑；互斥项选中 |
| `s` | 保存到 `--config` 指定文件 |
| `q` | 退出；有未保存改动时需二次确认（`y` 退出，`n`/`Esc` 取消） |
| `/` | 进入搜索，按键名/标签过滤；`Enter`/`Esc` 退出搜索 |
| `?` | 开关当前项帮助面板 |
| `Esc` | 退出编辑 / 关闭帮助 / 取消搜索 |
| 编辑态 | 可打印字符输入，`Backspace` 删除，`Enter` 接受，`Esc` 放弃；整数项只接受数字 |

退出时恢复终端原始状态（Linux termios、Windows 控制台模式）；`SIGINT`/`SIGTERM` 同样先恢复再退出。

## 配置文件格式

每行 `KEY=VALUE`；布尔关闭写作 `# KEY is not set`；字符串无引号；数字十进制。
schema 之外的未知键原样保留并回写。

当前 15 个键（见 `config/schema.txt`）：

- 架构（四选一互斥）：`CONFIG_ARCH_X86_64`（默认 y）、`CONFIG_ARCH_AARCH64`、
  `CONFIG_ARCH_RISCV64`、`CONFIG_ARCH_LOONGARCH64`
- 内核：`CONFIG_BUILD_DEBUG`、`CONFIG_KASLR`(y)、`CONFIG_HOST_CPU_EXTENSIONS`(y)、
  `CONFIG_KERNEL_X86MEM`、`CONFIG_MAX_CPUS`(整数 1..512，默认 16)
- 安全：`CONFIG_UID_GID`(y)、`CONFIG_VPERM`(y)、`CONFIG_LINUX_COMPAT`(y)
- 图形：`CONFIG_GUI_PROTOCOLS`(y)
- 打包：`CONFIG_PACKAGE_ISO`(y)、`CONFIG_PACKAGE_HDD`

## 生成头文件

布尔 `y` → `#define CONFIG_X 1`；`n` → `/* #undef CONFIG_X */`；整数/字符串原样写入。
头文件带 `SKYLIN_CONFIG_H` 守卫， SPDX 头，禁止手工编辑。

## CMake 接入接口（供构建线调用）

- 目标名：`menuconfig`；源码 `tools/menuconfig/menuconfig.cpp`；`CXX_STANDARD 17`；
  无链接库（Linux 旧工具链若需 `std::filesystem` 再补 `-lstdc++fs`，g++ 9+ 不需要）。
- 配置期生成头建议：

  ```cmake
  add_custom_target(menuconfig
    COMMAND menuconfig --config ${CMAKE_BINARY_DIR}/.config
                       --schema ${CMAKE_SOURCE_DIR}/config/schema.txt
                       --gen-header ${CMAKE_BINARY_DIR}/generated/skylin_config.h
    BYPRODUCTS ${CMAKE_BINARY_DIR}/generated/skylin_config.h)
  ```

  或者直接在 configure 阶段执行 `menuconfig --gen-header ...`，把生成的头通过
  `target_include_directories` / `-include` 传给 kernel、组件、SSFL 与测试。
- `.config` 缺省读取顺序：`--config` 指定路径 → 不存在时套用默认值。
- 注意：工具按可执行文件相对路径探测 schema，构建产物不在仓库树内时，CMake 必须显式传
  `--schema ${CMAKE_SOURCE_DIR}/config/schema.txt`。

## 已验证

- Windows（MSYS2 g++ 15.2.0）：`--selftest` 28 项全过；`--defconfig`、`--gen-header` 输出符合格式；
  stdin 重定向（非控制台）退出码 2。
- WSL Ubuntu-24.04（g++ 16.0.1）：`--selftest` 28 项全过；pty 驱动交互完成
  切换 `CONFIG_PACKAGE_HDD=y`、改 `CONFIG_MAX_CPUS=32`、保存退出（exit 0），读回后生成头文件
  `#define CONFIG_MAX_CPUS 32`、`#define CONFIG_PACKAGE_HDD 1`、`#define CONFIG_UID_GID 1`。

## 已知边界

- schema 目前无字符串类型实例；模型与编辑路径支持 string，但未经真实字符串键打磨。
- 界面为单屏列表，无子菜单层级；分组仅用于分区显示与左右跳转。
- 不处理多行 help、依赖项（`depends on`）、默认值依赖条件等 Kconfig 高级语义。
- 终端宽度按控制台宽截断显示，未做纵向滚动；超长键名/标签在窄终端可能折行。
- Windows 下 VT 序列依赖控制台启用虚拟终端处理；老版本 Win32 控制台若不支持，颜色/光标可能退化。
