// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * SkyExt4 内部共享声明：拆分后的各实现文件共用。
 */

#ifndef _SKYEXT4_INTERNAL_H_
#define _SKYEXT4_INTERNAL_H_

#include <fs/skyext4_core.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>


/* ---- 常量与 errno（与 skyext4_core.cpp 原先同一份）---- */

/* 标准 errno 数值，和内核 syscall ABI 对齐。 */
#define SK_E_OK        0
#define SK_E_PERM      1
#define SK_E_NOENT     2
#define SK_E_IO        5
#define SK_E_NOMEM     12
#define SK_E_ACCES     13
#define SK_E_EXIST     17
#define SK_E_NOTDIR    20
#define SK_E_ISDIR     21
#define SK_E_INVAL     22
#define SK_E_NOSPC     28
#define SK_E_ROFS      30
#define SK_E_NAMETOOLONG 36
#define SK_E_NOTEMPTY  39
#define SK_E_LOOP      40
#define SK_E_NOTSUP    95

#define SKY_EXT4_MAX_MOUNTS 4
#define SKY_EXT4_PATH_MAX 512
#define SKY_EXT4_NAME_MAX 255

#define EXT4_INCOMPAT_FILETYPE  0x0002u
#define EXT4_INCOMPAT_RECOVER   0x0004u
#define EXT4_INCOMPAT_EXTENTS   0x0040u
#define EXT4_INCOMPAT_64BIT     0x0080u
#define EXT4_INCOMPAT_CSUM_SEED 0x2000u
#define EXT4_RO_COMPAT_SPARSE_SUPER 0x0001u
#define EXT4_RO_COMPAT_LARGE_FILE   0x0002u
#define EXT4_RO_COMPAT_HUGE_FILE    0x0008u
#define EXT4_RO_COMPAT_DIR_NLINK    0x0020u
#define EXT4_RO_COMPAT_EXTRA_ISIZE  0x0040u
#define EXT4_RO_COMPAT_METADATA_CSUM 0x0400u
#define EXT4_EXTENTS_FL         0x00080000u
#define EXT4_INDEX_FL           0x00001000u
#define EXT4_EXTENT_MAGIC       0xF30Au
#define EXT4_COMPAT_HAS_JOURNAL 0x0004u

/* ---- 日志（journal）常量：见 skyext4_journal.cpp ---- */
#define SKY_EXT4_JOURNAL_INO    8u     /* ext4 约定的日志 inode 号 */
#define SKY_EXT4_JOURNAL_BLOCKS 1024u  /* 格式化时日志区总块数（含日志超级块），e2fsck 要求 >= 1024 */
#define SKY_EXT4_JOURNAL_MAGIC  0xC03B3998u  /* jbd2 兼容的头魔数（大端序） */
#define SKY_EXT4_JOURNAL_MAX_TX 120u   /* 单事务最多暂存的元数据块数（<= 日志区容量-2） */

#define S_IFMT   0xF000
#define S_IFDIR  0x4000
#define S_IFREG  0x8000
#define S_IFLNK  0xA000
#define S_ISUID  04000u   /* set-user-ID on execution */
#define S_ISGID  02000u   /* set-group-ID on execution / 目录组继承 */
#define S_ISVTX  01000u   /* 粘滞位：仅属主/目录属主/root 可删改 */

#ifndef O_ACCMODE
#define O_ACCMODE 3
#endif
#ifndef O_RDONLY
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#endif
#ifndef O_CREAT
#define O_CREAT  0100
#define O_EXCL   0200
#define O_TRUNC  01000
#define O_APPEND 02000
#endif

/* ---- 挂载上下文 ---- */

