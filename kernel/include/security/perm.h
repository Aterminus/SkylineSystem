//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once
#ifndef _SKY_PERM_H_
#define _SKY_PERM_H_

#include <stdint.h>
#include <security/sky_cred.h>

#ifndef CONFIG_UID_GID
#define CONFIG_UID_GID 1
#endif

/* 请求权限位 —— 与 sky_cred.h 的 SKY_ACCESS_* 取值对齐:
 *   SKY_PERM_R = 4 (SKY_ACCESS_R_OK)
 *   SKY_PERM_W = 2 (SKY_ACCESS_W_OK)
 *   SKY_PERM_X = 1 (SKY_ACCESS_X_OK)
 * 可按位或组合; 0 仅表示 F_OK(存在性), 存在性由调用方 stat 判断。 */
#define SKY_PERM_R   SKY_ACCESS_R_OK
#define SKY_PERM_W   SKY_ACCESS_W_OK
#define SKY_PERM_X   SKY_ACCESS_X_OK

#ifdef __cplusplus
extern "C" {
#endif

/* 按 fsuid/fsgid + 附加组判断对象属主/属组/其它位。
 *  - root(fsuid==0) 对 R/W 放行; X 仍要求 mode 中至少有一个 x 位;
 *  - 非 root 按 owner/group/other 选取权限位, 逐项核对 want;
 *  - want 为 0 时返回 true (F_OK 由调用方另行校验)。
 * 返回 true = 允许, false = 拒绝。 */
bool SkyPermCheckFile(const sky_cred_t *c, uint32_t mode,
                      uint32_t uid, uint32_t gid, uint32_t want);

/* chmod 授权: root 或当前 fsuid 即文件属主。 */
bool SkyPermChmodAllowed(const sky_cred_t *c, uint32_t file_uid);

/* chown 授权: 仅 euid==0。SKY_INVALID_ID 表示目标字段不变, 该透传语义
 * 由调用方(ext4_chown)保留; 本判定只看有效用户 ID。 */
bool SkyPermChownAllowed(const sky_cred_t *c,
                         uint32_t file_uid, uint32_t file_gid,
                         uint32_t new_uid, uint32_t new_gid);

/* 新建普通文件 mode: requested 通常为 0666, 再与 ~umask 取交, 只留 0777。 */
uint32_t SkyPermFileMode(uint32_t requested, uint32_t umask);

/* 新建目录 mode: requested & ~umask & 0777 (setuid/setgid/sticky 位
 * 由调用方按需保留, 这里只规整权限位)。 */
uint32_t SkyPermDirMode(uint32_t requested, uint32_t umask);

#ifdef __cplusplus
}
#endif

#endif /* _SKY_PERM_H_ */
