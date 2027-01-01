//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
///////////////////////////////////////////////////////////////////////////////
// \author (c) Marco Paland (info@paland.com)
//             2014-2019, PALANDesign Hannover, Germany
//
// \license The MIT License (MIT)
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.
//
// \brief Tiny printf, sprintf and (v)snprintf implementation, optimized for speed on
//        embedded systems with a very limited resources. These routines are thread
//        safe and reentrant!
//        Use this instead of the bloated standard/newlib printf cause these use
//        malloc for printf (and may not be thread safe).
//
///////////////////////////////////////////////////////////////////////////////

#include <stdbool.h>
#include <stdint.h>

#include <klib/kprintf.h>

#include <klib/klib.h>
#include <print/e9print.h>

#ifdef __x86_64__
#include <arch/x86_64/smp/smp.h>   /* this_cpu() / MAX_CPU */
#endif

/* 串口所有权见下方 ptf_writer: 这里刻意**不再有**自旋锁。 */
extern uint32_t PrintFSERIAL;

/* ===========================================================================
 * 启动安静模式 (boot quiet)
 *
 * 并行 init / 并发 spawn 阶段, 串口 115200 轮询发送是关键路径上的纯开销:
 * 基线 26.6KB / 506 行, 光 UART 发送就 ≥2.3s。这里在日志层统一门控:
 *   - 保留: 门禁标记、[ OK ]、[KERR]、[WARN]、致命诊断 (PANIC/STALL/HALT/
 *     Exception);
 *   - 抑制: 安静期的 INFO 标签行、组件初始化摘要、驱动逐项探测、fc-nn 周期
 *     遥测等裸标签噪声。
 * 过滤只作用于串口 flush 路径; snprintf/sprintf 写内存的路径不受影响。
 * =========================================================================== */
volatile int g_log_boot_quiet = 1;   /* 启动期默认安静; 访问器见 kprintf.h */

void klog_set_quiet(int quiet) {
    __atomic_store_n(&g_log_boot_quiet, quiet ? 1 : 0, __ATOMIC_RELEASE);
}

int klog_quiet_active(void) {
    return __atomic_load_n(&g_log_boot_quiet, __ATOMIC_ACQUIRE) != 0;
}

/* 门禁 / 错误 / 警告 / 致命: 安静期也必须原样出现在串口。 */
static const char *const klog_keep_sub[] = {
    "Welcome to the SkylineSystem",
    "boot load:",
    "boot layer ",
    "kernel exports:",
    "desktop ready",
    "linuxgui",
    "KMOD_SELFTEST",
    "self-test: PASS",
    "PANIC",
    "STALL",
    "HALT",
    "Exception",
    "KERR",
    "WARN",
    "kmod] saf:",
    "kmod] boot ingest",
    "kmod] core ready",
    "kmod] boot selftest done",
    "kdll] dynlink",
    "ssfl] kernel.ssfl",
    "INIT x86_64 ARCH",
};

/* 裸标签噪声: 组件初始化摘要 / 驱动探测 / 周期遥测 (安静期抑制)。 */
static const char *const klog_noise_tag[] = {
    "[fc-nn]",
    "[comp.",
    "[comp]",
    "[fs.",
    "[net.",
    "[dosvm]",
    "[kmod]",
    "[kdll]",
    "[ssfl]",
    "[user.init]",
    "[display",
    "[skyext4]",
    "[ps2",
    "[pci",
    "[dev.",
    "[block.",
    "[arch.",
    "[time.",
    "[alloc.",
    "[driver",
};

/* 正文前缀噪声: ELF/dynlink/栈/慢系统调用/驱动逐项细节 (安静期抑制)。
 * 注意: 加载通知 ("LOAD ELF" / "LOADED PID") 虽然走绿色 OK 宏, 本质是
 * 进程生成噪声, 与 INFO 级刷屏同等处理, 因此噪声表判定先于 OK 白名单。 */
static const char *const klog_noise_body[] = {
    "ELF LOADER",
    "ELF entry",
    "[dynlink]",
    "[ustack]",
    "[syscall] slow",
    "[exit]",
    "Exit PROC",
    "PROC->ID",
    "[sched.install]",
    "tick gap",
    "tsc: calibrated",
    "AHCI",
    "e1000",
    "AHCIDriver",
    "SATA drive",
    "SATAPI",
    "Not interested",
    "> Intel",
    "> QEMU",
    "REMOVE SYSINFO",
    "FB Base",
    "VADDR",
    "Framebuffer",
    "PS2 mouse",
    "lwip",
    "LOAD ELF",
    "LOADED PID",
};

static int klog_has_sub(const char *buf, int32_t len, const char *sub) {
    int32_t sl = 0;
    while (sub[sl]) sl++;
    if (sl == 0 || sl > len) return 0;
    for (int32_t i = 0; i + sl <= len; i++) {
        int32_t k = 0;
        while (k < sl && buf[i + k] == sub[k]) k++;
        if (k == sl) return 1;
    }
    return 0;
}

static int klog_tag_match(const char *buf, int32_t len, int32_t p, const char *tag) {
    int32_t tl = 0;
    while (tag[tl]) tl++;
    if (len - p < tl) return 0;
    for (int32_t k = 0; k < tl; k++) {
        if (buf[p + k] != tag[k]) return 0;
    }
    return 1;
}

