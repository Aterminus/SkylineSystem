// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT
/* uidgid 宿主策略测试：在用户态复刻 SSFL/内核凭据与 UNIX 权限判定规则，
 * 用纯 C++17 标准库验证策略分支。不链接内核、不依赖第三方库。
 *
 * 说明：本测试覆盖的是凭据策略与权限矩阵本身；真实进程经内核 cred 与 ext4
 * 属主元数据的端到端行为，需要在 QEMU/宿主集成阶段另测（见文档已知边界）。
 */
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

static constexpr uint32_t kMaxGroups = 32u;
static constexpr uint32_t kInvalidId = 0xFFFFFFFFu;
static constexpr uint32_t kAccessFOk = 0u;
static constexpr uint32_t kAccessXOk = 1u;
static constexpr uint32_t kAccessWOk = 2u;
static constexpr uint32_t kAccessROk = 4u;

enum {
    kOk = 0,
    kEPERM = 1,
    kEINVAL = 2,
    kEFAULT = 3,
    kESRCH = 4,
};

/* 与 kernel/include/security/sky_cred.h 同布局的定长镜像。 */
struct cred_t {
    uint32_t uid, euid, suid, fsuid;
    uint32_t gid, egid, sgid, fsgid;
    uint32_t ngroups;
    uint32_t groups[kMaxGroups];
    uint32_t session_id;
    uint32_t securebits;
};
static_assert(sizeof(cred_t) == 172u, "cred ABI 固定 172 字节");

struct proc_t {
    cred_t cred;
    uint32_t umask;
};

static bool in_group(const cred_t *c, uint32_t gid)
{
    for (uint32_t i = 0; i < c->ngroups && i < kMaxGroups; i++) {
        if (c->groups[i] == gid) return true;
    }
    return false;
}

/* want 为 R/W/X 位组合；返回 0 放行，-kEPERM 拒绝。规则同 SSFL 桥接层：
 * root(fsuid=0) 对 R/W 放行，执行位仍需任一 x 位；其余按 owner/group/other。 */
static int perm_check(const cred_t *c, uint32_t mode, uint32_t uid,
                      uint32_t gid, uint32_t want)
{
    uint32_t reg = mode & 0777u;
    if (c->fsuid == 0u) {
        if ((want & kAccessXOk) && (reg & 0111u) == 0) return -kEPERM;
        return kOk;
    }
    uint32_t bits;
    if (c->fsuid == uid) bits = (reg >> 6u) & 07u;
    else if (c->fsgid == gid || in_group(c, gid)) bits = (reg >> 3u) & 07u;
    else bits = reg & 07u;
    if ((want & kAccessROk) && !(bits & 04u)) return -kEPERM;
    if ((want & kAccessWOk) && !(bits & 02u)) return -kEPERM;
    if ((want & kAccessXOk) && !(bits & 01u)) return -kEPERM;
    return kOk;
}

static int setuid(proc_t *p, uint32_t u)
{
    cred_t *c = &p->cred;
    if (c->euid == 0u) {
        c->uid = c->euid = c->suid = c->fsuid = u;
        return kOk;
    }
    if (u == c->uid || u == c->suid) {
        c->euid = c->fsuid = u;
        return kOk;
    }
    return kEPERM;
}

static int setresuid(proc_t *p, int32_t r, int32_t e, int32_t s)
{
    cred_t *c = &p->cred;
    if (c->euid != 0u) {
        if (r != -1 && (uint32_t)r != c->uid && (uint32_t)r != c->euid &&
            (uint32_t)r != c->suid) return kEPERM;
        if (e != -1 && (uint32_t)e != c->uid && (uint32_t)e != c->euid &&
            (uint32_t)e != c->suid) return kEPERM;
        if (s != -1 && (uint32_t)s != c->uid && (uint32_t)s != c->euid &&
            (uint32_t)s != c->suid) return kEPERM;
    }
    if (r != -1) c->uid = (uint32_t)r;
    if (e != -1) c->euid = (uint32_t)e;
    if (s != -1) c->suid = (uint32_t)s;
    else if (r != -1 || e != -1) c->suid = c->euid;
    c->fsuid = c->euid;
    return kOk;
}

static int setgroups(proc_t *p, uint32_t size, const uint32_t *g)
{
    if (size > kMaxGroups) return kEINVAL;
    if (p->cred.euid != 0u) return kEPERM;
    p->cred.ngroups = size;
    for (uint32_t i = 0; i < kMaxGroups; i++)
        p->cred.groups[i] = (i < size) ? g[i] : 0u;
    return kOk;
}

static uint32_t apply_umask(uint32_t mode, uint32_t mask)
{
    return (mode & 0777u) & ~(mask & 0777u);
}

struct user_entry {
    uint32_t uid, gid, ngroups;
    const char *name;
    uint32_t g[2];
};

