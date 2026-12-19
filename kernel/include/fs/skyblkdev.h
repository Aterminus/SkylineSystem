// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#ifndef _SKYBLKDEV_H_
#define _SKYBLKDEV_H_
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* 512 字节扇区块设备接口；回调返回 0 表示成功。 */
typedef struct SkyBlkDev {
    void *ctx;
    int (*read)(void *ctx, uint64_t lba, uint32_t count, void *buf);
    int (*write)(void *ctx, uint64_t lba, uint32_t count, const void *buf);
    uint64_t sectors;
} SkyBlkDev;
#ifdef __cplusplus
}
#endif
#endif