static int klog_line_allowed(const char *buf, int32_t len) {
    if (!klog_quiet_active()) return 1;

    /* 1) 门禁 / 致命 / 错误 / 警告: 无条件保留。 */
    for (size_t i = 0; i < sizeof(klog_keep_sub) / sizeof(klog_keep_sub[0]); i++) {
        if (klog_has_sub(buf, len, klog_keep_sub[i])) return 1;
    }

    /* 2) INFO / DEBUG 标签: 安静期抑制 (白名单已在上面放行)。 */
    if (klog_has_sub(buf, len, "[38;2;0;255;255mINFO") ||
        klog_has_sub(buf, len, "[38;2;255;0;255mDEBUG")) {
        return 0;
    }

    /* 3) 跳过 ANSI 转义序列与前导空白, 定位行首标签。 */
    int32_t p = 0;
    while (p < len && (buf[p] == ' ' || buf[p] == '\t' ||
                       buf[p] == '\r' || buf[p] == '\n')) p++;
    while (p < len && buf[p] == '\033') {
        p++;
        while (p < len && buf[p] != 'm') p++;
        if (p < len) p++;
    }
    while (p < len && (buf[p] == ' ' || buf[p] == '\t')) p++;

    /* 4) 裸标签 / 正文噪声: 安静期抑制 (先于 OK 白名单, 以便把走绿色宏的
     *    进程生成通知也一并压掉)。 */
    for (size_t i = 0; i < sizeof(klog_noise_tag) / sizeof(klog_noise_tag[0]); i++) {
        if (klog_tag_match(buf, len, p, klog_noise_tag[i])) return 0;
    }
    for (size_t i = 0; i < sizeof(klog_noise_body) / sizeof(klog_noise_body[0]); i++) {
        if (klog_has_sub(buf, len, klog_noise_body[i])) return 0;
    }

    /* 5) 其余绿色 [ OK ] 行保留 (ANSI 绿: 38;2;0;255;0)。 */
    if (klog_has_sub(buf, len, "38;2;0;255;0m OK")) return 1;

    /* 未知行保留: 避免误杀未归类的诊断。 */
    return 1;
}

void _putchar(char character){
#if PRINT_INFORMATION_ == 0
    Serial::Write(character);
#else
    if(!PrintFSERIAL)
        e9_putc(character);
    Serial::Write(character);
#endif
    return;
}

/* ---- 控制台输出: 中断安全 + 重入安全 -------------------------------------
   旧实现是 `spinlock_lock(&ptf_lock)` 一把裸自旋锁, 而且**开着中断**持锁。
   内核里有三处会在中断上下文里打印:
     - LAPIC 定时器 → Schedule::Internal::Switch → stall_watch_tick (看门狗自己)
     - e1000 IRQ → PollRX 的慢路径诊断
     - PS/2 鼠标 IRQ 的首包日志
   只要本核正在 printf_ 里持锁时被这类中断打断, 中断里的打印就会**在自己
   持有的锁上永旋**: 被打断的上下文永远回不去释放锁, 其它核一打印也全堵死。
   整机表现为"日志停在某一行中间然后彻底静默"(实测停在 lwip 那一行), 而且
   看门狗自己也在中断里打印, 所以连告警都出不来 —— 这就是那个小概率骤停。

   现在分三层:
     1) 抢锁前后各关一次中断 —— 拿锁的过程不能被本核中断打断;
     2) 持锁期间**恢复中断** —— 串口一行 ~5ms, 关着中断写会把本核定时器/NIC
        中断一起拖住;
     3) 每核一个 ptf_busy: 本核已经在打印临界区里时 (NMI/异常, 或任何持锁
        期间进来的打印) **不抢锁**。

   旧的第 3 层是"直接写", 它和另外两条路径都会产生烂行 (实测):
     - 本核: "Initialized CPU (Logic[fcal-nn]:3, APIC:3)" —— 外层持锁时开着
       中断 (第 2 层), IRQ 里的打印直写, 插进外层消息中间;
     - 跨核: "[fc-nn] cpu=3 cls_bytes(K):[fc-nn] cpu=1 ..." —— 一个核在无锁
       直写, 另一个核正持锁写, 两边交错。
   现在第 3 层改为**按核暂存**: 重入的消息进本核的延迟缓冲, 由外层在写完自己
   那条消息之后、**仍持锁**时补发。这样每条消息都是完整的一段, 既不交错,
   也不会自己等自己。缓冲满时计数丢弃并打一条固定提示, 绝不再直写。 */
#ifdef __x86_64__
#define PTF_CPUS MAX_CPU
#else
#define PTF_CPUS 1
#endif
static uint32_t ptf_busy[PTF_CPUS];
/* 每核延迟缓冲: 只由本核访问, 不需要锁。512B ≈ 6 条 fc-nn 遥测行;
   256B 时早期 XSAVE 初始化那段一次性丢了 16 条, 所以放大一档。 */
#define PTF_DEFER_SZ 512
static char     ptf_defer_buf[PTF_CPUS][PTF_DEFER_SZ];
static uint32_t ptf_defer_len[PTF_CPUS];
static uint32_t ptf_defer_drop[PTF_CPUS];

/* 串口所有权令牌: 0 = 空闲, 否则 cpu_id + 1。
 *
 * 这里**不能**用自旋锁。写一行要 ~5ms, 而持锁期间中断是开着的 (上面第 2 层),
 * 于是中断里的代码一旦调 Schedule::Yield(), 这把锁就被交给被换下去的线程,
 * 之后所有核 (包括看门狗自己) 都在这把锁上自旋 —— 日志"停在某一行中间然后
 * 彻底静默", 连告警都出不来。
 * 实测取证 (Yield under spinlock 报文): outer=ptf_flush+0x94, 也就是这里
 * 原来的 spinlock_lock(&ptf_lock); 同一轮启动里命中 2~8 次。
 *
 * 令牌没有这个问题: 等待者不持任何锁, 中断/抢占在任何时刻都能把它换下去,
 * 也不会把"锁"带走; 持令牌的核被换下去时, 其它核只是自旋等它回来, 而它
 * 回来就能继续写并释放令牌。 */
static volatile int32_t ptf_writer = 0;

