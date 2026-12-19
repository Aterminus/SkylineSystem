// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once
#ifndef _FILE_CACHE_H_
#define _FILE_CACHE_H_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <klib/algorithm/art.h>
#include <klib/klib.h>
#include <kmod/contracts/fc_nn.h>

#ifdef __cplusplus
extern "C" {
#endif

#pragma region Constants & Macros

#define FC_MAX_CPUS              128
#define FC_ERR_NO_MEMORY         -2
#define FC_ERR_FLUSHING          -3

#define FC_INLINE_DATA_SIZE      64
#define FC_TINY_FILE_THRESHOLD   4096
#define FC_FSYNC_BATCH_SIZE      256

/* FC-NN v1: 到达间隔低于这个 tick 数才算"密集" —— 用来累计 burst_ewma。
   PIT tick 是毫秒级, 4 tick = 4ms; 量化交易的行情突发远低于此, 普通交互
   文件读写远高于此。 */
#define FC_NN_BURST_IAT_TICK     4u
/* 条目的 nn_cls 超过这个 tick 数就算过期, 需要重算 (限流: 扫描里遇到新鲜
   条目直接跳过推理)。 */
#define FC_NN_STALE_TICK         500u
/* 预算头滞回: 连续 N 个周期给出同一方向的档位变化才真的改 soft_limit。 */
#define FC_NN_SIZE_HYST          2u

#pragma endregion

#pragma region Data Structures

typedef enum {
    FC_STATE_CACHED           = 0,
    FC_STATE_EVICTING         = 1,
    FC_STATE_INVALID          = 2,
    FC_STATE_WRITEBACK_FAILED = 3,
    FC_STATE_FLUSHING         = 4
} fc_state_t;

typedef struct fc_oscillate {
    uint64_t freq;          
    uint64_t io_len;        
    uint64_t osc_count;     
    uint64_t file_size;     
    uint64_t file_id;       
} fc_oscillate_t;

typedef struct file_cache_entry {
    uint8_t            *key;
    uint32_t            key_len;
    void               *data;
    size_t              data_len;
    uint32_t            crc32;          

    uint64_t            access_freq;
    uint64_t            total_io_len;
    uint64_t            last_access_tick;
    uint64_t            create_tick;
    uint64_t            file_size;     
    uint64_t            osc_count;     
    uint64_t            file_id;       

    fc_state_t          state;
    uint32_t            pin_count;
    uint32_t            cpu_id;
    bool                is_dirty;
    bool                pending_reclaim;
    uint8_t             writeback_retries;

    /* ---- FC-NN v1 (kernel/include/kmod/contracts/fc_nn.h) ----
       频率头的输入统计 + 上次输出。全部是"顺手维护"的计数器: get/record_io
       每次访问只多几条整数运算, 推理本身被 FC_NN_STALE_TICK 限流在扫描路径
       上, 不进 get 的热路径。 */
    uint32_t            nn_cls;        /* 频率头输出 0..7 (FCN_CLS_*) */
    uint32_t            nn_tick;       /* 上次推理时的 s->clock */
    uint64_t            nn_pred_freq;  /* 上次推理时的 access_freq (在线对账基线) */
    uint32_t            iat_ewma;      /* 到达间隔 EWMA (tick) */
    uint32_t            burst_ewma;    /* 连续密集访问计数 (非密集时折半) */
    uint32_t            last_iat;      /* 上次访问的 s->clock */
    int8_t              nn_hist[FCN_HIST_SLOT][FCN_HIST_DIM];

    struct file_cache_entry *lru_prev;
    struct file_cache_entry *lru_next;

    uint8_t             inline_data[0];
} file_cache_entry_t;

typedef struct file_cache_cpu {
    art_tree             index;          
    art_tree             oscillate_tree; 
    
    spinlock_t           lock;
    uint32_t             cpu_id;         

    file_cache_entry_t  *lru_head;
    file_cache_entry_t  *lru_tail;
    file_cache_entry_t  *decay_cursor;      

    uint64_t total_cache_io;        
    uint64_t total_cache_freq;      
    uint64_t total_oscillations;    
    uint64_t max_file_size;         
    
    uint64_t total_cache_bytes;   
    uint64_t dirty_cache_bytes;
    uint64_t smoothed_cache_bytes; 
    uint64_t tiny_cache_bytes;      
    
    uint64_t soft_limit;
    uint64_t hard_limit;
    
    uint64_t avg_io_cache;
    uint64_t avg_freq_cache;
    uint64_t avg_osc_cache;
    
    uint32_t total_entries;       
    uint32_t evict_scan_window;
    int32_t  evict_hit_count;
    uint32_t evict_miss_count;
    uint32_t evict_hit_threshold;
    
    uint64_t hits;
    uint64_t misses;
    uint64_t evictions;
    uint64_t migrations_in;
    uint64_t migrations_out;
    uint64_t readahead_evictions; 

    uint64_t clock;
    uint64_t last_decay_tick;

    uint32_t io_congestion;
    uint64_t total_writeback_failures;

    /* ---- FC-NN v1 ---- */
    uint64_t nn_cls_bytes[FCN_CLASS_N];  /* 每档当前占用字节 (配额分配的账本) */
    uint64_t nn_prev_hits;               /* 上一周期 hits (窗口增量用) */
    uint64_t nn_prev_misses;
    uint64_t nn_prev_evictions;
    uint32_t nn_prev_hit_q10;            /* 上一周期命中率, Q10 */
    uint32_t nn_prev_free_q10;           /* 上一周期空闲内存占比, Q10 */
    uint32_t nn_size_cls;                /* 当前预算档 0..7 */
    uint32_t nn_size_streak;             /* 滞回计数 */
    int32_t  nn_size_dir;                /* 滞回方向 (+1 涨 / -1 缩 / 0 无) */
    uint64_t nn_base_soft;               /* set_limits 给的基准预算 (乘数 x1.0) */
    uint64_t nn_min_soft;                /* 预算下限 (硬钳, NN 永远压不到这下面) */
    uint64_t nn_max_soft;                /* 预算上限 (硬钳, NN 永远涨不到这上面) */
    uint32_t nn_enabled;                 /* 0 = 自检失败/未启用, 走旧启发式 */
    uint32_t nn_epoch;                   /* 已跑的预算头周期数 */
    uint32_t nn_infer_cnt;               /* 频率头推理次数 (诊断) */
    uint32_t nn_esc_cnt;                 /* 其中升级到 Full 的次数 (诊断) */
    int16_t  nn_freq_bias[FCN_CLASS_N];  /* 频率头 logits 在线偏置 (每核独立学) */
    int16_t  nn_size_bias[FCN_CLASS_N];  /* 预算头 logits 在线偏置 */
    uint32_t nn_fb_seen;                 /* 频率头在线对账样本数 */
    uint32_t nn_fb_hit;                  /* 其中 pred == truth 的样本数 */
    uint64_t nn_prev_epoch_evictions;    /* 上周期末的 evictions (预算头对账用) */

    /* 回调签名补 file_id —— 写回必须经原始 filedesc
       直写 (消除路径重开 + O_TRUNC 截断同名新文件的风险) */
    int32_t (*writeback_cb)(uint64_t file_id, const uint8_t *key, uint32_t key_len, void *data, size_t data_len);
} file_cache_cpu_t;

#pragma endregion

#pragma region Public API

int32_t file_cache_fsync(file_cache_cpu_t *s, uint64_t file_id);

void    file_cache_cpu_init(file_cache_cpu_t *s, uint32_t cpu_id, 
                            int32_t (*writeback_cb)(uint64_t, const uint8_t*, uint32_t, void*, size_t));
void    file_cache_cpu_destroy(file_cache_cpu_t *s); 

void    file_cache_set_limits(file_cache_cpu_t *s, uint64_t soft_limit, uint64_t hard_limit);

/* FC-NN v1 自检：用 fc_nn_weights.h 里的 golden 向量逐位核对推理核。
   返回 0 = 一致 (NN 路径启用); 非 0 = 不一致 (调用方必须把 nn_enabled 清 0,
   整条 NN 路径关掉退回旧启发式, 绝不带病上线)。 */
int32_t fc_nn_selftest(void);
/* 诊断打印: 预算档位 / 各频率档占用 / 升级率。 */
void    file_cache_nn_report(file_cache_cpu_t *s);

void*   file_cache_get(file_cache_cpu_t *s, const uint8_t *key, uint32_t key_len,
                       size_t io_len, size_t *out_len, file_cache_entry_t **out_entry);
void    file_cache_put(file_cache_cpu_t *s, file_cache_entry_t *e);

int32_t file_cache_record_io(file_cache_cpu_t *s, const uint8_t *key, uint32_t key_len,
                             size_t io_len, void *data_if_promote, uint64_t file_size, uint64_t file_id);

int32_t file_cache_promote(file_cache_cpu_t *s, const uint8_t *key, uint32_t key_len,
                           void *data, size_t data_len, bool is_dirty, uint64_t file_size, uint64_t file_id);

int32_t file_cache_readahead(file_cache_cpu_t *s, const uint8_t *key, uint32_t key_len,
                             void *data, size_t data_len, uint64_t file_size, uint64_t file_id);

int32_t file_cache_invalidate(file_cache_cpu_t *s, const uint8_t *key, uint32_t key_len);

/* ---- 块级缓存 API (fc-block-cache-design.md Step 1, ) ----
   键 = (file_id, block#) 16 字节; 与 path 版并存, 语义相同 (本阶段
   仍为整条目语义, 键构造先行 —— 后续 Step 2/3 由 fops 逐块调用后
   自然获得块粒度)

   ⚠ 入缓存的块数据必须**从块首开始**: 命中路径以 (块号) 取块、再按调用
   方的 `块内偏移` 直接索引 data[from .. from+len)。若把"块内偏移 2644 处
   读到的 54 字节"当成一个块 promote, 同一块内其它偏移的合法读就会命中并
   拿到错位数据 —— 表现为文件内容随机损坏。见 fops.cpp 的 promote 循环。 */
void*   file_cache_get_block(file_cache_cpu_t *s, uint64_t file_id, uint64_t block,
                             size_t io_len, size_t *out_len, file_cache_entry_t **out_entry);
int32_t file_cache_promote_block(file_cache_cpu_t *s, uint64_t file_id, uint64_t block,
                                 void *data, size_t data_len, bool is_dirty,
                                 uint64_t file_size);
void    file_cache_invalidate_block(file_cache_cpu_t *s, uint64_t file_id, uint64_t block);
void    file_cache_invalidate_file(file_cache_cpu_t *s, uint64_t file_id,
                                   uint64_t file_size);

/* 块缓存的 file_id 分配器。fops 用它替代 `FD->filedesc` 指针: 指针在
   fclose 之后会被下一次 open 的 kmalloc 复用, 于是两个不同文件共用同一批
   (file_id, block#) 键 —— 读新文件会静默返回旧文件的数据。 */
uint64_t fc_next_file_uid(void);

void    file_cache_check_load(file_cache_cpu_t *s, uint32_t load_factor);
void    file_cache_idle_handler(file_cache_cpu_t *s);
void    file_cache_tick(file_cache_cpu_t *s);
/* 进程上下文调用：到点才做 LRU 频率衰减/ART 震荡表清理。IRQ 的 tick
   只做无锁计数，不在中断里持 s->lock（否则会与 idle 上下文自死锁）。 */
void    file_cache_maybe_decay(file_cache_cpu_t *s);
/* Tier0 跳板：fc.cpp/fc_idle.cpp 在 kernel.fs.vfs.ko。 */
void    file_cache_tick_hook(file_cache_cpu_t *s);
int32_t file_cache_fsync_hook(file_cache_cpu_t *s, uint64_t file_id);
void    file_cache_idle_handler_hook(file_cache_cpu_t *s);
void    file_cache_cpu_init_hook(file_cache_cpu_t *s, uint32_t cpu_id,
                                 int32_t (*writeback_cb)(uint64_t, const uint8_t *, uint32_t, void *, size_t));
void    file_cache_set_limits_hook(file_cache_cpu_t *s, uint64_t soft_limit, uint64_t hard_limit);

#pragma endregion

#ifdef __cplusplus
}
#endif

#endif /* _FILE_CACHE_H_ */