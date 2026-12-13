# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: GPL-2.0-only
#
# tests/fc/nn/Makefile — 文件缓存策略网络（FC-NN v1）宿主验证 + 基准
#
# -fno-tree-vectorize 是刻意的：内核 KMOD_CXXFLAGS 是 -mno-sse，标量整数；
# 若让宿主 GCC 向量化，这里测出来的周期数就不可信。
# 想更贴近内核可再加 SCALAR=1（-mno-sse -mno-sse2 -mno-80387）。

CC      ?= gcc
CFLAGS  := -O2 -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
           -fno-tree-vectorize -I../../../kernel/include
ifeq ($(SCALAR),1)
CFLAGS  += -mno-sse -mno-sse2 -mno-80387
endif

WEIGHTS := ../../../kernel/include/fs/fc_nn_weights.h
CORE    := ../../../kernel/include/kmod/contracts/fc_nn.h
GEN_FC_NN ?= ../../../tools/bin/gen_fc_nn

all: fc_nn_bench

fc_nn_bench: fc_nn_bench.c $(WEIGHTS) $(CORE)
	$(CC) $(CFLAGS) fc_nn_bench.c -o $@

# 重新生成权重（纯 C，只依赖 libc/libm，单线程约 3 分钟；
# 合成数据，真机部署前必须用真机 trace 重训）。
# 先在仓库根 `make tools`；生成器按仓库根的相对路径写产物，所以 cd 回去。
gen: $(WEIGHTS)
$(WEIGHTS): $(GEN_FC_NN)
	cd ../../.. && tools/bin/gen_fc_nn --out kernel/include/fs/fc_nn_weights.h

check: fc_nn_bench
	./fc_nn_bench

clean:
	rm -f fc_nn_bench

.PHONY: all gen check clean
