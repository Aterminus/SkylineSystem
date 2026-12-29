//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

#include <drivers/uart/pl011.h>

/* PL011 register offsets, relative to the MMIO base. */
#define PL011_DR        0x00u
#define PL011_FR        0x18u
#define PL011_IBRD      0x24u
#define PL011_FBRD      0x28u
#define PL011_LCR_H     0x2Cu
#define PL011_CR        0x30u
#define PL011_IMSC      0x38u
#define PL011_ICR       0x44u

/* FR (flags register) bits. */
#define PL011_FR_BUSY   (1u << 3)
#define PL011_FR_RXFE   (1u << 4)
#define PL011_FR_TXFF   (1u << 5)

/* CR (control register) bits. */
#define PL011_CR_UARTEN (1u << 0)
#define PL011_CR_TXE    (1u << 8)
#define PL011_CR_RXE    (1u << 9)

/* LCR_H: 8-bit word length (0x60) + FIFO enable (0x10) = 0x70. */
#define PL011_LCR_H_8N1_FEN 0x70u

/* Bounded spin ceiling for the TX wait; see pl011_putc(). */
#define PL011_TX_SPIN_LIMIT 200000u

static inline volatile uint32_t *pl011_reg(uint32_t off)
{
    return (volatile uint32_t *)(uintptr_t)(PL011_UART0_BASE + off);
}

static inline uint32_t pl011_read32(uint32_t off)
{
    return *pl011_reg(off);
}

static inline void pl011_write32(uint32_t off, uint32_t v)
{
    *pl011_reg(off) = v;
}

void pl011_init(void)
{
    /* Disable the UART before reprogramming the divisor and line control. */
    pl011_write32(PL011_CR, 0u);
    /* Clear every pending interrupt (bits 0..10). */
    pl011_write32(PL011_ICR, 0x7FFu);

    /* 24 MHz / (16 * 115200) = 13.0208 -> IBRD=13, FBRD=1. */
    pl011_write32(PL011_IBRD, 13u);
    pl011_write32(PL011_FBRD, 1u);
    pl011_write32(PL011_LCR_H, PL011_LCR_H_8N1_FEN);
    /* Polling driver: mask all interrupts. */
    pl011_write32(PL011_IMSC, 0u);

    /* Enable UART, transmitter and receiver. */
    pl011_write32(PL011_CR,
                  PL011_CR_UARTEN | PL011_CR_TXE | PL011_CR_RXE);
}

void pl011_putc(char c)
{
    uint32_t spins = 0;
    while (pl011_read32(PL011_FR) & PL011_FR_TXFF) {
        if (++spins > PL011_TX_SPIN_LIMIT) break;
    }

    if (c == '\n') {
        /* Emit a carriage return first so the line ends at column 0. */
        pl011_write32(PL011_DR, (uint32_t)'\r');
        spins = 0;
        while (pl011_read32(PL011_FR) & PL011_FR_TXFF) {
            if (++spins > PL011_TX_SPIN_LIMIT) break;
        }
    }

    pl011_write32(PL011_DR, (uint32_t)(uint8_t)c);
}

char pl011_getc(void)
{
    while (pl011_read32(PL011_FR) & PL011_FR_RXFE) {
        /* Wait for a byte; RX is the blocking path, no spin ceiling. */
    }
    return (char)(uint8_t)pl011_read32(PL011_DR);
}

int pl011_try_getc(void)
{
    if (pl011_read32(PL011_FR) & PL011_FR_RXFE) return -1;
    return (int)(uint8_t)pl011_read32(PL011_DR);
}

void pl011_write(const char *s, size_t n)
{
    if (s == nullptr) return;
    for (size_t i = 0; i < n; i++) {
        pl011_putc(s[i]);
    }
}
