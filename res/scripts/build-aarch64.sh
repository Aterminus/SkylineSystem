#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

# build-aarch64.sh — aarch64 内核交叉编译入口（WSL Ubuntu 24.04）。
#
# 用法（仓库根执行）:
#   bash res/scripts/build-aarch64.sh
#
# 宿主依赖: aarch64-linux-gnu-g++/gcc, cmake, ninja-build。
# 产物: kernel/bin-aarch64/kernel（AArch64 ELF64）。
#
# 说明: aarch64 通道仍在 bring-up。CMake 侧（工具链文件 / 配置文件 / 启动链）
# 由构建通道落地；本脚本在工具链文件存在时自动启用，缺失时退回显式
# -DSKY_ARCH=aarch64 / -DCONFIG_ARCH_AARCH64=y 配置，不回退任何他人文件。
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
cd "$ROOT"

BUILD_DIR=build-aarch64
KERNEL_BIN="$ROOT/kernel/bin-aarch64/kernel"

log()  { echo "[build-aarch64] $*"; }
die()  { echo "[build-aarch64] ERROR: $*" >&2; exit 1; }

# 1. 工具链检查 -------------------------------------------------------------
for tool in aarch64-linux-gnu-g++ aarch64-linux-gnu-gcc cmake ninja; do
    command -v "$tool" >/dev/null 2>&1 || \
        die "缺少工具链: $tool (apt: gcc-aarch64-linux-gnu g++-aarch64-linux-gnu cmake ninja-build)"
done

# 2. 组装 CMake 配置参数 -----------------------------------------------------
CMAKE_OPTS=(-G Ninja -DSKY_ARCH=aarch64 -DCONFIG_ARCH_AARCH64=y)

TOOLCHAIN="$ROOT/cmake/toolchain-aarch64.cmake"
if [ -f "$TOOLCHAIN" ]; then
    CMAKE_OPTS+=(-DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN")
    log "使用工具链文件: cmake/toolchain-aarch64.cmake"
else
    log "未找到 cmake/toolchain-aarch64.cmake，使用默认交叉配置"
fi

CONFIG_FILE=""
for cfg in "$ROOT/config/aarch64.config" "$ROOT/.config-aarch64"; do
    [ -f "$cfg" ] && CONFIG_FILE="$cfg" && break
done
if [ -n "$CONFIG_FILE" ]; then
    CMAKE_OPTS+=(-DSKY_CONFIG_FILE="$CONFIG_FILE")
    log "使用配置文件: $CONFIG_FILE"
fi

# 3. 配置 + 构建 -------------------------------------------------------------
log "CMake 配置: cmake -S . -B $BUILD_DIR ${CMAKE_OPTS[*]}"
cmake -S "$ROOT" -B "$ROOT/$BUILD_DIR" "${CMAKE_OPTS[@]}"

log "构建 kernel 目标"
cmake --build "$ROOT/$BUILD_DIR" --target kernel -j"$(nproc)"

# 4. 产物断言 ---------------------------------------------------------------
[ -f "$KERNEL_BIN" ] || die "未找到内核产物 $KERNEL_BIN"

if command -v readelf >/dev/null 2>&1; then
    MACHINE="$(readelf -h "$KERNEL_BIN" | grep -iE 'Machine|系统架构' || true)"
    log "ELF 头: $MACHINE"
    case "$MACHINE" in
        *AArch64*|*aarch64*) ;;
        *) die "产物不是 AArch64 ELF: $MACHINE" ;;
    esac
else
    log "readelf 不可用，跳过 Machine 字段断言"
fi

log "OK: $KERNEL_BIN"