static inline bool ptf_try_claim(uint32_t cpu) {
    int32_t expected = 0;
    return __atomic_compare_exchange_n(&ptf_writer, &expected, (int32_t)cpu + 1,
                                       false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static inline void ptf_release(void) {
    __atomic_store_n(&ptf_writer, 0, __ATOMIC_RELEASE);
}

static inline uint32_t ptf_cpu(void) {
#ifdef __x86_64__
    cpu_t *c = this_cpu();
    return (c && c->id < (uint32_t)PTF_CPUS) ? c->id : 0u;
#else
    return 0u;
#endif
}

static void ptf_flush(const char *buf, int32_t len) {
    const uint32_t cpu = ptf_cpu();
    if (__atomic_load_n(&ptf_busy[cpu], __ATOMIC_ACQUIRE)) {
        /* 本核重入: 暂存, 绝不直写 (直写会插进外层消息中间, 也会和别的核
           持锁写的那段交错)。由本核的 ptf_flush 外层在铁定持锁时补发。 */
        uint32_t have = ptf_defer_len[cpu];
        if (likely(len > 0) && have + (uint32_t)len <= PTF_DEFER_SZ) {
            for (int32_t i = 0; i < len; i++) ptf_defer_buf[cpu][have + i] = buf[i];
            ptf_defer_len[cpu] = have + (uint32_t)len;
        } else if (len > 0) {
            ptf_defer_drop[cpu]++;      /* 满: 计数丢弃, 保持已排队的顺序不变 */
        }
        return;
    }
    const bool prev = Interrupt::SaveMask();
    __atomic_store_n(&ptf_busy[cpu], 1u, __ATOMIC_RELEASE);
    /* 等令牌。本核此刻没持任何自旋锁, 定时器抢占可以随时把本核换下去,
       所以持令牌的核一定能被轮到。 */
    while (!ptf_try_claim(cpu)) {
#ifdef __x86_64__
        asm volatile("pause");
#endif
    }
    Interrupt::Restore(prev);              /* 持令牌期间开中断 */
    for (int32_t i = 0; i < len; i++) _putchar(buf[i]);

    /* 补发本核在持令牌期间攒下的消息。仍持有令牌, 所以对别的核来说
       这一段依旧是连续输出。取快照时短暂关中断, 避免搬的过程中被追加。 */
    for (;;) {
        const bool p = Interrupt::SaveMask();
        uint32_t n = ptf_defer_len[cpu];
        if (n == 0) { Interrupt::Restore(p); break; }
        char snap[PTF_DEFER_SZ];
        for (uint32_t i = 0; i < n; i++) snap[i] = ptf_defer_buf[cpu][i];
        ptf_defer_len[cpu] = 0;
        Interrupt::Restore(p);
        for (uint32_t i = 0; i < n; i++) _putchar(snap[i]);
    }
    if (ptf_defer_drop[cpu] != 0) {
        const uint32_t d = ptf_defer_drop[cpu];
        ptf_defer_drop[cpu] = 0;
        const char *m = "[log] reentrant buffer full, dropped\r\n";
        for (const char *q = m; *q; q++) _putchar(*q);
        for (uint32_t i = 0; i < d; i++) _putchar('.');   /* 丢了几个就是几个点 */
        _putchar('\r'); _putchar('\n');
    }

    const bool prev2 = Interrupt::SaveMask();
    ptf_release();
    __atomic_store_n(&ptf_busy[cpu], 0u, __ATOMIC_RELEASE);
    Interrupt::Restore(prev2);
}


// define this globally (e.g. gcc -DPRINTF_INCLUDE_CONFIG_H ...) to include the
// printf_config.h header file
// default: undefined
#ifdef PRINTF_INCLUDE_CONFIG_H
#include "printf_config.h"
#endif


// 'ntoa' conversion buffer size, this must be big enough to hold one converted
// numeric number including padded zeros (dynamically created on stack)
// default: 32 byte
#ifndef PRINTF_NTOA_BUFFER_SIZE
#define PRINTF_NTOA_BUFFER_SIZE    32U
#endif

// 'ftoa' conversion buffer size, this must be big enough to hold one converted
// float number including padded zeros (dynamically created on stack)
// default: 32 byte
#ifndef PRINTF_FTOA_BUFFER_SIZE
#define PRINTF_FTOA_BUFFER_SIZE    32U
#endif

// support for the floating point type (%f)
// default: activated
#ifndef PRINTF_DISABLE_SUPPORT_FLOAT
#define PRINTF_SUPPORT_FLOAT
#endif

// support for exponential floating point notation (%e/%g)
// default: activated
#ifndef PRINTF_DISABLE_SUPPORT_EXPONENTIAL
#define PRINTF_SUPPORT_EXPONENTIAL
#endif

// define the default floating point precision
// default: 6 digits
#ifndef PRINTF_DEFAULT_FLOAT_PRECISION
#define PRINTF_DEFAULT_FLOAT_PRECISION  6U
#endif

// define the largest float suitable to print with %f
// default: 1e9
#ifndef PRINTF_MAX_FLOAT
#define PRINTF_MAX_FLOAT  1e9
#endif

// support for the long long types (%llu or %p)
// default: activated
#ifndef PRINTF_DISABLE_SUPPORT_LONG_LONG
#define PRINTF_SUPPORT_LONG_LONG
#endif

// support for the ptrdiff_t type (%t)
// ptrdiff_t is normally defined in <stddef.h> as long or long long type
// default: activated
#ifndef PRINTF_DISABLE_SUPPORT_PTRDIFF_T
#define PRINTF_SUPPORT_PTRDIFF_T
#endif

///////////////////////////////////////////////////////////////////////////////

// internal flag definitions
#define FLAGS_ZEROPAD   (1U <<  0U)
#define FLAGS_LEFT      (1U <<  1U)
#define FLAGS_PLUS      (1U <<  2U)
#define FLAGS_SPACE     (1U <<  3U)
#define FLAGS_HASH      (1U <<  4U)
#define FLAGS_UPPERCASE (1U <<  5U)
#define FLAGS_CHAR      (1U <<  6U)
#define FLAGS_SHORT     (1U <<  7U)
#define FLAGS_LONG      (1U <<  8U)
#define FLAGS_LONG_LONG (1U <<  9U)
#define FLAGS_PRECISION (1U << 10U)
#define FLAGS_ADAPT_EXP (1U << 11U)


// import float.h for DBL_MAX
#if defined(PRINTF_SUPPORT_FLOAT)
#include <float.h>
#endif


// output function type
typedef void (*out_fct_type)(char character, void* buffer, size_t idx, size_t maxlen);


// wrapper (used as buffer) for output function type
typedef struct {
  void  (*fct)(char character, void* arg);
  void* arg;
} out_fct_wrap_type;


// internal buffer output
static __attribute__((always_inline)) inline void _out_buffer(char character, void* buffer, size_t idx, size_t maxlen)
{
  if (idx < maxlen) {
    ((char*)buffer)[idx] = character;
  }
}


// internal null output
static __attribute__((always_inline)) inline void _out_null(char character, void* buffer, size_t idx, size_t maxlen)
{
  (void)character; (void)buffer; (void)idx; (void)maxlen;
}


// internal _putchar wrapper
static __attribute__((always_inline)) inline void _out_char(char character, void* buffer, size_t idx, size_t maxlen)
{
  (void)buffer; (void)idx; (void)maxlen;
  if (character) {
    _putchar(character);
  }
}


// internal output function wrapper
static __attribute__((always_inline)) inline void _out_fct(char character, void* buffer, size_t idx, size_t maxlen)
{
  (void)idx; (void)maxlen;
  if (character) {
    // buffer is the output fct pointer
    ((out_fct_wrap_type*)buffer)->fct(character, ((out_fct_wrap_type*)buffer)->arg);
  }
}


// internal secure strlen
// \return The length of the string (excluding the terminating 0) limited by 'maxsize'
static __attribute__((always_inline)) inline uint32_t _strnlen_s(const char* str, size_t maxsize)
{
  const char* s;
  for (s = str; *s && maxsize--; ++s);
  return (uint32_t)(s - str);
}


// internal test if char is a digit (0-9)
// \return true if char is a digit
static __attribute__((always_inline)) inline bool _is_digit(char ch)
{
  return (ch >= '0') && (ch <= '9');
}


// internal ASCII string to uint32_t conversion
static uint32_t _atoi(const char** str)
{
  uint32_t i = 0U;
  while (_is_digit(**str)) {
    i = i * 10U + (uint32_t)(*((*str)++) - '0');
  }
  return i;
}


// output the specified string in reverse, taking care of any zero-padding
static size_t _out_rev(out_fct_type out, char* buffer, size_t idx, size_t maxlen, const char* buf, size_t len, uint32_t width, uint32_t flags)
{
  const size_t start_idx = idx;

  // pad spaces up to given width
  if (!(flags & FLAGS_LEFT) && !(flags & FLAGS_ZEROPAD)) {
    for (size_t i = len; i < width; i++) {
      out(' ', buffer, idx++, maxlen);
    }
  }

  // reverse string
  while (len) {
    out(buf[--len], buffer, idx++, maxlen);
  }

  // append pad spaces up to given width
  if (flags & FLAGS_LEFT) {
    while (idx - start_idx < width) {
      out(' ', buffer, idx++, maxlen);
    }
  }

  return idx;
}


// internal itoa format
static size_t _ntoa_format(out_fct_type out, char* buffer, size_t idx, size_t maxlen, char* buf, size_t len, bool negative, uint32_t base, uint32_t prec, uint32_t width, uint32_t flags)
{
  // pad leading zeros
  if (!(flags & FLAGS_LEFT)) {
    if (width && (flags & FLAGS_ZEROPAD) && (negative || (flags & (FLAGS_PLUS | FLAGS_SPACE)))) {
      width--;
    }
    while ((len < prec) && (len < PRINTF_NTOA_BUFFER_SIZE)) {
      buf[len++] = '0';
    }
    while ((flags & FLAGS_ZEROPAD) && (len < width) && (len < PRINTF_NTOA_BUFFER_SIZE)) {
      buf[len++] = '0';
    }
  }

  // handle hash
  if (flags & FLAGS_HASH) {
    if (!(flags & FLAGS_PRECISION) && len && ((len == prec) || (len == width))) {
      len--;
      if (len && (base == 16U)) {
        len--;
      }
    }
    if ((base == 16U) && !(flags & FLAGS_UPPERCASE) && (len < PRINTF_NTOA_BUFFER_SIZE)) {
      buf[len++] = 'x';
    }
    else if ((base == 16U) && (flags & FLAGS_UPPERCASE) && (len < PRINTF_NTOA_BUFFER_SIZE)) {
      buf[len++] = 'X';
    }
    else if ((base == 2U) && (len < PRINTF_NTOA_BUFFER_SIZE)) {
      buf[len++] = 'b';
    }
    if (len < PRINTF_NTOA_BUFFER_SIZE) {
      buf[len++] = '0';
    }
  }

  if (len < PRINTF_NTOA_BUFFER_SIZE) {
    if (negative) {
      buf[len++] = '-';
    }
    else if (flags & FLAGS_PLUS) {
      buf[len++] = '+';  // ignore the space if the '+' exists
    }
    else if (flags & FLAGS_SPACE) {
      buf[len++] = ' ';
    }
  }

  return _out_rev(out, buffer, idx, maxlen, buf, len, width, flags);
}


// internal itoa for 'long' type
static size_t _ntoa_long(out_fct_type out, char* buffer, size_t idx, size_t maxlen, unsigned long value, bool negative, unsigned long base, uint32_t prec, uint32_t width, uint32_t flags)
{
  char buf[PRINTF_NTOA_BUFFER_SIZE];
  size_t len = 0U;

  // no hash for 0 values
  if (!value) {
    flags &= ~FLAGS_HASH;
  }

  // write if precision != 0 and value is != 0
  if (!(flags & FLAGS_PRECISION) || value) {
    do {
      const char digit = (char)(value % base);
      buf[len++] = digit < 10 ? '0' + digit : (flags & FLAGS_UPPERCASE ? 'A' : 'a') + digit - 10;
      value /= base;
    } while (value && (len < PRINTF_NTOA_BUFFER_SIZE));
  }

  return _ntoa_format(out, buffer, idx, maxlen, buf, len, negative, (uint32_t)base, prec, width, flags);
}


// internal itoa for 'long long' type
#if defined(PRINTF_SUPPORT_LONG_LONG)
static size_t _ntoa_long_long(out_fct_type out, char* buffer, size_t idx, size_t maxlen, unsigned long long value, bool negative, unsigned long long base, uint32_t prec, uint32_t width, uint32_t flags)
{
  char buf[PRINTF_NTOA_BUFFER_SIZE];
  size_t len = 0U;

  // no hash for 0 values
  if (!value) {
    flags &= ~FLAGS_HASH;
  }

  // write if precision != 0 and value is != 0
  if (!(flags & FLAGS_PRECISION) || value) {
    do {
      const char digit = (char)(value % base);
      buf[len++] = digit < 10 ? '0' + digit : (flags & FLAGS_UPPERCASE ? 'A' : 'a') + digit - 10;
      value /= base;
    } while (value && (len < PRINTF_NTOA_BUFFER_SIZE));
  }

  return _ntoa_format(out, buffer, idx, maxlen, buf, len, negative, (uint32_t)base, prec, width, flags);
}
#endif  // PRINTF_SUPPORT_LONG_LONG


#if defined(PRINTF_SUPPORT_FLOAT)

#if defined(PRINTF_SUPPORT_EXPONENTIAL)
// forward declaration so that _ftoa can switch to exp notation for values > PRINTF_MAX_FLOAT
static size_t __ffunc _etoa(out_fct_type out, char* buffer, size_t idx, size_t maxlen, double value, uint32_t prec, uint32_t width, uint32_t flags);
#endif


// internal ftoa for fixed decimal floating point
static size_t __ffunc _ftoa(out_fct_type out, char* buffer, size_t idx, size_t maxlen, double value, uint32_t prec, uint32_t width, uint32_t flags)
{
  char buf[PRINTF_FTOA_BUFFER_SIZE];
  size_t len  = 0U;
  double diff = 0.0;

  // powers of 10
  static const double pow10[] = { 1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000 };

  // test for special values
  if (value != value)
    return _out_rev(out, buffer, idx, maxlen, "nan", 3, width, flags);
  if (value < -DBL_MAX)
    return _out_rev(out, buffer, idx, maxlen, "fni-", 4, width, flags);
  if (value > DBL_MAX)
    return _out_rev(out, buffer, idx, maxlen, (flags & FLAGS_PLUS) ? "fni+" : "fni", (flags & FLAGS_PLUS) ? 4U : 3U, width, flags);

  // test for very large values
  // standard printf behavior is to print EVERY whole number digit -- which could be 100s of characters overflowing your buffers == bad
  if ((value > PRINTF_MAX_FLOAT) || (value < -PRINTF_MAX_FLOAT)) {
#if defined(PRINTF_SUPPORT_EXPONENTIAL)
    return _etoa(out, buffer, idx, maxlen, value, prec, width, flags);
#else
    return 0U;
#endif
  }

  // test for negative
  bool negative = false;
  if (value < 0) {
    negative = true;
    value = 0 - value;
  }

  // set default precision, if not set explicitly
  if (!(flags & FLAGS_PRECISION)) {
    prec = PRINTF_DEFAULT_FLOAT_PRECISION;
  }
  // limit precision to 9, cause a prec >= 10 can lead to overflow errors
  while ((len < PRINTF_FTOA_BUFFER_SIZE) && (prec > 9U)) {
    buf[len++] = '0';
    prec--;
  }

  int32_t whole = (int32_t)value;
  double tmp = (value - whole) * pow10[prec];
  unsigned long frac = (unsigned long)tmp;
  diff = tmp - frac;

  if (diff > 0.5) {
    ++frac;
    // handle rollover, e.g. case 0.99 with prec 1 is 1.0
    if (frac >= pow10[prec]) {
      frac = 0;
      ++whole;
    }
  }
  else if (diff < 0.5) {
  }
  else if ((frac == 0U) || (frac & 1U)) {
    // if halfway, round up if odd OR if last digit is 0
    ++frac;
  }

  if (prec == 0U) {
    diff = value - (double)whole;
    if ((!(diff < 0.5) || (diff > 0.5)) && (whole & 1)) {
      // exactly 0.5 and ODD, then round up
      // 1.5 -> 2, but 2.5 -> 2
      ++whole;
    }
  }
  else {
    uint32_t count = prec;
    // now do fractional part, as an unsigned number
    while (len < PRINTF_FTOA_BUFFER_SIZE) {
      --count;
      buf[len++] = (char)(48U + (frac % 10U));
      if (!(frac /= 10U)) {
        break;
      }
    }
    // add extra 0s
    while ((len < PRINTF_FTOA_BUFFER_SIZE) && (count-- > 0U)) {
      buf[len++] = '0';
    }
    if (len < PRINTF_FTOA_BUFFER_SIZE) {
      // add decimal
      buf[len++] = '.';
    }
  }

  // do whole part, number is reversed
  while (len < PRINTF_FTOA_BUFFER_SIZE) {
    buf[len++] = (char)(48 + (whole % 10));
    if (!(whole /= 10)) {
      break;
    }
  }

  // pad leading zeros
  if (!(flags & FLAGS_LEFT) && (flags & FLAGS_ZEROPAD)) {
    if (width && (negative || (flags & (FLAGS_PLUS | FLAGS_SPACE)))) {
      width--;
    }
    while ((len < width) && (len < PRINTF_FTOA_BUFFER_SIZE)) {
      buf[len++] = '0';
    }
  }

  if (len < PRINTF_FTOA_BUFFER_SIZE) {
    if (negative) {
      buf[len++] = '-';
    }
    else if (flags & FLAGS_PLUS) {
      buf[len++] = '+';  // ignore the space if the '+' exists
    }
    else if (flags & FLAGS_SPACE) {
      buf[len++] = ' ';
    }
  }

  return _out_rev(out, buffer, idx, maxlen, buf, len, width, flags);
}


#if defined(PRINTF_SUPPORT_EXPONENTIAL)
// internal ftoa variant for exponential floating-point type, contributed by Martijn Jasperse <m.jasperse@gmail.com>
static size_t __ffunc _etoa(out_fct_type out, char* buffer, size_t idx, size_t maxlen, double value, uint32_t prec, uint32_t width, uint32_t flags)
{
    // check for NaN and special values
    if ((value != value) || (value > DBL_MAX) || (value < -DBL_MAX)) {
        return _ftoa(out, buffer, idx, maxlen, value, prec, width, flags);
    }

    // determine the sign
    const bool negative = value < 0;
    if (negative) {
        value = -value;
    }

    // default precision
    if (!(flags & FLAGS_PRECISION)) {
        prec = PRINTF_DEFAULT_FLOAT_PRECISION;
    }

    // determine the decimal exponent
    // based on the algorithm by David Gay (https://www.ampl.com/netlib/fp/dtoa.c)
    union {
        uint64_t U;
        double   F;
    } conv;

    conv.F = value;
    int32_t exp2 = (int32_t)((conv.U >> 52U) & 0x07FFU) - 1023;           // effectively log2
    conv.U = (conv.U & ((1ULL << 52U) - 1U)) | (1023ULL << 52U);  // drop the exponent so conv.F is now in [1,2)
    // now approximate log10 from the log2 integer part and an expansion of ln around 1.5
    int32_t expval = (int32_t)(0.1760912590558 + exp2 * 0.301029995663981 + (conv.F - 1.5) * 0.289529654602168);
    // now we want to compute 10^expval but we want to be sure it won't overflow
    exp2 = (int32_t)(expval * 3.321928094887362 + 0.5);
    const double z  = expval * 2.302585092994046 - exp2 * 0.6931471805599453;
    const double z2 = z * z;
    conv.U = (uint64_t)(exp2 + 1023) << 52U;
    // compute exp(z) using continued fractions, see https://en.wikipedia.org/wiki/Exponential_function#Continued_fractions_for_ex
    conv.F *= 1 + 2 * z / (2 - z + (z2 / (6 + (z2 / (10 + z2 / 14)))));
    // correct for rounding errors
    if (value < conv.F) {
        expval--;
        conv.F /= 10;
    }

    // the exponent format is "%+03d" and largest value is "307", so set aside 4-5 characters
    uint32_t minwidth = ((expval < 100) && (expval > -100)) ? 4U : 5U;

    // in "%g" mode, "prec" is the number of *significant figures* not decimals
    if (flags & FLAGS_ADAPT_EXP) {
        // do we want to fall-back to "%f" mode?
        if ((value >= 1e-4) && (value < 1e6)) {
        if ((int32_t)prec > expval) {
            prec = (unsigned)((int32_t)prec - expval - 1);
        }
        else {
            prec = 0;
        }
        flags |= FLAGS_PRECISION;   // make sure _ftoa respects precision
        // no characters in exponent
        minwidth = 0U;
        expval   = 0;
        }
        else {
        // we use one sigfig for the whole part
        if ((prec > 0) && (flags & FLAGS_PRECISION)) {
            --prec;
        }
        }
    }

    // will everything fit?
    uint32_t fwidth = width;
    if (width > minwidth) {
        // we didn't fall-back so subtract the characters required for the exponent
        fwidth -= minwidth;
    } else {
        // not enough characters, so go back to default sizing
        fwidth = 0U;
    }
    if ((flags & FLAGS_LEFT) && minwidth) {
        // if we're padding on the right, DON'T pad the floating part
        fwidth = 0U;
    }

    // rescale the float value
    if (expval) {
        value /= conv.F;
    }

    // output the floating part
    const size_t start_idx = idx;
    idx = _ftoa(out, buffer, idx, maxlen, negative ? -value : value, prec, fwidth, flags & ~FLAGS_ADAPT_EXP);

    // output the exponent part
    if (minwidth) {
        // output the exponential symbol
        out((flags & FLAGS_UPPERCASE) ? 'E' : 'e', buffer, idx++, maxlen);
        // output the exponent value
        idx = _ntoa_long(out, buffer, idx, maxlen, (expval < 0) ? -expval : expval, expval < 0, 10, 0, minwidth-1, FLAGS_ZEROPAD | FLAGS_PLUS);
        // might need to right-pad spaces
        if (flags & FLAGS_LEFT) {
        while (idx - start_idx < width) out(' ', buffer, idx++, maxlen);
        }
    }
    return idx;
}
#endif  // PRINTF_SUPPORT_EXPONENTIAL
#endif  // PRINTF_SUPPORT_FLOAT
// internal vsnprintf
// Safety guard for maxlen == 0
static int32_t __ffunc _vsnprintf(out_fct_type out, char* buffer, const size_t maxlen, const char* format, va_list va)
{
  uint32_t flags, width, precision, n;
  size_t idx = 0U;

  if (!buffer) {
    // use null output function
    out = _out_null;
  }

  while (*format)
  {
    // format specifier?  %[flags][width][.precision][length]
    if (*format != '%') {
      // no
      out(*format, buffer, idx++, maxlen);
      format++;
      continue;
    }
    else {
      // yes, evaluate it
      format++;
    }

    // evaluate flags
    flags = 0U;
    do {
      switch (*format) {
        case '0': flags |= FLAGS_ZEROPAD; format++; n = 1U; break;
        case '-': flags |= FLAGS_LEFT;    format++; n = 1U; break;
        case '+': flags |= FLAGS_PLUS;    format++; n = 1U; break;
        case ' ': flags |= FLAGS_SPACE;   format++; n = 1U; break;
        case '#': flags |= FLAGS_HASH;    format++; n = 1U; break;
        default :                                   n = 0U; break;
      }
    } while (n);

    // evaluate width field
    width = 0U;
    if (_is_digit(*format)) {
      width = _atoi(&format);
    }
    else if (*format == '*') {
      const int32_t w = va_arg(va, int32_t);
      if (w < 0) {
        flags |= FLAGS_LEFT;    // reverse padding
        width = (uint32_t)-w;
      }
      else {
        width = (uint32_t)w;
      }
      format++;
    }

    // evaluate precision field
    precision = 0U;
    if (*format == '.') {
      flags |= FLAGS_PRECISION;
      format++;
      if (_is_digit(*format)) {
        precision = _atoi(&format);
      }
      else if (*format == '*') {
        const int32_t prec = (int32_t)va_arg(va, int32_t);
        precision = prec > 0 ? (uint32_t)prec : 0U;
        format++;
      }
    }

    // evaluate length field
    switch (*format) {
      case 'l' :
        flags |= FLAGS_LONG;
        format++;
        if (*format == 'l') {
          flags |= FLAGS_LONG_LONG;
          format++;
        }
        break;
      case 'h' :
        flags |= FLAGS_SHORT;
        format++;
        if (*format == 'h') {
          flags |= FLAGS_CHAR;
          format++;
        }
        break;
#if defined(PRINTF_SUPPORT_PTRDIFF_T)
      case 't' :
        flags |= (sizeof(ptrdiff_t) == sizeof(long) ? FLAGS_LONG : FLAGS_LONG_LONG);
        format++;
        break;
#endif
      case 'j' :
        flags |= (sizeof(intmax_t) == sizeof(long) ? FLAGS_LONG : FLAGS_LONG_LONG);
        format++;
        break;
      case 'z' :
        flags |= (sizeof(size_t) == sizeof(long) ? FLAGS_LONG : FLAGS_LONG_LONG);
        format++;
        break;
      default :
        break;
    }

    // evaluate specifier
    switch (*format) {
      case 'd' :
      case 'i' :
      case 'u' :
      case 'x' :
      case 'X' :
      case 'o' :
      case 'b' : {
        // set the base
        uint32_t base;
        if (*format == 'x' || *format == 'X') {
          base = 16U;
        }
        else if (*format == 'o') {
          base =  8U;
        }
        else if (*format == 'b') {
          base =  2U;
        }
        else {
          base = 10U;
          flags &= ~FLAGS_HASH;   // no hash for dec format
        }
        // uppercase
        if (*format == 'X') {
          flags |= FLAGS_UPPERCASE;
        }

        // no plus or space flag for u, x, X, o, b
        if ((*format != 'i') && (*format != 'd')) {
          flags &= ~(FLAGS_PLUS | FLAGS_SPACE);
        }

        // ignore '0' flag when precision is given
        if (flags & FLAGS_PRECISION) {
          flags &= ~FLAGS_ZEROPAD;
        }

        // convert the integer
        if ((*format == 'i') || (*format == 'd')) {
          // signed
          if (flags & FLAGS_LONG_LONG) {
#if defined(PRINTF_SUPPORT_LONG_LONG)
            const long long value = va_arg(va, long long);
            idx = _ntoa_long_long(out, buffer, idx, maxlen, (unsigned long long)(value > 0 ? value : 0 - value), value < 0, base, precision, width, flags);
#endif
          }
          else if (flags & FLAGS_LONG) {
            const long value = va_arg(va, long);
            idx = _ntoa_long(out, buffer, idx, maxlen, (unsigned long)(value > 0 ? value : 0 - value), value < 0, base, precision, width, flags);
          }
          else {
            const int32_t value = (flags & FLAGS_CHAR) ? (char)va_arg(va, int32_t) : (flags & FLAGS_SHORT) ? (short int)va_arg(va, int32_t) : va_arg(va, int32_t);
            idx = _ntoa_long(out, buffer, idx, maxlen, (uint32_t)(value > 0 ? value : 0 - value), value < 0, base, precision, width, flags);
          }
        }
        else {
          // unsigned
          if (flags & FLAGS_LONG_LONG) {
#if defined(PRINTF_SUPPORT_LONG_LONG)
            idx = _ntoa_long_long(out, buffer, idx, maxlen, va_arg(va, unsigned long long), false, base, precision, width, flags);
#endif
          }
          else if (flags & FLAGS_LONG) {
            idx = _ntoa_long(out, buffer, idx, maxlen, va_arg(va, unsigned long), false, base, precision, width, flags);
          }
          else {
            const uint32_t value = (flags & FLAGS_CHAR) ? (uint8_t)va_arg(va, uint32_t) : (flags & FLAGS_SHORT) ? (unsigned short int)va_arg(va, uint32_t) : va_arg(va, uint32_t);
            idx = _ntoa_long(out, buffer, idx, maxlen, value, false, base, precision, width, flags);
          }
        }
        format++;
        break;
      }
#if defined(PRINTF_SUPPORT_FLOAT)
      case 'f' :
      case 'F' :
        if (*format == 'F') flags |= FLAGS_UPPERCASE;
        idx = _ftoa(out, buffer, idx, maxlen, va_arg(va, double), precision, width, flags);
        format++;
        break;
#if defined(PRINTF_SUPPORT_EXPONENTIAL)
      case 'e':
      case 'E':
      case 'g':
      case 'G':
        if ((*format == 'g')||(*format == 'G')) flags |= FLAGS_ADAPT_EXP;
        if ((*format == 'E')||(*format == 'G')) flags |= FLAGS_UPPERCASE;
        idx = _etoa(out, buffer, idx, maxlen, va_arg(va, double), precision, width, flags);
        format++;
        break;
#endif  // PRINTF_SUPPORT_EXPONENTIAL
#endif  // PRINTF_SUPPORT_FLOAT
      case 'c' : {
        uint32_t l = 1U;
        // pre padding
        if (!(flags & FLAGS_LEFT)) {
          while (l++ < width) {
            out(' ', buffer, idx++, maxlen);
          }
        }
        // char output
        out((char)va_arg(va, int32_t), buffer, idx++, maxlen);
        // post padding
        if (flags & FLAGS_LEFT) {
          while (l++ < width) {
            out(' ', buffer, idx++, maxlen);
          }
        }
        format++;
        break;
      }

      case 's' : {
        const char* p = va_arg(va, char*);
        if (p == nullptr) p = "(null)";   // Hardening: NULL-safe (hit by lwIP debug streams)
        uint32_t l = _strnlen_s(p, precision ? precision : (size_t)-1);
        // pre padding
        if (flags & FLAGS_PRECISION) {
          l = (l < precision ? l : precision);
        }
        if (!(flags & FLAGS_LEFT)) {
          while (l++ < width) {
            out(' ', buffer, idx++, maxlen);
          }
        }
        // string output
        while ((*p != 0) && (!(flags & FLAGS_PRECISION) || precision--)) {
          out(*(p++), buffer, idx++, maxlen);
        }
        // post padding
        if (flags & FLAGS_LEFT) {
          while (l++ < width) {
            out(' ', buffer, idx++, maxlen);
          }
        }
        format++;
        break;
      }

      case 'p' : {
        width = sizeof(void*) * 2U;
        flags |= FLAGS_ZEROPAD | FLAGS_UPPERCASE;
#if defined(PRINTF_SUPPORT_LONG_LONG)
        const bool is_ll = sizeof(uintptr_t) == sizeof(long long);
        if (is_ll) {
          idx = _ntoa_long_long(out, buffer, idx, maxlen, (uintptr_t)va_arg(va, void*), false, 16U, precision, width, flags);
        }
        else {
#endif
          idx = _ntoa_long(out, buffer, idx, maxlen, (unsigned long)((uintptr_t)va_arg(va, void*)), false, 16U, precision, width, flags);
#if defined(PRINTF_SUPPORT_LONG_LONG)
        }
#endif
        format++;
        break;
      }

      case '%' :
        out('%', buffer, idx++, maxlen);
        format++;
        break;

      default :
        /* Proven by fuzzing: when a format string ends in "%0"/
           "%<flag>", spec parsing lands on the NUL -- the old code called
           out(0) then format++ stepping past the terminator, and the outer
           while (*format) read out of bounds (ASAN heap-buffer-overflow,
           kprintf.cpp:605). Fix: do not advance past NUL; the loop condition
           terminates naturally */
        if (*format == 0) break;
        out(*format, buffer, idx++, maxlen);
        format++;
        break;
    }
  }

  // Fix: underflow guard when maxlen == 0
  if (maxlen > 0) {
    // termination
    out((char)0, buffer, idx < maxlen ? idx : maxlen - 1U, maxlen);
  }

  // return written chars without terminating \0
  return (int32_t)idx;
}


///////////////////////////////////////////////////////////////////////////////

// [Optimization]: format outside the lock, write hardware inside the lock,
// greatly reducing lock hold time
int32_t printf_(const char* format, ...) {
    va_list va;
    va_start(va, format);

    char buffer[512]; // local stack buffer; formatting needs no lock
    int32_t ret = _vsnprintf(_out_buffer, buffer, sizeof(buffer), format, va);
    va_end(va);

    // _vsnprintf return value ret may exceed sizeof(buffer); must truncate to avoid out-of-bounds reads
    int32_t write_len = (ret >= (int32_t)sizeof(buffer)) ? (sizeof(buffer) - 1) : ret;

    // 安静模式: 被抑制的行不落串口 (也不进 E9 端口), 跳过整段 flush。
    if (!klog_line_allowed(buffer, write_len)) return ret;

    // Lock only while flushing the buffer to the underlying device to avoid interleaved multi-core output
    ptf_flush(buffer, write_len);

    return ret;
}

int32_t sprintf_(char* buffer, const char* format, ...) {
    va_list va;
    va_start(va, format);
    const int32_t ret = _vsnprintf(_out_buffer, buffer, (size_t)-1, format, va);
    va_end(va);
    return ret;
}


int32_t snprintf_(char* buffer, size_t count, const char* format, ...) {
    va_list va;
    va_start(va, format);
    const int32_t ret = _vsnprintf(_out_buffer, buffer, count, format, va);
    va_end(va);
    return ret;
}


int32_t vprintf_(const char* format, va_list va) {
    char buffer[512];
    int32_t ret = _vsnprintf(_out_buffer, buffer, sizeof(buffer), format, va);

    int32_t write_len = (ret >= (int32_t)sizeof(buffer)) ? (sizeof(buffer) - 1) : ret;

    if (!klog_line_allowed(buffer, write_len)) return ret;

    ptf_flush(buffer, write_len);

    return ret;
}


int32_t vsnprintf_(char* buffer, size_t count, const char* format, va_list va) {
    return _vsnprintf(_out_buffer, buffer, count, format, va);
}


int32_t fctprintf(void (*out)(char character, void* arg), void* arg, const char* format, ...) {
    va_list va;
    va_start(va, format);
    const out_fct_wrap_type out_fct_wrap = { out, arg };
    const int32_t ret = _vsnprintf(_out_fct, (char*)(uintptr_t)&out_fct_wrap, (size_t)-1, format, va);
    va_end(va);
    return ret;
}