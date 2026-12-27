//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once
#ifndef _X86_64_SYSCALLN_H_
#define _X86_64_SYSCALLN_H_

#define SYSCALL_FOPEN           0
#define SYSCALL_FWRITE          1
#define SYSCALL_FREAD           2
#define SYSCALL_FCLOSE          3
#define SYSCALL_FLSEEK          4
#define SYSCALL_FSIZE           5

#define SYSCALL_THREAD_LAUNCH   6
#define SYSCALL_GETTID          7
#define SYSCALL_GETPID          8
#define SYSCALL_EXIT            9
#define SYSCALL_PMMAP           10
#define SYSCALL_YIELD           11
#define SYSCALL_LOAD            12
#define SYSCALL_LAUNCH          13

#define SYSCALL_MMAP            14
#define SYSCALL_MUNMAP          15

#define SYSCALL_SYSINFO         16

/* 补全后段编号的命名宏 (原 syscall.cpp 用裸数字 17-26) */
#define SYSCALL_TIME            17
#define SYSCALL_ARCH_PRCTL      18
#define SYSCALL_KILL            19
#define SYSCALL_GETRANDOM       20
#define SYSCALL_DEV_MMAP        21
#define SYSCALL_DBGSOUT         24
#define SYSCALL_DEV_GETINFO     25
#define SYSCALL_DEV_IOCTL       26
#define SYSCALL_MONOTONIC_MS    27   /* 毫秒级单调时钟 */
#define SYSCALL_SLEEP_MS        28   /* 毫秒级真睡眠 */

/* ---- kmod 治理自省槽（固定契约；实现由 Tier0 kmod 子系统提供） ---- */
#define SYSCALL_KMOD_INFO       29   /* 写模块表快照，返回记录数；语义固定 */
#define SYSCALL_KMOD_PROBE      30   /* 诊断探针：返回 MAGIC|impl_generation<<32；
                                        语义固定，实现允许被治理层热替换 */

/* ---- 调试/实验槽（32..63 保留区；不进 0..31 固定契约表） ----
 * 32: sched_ctl. a0=0 GET -> 解析后的进度反馈模式;
 *     a0=1 SET(a1=mode 0..3) -> 新解析模式; 其它 -EINVAL。 */
#define SYSCALL_SCHED_CTL       32
/* 33: eco 编号控制（0 = Skyline 原生调用表，非 0 为模块注册的外部生态行）。
 *     a0=0 GET -> 当前进程 eco；a0=1 SET(a1=eco) -> 0 / -errno；
 *     a0=2 QUERY(a1=eco) -> 1/0（该 eco 是否可用）。 */
#define SYSCALL_ECO             33
/* 34: vperm 虚拟权限管理槽。a0: 0 GET / 1 QUERY / 2 DROP / 3 SET /
 *     4 AUDIT / 5 AUDIT_COUNTERS；操作码语义见 kmod/kmod_perm.h。 */
#define SYSCALL_VPERM           34

/* ---- 身份/凭据/用户组/登录会话/文件属主权限（固定槽 35..59） ----
 * 35..38  getuid/geteuid/getgid/getegid -> uid/gid
 * 39..40  setuid/setgid(uid|gid) -> 0 / -errno
 * 41..42  setreuid/setregid(ruid,euid | rgid,egid)  (-1 = 不变)
 * 43..44  setresuid/getresuid(r,e,s ptr)
 * 45..46  setresgid/getresgid(r,e,s ptr)
 * 47..48  setfsuid/setfsgid(uid|gid) -> 旧 fsuid/fsgid
 * 49..50  getgroups(size,list) / setgroups(size,list)
 * 51      umask(mask) -> 旧 umask
 * 52      stat(path, sky_stat_t *out) -> 0 / -errno
 * 53      chmod(path, mode) -> 0 / -errno
 * 54      chown(path, uid, gid)  (uint32 -1 = 不变)
 * 55      login(name, pass) -> session id / -errno（设置当前进程凭据）
 * 56      logout(session_id) -> 0 / -errno
 * 57      userdb_lookup(name_or_null, uid, out, cap) -> 0 / -errno
 * 58      session_info(index, out, cap) -> 0 / -errno
 * 59      access(path, mode) -> 0 / -errno
 */
#define SYSCALL_GETUID          35
#define SYSCALL_GETEUID         36
#define SYSCALL_GETGID          37
#define SYSCALL_GETEGID         38
#define SYSCALL_SETUID          39
#define SYSCALL_SETGID          40
#define SYSCALL_SETREUID        41
#define SYSCALL_SETREGID        42
#define SYSCALL_SETRESUID       43
#define SYSCALL_GETRESUID       44
#define SYSCALL_SETRESGID       45
#define SYSCALL_GETRESGID       46
#define SYSCALL_SETFSUID        47
#define SYSCALL_SETFSGID        48
#define SYSCALL_GETGROUPS       49
#define SYSCALL_SETGROUPS       50
#define SYSCALL_UMASK           51
#define SYSCALL_STAT            52
#define SYSCALL_CHMOD           53
#define SYSCALL_CHOWN           54
#define SYSCALL_LOGIN           55
#define SYSCALL_LOGOUT          56
#define SYSCALL_USERDB_LOOKUP   57
#define SYSCALL_SESSION_INFO    58
#define SYSCALL_ACCESS          59

#endif