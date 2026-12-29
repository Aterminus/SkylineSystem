//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * kmod_perm.h —— 跨 eco 虚拟权限系统（vperm）公共位布局与内联策略
 * ============================================================================
 * 模型：有效权限 eff = row_policy[eco] & proc->vperm；分派强制点按
 * (eco, nr) 查需求位 req，放行当且仅当 (eff & req) == req。
 * 位布局：6 类 × 8 动作 = 48 位，位 48..63 预留为 0；所有 SET/DROP/交集
 * 都与 VPERM_VALID_MASK 求交。
 *
 * 头文件内联函数（行策略/默认掩码/子进程掩码/单向降权）供 task.cpp、
 * exec.cpp（.ko 组件编译）直接使用，不依赖未导出的内核符号；运行时状态、
 * 需求表、审计环在 perm.cpp。
 * ==========================================================================*/
#ifndef _KMOD_PERM_H_
#define _KMOD_PERM_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* 权限位：位号 = class*8 + action                                     */
/* ------------------------------------------------------------------ */
#define VPERM_FS_READ        (1ull << 0)
#define VPERM_FS_WRITE       (1ull << 1)
#define VPERM_FS_CREATE      (1ull << 2)
#define VPERM_FS_DELETE      (1ull << 3)
#define VPERM_FS_META        (1ull << 4)
#define VPERM_FS_ENUM        (1ull << 5)
#define VPERM_FS_MOUNT       (1ull << 6)

#define VPERM_MEM_ALLOC      (1ull << 8)
#define VPERM_MEM_MAP        (1ull << 9)
#define VPERM_MEM_DEVMAP     (1ull << 10)
#define VPERM_MEM_DEBUG      (1ull << 11)

#define VPERM_PROC_SELF_INFO (1ull << 16)
#define VPERM_PROC_FORK      (1ull << 17)
#define VPERM_PROC_KILL_OTHER  (1ull << 18)
#define VPERM_PROC_CTRL_OTHER   (1ull << 19)
#define VPERM_PROC_SWITCH_ECO   (1ull << 20)
#define VPERM_PROC_LOAD_EXEC    (1ull << 21)
#define VPERM_PROC_SELF_EXIT    (1ull << 22)
/* 身份凭据变更（setuid/setgid/setresuid/setgroups/login 等）；读取身份走 SELF_INFO。
 * 使用 PROC 类剩余位 23，不改变 6x8=48 位总布局。 */
#define VPERM_PROC_SET_CRED     (1ull << 23)

#define VPERM_IPC_PIPE       (1ull << 24)
#define VPERM_IPC_SHM        (1ull << 25)
#define VPERM_IPC_SIGNAL     (1ull << 26)
#define VPERM_NET_CONNECT    (1ull << 27)
#define VPERM_NET_IO         (1ull << 28)
#define VPERM_NET_LISTEN     (1ull << 29)
#define VPERM_NET_MGMT       (1ull << 30)

#define VPERM_DEV_CONSOLE    (1ull << 32)
#define VPERM_DEV_INPUT      (1ull << 33)
#define VPERM_DEV_BLOCK      (1ull << 34)
#define VPERM_DEV_NETDEV     (1ull << 35)
#define VPERM_DEV_IOCTL      (1ull << 36)
#define VPERM_DEV_INFO       (1ull << 37)

#define VPERM_GOV_MOD_LOAD   (1ull << 40)
#define VPERM_GOV_MOD_UNLOAD (1ull << 41)
#define VPERM_GOV_MOD_QUERY  (1ull << 42)
#define VPERM_GOV_SCHED_CTL  (1ull << 43)
#define VPERM_SYS_CLOCK      (1ull << 44)
#define VPERM_SYS_RANDOM     (1ull << 45)
#define VPERM_SYS_LOG        (1ull << 46)
#define VPERM_SYS_DEBUG      (1ull << 47)

/* 48 位有效；位 48..63 预留，任何写路径都必须求交 */
#define VPERM_VALID_MASK     (0x0000FFFFFFFFFFFFull)

/* ------------------------------------------------------------------ */
/* 预定义域掩码（编译期常量）                                          */
/* ------------------------------------------------------------------ */
/* 原生非信任桌面应用：文件/内存/自省派生/IPC/基础网络/输入输出/时钟随机自省。
 * 不授予身份凭据变更（PROC_SET_CRED）：凭据切换只属于信任/根上下文。 */
