<!-- SPDX-FileCopyrightText: 2026 Yo-yo-ooo -->
<!-- SPDX-License-Identifier: MIT -->

# SkylineSystem

SkylineSystem 是一个从零写起的 x86_64 操作系统：内核、调度器、虚拟内存、文件系统、窗口合成器与桌面应用都在同一棵树里，不实现 POSIX/Linux ABI。仅在 QEMU 中测试，不要在真机上运行。

项目文档统一放在文档站：<https://aterminus.github.io/>。先看[项目总览](https://aterminus.github.io/docs/skylinesystem/overview)（架构、构建、运行、测试门禁），再按[文档索引](https://aterminus.github.io/docs/) 往下读。

## 构建、调试与测试口径

- **构建入口**：顶层 CMake（旧手写 Makefile 已退役）。默认 `Release`；`CONFIG_BUILD_DEBUG=y`
  走独立 `build-debug` 目录与 `config/debug.config`。
- **SAF v2 扁平键值索引**：`modules.saf` 由打包工具以无目录扁平 v2 产出（文件记录 +
  FNV-1a 64 哈希桶表 + 字符串表 + 数据区，保留 magic/version/边界/CRC），内核 ingest
  只接受该 v2；格式与启动/加载耗时对照见
  [SAF 格式文档](https://aterminus.github.io/docs/skylinesystem/saf-format)。
- **DEBUG 门控**：Release（`CONFIG_BUILD_DEBUG=n`）不编入、不执行内核自检，demo/扩展
  模块也不进启动事务；Debug（`=y`）完整保留自检与 demo。
- **Release QEMU 冒烟**：`sh res/scripts/test/qemu_smoke.sh --wait 420 --disk disk.img`，
  默认不要求自检 PASS 行。
- **Debug 自检门禁**：`cmake -S . -B build-debug -G Ninja -DSKY_CONFIG_FILE=$PWD/config/debug.config`
  构建后，`sh res/scripts/test/qemu_smoke.sh --require-selftest --wait 420 --disk disk.img`
  额外断言自检通过。
- **宿主测试**：CTest 统一覆盖（含 SAF `saf_test` 等新套件），`ctest --test-dir build`。

许可按目录区分：`kernel/` 为 GPL-2.0-only WITH Skyline Kernel Linking Exception，`lib/`、`programs/`、`ablib/atomic/` 为 MIT，详见 `LICENSE` 与 `LICENSES/`。
