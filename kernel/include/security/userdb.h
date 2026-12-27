//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * userdb.h —— 内置用户/组数据库与登录会话 API（C 链接）
 * ============================================================================
 * 内置账户（契约 §3）：
 *   root  0/0   groups{0}     pass "root"
 *   sky   1000/100 groups{100,10} pass "sky"
 *   guest 1001/100 groups{100}  pass "guest"
 * 内置组：root(0)、wheel(10)、users(100)。
 * 会话表固定 16 项，sid 从 1 递增；0 保留为无会话。
 * ==========================================================================*/
#ifndef _SKY_USERDB_API_H_
#define _SKY_USERDB_API_H_

#include <security/sky_cred.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SKY_USERDB_MAX_USERS    16u
#define SKY_USERDB_MAX_GROUPS   16u
#define SKY_SESSION_MAX         16u

/* 按名字（name 非 NULL）或按 uid（name 为 NULL、uid 给出）查用户。
 * 找到填 out（cap 必须 ≥ sizeof(sky_user_info_t)），返回 0；
 * 未找到返回 -ENOENT；容量不足返回 -EINVAL。 */
int32_t SkyUserDbLookup(const char *name, uint32_t uid,
                        sky_user_info_t *out, uint32_t cap);

/* 按 gid 查组；找不到返回 -ENOENT。 */
int32_t SkyGroupDbLookup(uint32_t gid, sky_group_info_t *out, uint32_t cap);

/* 校验密码：匹配返回 1，不匹配 0，条目不存在 -ENOENT。 */
int32_t SkyUserDbCheckPass(const char *name, const char *pass);

/* ---- 登录会话 ---- */
/* 校验密码并建立会话；成功返回 sid（≥1），失败返回负 errno。
 * 同时把当前进程凭据切换到该用户（uid/gid 族 + 附加组 + session_id）。
 * tty 为内核 tty 句柄（可 0）。 */
int32_t SkyLogin(const char *name, const char *pass, uint32_t tty,
                 const char *tty_name);

/* 注销：仅会话 owner（当前 cred uid == 会话 uid）或 euid==0 允许；
 * 退出后恢复 root 凭据并清 session_id。sid 0 = 当前会话。 */
int32_t SkyLogout(uint32_t sid);

/* 取会话快照：index 0xFFFFFFFF = 当前会话；cap ≥ sizeof(sky_session_info_t)。
 * 找不到/非活动返回 -ENOENT；容量不足 -EINVAL。 */
int32_t SkySessionInfo(uint32_t index, sky_session_info_t *out, uint32_t cap);

/* 会话表项数（诊断/自省用）。 */
uint32_t SkySessionCount(void);

#ifdef __cplusplus
}
#endif

#endif /* _SKY_USERDB_API_H_ */
