// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT
/* uidgid 宿主测试：直接编译内核真实源码（cred.cpp/perm.cpp/userdb.cpp/login.cpp），
 * 在用户态验证 uid/gid 全矩阵、securebits、exec 凭据应用、口令散列与登录锁定。
 * 不链接内核调度/FS，仅依赖 C++17 标准库；-D__KERNEL_TEST_HOST__ 走源码内的
 * 宿主分支（静态当前凭据上下文 + libc 字符串函数）。
 */
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <security/sky_cred.h>
#include <security/cred.h>
#include <security/perm.h>
#include <security/userdb.h>

enum {
    kOk = 0,
    kEPERM = 1,
    kENOENT = 2,
    kEAGAIN = 11,
    kEACCES = 13,
    kEBUSY = 16,
    kEINVAL = 22,
};

/* ---- 宿主钩子（源码 __KERNEL_TEST_HOST__ 分支导出） ---- */
extern "C" void SkyCredSetHostCurrentForTest(int active, const sky_cred_t *seed);
extern "C" int32_t SkyUserDbGetCredentialForTest(const char *name,
                                                  uint8_t out_salt[16],
                                                  uint8_t out_hash[32]);
extern "C" void SkyLoginSetClockForTest(uint64_t (*fn)(void));
extern "C" void SkyLoginResetLockoutForTest(void);

