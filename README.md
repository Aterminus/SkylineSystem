<!-- SPDX-FileCopyrightText: 2026 Yo-yo-ooo -->
<!-- SPDX-License-Identifier: MIT -->

# SkylineSystem

SkylineSystem 是一个从零写起的 x86_64 操作系统：内核、调度器、虚拟内存、文件系统、窗口合成器与桌面应用都在同一棵树里，不实现 POSIX/Linux ABI。仅在 QEMU 中测试，不要在真机上运行。

项目文档统一放在文档站：<https://aterminus.github.io/>。先看[项目总览](https://aterminus.github.io/docs/skylinesystem/overview)（架构、构建、运行、测试门禁），再按[文档索引](https://aterminus.github.io/docs/) 往下读。

许可按目录区分：`kernel/` 为 GPL-2.0-only WITH Skyline Kernel Linking Exception，`lib/`、`programs/`、`ablib/atomic/` 为 MIT，详见 `LICENSE` 与 `LICENSES/`。
