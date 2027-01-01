//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once

#ifndef _SMP_H_
#define _SMP_H_

#include <klib/klib.h>

#define MAX_CPU 128
#define THREAD_QUEUE_CNT 16
#define MAX_PROMOTE_SNAPSHOT 256  

typedef struct thread_t thread_t;

#include <arch/x86_64/schedule/syscall.h>
#include <fs/fc.h>

#define PMM_PCP_MAX 256    
#define PMM_PCP_BATCH 64   

typedef struct cpu_overloadable_functions_t{
    void (*StoreSIMDState)(char* area,uint32_t Lo,uint32_t Hi);
    void (*LoadSIMDState)(char* area,uint32_t Lo,uint32_t Hi);
    void (*WRFSBASE)(uint64_t value);

    void *(*MemcpyCore)(void *dest, void *src, size_t numbytes);
    void *(*MemmoveCore)(void *dest, void *src, size_t numbytes);
    void *(*MemsetCore)(void *dest, const uint8_t val, size_t numbytes);
    int32_t (*MemcmpCore)(const void *str1, const void *str2, size_t numbytes, int equality);
} cpu_overloadable_functions_t;

#define TV_BITS 6
#define TV_SIZE (1 << TV_BITS)
#define TV_MASK (TV_SIZE - 1)

typedef struct sched_stats_t {
    uint64_t context_switches;
    uint64_t thread_steals;
    uint64_t steal_attempts;
    uint64_t zombie_reclaims;
    uint64_t try_pushes;
    uint64_t push_success;
} sched_stats_t;

typedef void (*interrupt_handler_t)(context_t*);

#define MAX_SLAB_ORDER 7
/* Depth of each CPU's incoming TLB-shootdown queue. Sized to absorb a whole
   deferred batch (LazyTLB::BatchCommit) in addition to concurrent requests. */
#define TLB_SHOOTDOWN_QMAX 64
typedef struct {
    void* freelist[MAX_SLAB_ORDER]; 
    uint32_t count[MAX_SLAB_ORDER]; 
} cpu_slab_t;