/* ---- 简易测试框架 ---- */
static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (cond) g_pass++;                                                 \
        else { g_fail++; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

static sky_cred_t root_cred(void)
{
    sky_cred_t c;
    SkyCredInitRoot(&c);
    return c;
}

/* ------------------------------------------------------------------ */
/* ABI 布局（冻结线，不可回归）                                         */
/* ------------------------------------------------------------------ */
static void test_layout(void)
{
    CHECK(sizeof(sky_cred_t) == 172u);
    CHECK(offsetof(sky_cred_t, uid) == 0u);
    CHECK(offsetof(sky_cred_t, gid) == 16u);
    CHECK(offsetof(sky_cred_t, ngroups) == 32u);
    CHECK(offsetof(sky_cred_t, groups) == 36u);
    CHECK(offsetof(sky_cred_t, session_id) == 164u);
    CHECK(offsetof(sky_cred_t, securebits) == 168u);
    CHECK(sizeof(sky_user_info_t) == 272u);
    CHECK(sizeof(sky_group_info_t) == 48u);
    CHECK(sizeof(sky_session_info_t) == 96u);
    CHECK(sizeof(sky_stat_t) == 48u);
}

/* ------------------------------------------------------------------ */
/* uid/gid 基础矩阵                                                    */
/* ------------------------------------------------------------------ */
static void test_setuid_rules(void)
{
    sky_cred_t c = root_cred();
    CHECK(SkyCredSetUid(&c, 1000u) == kOk);
    CHECK(c.uid == 1000u && c.euid == 1000u && c.suid == 1000u && c.fsuid == 1000u);
    /* 非 root：只能在 real/effective/saved 三者之间切换。 */
    CHECK(SkyCredSetUid(&c, 1000u) == kOk);
    CHECK(SkyCredSetUid(&c, 0u) == -kEPERM);
    CHECK(SkyCredSetUid(&c, 1001u) == -kEPERM);

    sky_cred_t q = root_cred();
    q.uid = 1000u; q.euid = 1000u; q.suid = 0u; q.fsuid = 1000u;
    CHECK(SkyCredSetUid(&q, 0u) == kOk);   /* saved 为 0，允许切回 */
    CHECK(q.euid == 0u && q.fsuid == 0u);
}

static void test_setreuid_matrix(void)
{
    sky_cred_t c = root_cred();
    CHECK(SkyCredSetReUid(&c, 1000u, 1000u) == kOk);
    CHECK(c.uid == 1000u && c.euid == 1000u && c.suid == 1000u && c.fsuid == 1000u);
    /* 非 root：ruid/euid 必须落在 r/e/s 集合内。 */
    CHECK(SkyCredSetReUid(&c, SKY_INVALID_ID, 0u) == -kEPERM);
    CHECK(SkyCredSetReUid(&c, SKY_INVALID_ID, 1001u) == -kEPERM);
    CHECK(SkyCredSetReUid(&c, SKY_INVALID_ID, 1000u) == kOk);

    /* root 可任意设置。 */
    sky_cred_t r = root_cred();
    CHECK(SkyCredSetReUid(&r, 1000u, 1001u) == kOk);
    CHECK(r.uid == 1000u && r.euid == 1001u && r.fsuid == 1001u);
}

static void test_setresuid_matrix(void)
{
    sky_cred_t c = root_cred();
    c.uid = 1000u; c.euid = 1000u; c.suid = 1000u; c.fsuid = 1000u;
    CHECK(SkyCredSetResUid(&c, SKY_INVALID_ID, 0u, SKY_INVALID_ID) == -kEPERM);
    CHECK(SkyCredSetResUid(&c, 1000u, 1000u, 0u) == -kEPERM);
    CHECK(SkyCredSetResUid(&c, 1000u, SKY_INVALID_ID, 1000u) == kOk);

    sky_cred_t r = root_cred();
    CHECK(SkyCredSetResUid(&r, 1000u, 1001u, 1002u) == kOk);
    CHECK(r.uid == 1000u && r.euid == 1001u && r.suid == 1002u && r.fsuid == 1001u);
}

static void test_gid_matrix(void)
{
    sky_cred_t c = root_cred();
    CHECK(SkyCredSetGid(&c, 100u) == kOk);
    CHECK(c.gid == 100u && c.egid == 100u && c.sgid == 100u && c.fsgid == 100u);
    c.euid = 1001u;   /* 降权后再改组才受限。 */
    CHECK(SkyCredSetGid(&c, 0u) == -kEPERM);

    sky_cred_t g = root_cred();
    CHECK(SkyCredSetResGid(&g, 100u, 101u, 102u) == kOk);
    CHECK(g.gid == 100u && g.egid == 101u && g.sgid == 102u && g.fsgid == 101u);

    /* setfsuid/setfsgid 返回旧值；权限不足静默保留。 */
    sky_cred_t f = root_cred();
    CHECK(SkyCredSetFsuid(&f, 2000u) == 0u);
    CHECK(f.fsuid == 2000u);
    CHECK(SkyCredSetFsgid(&f, 200u) == 0u);
    CHECK(f.fsgid == 200u);
}

static void test_setgroups(void)
{
    uint32_t g[32];
    for (uint32_t i = 0; i < 32; i++) g[i] = 100u;
    sky_cred_t c = root_cred();
    c.euid = 1001u;
    CHECK(SkyCredSetGroups(&c, 1u, g) == -kEPERM);
    c.euid = 0u;
    CHECK(SkyCredSetGroups(&c, 33u, g) == -kEINVAL);
    CHECK(SkyCredSetGroups(&c, 3u, g) == kOk);
    CHECK(c.ngroups == 3u);
    CHECK(SkyCredInGroup(&c, 100u) == 1);
    CHECK(SkyCredInGroup(&c, 200u) == 0);
}

/* ------------------------------------------------------------------ */
/* securebits                                                          */
/* ------------------------------------------------------------------ */
static void test_securebits_noroot(void)
{
    sky_cred_t c = root_cred();
    CHECK(SkyCredIsRoot(&c) == 1);
    CHECK(SkyCredSetSecurebits(&c, SECBIT_NOROOT) == kOk);
    CHECK(SkyCredIsRoot(&c) == 0);   /* NOROOT 剥离特权 */
    /* perm 层：NOROOT 后 uid 0 不再享受 root 绕过。 */
    CHECK(SkyPermCheckFile(&c, 0000u, 1000u, 100u, SKY_PERM_R) == false);
    CHECK(SkyPermChownAllowed(&c, 1000u, 100u, 1001u, 100u) == false);
}

static void test_securebits_lock(void)
{
    sky_cred_t c = root_cred();
    CHECK(SkyCredSetSecurebits(&c, SECBIT_NOROOT | SECBIT_NOROOT_LOCKED) == kOk);
    /* 锁定后试图清除：NOROOT 与其锁定位都保持置位。 */
    CHECK(SkyCredSetSecurebits(&c, 0u) == kOk);
    CHECK((c.securebits & SECBIT_NOROOT) != 0u);
    CHECK((c.securebits & SECBIT_NOROOT_LOCKED) != 0u);

    /* 非 root 不可设置 securebits。 */
    sky_cred_t n = root_cred();
    n.euid = 1000u;
    CHECK(SkyCredSetSecurebits(&n, SECBIT_KEEP_CAPS) == -kEPERM);
}

static void test_securebits_fixup(void)
{
    /* 无 NO_SETUID_FIXUP：root 降权时清除 saved set uid。 */
    sky_cred_t a = root_cred();
    CHECK(SkyCredSetUid(&a, 1000u) == kOk);
    CHECK(a.suid == 1000u);

    /* NO_SETUID_FIXUP：降权时保留 saved set uid。 */
    sky_cred_t b = root_cred();
    CHECK(SkyCredSetSecurebits(&b, SECBIT_NO_SETUID_FIXUP) == kOk);
    CHECK(SkyCredSetUid(&b, 1000u) == kOk);
    CHECK(b.suid == 0u);

    /* KEEP_CAPS：同样跳过 saved 清除。 */
    sky_cred_t d = root_cred();
    CHECK(SkyCredSetSecurebits(&d, SECBIT_KEEP_CAPS) == kOk);
    CHECK(SkyCredSetUid(&d, 1000u) == kOk);
    CHECK(d.suid == 0u);
}

/* ------------------------------------------------------------------ */
/* SkyCredApplyExec                                                    */
/* ------------------------------------------------------------------ */
static void test_apply_exec(void)
{
    /* setuid + setgid 可执行文件：身份切换到属主。 */
    sky_cred_t c = root_cred();
    SkyCredApplyExec(&c, 06755u, 1000u, 100u, 0);
    CHECK(c.euid == 1000u && c.suid == 1000u && c.fsuid == 1000u);
    CHECK(c.egid == 100u && c.sgid == 100u && c.fsgid == 100u);

    /* setuid 属主为 root：euid/suid 回到 0。 */
    sky_cred_t r = root_cred();
    r.euid = 1000u; r.suid = 1000u; r.fsuid = 1000u;
    SkyCredApplyExec(&r, 04755u, 0u, 100u, 0);
    CHECK(r.euid == 0u && r.suid == 0u && r.fsuid == 0u);

    /* nosuid：忽略 setx 位，saved 跟随有效身份。 */
    sky_cred_t n = root_cred();
    n.euid = 1000u; n.suid = 1000u;
    SkyCredApplyExec(&n, 04755u, 0u, 0u, 1);
    CHECK(n.euid == 1000u && n.suid == 1000u);

    /* 无可执行位：忽略 setx 位。 */
    sky_cred_t x = root_cred();
    x.euid = 1000u; x.suid = 1000u;
    SkyCredApplyExec(&x, 0644u, 0u, 0u, 0);
    CHECK(x.euid == 1000u && x.suid == 1000u);

    /* 非 root exec 普通文件：suid/sgid 跟随 euid/egid。 */
    sky_cred_t p = root_cred();
    p.uid = 1000u; p.euid = 1000u; p.suid = 1000u; p.fsuid = 1000u;
    p.gid = 100u; p.egid = 100u; p.sgid = 100u; p.fsgid = 100u;
    SkyCredApplyExec(&p, 0755u, 1000u, 100u, 0);
    CHECK(p.suid == p.euid && p.sgid == p.egid);
}

/* ------------------------------------------------------------------ */
/* 口令散列                                                            */
/* ------------------------------------------------------------------ */
static void test_password_hash(void)
{
    CHECK(SkyUserDbCheckPass("root", "root") == 1);
    CHECK(SkyUserDbCheckPass("sky", "sky") == 1);
    CHECK(SkyUserDbCheckPass("guest", "guest") == 1);
    CHECK(SkyUserDbCheckPass("root", "wrong") == 0);
    CHECK(SkyUserDbCheckPass("sky", "root") == 0);
    CHECK(SkyUserDbCheckPass("nobody", "x") == -kENOENT);

    /* 落库的是盐 + 散列摘要，不等于明文口令本身。 */
    uint8_t salt[16], hash[32];
    CHECK(SkyUserDbGetCredentialForTest("root", salt, hash) == kOk);
    CHECK(std::memcmp(hash, "root", 4u) != 0);
    CHECK(std::memcmp(salt, "root", 4u) != 0);
    int all_zero = 1;
    for (uint32_t i = 0; i < 32u; i++) if (hash[i] != 0u) all_zero = 0;
    CHECK(all_zero == 0);
}

/* ------------------------------------------------------------------ */
/* 登录锁定与会话                                                      */
/* ------------------------------------------------------------------ */
static uint64_t g_test_now = 0u;
static uint64_t test_clock(void) { return g_test_now; }

static void test_login_lockout(void)
{
    SkyLoginResetLockoutForTest();
    g_test_now = 0u;
    SkyLoginSetClockForTest(test_clock);
    SkyCredSetHostCurrentForTest(1, nullptr);

    /* 连续失败 5 次内返回 EACCES，第 5 次后进入锁定。 */
    for (int i = 0; i < 4; i++) {
        CHECK(SkyLogin("sky", "bad", 0, nullptr) == -kEACCES);
    }
    CHECK(SkyLogin("sky", "bad", 0, nullptr) == -kEACCES);
    /* 锁定窗口内：拒绝。 */
    CHECK(SkyLogin("sky", "sky", 0, nullptr) == -kEBUSY);

    /* 越过锁定窗口后允许登录。 */
    g_test_now = SKY_USERDB_LOCK_MS + 1u;
    CHECK(SkyLogin("sky", "sky", 0, nullptr) >= 1);
    CHECK(SkySessionCount() == 1u);

    /* 成功后计数清零：复位后再失败不应立即锁定。 */
    SkyLoginResetLockoutForTest();
    CHECK(SkyLogin("guest", "bad", 0, nullptr) == -kEACCES);
}

static void test_session_ownership(void)
{
    SkyLoginResetLockoutForTest();
    g_test_now = 0u;
    SkyCredSetHostCurrentForTest(1, nullptr);

    int32_t sid = SkyLogin("sky", "sky", 0, "tty1");
    CHECK(sid >= 1);
    CHECK(SkySessionCount() == 1u);

    /* 重复登录同一用户：复用既有会话，不新增槽位。 */
    int32_t sid2 = SkyLogin("sky", "sky", 0, "tty1");
    CHECK(sid2 == sid);
    CHECK(SkySessionCount() == 1u);

    /* 切到 guest 凭据后不能注销 sky 的会话（越权 EPERM）。 */
    SkyCredSetHostCurrentForTest(1, nullptr);
    sky_cred_t g;
    SkyCredInitRoot(&g);
    g.uid = 1001u; g.euid = 1001u;
    SkyCredSetHostCurrentForTest(1, &g);
    CHECK(SkyLogout((uint32_t)sid) == -kEPERM);

    /* root 可以注销任意会话。 */
    SkyCredSetHostCurrentForTest(1, nullptr);
    CHECK(SkyLogout((uint32_t)sid) == kOk);
    CHECK(SkySessionCount() == 0u);

    /* 注销不存在会话返回 ENOENT。 */
    CHECK(SkyLogout(999u) == -kENOENT);
}

int main(void)
{
    test_layout();
    test_setuid_rules();
    test_setreuid_matrix();
    test_setresuid_matrix();
    test_gid_matrix();
    test_setgroups();
    test_securebits_noroot();
    test_securebits_lock();
    test_securebits_fixup();
    test_apply_exec();
    test_password_hash();
    test_login_lockout();
    test_session_ownership();

    std::printf("[uidgid] pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
