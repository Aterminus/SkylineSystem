//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
//#include <arch/x86_64/smp/smp.h>
#include <klib/klib.h>
#include <arch/x86_64/schedule/syscall.h>
#include <klib/kio.h>
#include <errno.h>
#include <arch/x86_64/schedule/sched.h>
#include <arch/x86_64/vmm/vmm.h>
#include <arch/x86_64/schedule/syscalln.h>
#include <klib/stallwatch.h>
#include <kmod/kmod.h>

extern volatile bool IsPM5LVL;

/* syscall_entry 先 cli：handler 期间 IF=0，长 syscall 会把定时器中断
 * 一起挡掉。这里记录 >5ms 的慢 syscall，用来定位交互尾延迟来源。 */
extern uint64_t sched_tsc_per_ms(void);
static volatile uint64_t g_slow_syscall_count;
static volatile uint32_t g_slow_syscall_logs;

static inline uint64_t syscall_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static inline void syscall_report_slow(uint64_t nr, uint64_t t0)
{
    uint64_t cpm = sched_tsc_per_ms();
    if (!cpm)
        return;
    uint64_t us = (syscall_rdtsc() - t0) * 1000ull / cpm;
    if (us <= 5000ull)
        return;
    __atomic_add_fetch(&g_slow_syscall_count, 1u, __ATOMIC_RELAXED);
    uint32_t lg = __atomic_fetch_add(&g_slow_syscall_logs, 1u, __ATOMIC_RELAXED);
    if (lg < 16u)
        kinfoln("[syscall] slow nr=%llu %llu us",
                (unsigned long long)nr, (unsigned long long)us);
}

extern "C" uint64_t SchedCtlSlowSyscallCount(void)
{
    return __atomic_load_n(&g_slow_syscall_count, __ATOMIC_RELAXED);
}

/* 系统调用统一走 syscall_registry.cpp 的全局二维表 g_eco_syscall_table[eco][nr]：
 * eco=0 是 Skyline 原生行，固定槽/动态槽条目统一指向治理哨兵，由
 * KmodSyscallEntry 查治理表并处理模块 epoch 与状态；eco=1 起是兼容层模块
 * 注册的整行表项，调度入口只做 [eco][nr] 查表并调用。 */

void dump_REG(syscall_frame_t *frame){
    kinfoln("START DUMP REG");
    kinfoln("RAX:0x%X RBX:0x%X RCX:0x%X RDX:0x%X",frame->rax,frame->rbx,frame->rcx,frame->rdx);
    kinfoln("RSI:0x%X RDI:0x%X RBP:0x%X RSP:0x%X",frame->rsi,frame->rdi,frame->rbp,frame->rsp);
    kinfoln("R8:0x%X R9:0x%X R10:0x%X R11:0x%X",frame->r8,frame->r9,frame->r10,frame->r11);
    kinfoln("END DUMP REG");
}

