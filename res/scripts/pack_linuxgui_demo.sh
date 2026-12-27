#!/bin/bash
# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
# ============================================================================
# res/scripts/pack_linuxgui_demo.sh — 把 skygui Linux 演示程序增量打进 disk.img
#
# 客体内视图: /mp 对应 disk.img 根目录; 演示程序固定落在 /mp/linuxgui_demo,
# 由 SSFL 原生槽 402 tool_id=1 以 `/mp/linux_ld.so /mp/linuxgui_demo` 启动。
#
# 本脚本只做增量 e2tools 写入, 不动镜像里的其它文件:
#   - 源 ELF 不存在时跳过 (非致命): 干净检出/未施工 SSFL/gui 时不打断构建;
#   - 目标已存在时先 e2rm 再 e2cp: 沿用 programs/Makefile 里 explorer.elf /
#     dos.elf 的教训 —— e2tools 覆盖刚新建的文件可能把 inode 截成 0 字节;
#   - 拷贝后回读校验大小, 不一致按失败处理。
#
# 用法:
#   res/scripts/pack_linuxgui_demo.sh [--img <disk.img>] [--src <elf>]
#                                     [--name <镜像内文件名>] [--dry-run] [--list]
#
# 环境变量:
#   LINUXGUI_DEMO_SRC    覆盖源 ELF 路径
#   LINUXGUI_DEMO_NAME   覆盖镜像内文件名 (默认 linuxgui_demo)
#
# 退出码: 0 成功/已跳过; 1 拷贝或校验失败; 2 环境缺 e2tools。
# ============================================================================
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

IMG="${REPO_ROOT}/disk.img"
SRC="${LINUXGUI_DEMO_SRC:-${REPO_ROOT}/SSFL/gui/linux_gui_demo}"
NAME="${LINUXGUI_DEMO_NAME:-linuxgui_demo}"
DRY_RUN=0
LIST_ONLY=0

while [ $# -gt 0 ]; do
    case "$1" in
        --img)   IMG="$2"; shift 2 ;;
        --src)   SRC="$2"; shift 2 ;;
        --name)  NAME="$2"; shift 2 ;;
        --dry-run) DRY_RUN=1; shift ;;
        --list)  LIST_ONLY=1; shift ;;
        *) echo "pack_linuxgui_demo: unknown argument: $1" >&2; exit 1 ;;
    esac
done

have() { command -v "$1" >/dev/null 2>&1; }

if ! have e2ls || ! have e2cp || ! have e2rm; then
    echo "pack_linuxgui_demo: 缺少 e2tools (e2ls/e2cp/e2rm), 请在 WSL/Ubuntu 下安装 e2tools" >&2
    exit 2
fi

if [ ! -f "$IMG" ]; then
    echo "pack_linuxgui_demo: 镜像不存在: $IMG (跳过)"
    exit 0
fi

if [ "$LIST_ONLY" -eq 1 ]; then
    echo "== $IMG:/ =="
    e2ls -l "$IMG:/" || exit 1
    exit 0
fi

if [ ! -f "$SRC" ]; then
    echo "pack_linuxgui_demo: 源 ELF 不存在: $SRC (跳过; SSFL/gui 演示程序尚未构建)"
    exit 0
fi

if [ ! -r "$SRC" ]; then
    echo "pack_linuxgui_demo: 源 ELF 不可读: $SRC" >&2
    exit 1
fi

# ELF 魔数粗检: 防止把脚本/日志误打进镜像。
magic="$(od -An -tx1 -N4 "$SRC" | tr -d ' \n')"
if [ "$magic" != "7f454c46" ]; then
    echo "pack_linuxgui_demo: 警告: $SRC 不是 ELF (magic=$magic), 仍按调用方要求继续" >&2
fi

src_size="$(stat -c '%s' "$SRC")"
echo "pack_linuxgui_demo: src=$SRC (${src_size}B) -> $IMG:/$NAME"

# 镜像内是否已有同名文件。e2ls 不带 -l 时一行并排两个文件名, 按空白拆成
# token 再整列匹配, 避免目标落在第一列时漏判。
exists=0
if e2ls "$IMG:/" 2>/dev/null | tr -s ' \t' '\n' | grep -qx "$NAME"; then
    exists=1
fi

run() {
    echo "+ $*"
    [ "$DRY_RUN" -eq 1 ] && return 0
    "$@"
}

if [ "$exists" -eq 1 ]; then
    echo "pack_linuxgui_demo: 镜像内已有 /$NAME, 先删除以避免覆盖截断 0 字节 inode"
    run e2rm "$IMG:/$NAME" || { echo "pack_linuxgui_demo: e2rm 失败" >&2; exit 1; }
fi

run e2cp "$SRC" "$IMG:/$NAME" || { echo "pack_linuxgui_demo: e2cp 失败" >&2; exit 1; }

if [ "$DRY_RUN" -eq 1 ]; then
    echo "pack_linuxgui_demo: dry-run, 未写入镜像"
    exit 0
fi

# 回读校验: 镜像内文件大小必须与源一致。
back="/tmp/_linuxgui_demo_check.elf"
rm -f "$back"
if ! e2cp "$IMG:/$NAME" "$back" >/dev/null 2>&1; then
    echo "pack_linuxgui_demo: 回读失败 (镜像内找不到 /$NAME)" >&2
    exit 1
fi
img_size="$(stat -c '%s' "$back" 2>/dev/null || echo 0)"
rm -f "$back"

if [ "$img_size" != "$src_size" ]; then
    echo "pack_linuxgui_demo: 大小不符: 源=${src_size}B 镜像=${img_size}B" >&2
    exit 1
fi

echo "pack_linuxgui_demo: OK /$NAME (${img_size}B) 已在镜像内"
exit 0
