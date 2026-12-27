//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * cred.h —— 内核凭据操作 API（C 链接；宿主测试与内核同头编译）
 * ============================================================================
 * 规则口径（契约 §3）：
 *   - 初始/内核/root：uid=gid=0，euid=suid=fsuid=0，egid=sgid=fsgid=0，
 *     附加组空（ngroups=0），但 SkyCredInGroup(0) 对 root 有效；
 *   - fork 继承；exec 继承，ELF setuid/setgid 位按内核用户库应用（当前实现
 *     完成常规继承 + 位检测，见报告已知边界）；
 *   - 只有 euid==0 可任意 set；非 root 只能在 uid/euid/suid 之间切换；
 *   - setgroups 仅 euid==0；setfsuid/fsgid 返回旧值，权限不足时静默不改；
 *   - umask 存 proc_t（默认 022），不在本头。
 * 返回：0 成功；-EPERM/-EINVAL 等负 errno（见 klib/errno.h）。
 * ==========================================================================*/
#ifndef _SKY_CRED_API_H_
#define _SKY_CRED_API_H_

#include <security/sky_cred.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 写入 root 凭据到 c（uid/gid 族全 0，ngroups=0，session_id=0）。 */
void SkyCredInitRoot(sky_cred_t *c);

/* 逐字段拷贝；dst/NULL 防御。 */
void SkyCredCopy(sky_cred_t *dst, const sky_cred_t *src);

/* ---- uid 族 ---- */
int32_t SkyCredSetUid(sky_cred_t *c, uint32_t uid);
int32_t SkyCredSetGid(sky_cred_t *c, uint32_t gid);
/* -1 (SKY_INVALID_ID) 表示该项不变。 */
int32_t SkyCredSetReUid(sky_cred_t *c, uint32_t ruid, uint32_t euid);
int32_t SkyCredSetReGid(sky_cred_t *c, uint32_t rgid, uint32_t egid);
int32_t SkyCredSetResUid(sky_cred_t *c, uint32_t ruid, uint32_t euid,
                         uint32_t suid);
int32_t SkyCredSetResGid(sky_cred_t *c, uint32_t rgid, uint32_t egid,
                         uint32_t sgid);
/* 返回旧 fsuid/fsgid（语义同 Linux setfsuid/setfsgid）；权限不足静默保留。 */
uint32_t SkyCredSetFsuid(sky_cred_t *c, uint32_t fsuid);
uint32_t SkyCredSetFsgid(sky_cred_t *c, uint32_t fsgid);

/* 附加组：仅 euid==0 可写；ngroups ≤ SKY_CRED_MAX_GROUPS。 */
int32_t SkyCredSetGroups(sky_cred_t *c, uint32_t ngroups,
                         const uint32_t *groups);
/* 是否属于某组：root 恒属于组 0；否则查附加组。 */
int32_t SkyCredInGroup(const sky_cred_t *c, uint32_t gid);

/* euid==0 判定（root）。 */
int32_t SkyCredIsRoot(const sky_cred_t *c);

/* ---- 当前进程上下文（内核内使用；SSFL 经 KmodCredGetCurrent/SetCurrent） ---- */
/* 拷贝当前进程凭据到 out；无上下文时写 root 凭据。 */
void SkyCredGetCurrent(sky_cred_t *out);
/* 用 in 覆盖当前进程凭据；无上下文时返回 -EPERM。 */
int32_t SkyCredSetCurrent(const sky_cred_t *in);

/* exec 路径：检测 ELF setuid/setgid 位（mode 含 04000/02000）。
 * 当前只做检测与 securebits 记录；按属主库切换凭据为后续边界。 */
uint32_t SkyCredDetectSetX(uint32_t mode);

#ifdef __cplusplus
}
#endif

#endif /* _SKY_CRED_API_H_ */