extern "C" void syscall_handler(syscall_frame_t *frame) {
    /* 停滞看门狗: 系统调用也是"本核还在动"的证据, 而且卡在自旋锁里时
       (syscall_entry 先 cli, 中断不来) 只有这里能刷新现场 —— 缺了这一步,
       看门狗看到的是上一次中断的老快照, 会把现场读成垃圾。 */
    stall_note_entry(frame->rip, frame->rsp, frame->rflags, 0, 1);
    stall_set_kernel_busy(1);
    const uint64_t sys_nr = frame->rax;
    const uint64_t sys_t0 = syscall_rdtsc();

    /* 用户 RCX 会由 sysret 直接装入 RIP：非规范或内核区的返回地址会在 CPL0
       触发 #GP，最终 hcf。合法程序不会构造这种值，按用户态 #GP 处理：
       直接终止当前进程（等价于 SIGSEGV），而不是把整机拖去停机。 */
    {
        const uint64_t user_end = IsPM5LVL ? USER_SPACE_END_5LVL
                                           : USER_SPACE_END_4LVL;
        if (__builtin_expect(frame->rip > user_end, 0)) {
            static uint32_t bad_rip_logs;
            if (bad_rip_logs < 8u) {
                bad_rip_logs++;
                kinfoln("[syscall] kill: bad user RIP 0x%llx",
                        (unsigned long long)frame->rip);
            }
            stall_set_kernel_busy(0);
            Schedule::Exit(-1);
            return;
        }
    }

    /* 进程描述符的 eco 编号是二维全局系统调用表的行号：
       0 = Skyline 原生行（治理哨兵/固定槽/动态槽），
       非 0 行由具备能力的模块整行注册。
       两条路径都走 KmodEcoDispatch(eco, frame)，这里不再保留旧的一维表。 */
    proc_t *cur_proc = Schedule::this_proc();
    /* 线程级 eco 覆盖优先（SSFL 端口临时借用外部行做 sys_load 时只影响本线程），
       其余线程仍按所属进程的 proc->eco 路由。 */
    const uint32_t eco =
        thread_effective_eco(cur_proc, Schedule::this_thread());
    frame->rax = KmodEcoDispatch(eco, frame);
    stall_set_kernel_busy(0);
    syscall_report_slow(sys_nr, sys_t0);
    /* 退出前消费同核唤醒抢占请求（mutex/timer 已把 need_resched
     * 置位），否则要等下一个 timer tick 才切走。 */
    Schedule::CheckPreempt(nullptr);

    //kinfoln("Syscall returned %ld", frame->rax);
}

#include <klib/algorithm/queue.h>
extern "C" void syscall_entry();

// RFLAGS 关键标志位
#define RFLAGS_TF   (1 << 8)  // Trap Flag (单步调试)
#define RFLAGS_IF   (1 << 9)  // Interrupt Flag (中断响应)
#define RFLAGS_DF   (1 << 10) // Direction Flag (方向标志)
#define RFLAGS_IOPL (3 << 12) // I/O Privilege Level
#define RFLAGS_NT   (1 << 14) // Nested Task
#define RFLAGS_AC   (1 << 18) // Alignment Check

/*
g_eco_syscall_table[0][x] //! <---- 原生行上某些槽位语义还不完整
g_eco_syscall_table[0][x] //? <---- 原生行上尚未实现的调用
*/
/* time.cpp: wall-clock seconds derived from the RTC; exposed to userspace as
   syscall 17 (SYSCALL_TIME). Calling it with a null buffer just returns the
   current civil-time second count (see sys_time in syscall/time.cpp). */
uint64_t sys_time(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,syscall_frame_t*);

void syscall_init() {
    /* 固定槽 0..63 的实现不再在 Tier0 硬编码：由内建组件 kernel.syscall.*
     * （kernel/src/arch/x86_64/components/syscall_*.cpp）在
     * KmodBootComponents() 阶段通过导出表 kind=KMOD_SYM_SYSCALL 注册；
     * 槽位哨兵由 KmodSyscallInit() 安装（0..63 + 128..511），dispatch 在
     * syscall_handler 里经哨兵进入治理表（编号/参数/返回/错误码/语义不变）。
     * 本函数只保留 CPU 侧 syscall 入口装配（EFER/STAR/LSTAR/FMASK）。
     * 29(SYSCALL_KMOD_INFO)/30(SYSCALL_KMOD_PROBE) 的实现仍在 Tier0
     * syscall_registry.cpp 内部分派。 */


    uint64_t efer = rdmsr(IA32_EFER);
    efer |= (1 << 0);
    wrmsr(IA32_EFER, efer);
    uint64_t star = 0;
    star |= ((uint64_t)0x08 << 32);
    star |= ((uint64_t)0x13 << 48);
    wrmsr(IA32_STAR, star);
    wrmsr(IA32_LSTAR, (uint64_t)syscall_entry);
    uint64_t fmask = RFLAGS_IF | RFLAGS_DF | RFLAGS_TF | RFLAGS_IOPL | RFLAGS_NT | RFLAGS_AC;
    wrmsr(IA32_FMASK, fmask);
    kinfo("User INIT(syscall_init): enabled.\n");
}