# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: GPL-2.0-only
#
# tests/sched/nn/Makefile — 调度意图分类器（NN v1）宿主基准
#
# -fno-tree-vectorize 是刻意的：内核 KMOD_CXXFLAGS 是 -mno-sse，
# 标量整数；若让宿主 GCC 向量化，这里测出来的周期数就不可信。
# 想更贴近内核可再加 SCALAR=1（-mno-sse -mno-sse2 -mno-80387）。

CC      ?= gcc
CFLAGS  := -O2 -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
           -fno-tree-vectorize -I../../../kernel/include
ifeq ($(SCALAR),1)
CFLAGS  += -mno-sse -mno-sse2 -mno-80387
endif

all: nn_bench

nn_bench: nn_bench.c nn_weights.h ../../../kernel/include/kmod/contracts/sched_nn.h
	$(CC) $(CFLAGS) nn_bench.c -o $@

GEN_NN ?= ../../../tools/bin/gen_nn

# 重新生成权重（纯 C，只依赖 libc/libm，单线程约 1 分钟；
# 合成数据，真机部署前必须用真机 trace 重训）。
# 先在仓库根 `make tools`；生成器按仓库根的相对路径写产物，所以 cd 回去。
gen: nn_weights.h
nn_weights.h: $(GEN_NN)
	cd ../../.. && tools/bin/gen_nn --out tests/sched/nn/nn_weights.h

clean:
	rm -f nn_bench

.PHONY: all gen clean
