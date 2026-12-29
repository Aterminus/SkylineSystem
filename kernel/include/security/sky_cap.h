//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * sky_cap.h —— 内核能力模型（Linux 风格能力位，无状态判定）
 * ----------------------------------------------------------------------------
 * 本层不修改 sky_cred_t / vperm 任何 ABI 结构：判定完全由凭据 euid + securebits
 * 与现有 vperm 位投影推导，纯函数、可宿主测试。
 *
 * 判定口径（与 Linux capabilities 对齐）：
 *   - euid==0 且未置 SECBIT_NOROOT：视为具备全部能力；
 *   - 非 root（或 NOROOT 剥离后）：能力由 vperm 位经 SkyCapSetToMask 投影得到。
 * ==========================================================================*/
#ifndef _SKY_CAP_H_
#define _SKY_CAP_H_

#include <stdint.h>
#include <security/sky_cred.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Linux 风格能力位（子集；编号与 Linux <linux/capability.h> 对齐）    */
/* ------------------------------------------------------------------ */
#define CAP_CHOWN            0u
#define CAP_DAC_OVERRIDE     1u
#define CAP_DAC_READ_SEARCH  2u
#define CAP_FOWNER           3u
#define CAP_FSETID           4u
#define CAP_KILL             5u
#define CAP_SETGID           6u
#define CAP_SETUID          7u
#define CAP_SETPCAP          8u
#define CAP_NET_RAW         13u
#define CAP_SYS_MODULE      16u
#define CAP_SYS_RAWIO       17u
#define CAP_SYS_ADMIN       21u
#define CAP_SYS_NICE        23u

#define CAP__LAST           23u

/* 特权位剥离标记：与 cred.h securebits 复用同一位；守卫防重复定义冲突。 */
#ifndef SECBIT_NOROOT
#define SECBIT_NOROOT 0x01u
#endif

/* ------------------------------------------------------------------ */
/* API                                                                 */
/* ------------------------------------------------------------------ */
/* 能力判定：0 = 允许；-EPERM = 拒绝。c 为空按拒绝处理。 */
int32_t SkyCapCheck(const sky_cred_t *c, uint64_t vperm, uint32_t cap);

/* 能力名（自省/审计用）；越界返回 "UNKNOWN"。 */
const char *SkyCapName(uint32_t cap);

/* vperm → 能力掩码投影：位号即能力编号（1ull << CAP_xxx）。 */
uint64_t SkyCapSetToMask(uint64_t vperm);

#ifdef __cplusplus
}
#endif

#endif /* _SKY_CAP_H_ */
