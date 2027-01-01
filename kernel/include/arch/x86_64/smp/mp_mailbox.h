//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * mp_mailbox.h —— 启动期 AP 并行邮箱（无调度器线程的多核 worker）
 * ----------------------------------------------------------------------------
 * 背景：KmodBootLoad 在 sti 前、调度器/内核线程尚未上线时运行；AP 在
 * arch.smp 组件的 smp_init() 里被拉起，随后进入 sched_idle 空闲循环。
 * 本模块提供一条不依赖调度器线程的 AP 任务通道：
 *
 *   - BSP 把一批工作项挂到全局共享批次上，向所有在线 AP 发专用 IPI；
 *   - AP 在 MP_MBOX_VEC 中断上下文里进入工作窃取循环，从原子计数器取下标
 *     目执行，直到批次耗尽；
 *   - BSP 自旋等待全部进入过邮箱的 AP 回执后返回。
 *
 * 工作项函数契约（**必须** MP-safe，否则会破坏引导期单写者治理语义）：
 *   - 不得获取治理/座位/syscall 全局注册表自旋锁后阻塞；
 *   - 不得在没有 BSP 串行提交保护的情况下改动模块全局表；
 *   - 允许：只读解析镜像、纯计算、只写本条目私有存储；
 *   - 不要求可分配堆；不确定就不要在 fn 里 kmalloc/kfree。
 *
 * 向量 50：IRQ 占 0x20..0x3F，SCHED_VEC=48、TLB_FLUSH_VEC=49、DOSVM=0xF0，
 * 50 空闲；通用 idt_irq_handler 对 0x20..0x3F 统一 EOI，本 ISR 不自行 EOI。
 * ==========================================================================*/
#pragma once

#include <stdint.h>
#include <stdbool.h>

#define MP_MBOX_VEC 50u

#ifdef __cplusplus
extern "C" {
#endif

/* 早段初始化：清空批次状态，并在 BSP 自身 IDT 上安装邮箱 handler。
 * 在 smp_init() 建立好 smp_cpu_list[0] 之后调用。 */
void mp_mbox_init(void);

/* 每个 AP 在 smp_cpu_init() 完成 IDT 重装配后调用：在本核 IDT 上安装
 * MP_MBOX_VEC handler。 */
void mp_mbox_setup_cpu(uint32_t cpu_id);

/* 当前在线 AP 数量（不含 BSP）。smp 未启动时返回 0。 */
uint32_t mp_mbox_online_aps(void);

/* 并行执行 n 个工作项。fn(i, arg) 在各 AP 上被并发调用，下标 i 由全局原子
 * 计数器分配（工作窃取，每项恰好执行一次）。若当前只有 BSP 在线，则在 BSP
 * 上串行跑完 n 项，保证语义等价。
 *
 * fn 必须满足文件头列出的 MP-safe 契约。本函数在 BSP 上下文自旋等待全部
 * AP 回执；调用者侧仍需保证 fn 之间、fn 与 BSP 串行治理事务之间无共享可变
 * 状态竞争。 */
void mp_mbox_run_parallel(uint32_t n, void (*fn)(uint32_t item, void *arg),
                          void *arg);

#ifdef __cplusplus
}
#endif
