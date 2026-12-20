// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
//
// GCC 在没有目标硬件指令时会为内建函数生成 libgcc 辅助调用。内核用
// -nostdlib 链接，不拉 libgcc.a，这里提供实际会引用到的整数辅助函数。

#include <stdint.h>

extern "C" int __popcountdi2(uint64_t x) {
    x = x - ((x >> 1) & 0x5555555555555555ULL);
    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return (int)((x * 0x0101010101010101ULL) >> 56);
}

extern "C" int __popcountsi2(uint32_t x) {
    uint32_t a = x - ((x >> 1) & 0x55555555U);
    a = (a & 0x33333333U) + ((a >> 2) & 0x33333333U);
    return (int)((((a + (a >> 4)) & 0x0F0F0F0FU) * 0x01010101U) >> 24);
}