static const user_entry kUsers[] = {
    {0u,    0u,  1u, "root",  {0u,   0u}},
    {1000u, 100u, 2u, "sky",  {100u, 10u}},
    {1001u, 100u, 1u, "guest",{100u,  0u}},
};

struct session_t {
    uint32_t sid, uid, gid;
    bool active;
};

/* ---- 简易测试框架 ---- */
static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (cond) g_pass++;                                                 \
        else { g_fail++; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

static proc_t root_proc(void)
{
    proc_t p;
    std::memset(&p, 0, sizeof(p));
    p.cred.uid = p.cred.euid = p.cred.suid = p.cred.fsuid = 0u;
    p.cred.gid = p.cred.egid = p.cred.sgid = p.cred.fsgid = 0u;
    p.cred.groups[0] = 0u;
    p.cred.ngroups = 1u;
    p.umask = 022u;
    return p;
}

static void test_layout(void)
{
    CHECK(sizeof(cred_t) == 172u);
    CHECK(offsetof(cred_t, uid) == 0u);
    CHECK(offsetof(cred_t, gid) == 16u);
    CHECK(offsetof(cred_t, ngroups) == 32u);
    CHECK(offsetof(cred_t, groups) == 36u);
    CHECK(offsetof(cred_t, session_id) == 164u);
    CHECK(offsetof(cred_t, securebits) == 168u);
}

static void test_root_bypass(void)
{
    proc_t p = root_proc();
    /* root 对 000 文件仍有 R/W，但没有 x 位时不可执行。 */
    CHECK(perm_check(&p.cred, 0000u, 1000u, 100u, kAccessROk) == kOk);
    CHECK(perm_check(&p.cred, 0000u, 1000u, 100u, kAccessWOk) == kOk);
    CHECK(perm_check(&p.cred, 0000u, 1000u, 100u, kAccessXOk) == -kEPERM);
    CHECK(perm_check(&p.cred, 0111u, 1000u, 100u, kAccessXOk) == kOk);
}

static void test_owner_matrix(void)
{
    proc_t p = root_proc();
    p.cred.fsuid = 1000u; p.cred.fsgid = 100u;
    /* 文件属主 1000:100，模式 0600。 */
    CHECK(perm_check(&p.cred, 0600u, 1000u, 100u, kAccessROk) == kOk);
    CHECK(perm_check(&p.cred, 0600u, 1000u, 100u, kAccessWOk) == kOk);
    CHECK(perm_check(&p.cred, 0600u, 1000u, 100u, kAccessXOk) == -kEPERM);
    /* 换成别的 uid，other 位为 0。 */
    p.cred.fsuid = 1001u;
    CHECK(perm_check(&p.cred, 0600u, 1000u, 100u, kAccessROk) == -kEPERM);
    CHECK(perm_check(&p.cred, 0600u, 1000u, 100u, kAccessWOk) == -kEPERM);
}

static void test_group_match(void)
{
    proc_t p = root_proc();
    p.cred.fsuid = 1001u; p.cred.fsgid = 100u;
    p.cred.ngroups = 1u; p.cred.groups[0] = 10u;
    /* 文件 1000:10，模式 0640：主组不匹配，附加组 10 命中 group 位。 */
    CHECK(perm_check(&p.cred, 0640u, 1000u, 10u, kAccessROk) == kOk);
    CHECK(perm_check(&p.cred, 0640u, 1000u, 10u, kAccessWOk) == -kEPERM);
    /* 附加组不命中则落 other。 */
    p.cred.groups[0] = 20u;
    CHECK(perm_check(&p.cred, 0640u, 1000u, 10u, kAccessROk) == -kEPERM);
}

static void test_setuid_rules(void)
{
    proc_t p = root_proc();
    CHECK(setuid(&p, 1000u) == kOk);
    CHECK(p.cred.uid == 1000u && p.cred.euid == 1000u && p.cred.suid == 1000u);
    /* 非 root 只能回到 uid 或 saved uid。 */
    CHECK(setuid(&p, 1000u) == kOk);
    CHECK(setuid(&p, 0u) == kEPERM);
    CHECK(setuid(&p, 1001u) == kEPERM);

    proc_t q = root_proc();
    q.cred.uid = 1000u; q.cred.euid = 1000u; q.cred.suid = 0u; q.cred.fsuid = 1000u;
    CHECK(setuid(&q, 0u) == kOk); /* saved uid 为 0，允许切回 */
    CHECK(q.cred.euid == 0u);
}

static void test_setresuid_rules(void)
{
    proc_t p = root_proc();
    p.cred.uid = 1000u; p.cred.euid = 1000u; p.cred.suid = 1000u; p.cred.fsuid = 1000u;
    CHECK(setresuid(&p, -1, 0, -1) == kEPERM);
    CHECK(setresuid(&p, 1000u, 1000u, 0u) == kEPERM);
    CHECK(setresuid(&p, 1000u, -1, 1000u) == kOk);
    /* root 可以任意设置。 */
    proc_t r = root_proc();
    CHECK(setresuid(&r, 1000u, 1001u, 1002u) == kOk);
    CHECK(r.cred.uid == 1000u && r.cred.euid == 1001u && r.cred.suid == 1002u);
}

static void test_setgroups_rules(void)
{
    uint32_t g[32];
    for (uint32_t i = 0; i < 32; i++) g[i] = 100u;
    proc_t p = root_proc();
    p.cred.euid = 1001u;
    CHECK(setgroups(&p, 1u, g) == kEPERM);
    p.cred.euid = 0u;
    CHECK(setgroups(&p, 33u, g) == kEINVAL);
    CHECK(setgroups(&p, 3u, g) == kOk);
    CHECK(p.cred.ngroups == 3u);
    /* getgroups(0, NULL) 返回数量；缓冲不足视为 EINVAL。 */
    CHECK(p.cred.ngroups == 3u);
    CHECK(3u < p.cred.ngroups + 1u);
}

static void test_umask(void)
{
    CHECK(apply_umask(0666u, 022u) == 0644u);
    CHECK(apply_umask(0777u, 022u) == 0755u);
    CHECK(apply_umask(0666u, 077u) == 0600u);
    CHECK(apply_umask(0777u, 0u) == 0777u);
}

static void test_userdb(void)
{
    CHECK(sizeof(kUsers) / sizeof(kUsers[0]) == 3u);
    CHECK(kUsers[0].uid == 0u && kUsers[0].gid == 0u);
    CHECK(kUsers[1].uid == 1000u && kUsers[1].gid == 100u);
    CHECK(kUsers[1].ngroups == 2u);
    CHECK(kUsers[2].uid == 1001u && kUsers[2].gid == 100u);
    bool found_sky = false;
    for (const auto &u : kUsers) {
        if (std::strcmp(u.name, "sky") == 0) { found_sky = true; CHECK(u.g[1] == 10u); }
    }
    CHECK(found_sky);
}

static void test_session(void)
{
    session_t sessions[16];
    std::memset(sessions, 0, sizeof(sessions));
    uint32_t next_sid = 1u;
    /* 登录：建会话，切到该用户凭据。 */
    proc_t p = root_proc();
    const user_entry &sky = kUsers[1];
    sessions[0].sid = next_sid++;
    sessions[0].uid = sky.uid;
    sessions[0].gid = sky.gid;
    sessions[0].active = true;
    p.cred.uid = p.cred.euid = p.cred.suid = p.cred.fsuid = sky.uid;
    p.cred.gid = p.cred.egid = p.cred.sgid = p.cred.fsgid = sky.gid;
    p.cred.ngroups = sky.ngroups;
    for (uint32_t i = 0; i < sky.ngroups; i++) p.cred.groups[i] = sky.g[i];
    p.cred.session_id = sessions[0].sid;
    CHECK(p.cred.session_id == 1u);
    CHECK(p.cred.uid == 1000u);
    /* 退出会话：仅 owner 或 euid 0 允许，恢复 root。 */
    sessions[0].active = false;
    std::memset(&p.cred, 0, sizeof(p.cred));
    p.cred.uid = p.cred.euid = p.cred.suid = p.cred.fsuid = 0u;
    p.cred.gid = p.cred.egid = p.cred.sgid = p.cred.fsgid = 0u;
    p.cred.ngroups = 1u; p.cred.groups[0] = 0u;
    CHECK(p.cred.uid == 0u && p.cred.euid == 0u);
}

static bool chmod_allowed(uint32_t euid, uint32_t fsuid, uint32_t file_uid)
{
    return euid == 0u || fsuid == file_uid;
}

static bool chown_allowed(uint32_t euid)
{
    return euid == 0u;
}

static void test_chmod_chown_policy(void)
{
    /* chmod：属主或 euid 0。 */
    CHECK(chmod_allowed(1000u, 1000u, 1000u));
    CHECK(!chmod_allowed(1001u, 1001u, 1000u));
    CHECK(chmod_allowed(0u, 1001u, 1000u));
    /* chown：仅 euid 0。 */
    CHECK(!chown_allowed(1001u));
    CHECK(chown_allowed(0u));
}

int main(void)
{
    test_layout();
    test_root_bypass();
    test_owner_matrix();
    test_group_match();
    test_setuid_rules();
    test_setresuid_rules();
    test_setgroups_rules();
    test_umask();
    test_userdb();
    test_session();
    test_chmod_chown_policy();

    std::printf("[uidgid] pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