#define VPERM_NATIVE_USER_MASK \
    (VPERM_FS_READ | VPERM_FS_WRITE | VPERM_FS_CREATE | VPERM_FS_DELETE | \
     VPERM_FS_META | VPERM_FS_ENUM | \
     VPERM_MEM_ALLOC | VPERM_MEM_MAP | VPERM_MEM_DEVMAP | \
     VPERM_PROC_SELF_INFO | VPERM_PROC_FORK | VPERM_PROC_LOAD_EXEC | \
     VPERM_PROC_SELF_EXIT | \
     VPERM_IPC_PIPE | VPERM_IPC_SHM | VPERM_IPC_SIGNAL | \
     VPERM_NET_CONNECT | VPERM_NET_IO | \
     VPERM_DEV_CONSOLE | VPERM_DEV_INPUT | VPERM_DEV_INFO | \
     VPERM_GOV_MOD_QUERY | VPERM_SYS_CLOCK | VPERM_SYS_RANDOM | VPERM_SYS_DEBUG)

/* 原生信任进程：在 USER 之上追加凭据变更/他进程信号/设备 ioctl/eco 切换/调度控制/监听 */
#define VPERM_NATIVE_TRUSTED_MASK \
    (VPERM_NATIVE_USER_MASK | VPERM_PROC_SET_CRED | VPERM_DEV_IOCTL | \
     VPERM_PROC_KILL_OTHER | \
     VPERM_PROC_CTRL_OTHER | VPERM_PROC_SWITCH_ECO | VPERM_GOV_SCHED_CTL | \
     VPERM_NET_LISTEN)

/* Linux 兼容行：GCC 工具链/编译器/链接器/shell 所需；不含设备直连/调试/
 * 跨进程控制/eco 切换/模块装载/调度控制/日志调试 */
#define VPERM_LINUX_COMPAT_MASK \
    (VPERM_FS_READ | VPERM_FS_WRITE | VPERM_FS_CREATE | VPERM_FS_DELETE | \
     VPERM_FS_META | VPERM_FS_ENUM | \
     VPERM_MEM_ALLOC | VPERM_MEM_MAP | \
     VPERM_PROC_SELF_INFO | VPERM_PROC_FORK | VPERM_PROC_LOAD_EXEC | \
     VPERM_PROC_SELF_EXIT | VPERM_PROC_SET_CRED | VPERM_PROC_KILL_OTHER | \
     VPERM_IPC_PIPE | VPERM_IPC_SHM | VPERM_IPC_SIGNAL | \
     VPERM_NET_CONNECT | VPERM_NET_IO | VPERM_NET_LISTEN | VPERM_NET_MGMT | \
     VPERM_DEV_INFO | VPERM_DEV_IOCTL | VPERM_DEV_CONSOLE | \
     VPERM_GOV_MOD_QUERY | VPERM_SYS_CLOCK | VPERM_SYS_RANDOM)

#define VPERM_SANDBOX_MASK \
    (VPERM_FS_READ | VPERM_FS_META | VPERM_MEM_ALLOC | VPERM_MEM_MAP | \
     VPERM_PROC_SELF_INFO | VPERM_PROC_SELF_EXIT | \
     VPERM_IPC_PIPE | VPERM_IPC_SHM | VPERM_SYS_CLOCK | VPERM_SYS_RANDOM)

#define VPERM_MINIMAL_MASK \
    (VPERM_PROC_SELF_INFO | VPERM_PROC_SELF_EXIT | \
     VPERM_SYS_CLOCK | VPERM_SYS_RANDOM)

/* 虚拟域枚举（SET 槽的 domain 参数） */
enum vperm_domain {
    VPERM_DOMAIN_ROOT = 0,
    VPERM_DOMAIN_NATIVE_TRUSTED = 1,
    VPERM_DOMAIN_NATIVE_USER = 2,
    VPERM_DOMAIN_LINUX_COMPAT = 3,
    VPERM_DOMAIN_SANDBOX = 4,
    VPERM_DOMAIN_MINIMAL = 5,
    VPERM_DOMAIN__COUNT = 6,
};

/* ------------------------------------------------------------------ */
/* 行策略（编译期纯内联；perm.cpp 运行时表与之一致）                    */
/* ------------------------------------------------------------------ */
#ifndef KMOD_ECO_MAX
#define KMOD_ECO_MAX 16u
#endif

