#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

# qemu-aarch64-smoke.sh — 在 QEMU virt (cortex-a72) 上直启 aarch64 内核,
# 捕获串口日志并断言启动里程碑。
#
# 用法（仓库根执行）:
#   bash res/scripts/qemu-aarch64-smoke.sh [超时秒数]
#
# 当前 bring-up v1 里程碑:
#   "Welcome to the SkylineSystem in aarch64 architecture!"
#   "KERNEL STARTED!"
#
# 若启动链尚未到达第二条里程碑，脚本如实 FAIL 并保留完整串口日志，
# 不以缩短断言的方式凑 PASS。
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
cd "$ROOT"

KERNEL_BIN="$ROOT/kernel/bin-aarch64/kernel"
TIMEOUT="${1:-15}"
LOG="$(mktemp /tmp/skyline-aarch64-smoke.XXXXXX.log)"

WELCOME_LINE="Welcome to the SkylineSystem in aarch64 architecture!"
STARTED_LINE="KERNEL STARTED!"

log() { echo "[qemu-aarch64-smoke] $*"; }

[ -f "$KERNEL_BIN" ] || { log "ERROR: 内核产物不存在: $KERNEL_BIN（先跑 build-aarch64.sh）"; exit 1; }
command -v qemu-system-aarch64 >/dev/null 2>&1 || { log "ERROR: 缺少 qemu-system-aarch64（apt: qemu-system-arm）"; exit 1; }

# virt 默认 GICv2; aarch64 通道使用 GICv3, 必须带 gic-version=3。
# -smp 1 为单核冒烟; 多核验证可手动改跑 -smp 2。
log "启动 QEMU: qemu-system-aarch64 -M virt,gic-version=3 -smp 1 -cpu cortex-a72 -m 256M -nographic"
set +e
timeout "$TIMEOUT" qemu-system-aarch64 \
    -M virt,gic-version=3 -smp 1 -cpu cortex-a72 -m 256M \
    -nographic -no-reboot -no-shutdown \
    -kernel "$KERNEL_BIN" >"$LOG" 2>&1
QEMU_RC=$?
set -e

log "串口日志 ($LOG):"
cat "$LOG"

FAIL=0
grep -qF "$WELCOME_LINE" "$LOG" || { log "FAIL: 缺少里程碑行: $WELCOME_LINE"; FAIL=1; }
grep -qF "$STARTED_LINE" "$LOG" || { log "FAIL: 缺少里程碑行: $STARTED_LINE"; FAIL=1; }

if [ "$FAIL" -ne 0 ]; then
    log "SMOKE FAIL (qemu exit=$QEMU_RC)"
    exit 1
fi

log "SMOKE PASS (qemu exit=$QEMU_RC)，两条里程碑串口行均已出现"
