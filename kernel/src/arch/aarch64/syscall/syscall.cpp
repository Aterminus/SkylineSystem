//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#include <klib/kprintf.h>
#include <klib/errno.h>
#include <arch/aarch64/syscall/syscall.h>

#ifdef __aarch64__

long aarch64_svc_dispatch(trap_frame_t *tf) {
    int64_t ret = aarch64_syscall_dispatch(tf);
    tf->x[0] = (uint64_t)ret;
    return (long)ret;
}

__attribute__((weak)) int64_t aarch64_syscall_dispatch(trap_frame_t *tf) {
    kwarnln("[svc] unhandled nr=%lu", tf->x[8]);
    return -ENOSYS;
}

__attribute__((weak)) void aarch64_syscall_init(void) {
    // Bring-up phase: syscall table / hooks are installed by the process/VFS
    // layer once it lands.
}

void aarch64_enter_el0(uint64_t entry_pc, uint64_t user_sp) {
    asm volatile(
        "msr sp_el0, %[sp]\n"
        "msr elr_el1, %[pc]\n"
        "mov x2, #0\n"
        "msr spsr_el1, x2\n"   // EL0t: M[3:0] = 0b0000, DAIF unmasked.
                               // (Alternative 0x3c0 masks D/A/I/F on entry.)
        "eret\n"
        :
        : [sp] "r"(user_sp), [pc] "r"(entry_pc)
        : "x2", "memory");
}

__attribute__((weak)) void aarch64_syscall_selftest(void) {
    trap_frame_t tf;
    for (int i = 0; i < 31; i++) {
        tf.x[i] = 0;
    }
    tf.sp = 0;
    tf.elr_el1 = 0;
    tf.spsr_el1 = 0;
    tf.esr_el1 = 0;
    tf.far_el1 = 0;

    // Synthetic SVC: nr = 1, args x0=0x11, x1=0x22, x2=0x33.
    tf.x[8] = 1;
    tf.x[0] = 0x11;
    tf.x[1] = 0x22;
    tf.x[2] = 0x33;

    aarch64_svc_dispatch(&tf);
    kinfoln("[svc] selftest ok nr=1 ret=%ld", (int64_t)tf.x[0]);
}

#endif // __aarch64__
