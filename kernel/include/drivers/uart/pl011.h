//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once
#ifndef _AARCH64_PL011_UART_H_
#define _AARCH64_PL011_UART_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * QEMU virt machine PL011 (ARM PrimeCell UART) UART0 MMIO base.
 * Input clock 24 MHz, console 115200 8N1.
 */
#define PL011_UART0_BASE 0x09000000u

/*
 * Initialize the PL011 UART: baud rate 115200 (IBRD=13, FBRD=1),
 * 8N1 with the receive/transmit FIFO enabled, TX/RX enabled, pending
 * interrupts cleared, interrupts masked (this is a polling driver).
 *
 * The output routines below work before this call as well: they touch
 * the device registers directly. The call only reprograms baud/line
 * control and enables the UART.
 */
void pl011_init(void);

/*
 * Block until the TX FIFO has room, then output one byte.
 * '\n' is expanded to "\r\n" so line endings render correctly on the
 * serial console. The wait is bounded: if the device never reports
 * space, the function bails out instead of hanging the kernel.
 */
void pl011_putc(char c);

/* Block until a byte arrives, then return it (0..255 as unsigned char). */
char pl011_getc(void);

/*
 * Non-blocking read. Returns 0..255 when a byte is available,
 * -1 otherwise.
 */
int pl011_try_getc(void);

/* Write n bytes from s. A null s is a no-op. */
void pl011_write(const char *s, size_t n);

#ifdef __cplusplus
}
#endif

#endif