struct SkyExt4Mount {
    bool used;
    bool read_only;
    SkyBlkDev dev;
    char name[64];
    uint8_t sb[1024];
    uint32_t block_size;
    uint64_t blocks_count;
    uint64_t free_blocks_count;
    uint64_t inodes_count;
    uint64_t free_inodes_count;
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    uint32_t inode_size;
    uint32_t first_ino;
    uint32_t first_data_block;
    uint32_t group_count;
    uint32_t desc_size;
    uint32_t incompat;
    uint32_t compat;
    uint32_t ro_compat;
    bool metadata_csum;
    uint32_t csum_seed;
    uint64_t alloc_hint;
    uint64_t gdt_block;
    uint32_t gdt_blocks;
    uint8_t *gdt;
    /* 日志（journal）运行期状态，见 skyext4_journal.cpp。 */
    bool j_enabled;                       /* 卷带日志且日志头合法 */
    uint32_t j_blocks;                    /* 日志区总块数（含日志超级块） */
    uint64_t j_phys[SKY_EXT4_JOURNAL_BLOCKS]; /* 日志逻辑块 -> 物理块 */
    uint32_t j_seq;                       /* 下一事务序号 */
    int j_depth;                          /* 事务嵌套深度（0=事务外） */
    uint32_t j_count;                     /* 当前事务暂存的元数据块数 */
    struct SkyExt4TxEntry {
        uint64_t blk;
        uint8_t *data;
    } j_entries[SKY_EXT4_JOURNAL_MAX_TX];
};

/* ---- 内存中的 inode ---- */

struct SkyInode {
    uint16_t mode;
    uint32_t uid;
    uint32_t gid;
    uint16_t links;
    uint32_t flags;
    uint32_t generation;
    uint64_t size;
    uint64_t blocks512;
    uint64_t atime;
    uint64_t ctime;
    uint64_t mtime;
    uint64_t crtime;
    uint8_t block[60];
};

/* ---- extent 插入分裂记录 ---- */

struct ExtentSplit {
    int active;
    uint32_t logical;
    uint64_t blk;
};

/* ---- 全局状态（定义在 skyext4_io.cpp）---- */

extern SkyExt4Mount g_mounts[SKY_EXT4_MAX_MOUNTS];
extern uint64_t (*g_clock_fn)(void);


/* ---- 内存/字符串桩（skyext4_io.cpp，host 与内核两套实现）---- */

void *sf_alloc(size_t n);
void sf_free(void *p);
void *sf_memcpy(void *d, const void *s, size_t n);
void *sf_memset(void *d, int c, size_t n);
int sf_memcmp(const void *a, const void *b, size_t n);
size_t sf_strlen_local(const char *s);
#define sf_strlen sf_strlen_local
int strcmp_n(const char *a, const char *b);


/* ---- 跨翻译单元函数原型 ---- */

uint64_t ext4_now(void);

uint32_t make_inode_generation(uint32_t ino, uint64_t now);

uint16_t rd16(const uint8_t *p);

uint32_t rd32(const uint8_t *p);

void wr16(uint8_t *p, uint16_t v);

void wr32(uint8_t *p, uint32_t v);

uint32_t align4(uint32_t v);

uint32_t crc32c_update(uint32_t crc, const uint8_t *data, size_t len);

uint32_t inode_csum_seed_raw(uint32_t seed, uint32_t ino, uint32_t gen);

uint32_t inode_csum_seed(SkyExt4Mount *mp, uint32_t ino, uint32_t gen);

uint32_t inode_block_seed(SkyExt4Mount *mp, uint32_t ino, uint32_t gen);

/* 原始块设备读写（U 型参数 write=true 写盘；不经过日志）。 */
int mb_rw(SkyExt4Mount *mp, uint64_t blk, uint32_t count, void *buf,
          bool write);
int mb_read(SkyExt4Mount *mp, uint64_t blk, uint32_t count, void *buf);

int mb_write(SkyExt4Mount *mp, uint64_t blk, uint32_t count,
                    const void *buf);

/* 文件数据块直写：不进入日志，先于元数据事务提交落盘（ordered 语义）。 */
int mb_write_data(SkyExt4Mount *mp, uint64_t blk, uint32_t count,
                  const void *buf);