static inline uint64_t KmodPermRowPolicyConst(uint32_t eco)
{
    if (eco == 0u)
        return VPERM_NATIVE_TRUSTED_MASK & VPERM_VALID_MASK;
    if (eco == 1u)
        return VPERM_LINUX_COMPAT_MASK & VPERM_VALID_MASK;
    return 0ull;
}

/* NewProcess 初始掩码：内核线程 ROOT；用户信任进程信任域；用户非信任用户域。
 * 结果再与所在 eco 行策略求交，保证不越过行封顶。 */
static inline uint64_t KmodPermDefaultMaskFor(int user, int trusted, uint32_t eco)
{
    if (!user)
        return VPERM_VALID_MASK; /* ROOT：内核线程/系统管理上下文 */
    uint64_t m = trusted ? VPERM_NATIVE_TRUSTED_MASK : VPERM_NATIVE_USER_MASK;
    return m & KmodPermRowPolicyConst(eco);
}

/* exec/load 子进程掩码：Linux 行用兼容域，其余原生行用非信任用户域；
 * 与调用者现有 vperm 求交，任何路径不得提权。 */
static inline uint64_t KmodPermChildMask(uint32_t eco)
{
    uint64_t m = (eco == 1u) ? VPERM_LINUX_COMPAT_MASK : VPERM_NATIVE_USER_MASK;
    return m & KmodPermRowPolicyConst(eco);
}

/* 单向降权：只清不置，保留有效位以外的预留位清零 */
static inline uint64_t KmodPermDrop(uint64_t vperm, uint64_t bits)
{
    return (vperm & ~bits) & VPERM_VALID_MASK;
}

/* ------------------------------------------------------------------ */
/* 审计记录 / 计数（布局冻结，扩展升 ABI）                             */
/* ------------------------------------------------------------------ */
typedef struct vperm_audit_record {
    uint32_t eco;
    int32_t  pid;
    uint32_t nr;
    uint32_t pad;
    uint64_t req_bits;
    uint64_t seq;
} vperm_audit_record_t;

typedef struct vperm_audit_counters {
    uint64_t reject_total;
    uint64_t reject_by_eco[KMOD_ECO_MAX];
    uint64_t admin_ops;
    uint64_t audit_overflow;
    uint64_t contextless;
} vperm_audit_counters_t;

/* ------------------------------------------------------------------ */
/* 运行时 API（perm.cpp 实现）                                         */
/* ------------------------------------------------------------------ */
/* 初始化/重置：行策略、审计环、计数、测试上下文；幂等，可反复调用。 */
int32_t KmodPermInit(void);

/* 分派强制点：0 放行；-1 EPERM（位不足）；-38 ENOSYS（未收录号）。 */
int32_t KmodPermDispatchGate(uint32_t eco, uint32_t nr);

/* 行策略运行时取值（与 KmodPermRowPolicyConst 一致，供管理槽读取）。 */
uint64_t KmodPermRowPolicy(uint32_t eco);
/* 域掩码（未知名返回 0）。 */
uint64_t KmodPermDomainMask(uint32_t domain);
/* eff = row_policy[eco] & vperm。 */
uint64_t KmodPermEffective(uint64_t vperm, uint32_t eco);
/* 域掩码与目标 eco 行策略求交后的落权结果。 */
uint64_t KmodPermApplyDomain(uint32_t domain, uint32_t eco);

/* 审计快照：拷贝 seq >= start_seq 的记录，最多 cap 条；返回写入条数。 */
uint64_t KmodPermAuditSnapshot(vperm_audit_record_t *out, uint64_t cap,
                                uint64_t start_seq);
/* 计数快照拷贝。 */
void KmodPermAuditCounters(vperm_audit_counters_t *out);
/* 管理操作计数（SET/审计读取等受信操作），由管理槽调用。 */
void KmodPermAdminOp(void);

/* ---- 宿主测试钩子（仅 __KERNEL_TEST_HOST__ 编译有效） ---- */
#ifdef __KERNEL_TEST_HOST__
/* 注入当前进程上下文；active=0 时回到无上下文（放行并计 contextless）。 */
void KmodPermSetCurrentForTest(int active, uint32_t eco, uint64_t vperm,
                               uint64_t pid);
void KmodPermResetForTest(void);
/* 需求表观测：known 置位表示该号已收录；返回需求位。 */
uint64_t KmodPermNativeReq(uint32_t nr, int *known);
uint64_t KmodPermLinuxReq(uint32_t nr, int *known);
uint32_t KmodPermLinuxKnownCount(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _KMOD_PERM_H_ */
