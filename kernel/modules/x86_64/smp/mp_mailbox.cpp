//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * mp_mailbox.cpp —— 启动期 AP 并行邮箱实现（见 mp_mailbox.h 契约）
 * ----------------------------------------------------------------------------
 * 工作窃取批次：BSP 填好全局批次状态后向所有在线 AP 发 MP_MBOX_VEC IPI；
 * 每个 AP 在中断上下文里从原子计数器取一项执行，直到耗尽，最后回执 +1。
 * BSP 自旋等待回执数 == 在线 AP 数后返回。
 *
 * 本文件归属 x86_64 SMP 域：只依赖 Tier0 的 smp 表 / LAPIC IPI / IDT 装配，
 * 不触碰调度器、模块治理注册表或堆分配策略。
 * ==========================================================================*/
#include <arch/x86_64/smp/mp_mailbox.h>
#include <arch/x86_64/smp/smp.h>
#include <arch/x86_64/smp/cpu_offline.h>
#include <arch/x86_64/lapic/lapic.h>
#include <arch/x86_64/interrupt/idt.h>

namespace {

volatile uint32_t mbox_n      = 0u;   /* 批次工作项总数（0 = 空闲批次）      */
volatile uint32_t mbox_next   = 0u;   /* 下一个待分配下标（原子窃取）         */
volatile uint32_t mbox_done    = 0u;   /* 已进入邮箱并排空的 AP 数             */
void (*mbox_fn)(uint32_t item, void *arg) = nullptr;
void *mbox_arg = nullptr;

/* AP 邮箱中断入口：中断上下文，只跑 MP-safe 的纯计算/只读工作项。 */
void mp_mbox_isr(context_t *ctx)
{
    (void)ctx;
    uint32_t n = __atomic_load_n(&mbox_n, __ATOMIC_ACQUIRE);
    if (n == 0u || mbox_fn == nullptr)
        return;
    for (;;) {
        uint32_t item = __atomic_fetch_add(&mbox_next, 1u, __ATOMIC_ACQ_REL);
        if (item >= n)
            break;
        mbox_fn(item, mbox_arg);
    }
    __atomic_fetch_add(&mbox_done, 1u, __ATOMIC_RELEASE);
}

} /* namespace */

void mp_mbox_init(void)
{
    __atomic_store_n(&mbox_n, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&mbox_next, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&mbox_done, 0u, __ATOMIC_RELEASE);
    mbox_fn = nullptr;
    mbox_arg = nullptr;
    /* BSP 自身也装配一份：兜底 BSP 被误投 IPI，且便于后续复用。 */
    idt_install_irq_cpu(smp_bsp_cpu, MP_MBOX_VEC, (void *)&mp_mbox_isr);
    idt_set_ist_cpu(smp_bsp_cpu, MP_MBOX_VEC, 0u);
}

void mp_mbox_setup_cpu(uint32_t cpu_id)
{
    if (cpu_id >= MAX_CPU)
        return;
    idt_install_irq_cpu(cpu_id, MP_MBOX_VEC, (void *)&mp_mbox_isr);
    idt_set_ist_cpu(cpu_id, MP_MBOX_VEC, 0u);
}

uint32_t mp_mbox_online_aps(void)
{
    if (!smp_started)
        return 0u;
    uint32_t n = 0u;
    int32_t last = smp_last_cpu;
    if (last < 0) last = 0;
    for (int32_t i = 1; i <= last; i++) {
        cpu_t *c = smp_cpu_list[i];
        if (c && !cpu_is_offline((uint32_t)i))
            n++;
    }
    return n;
}

void mp_mbox_run_parallel(uint32_t n, void (*fn)(uint32_t item, void *arg),
                          void *arg)
{
    if (n == 0u || fn == nullptr)
        return;

    uint32_t aps = mp_mbox_online_aps();
    /* SMP 尚未拉起：退化为 BSP 串行，语义与并行版本逐项等价。 */
    if (aps == 0u) {
        for (uint32_t i = 0u; i < n; i++)
            fn(i, arg);
        return;
    }

    mbox_fn  = fn;
    mbox_arg = arg;
    __atomic_store_n(&mbox_n,    n,    __ATOMIC_RELEASE);
    __atomic_store_n(&mbox_next, 0u,  __ATOMIC_RELEASE);
    __atomic_store_n(&mbox_done, 0u,   __ATOMIC_RELEASE);

    /* 向所有在线 AP 投递邮箱 IPI（BSP 除外）。 */
    int32_t last = smp_last_cpu;
    if (last < 0) last = 0;
    for (int32_t i = 1; i <= last; i++) {
        cpu_t *c = smp_cpu_list[i];
        if (c && !cpu_is_offline((uint32_t)i))
            LAPIC::IPI(c->lapic_id, MP_MBOX_VEC);
    }

    /* 自旋等待全部 AP 排空回执。引导期关中断窗口内 AP 已各自开中断并在
     * sched_idle  halted，邮箱 IPI 可唤醒；此处忙等有界（批次耗尽即返回）。 */
    while (__atomic_load_n(&mbox_done, __ATOMIC_ACQUIRE) < aps)
        __asm__ volatile("pause" ::: "memory");

    /* 拆臂：下一批次看到 mbox_n==0 即视为空闲。 */
    __atomic_store_n(&mbox_n, 0u, __ATOMIC_RELEASE);
    mbox_fn  = nullptr;
    mbox_arg = nullptr;
}