/* ---- 日志（skyext4_journal.cpp）---- */
/* 写事务守卫：在 public 写操作入口构造，任何 return 路径析构时提交事务。 */
struct SkyExt4TxGuard {
    SkyExt4Mount *mp;
    explicit SkyExt4TxGuard(SkyExt4Mount *m);
    ~SkyExt4TxGuard();
};
void skyext4_journal_begin(SkyExt4Mount *mp);
void skyext4_journal_end(SkyExt4Mount *mp);
int skyext4_journal_stage(SkyExt4Mount *mp, uint64_t blk, const uint8_t *data);
int skyext4_journal_commit_tx(SkyExt4Mount *mp);
int skyext4_journal_load(SkyExt4Mount *mp);
int skyext4_journal_recover(SkyExt4Mount *mp);
void skyext4_journal_cleanup(SkyExt4Mount *mp);
void skyext4_journal_format_sb(uint8_t *blk, uint32_t block_size,
                               uint32_t maxlen, const uint8_t uuid[16]);

int sync_sb(SkyExt4Mount *mp);

int sync_gdt(SkyExt4Mount *mp);

uint8_t *gd_ptr(SkyExt4Mount *mp, uint32_t group);

uint64_t gd_block_bitmap(SkyExt4Mount *mp, uint32_t g);

uint64_t gd_inode_bitmap(SkyExt4Mount *mp, uint32_t g);

uint64_t gd_inode_table(SkyExt4Mount *mp, uint32_t g);

uint32_t gd_free_blocks(SkyExt4Mount *mp, uint32_t g);

void gd_set_free_blocks(SkyExt4Mount *mp, uint32_t g, uint32_t v);

uint32_t gd_free_inodes(SkyExt4Mount *mp, uint32_t g);

void gd_set_free_inodes(SkyExt4Mount *mp, uint32_t g, uint32_t v);

uint32_t gd_used_dirs(SkyExt4Mount *mp, uint32_t g);

void gd_set_used_dirs(SkyExt4Mount *mp, uint32_t g, uint32_t v);

void gd_set_bitmap_csum(SkyExt4Mount *mp, uint32_t g,
                               const uint8_t *bitmap, int inode_bitmap);

int gd_verify_bitmap_csum(SkyExt4Mount *mp, uint32_t g,
                                 int inode_bitmap);

void sb_set_free_blocks(SkyExt4Mount *mp, uint64_t v);

void sb_set_free_inodes(SkyExt4Mount *mp, uint64_t v);

int inode_read(SkyExt4Mount *mp, uint64_t ino, SkyInode *out);

int inode_write(SkyExt4Mount *mp, uint64_t ino, const SkyInode *in,
                       bool full);

uint8_t inode_type_from_mode(uint16_t mode);

int inode_is_dir(const SkyInode *in);

int inode_is_symlink(const SkyInode *in);

uint64_t alloc_block(SkyExt4Mount *mp, uint64_t hint_block);

void free_block(SkyExt4Mount *mp, uint64_t blk);

uint64_t alloc_inode(SkyExt4Mount *mp);

void free_inode(SkyExt4Mount *mp, uint64_t ino);

void extent_root_init(uint8_t root[60]);

void extent_entry_set(uint8_t *p, uint32_t logical, uint64_t phys,
                             uint16_t len);

int map_logical(SkyExt4Mount *mp, uint32_t inode_flags,
                       const uint8_t root[60], uint64_t logical,
                       uint64_t *phys_out, int *unwritten_out,
                       uint32_t block_seed);

int extent_append(SkyExt4Mount *mp, uint8_t root[60], uint32_t logical,
                         uint64_t phys, uint32_t block_seed,
                         uint64_t *meta_added);

int extent_trim_node(SkyExt4Mount *mp, uint8_t *node, uint16_t depth,
                            uint64_t node_blk, int is_root,
                            uint32_t keep_blocks, uint64_t *freed,
                            int *empty_out, uint32_t block_seed);

void free_classic_blocks(SkyExt4Mount *mp, const uint8_t root[60]);

void normalize_mount_name(const char *src, char *dst, size_t cap);

SkyExt4Mount *find_mount_path(const char *path, const char **rel);