typedef struct cpu_t {
    struct cpu_t* self;          
    uint64_t kernel_stack;       
    uint64_t user_scratch;       

    uint32_t id;
    uint64_t lapic_ticks;
    uint32_t lapic_id;
    pagemap_t *pagemap;

    rb_root_t runqueue_root;
    uint64_t min_vruntime;       
    uint64_t base_quantum;       
    
    thread_t *current_thread;
    
    volatile uint64_t thread_count;
    int32_t sched_lock;
    idt_desc_t idtdesc;
    interrupt_handler_t handlers[256];
    uint8_t IntrRegistCount = 0x20; 
    uint64_t IntrBitMap[4];         
    int8_t* KernelXsaveSpace;

    int32_t preempt_count = 0;
    /* 抢占计数泄漏自愈: 用户态被中断时计数仍 >1 的连续次数。
       见 sched.cpp Switch() 的说明 —— 超过阈值判定为泄漏并就地修复。 */
    uint32_t preempt_leak_streak = 0;
    /* 持自旋锁深度 (scope: 整个 kernel, 由 klib.cpp 的 spinlock_lock/unlock 维护)。
       **只用于诊断**, 不参与任何调度判定: Yield() 在 depth != 0 时打一条告警,
       因为"持锁让出 CPU"会把锁留在被挂起的线程栈上, 等这把锁的核就自旋到死
       (整机骤停)。上一版曾在此处抬 preempt_count 来阻止切换, 结果内核态一旦
       有漏解锁, sched.cpp 的泄漏自愈只认用户态上下文, 该核永久不再调度,
       desktop 起不来 —— 已回退, 不要再用 preempt_count 做这件事。 */
    uint32_t held_lock_depth = 0;
    /* 持锁点栈: 只记单个"最后一次取锁"的地址会**掩盖真正的持锁者** ——
       实测 Sleep 里先取 cpu->sched_lock 再放掉, 站点被覆盖成 sched_lock,
       而深度仍为 1 (外层还持着别的锁), 告警就指错了地方。所以按层记录,
       告警报**最外层** held_lock_sites[0]。 */
    uint64_t held_lock_sites[4] = {0, 0, 0, 0};
    uint32_t held_lock_warned = 0;  /* 告警限流, 避免刷屏                     */
    bool InIntr = false;
    
    bool has_runnable_thread;
    bool SupportSIMD = false;
    bool SupportXSAVE = false;
    bool SupportAVX = false;
    bool SupportAVX2 = false;
    bool SupportAVX512 = false;
    bool SupportSSE4_2 = false;
    bool SupportXSAVEOPT = false;

    uint64_t XsaveSize;
    uint32_t XsaveMaskLo;
    uint32_t XsaveMaskHi;

    void* pmm_cache[PMM_PCP_MAX];
    uint32_t pmm_cache_count;

    cpu_overloadable_functions_t OverLoadableFuncs;

    thread_t* tv1[TV_SIZE]; 
    thread_t* tv2[TV_SIZE]; 
    thread_t* tv3[TV_SIZE]; 
    uint64_t timer_last_tick; 

    alignas(16) uint8_t exit_stack[4096];
    
    uint64_t tick_count = 0;                 
    
    volatile bool has_surplus = false; 

    thread_t* promote_buf[MAX_PROMOTE_SNAPSHOT];
    uint32_t simd_mask;
    sched_stats_t sched_stats;
    thread_t *idle_thread;
    cpu_slab_t cslab;
    
    uint64_t zombie_count;
    thread_t *zombie_list;
    uint64_t total_weight;
    uint64_t avg_vruntime;
    uint64_t avg_vruntime_rem;

    spinlock_t        shootdown_lock;
    struct shootdown_req {
        pagemap_t *pm;
        uint64_t   vaddr;
        uint8_t    type;    // 1=page, 2=full pm, 3=global
        int32_t    ack_cpu; // initiator CPU to ACK; -1 = none (int8 ≥128 核溢出)
    } shootdown_queue[TLB_SHOOTDOWN_QMAX];
    volatile uint32_t shootdown_head;  // FIFO consumer index (this CPU)
    volatile uint32_t shootdown_tail;  // FIFO producer index (initiators)
    volatile int32_t  shootdown_acks;  // initiator: outstanding ACK counter
    /* 诊断: 本核已发出但尚未收回 ACK 的目标 CPU 位图。仅在 ACK 超时时打印,
       用来一眼看出"是哪个核没回" —— 正常路径只有两次原子位操作, 可忽略。
       不参与任何同步语义, 缺失/错位只会影响日志。 */
    volatile uint64_t shootdown_ack_mask;
    bool SMEP_ENABLED = false;   /* 原 ISSMEP_ENABLEED 拼写 */
    bool SMAP_ENABLED = false;   /* 原 ISSMAP_ENABLEED 拼写 */
    file_cache_cpu_t *file_cache;
    uint64_t rip_avg_rate;

    /* 追加在结构末尾, 不得插到既有字段中间: idt.asm 的 CPU_ININTR_OFF 等
       写死偏移依赖 stock 布局。last_pm/last_tlb_gen 是 TLB lazy flush-on-attach
       的本核私有记录 (只在本核 OnAttach 读写), 与 pagemap (当前在跑 pm) 不同:
       记录上次挂载的 pm 及其 TLB 代际, 用于判断切回同一 pm 时是否需要补刷本地 TLB。 */
    pagemap_t *last_pm;
    uint32_t   last_tlb_gen;
} cpu_t;

constexpr uint64_t SIZEOF_CPU_T = sizeof(cpu_t);
constexpr uint64_t OFF_CPU_ININTR = offsetof(cpu_t,InIntr);
/* ABI 护栏: idt.asm 的 CPU_ININTR_OFF 写死 2380, 与下面编译期 offsetof 绑定。
   若 cpu_t 布局漂移导致两者不一致, 直接在编译期报错, 不要把失配留到运行时
   让汇编 inc/dec 写错字段。新增 cpu_t 字段一律追加到结构末尾。 */
static_assert(OFF_CPU_ININTR == 2380u,
              "cpu_t.InIntr offset drifted from idt.asm CPU_ININTR_OFF=2380; update the asm constant");

extern uint32_t smp_bsp_cpu;
extern int32_t smp_last_cpu;
extern cpu_t *smp_cpu_list[MAX_CPU];
extern bool smp_started;

void smp_init();
extern "C" cpu_t *this_cpu();
cpu_t *get_cpu(uint32_t id);
void InitCPUThread();

static inline uint32_t cpu_simd_mask(const cpu_t *cpu) {
    uint32_t m = 0;
    if (cpu->SupportSIMD)     m |= 0x01;
    if (cpu->SupportXSAVE)    m |= 0x02;
    if (cpu->SupportSSE4_2)   m |= 0x04;
    if (cpu->SupportAVX)      m |= 0x08;
    if (cpu->SupportAVX2)     m |= 0x10;
    if (cpu->SupportAVX512)   m |= 0x20;
    if (cpu->SupportXSAVEOPT) m |= 0x40;
    return m;
}

static inline bool simd_compatible(const cpu_t *a, const cpu_t *b) {
    return cpu_simd_mask(a) == cpu_simd_mask(b);
}

#endif