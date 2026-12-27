#!/bin/sh
# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# skymem.sh — build the x86mem fat object (memops.o / memops.pic.o) tier by
# tier, replacing ablib/arch/x86_64/x86mem/Makefile. Invoked from CMake; gcc/ld
# are the real compilers/linkers here.
#
# Usage: skymem.sh <srcdir> <variant: static|pic> <outfile> [tier ...]
set -eu

SRCDIR="$1"
VARIANT="$2"
OUT="$3"
shift 3
TIERS="$@"

cd "$SRCDIR"

CC=gcc
# SRCDIR = <root>/ablib/arch/x86_64/x86mem  -> 4 up reaches repo root.
ROOT="${SRCDIR}/../../../../"
STD_INC="${ROOT}/ablib/freestndchdrs/x86_64/include"

COMMON="-ffreestanding -msse4.2 -O3 -isystem ${STD_INC} -nostdlib -nostdinc \
  -falign-functions=32 -falign-loops=32 -falign-jumps=32 \
  -fomit-frame-pointer -fno-common -fno-zero-initialized-in-bss \
  -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables \
  -fno-stack-protector -fno-stack-check \
  -fno-merge-all-constants -fno-merge-constants -mno-stack-arg-probe \
  -m64 -mno-red-zone -maccumulate-outgoing-args --std=gnu17 -g3 \
  -Wno-error=deprecated -fmessage-length=0 -ffunction-sections"

if [ "$VARIANT" = "pic" ]; then
  COMMON="$COMMON -fPIC -fno-plt"
else
  COMMON="$COMMON -fpie"
fi

FLAGS_base="-DX86MEM_NOT_COMPILE_AVX -DX86MEM_NOT_COMPILE_AVX2 -DX86MEM_NOT_COMPILE_AVX512"
FLAGS_avx="-mavx -DX86MEM_NOT_COMPILE_AVX2 -DX86MEM_NOT_COMPILE_AVX512"
FLAGS_avx2="-mavx -mavx2 -DX86MEM_NOT_COMPILE_AVX512"
FLAGS_avx512="-mavx -mavx2 -mavx512f -mprefer-vector-width=512"

SRCS="memcpy.c memmove.c memset.c memcmp.c x86mem_init.c"
TIER_OBJS=""
for tier in $TIERS; do
  eval "tier_flags=\${FLAGS_${tier}}"
  tier_obj="${SRCDIR}/_memops_${VARIANT}_${tier}.o"
  objs=""
  for s in $SRCS; do
    o="${SRCDIR}/_${VARIANT}_${tier}_${s%.c}.o"
    $CC $COMMON $tier_flags -c "$s" -o "$o"
    objs="$objs $o"
  done
  ld -r $objs -o "$tier_obj"
  rm -f $objs
  TIER_OBJS="$TIER_OBJS $tier_obj"
done

ld -r $TIER_OBJS -o "$OUT"
rm -f $TIER_OBJS