SkyExt4Mount *find_mount_name(const char *name);

int read_symlink_inode(SkyExt4Mount *mp, uint32_t ino,
                              const SkyInode *in, char *buf, size_t cap,
                              size_t *out_len);

int resolve_rel(SkyExt4Mount *mp, const char *rel, uint32_t *ino_out,
                       SkyInode *inode_out);

int lookup_nofollow(SkyExt4Mount *mp, const char *path,
                           uint32_t *ino_out, SkyInode *inode_out);

int split_parent_path(SkyExt4Mount *mp, const char *path,
                             char parent_rel[SKY_EXT4_PATH_MAX],
                             char base[SKY_EXT4_NAME_MAX + 1]);

int dir_lookup(SkyExt4Mount *mp, uint32_t dir_ino, const SkyInode *dir,
                      const char *name, size_t name_len, uint32_t *ino_out,
                      uint8_t *type_out);

int dir_add_entry(SkyExt4Mount *mp, uint32_t dir_ino, SkyInode *dir,
                         const char *name, size_t name_len, uint32_t target_ino,
                         uint8_t file_type);

int dir_remove_entry(SkyExt4Mount *mp, uint32_t dir_ino, SkyInode *dir,
                            const char *name, size_t name_len);

int skyext4_dir_mk(const char *path);

void file_fill_from_inode(SkyExt4File *f, SkyExt4Mount *mp,
                                 uint32_t ino, const SkyInode *in, int flags);

int inode_truncate_to(SkyExt4Mount *mp, uint32_t ino, SkyInode *in,
                             uint64_t new_size);

int skyext4_open(SkyExt4File *f, const char *path, int flags);

int skyext4_read(SkyExt4File *f, void *buf, size_t size, size_t *rcnt);

int skyext4_write(SkyExt4File *f, const void *buf, size_t size, size_t *wcnt);

int skyext4_seek(SkyExt4File *f, uint64_t offset, uint32_t whence);

int skyext4_close(SkyExt4File *f);

uint64_t skyext4_fsize(SkyExt4File *f);

int inode_release_data(SkyExt4Mount *mp, uint32_t ino, SkyInode *in);

int dir_is_empty(SkyExt4Mount *mp, uint32_t dir_ino,
                        const SkyInode *dir);

int dir_set_dotdot(SkyExt4Mount *mp, uint32_t dir_ino, SkyInode *dir,
                          uint32_t new_parent);

int dir_contains_ancestor(SkyExt4Mount *mp, uint32_t old_dir_ino,
                                 uint32_t start_parent_ino);

int dir_unlink_orphan(SkyExt4Mount *mp, uint32_t ino, SkyInode *in,
                             int free_dir_always);

int skyext4_stat(const char *path, SkyExt4Stat *out, int follow);

int skyext4_truncate(const char *path, uint64_t size);

int skyext4_unlink(const char *path);

int skyext4_rmdir(const char *path);

int skyext4_link(const char *old_path, const char *new_path);

int skyext4_symlink(const char *target, const char *link_path);

int skyext4_readlink(const char *path, char *buf, size_t size,
                     size_t *out_len);

int skyext4_chmod(const char *path, uint32_t mode);

int skyext4_chown(const char *path, uint32_t uid, uint32_t gid);

int skyext4_utimens(const char *path, uint64_t atime, uint64_t mtime);

void skyext4_set_clock(uint64_t (*clock_fn)(void));

int skyext4_rename(const char *old_path, const char *new_path);

int skyext4_dir_open(SkyExt4Dir *dir, const char *path);

const SkyExt4DirEntry *skyext4_dir_next(SkyExt4Dir *dir);

int skyext4_dir_close(SkyExt4Dir *dir);

int skyext4_mount(SkyBlkDev dev, const char *mount_point, int read_only);

int skyext4_umount(const char *mount_point);

int skyext4_stats(const char *mount_point, SkyExt4Stats *out);

int skyext4_format(SkyBlkDev dev, uint32_t blocks_count);


#endif
