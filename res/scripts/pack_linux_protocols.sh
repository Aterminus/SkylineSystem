#!/bin/bash
# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
# ============================================================================
# res/scripts/pack_linux_protocols.sh — 把 X11 / Wayland 协议栈四个静态 ELF
# 增量打进 disk.img 根目录（客体内视图 /mp/<name>）。
#
# 客体内视图: /mp 对应 disk.img 根目录。四个条目固定为：
#   SSFL/gui/x11/x11_server            -> /mp/x11_server
#   SSFL/gui/x11/x11_demo              -> /mp/x11_demo
#   SSFL/gui/wayland/wayland_server     -> /mp/wayland_server
#   SSFL/gui/wayland/wayland_demo       -> /mp/wayland_demo
#
# 本脚本只做增量 e2tools 写入，严格不触碰镜像里的其它文件：
#   - 源 ELF 不存在时跳过（非致命）：并行线尚未交付协议源码 / 未构建时不打断
#     programs 打包；
#   - 目标已存在时先 e2rm 再 e2cp：沿用 pack_linuxgui_demo.sh 与 programs/Makefile
#     里 explorer.elf / dos.elf 的教训——e2tools 覆盖刚新建的文件可能把 inode
#     截成 0 字节；
#   - 拷贝后回读校验大小，不一致按失败处理；
#   - 幂等：重复运行结果一致；--dry-run 不写镜像。
#
# 用法:
#   res/scripts/pack_linux_protocols.sh [--img <disk.img>] [--dry-run] [--list]
#
# 环境变量:
#   PROTO_GUI_DIR   覆盖 SSFL/gui 源目录（默认 <仓库根>/SSFL/gui）
#
# 退出码: 0 成功/已跳过; 1 拷贝或校验失败; 2 环境缺 e2tools。
# ============================================================================
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

IMG="${REPO_ROOT}/disk.img"
GUI_DIR="${PROTO_GUI_DIR:-${REPO_ROOT}/SSFL/gui}"
DRY_RUN=0
LIST_ONLY=0

# 条目: 相对 GUI_DIR 的源路径 : 镜像内文件名
ENTRIES="
x11/x11_server:x11_server
x11/x11_demo:x11_demo
wayland/wayland_server:wayland_server
wayland/wayland_demo:wayland_demo
"

while [ $# -gt 0 ]; do
    case "$1" in
        --img)      IMG="$2"; shift 2 ;;
        --dry-run)  DRY_RUN=1; shift ;;
        --list)     LIST_ONLY=1; shift ;;
        *) echo "pack_linux_protocols: unknown argument: $1" >&2; exit 1 ;;
    esac
done

have() { command -v "$1" >/dev/null 2>&1; }

if ! have e2ls || ! have e2cp || ! have e2rm; then
    echo "pack_linux_protocols: 缺少 e2tools (e2ls/e2cp/e2rm), 请在 WSL/Ubuntu 下安装 e2tools" >&2
    exit 2
fi

if [ ! -f "$IMG" ]; then
    echo "pack_linux_protocols: 镜像不存在: $IMG (跳过)"
    exit 0
fi

if [ "$LIST_ONLY" -eq 1 ]; then
    echo "== $IMG:/ =="
    e2ls -l "$IMG:/" || exit 1
    exit 0
fi

# 镜像内是否已有同名文件。e2ls 不带 -l 时一行并排两个文件名, 按空白拆成
# token 再整列匹配, 避免目标落在第一列时漏判。
image_has() {
    local name="$1"
    e2ls "$IMG:/" 2>/dev/null | tr -s ' \t' '\n' | grep -qx "$name"
}

run() {
    echo "+ $*"
    [ "$DRY_RUN" -eq 1 ] && return 0
    "$@"
}

fail=0
for entry in $ENTRIES; do
    rel_src="${entry%%:*}"
    name="${entry##*:}"
    src="$GUI_DIR/$rel_src"

    if [ ! -f "$src" ]; then
        echo "pack_linux_protocols: 源 ELF 不存在: $rel_src (跳过; 协议栈尚未构建)"
        continue
    fi
    if [ ! -r "$src" ]; then
        echo "pack_linux_protocols: 源 ELF 不可读: $rel_src" >&2
        fail=1
        continue
    fi

    # ELF 魔数粗检: 防止把脚本/日志误打进镜像。
    magic="$(od -An -tx1 -N4 "$src" | tr -d ' \n')"
    if [ "$magic" != "7f454c46" ]; then
        echo "pack_linux_protocols: 警告: $rel_src 不是 ELF (magic=$magic), 仍按调用方要求继续" >&2
    fi

    src_size="$(stat -c '%s' "$src")"
    echo "pack_linux_protocols: src=$rel_src (${src_size}B) -> $IMG:/$name"

    if image_has "$name"; then
        echo "pack_linux_protocols: 镜像内已有 /$name, 先删除以避免覆盖截断 0 字节 inode"
        run e2rm "$IMG:/$name" || { echo "pack_linux_protocols: e2rm /$name 失败" >&2; fail=1; continue; }
    fi

    run e2cp "$src" "$IMG:/$name" || { echo "pack_linux_protocols: e2cp /$name 失败" >&2; fail=1; continue; }

    if [ "$DRY_RUN" -eq 1 ]; then
        echo "pack_linux_protocols: dry-run, /$name 未写入镜像"
        continue
    fi

    # 回读校验: 镜像内文件大小必须与源一致。
    back="/tmp/_linux_proto_check_${name}.elf"
    rm -f "$back"
    if ! e2cp "$IMG:/$name" "$back" >/dev/null 2>&1; then
        echo "pack_linux_protocols: 回读失败 (镜像内找不到 /$name)" >&2
        fail=1
        continue
    fi
    img_size="$(stat -c '%s' "$back" 2>/dev/null || echo 0)"
    rm -f "$back"

    if [ "$img_size" != "$src_size" ]; then
        echo "pack_linux_protocols: 大小不符: $name 源=${src_size}B 镜像=${img_size}B" >&2
        fail=1
        continue
    fi

    echo "pack_linux_protocols: OK /$name (${img_size}B) 已在镜像内"
done

[ "$fail" -eq 1 ] && exit 1
exit 0
