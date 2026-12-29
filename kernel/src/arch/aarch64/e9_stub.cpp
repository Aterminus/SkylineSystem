//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
//
// aarch64 bring-up: the x86_64 e9 console backend (flanterm framebuffer) is
// not part of this image. klib/kprintf still reference e9_putc/e9_print/
// e9_printf from the shared print path; these no-op stubs keep the link green.
// The real console goes through Serial::Write -> PL011. Signatures match the
// C++ linkage used by the original e9print.cpp so the mangled symbols line up.

#include <stdint.h>
#include <stdarg.h>

void e9_putc(char)
{
}

void e9_print(const char *)
{
}

void e9_printf(const char *, ...)
{
}
