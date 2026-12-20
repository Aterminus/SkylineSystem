#!/bin/bash
# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT

# res/scripts/test/analyze.sh — 静态分析: GCC -fanalyzer 核心文件
# 迁移 (用户清理): 原根目录 _tmp_analyze.sh → 此处, 硬编码路径改为相对解析
cd "$(dirname "$0")/../../.."
OUT=/tmp/static_analysis.txt
echo "== g++ -fanalyzer core files ==" > $OUT
for f in \
  kernel/src/klib/klib.cpp \
  kernel/src/klib/mem.cpp \
  kernel/src/mem/slub.cpp \
  kernel/modules/common/fs/fd.cpp \
  kernel/modules/common/fs/fc.cpp \
  kernel/src/arch/x86_64/vmm/vmm.cpp \
  kernel/src/arch/x86_64/schedule/task.cpp \
  kernel/src/arch/x86_64/schedule/sched.cpp ; do
  echo "--- $f ---" >> $OUT
  g++ -fanalyzer -fsyntax-only -Wno-volatile \
    -std=gnu++20 -nostdinc -ffreestanding -fno-exceptions -fno-rtti \
    -I kernel/include -I ablib -I kernel/include/arch/x86_64 \
    -I ablib/freestndchdrs/x86_64/include \
    $f >> $OUT 2>&1
done
grep -cE "warning:" $OUT || true
echo "ANALYSIS_DONE"
