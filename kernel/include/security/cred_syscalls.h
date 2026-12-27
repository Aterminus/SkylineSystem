//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once
#ifndef _CRED_SYSCALLS_H_
#define _CRED_SYSCALLS_H_

#include <stdint.h>
#include <arch/x86_64/schedule/syscall.h>

/* 文件属主/权限类原生系统调用 (固定槽 52..54、59, 见 syscalln.h)。
 * 实现位于 modules/x86_64/syscall/cred_fs.cpp; 由 syscall_file 组件导出。
 * ABI 与既有 sys_* 一致: u64 参数 + 忽略槽 + frame*, 返回 0/正结果或负 errno。 */

/* 52 stat(path, sky_stat_t *out) -> 0 / -errno */
uint64_t sys_stat(uint64_t path, uint64_t out, GENERATE_IGN4());
/* 53 chmod(path, mode) -> 0 / -errno */
uint64_t sys_chmod(uint64_t path, uint64_t mode, GENERATE_IGN4());
/* 54 chown(path, new_uid, new_gid); SKY_INVALID_ID(0xFFFFFFFF) 表示不变 */
uint64_t sys_chown(uint64_t path, uint64_t new_uid, uint64_t new_gid,
                   GENERATE_IGN3());
/* 59 access(path, mode); mode = SKY_ACCESS_F_OK/X_OK/W_OK/R_OK 组合 */
uint64_t sys_access(uint64_t path, uint64_t mode, GENERATE_IGN4());

#endif /* _CRED_SYSCALLS_H_ */
