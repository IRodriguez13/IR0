/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: pl011.c
 * Description: PL011 UART — base from arm64_board (0 = no-op, honest stub).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "pl011.h"
#include "tty_internal.h"

#include <arm64_board.h>
#include <ir0/errno.h>
#include <ir0/io.h>
#include <ir0/irq.h>
#include <ir0/tty.h>

#include <stdint.h>

#define PL011_DR	  0x00UL
#define PL011_FR	  0x18UL
#define PL011_IMSC	  0x38UL
#define PL011_ICR	  0x44UL
#define PL011_FR_RXFE	  (1u << 4)
#define PL011_FR_TXFF	  (1u << 5)
#define PL011_INT_RX	  (1u << 4)	/* receive FIFO at its trigger level */
#define PL011_INT_RT	  (1u << 6)	/* receive timeout: bytes left below it */
#define PL011_INT_ALL	  0x7FFu
#define PL011_RX_BURST	  32
#define PL011_CR_UARTEN	  (1u << 0)
#define PL011_CR_TXE	  (1u << 8)
#define PL011_CR_RXE	  (1u << 9)
#define PL011_LCRH_WLEN_8 (3u << 5)
#define PL011_LCRH_FEN	  (1u << 4)

static uintptr_t g_pl011_base;

static volatile uint32_t *pl011_reg(uintptr_t off)
{
	return (volatile uint32_t *)(g_pl011_base + off);
}

/* PL011 register window (PrimeCell UART: 4 KiB). */
#define PL011_MMIO_SIZE 0x1000UL

static void pl011_init_at(uintptr_t base)
{
	g_pl011_base = base ? (uintptr_t)ioremap(base, PL011_MMIO_SIZE) : 0;
	if (!g_pl011_base)
	{
		return;
	}

	/* Disable while programming; QEMU pre-inits UART but sequence is safe. */
	*pl011_reg(0x30UL) = 0;
	*pl011_reg(0x24UL) = 1;
	*pl011_reg(0x28UL) = 0;
	*pl011_reg(0x2CUL) = PL011_LCRH_WLEN_8 | PL011_LCRH_FEN;
	*pl011_reg(0x30UL) = PL011_CR_UARTEN | PL011_CR_TXE | PL011_CR_RXE;
}

void pl011_init(void)
{
	const struct arm64_board_desc *b = arm64_board_get();
	const struct arm64_board_boot_info *boot = arm64_board_boot_info();
	uintptr_t base = b ? b->uart_mmio : 0x09000000UL;

	if (boot && boot->fdt_valid && boot->console_uart == ARM64_UART_PL011)
		base = (uintptr_t)boot->console_mmio.base;
	pl011_init_at(base);
}

void pl011_putc(char c)
{
	if (!g_pl011_base)
	{
		return;
	}

	while (*pl011_reg(0x18UL) & PL011_FR_TXFF)
	{
		;
	}
	*pl011_reg(0x00UL) = (uint32_t)(uint8_t)c;
}

void pl011_puts(const char *s)
{
	while (s && *s)
	{
		if (*s == '\n')
		{
			pl011_putc('\r');
		}
		pl011_putc(*s++);
	}
}

/*
 * Receive (Linux pl011_rx_chars()): on the receive and receive-timeout
 * interrupts drain the FIFO and hand the bytes to the tty class, which
 * feeds the console line discipline as for the 8250.
 */
static void pl011_irq(uint32_t irq, void *data)
{
	char buf[PL011_RX_BURST];

	(void)irq;
	(void)data;
	/*
	 * Drain the FIFO, and acknowledge only once it is empty: QEMU raises
	 * RX for a byte that arrives (and drops it as bytes are read), never
	 * for bytes still queued, so a byte left behind (the rest of a long
	 * line) would wait for ever. The host's input bounds the loop.
	 */
	for (;;)
	{
		size_t n = 0;

		while (n < sizeof(buf) && !(*pl011_reg(PL011_FR) & PL011_FR_RXFE))
			buf[n++] = (char)(*pl011_reg(PL011_DR) & 0xFFu);
		if (n)
			tty_serial_receive(buf, n);
		if (!(*pl011_reg(PL011_FR) & PL011_FR_RXFE))
			continue;
		*pl011_reg(PL011_ICR) = PL011_INT_RX | PL011_INT_RT;
		/* A byte that came before the acknowledgement raised nothing. */
		if (*pl011_reg(PL011_FR) & PL011_FR_RXFE)
			return;
	}
}

/*
 * Request the console UART's interrupt and unmask receive. The interrupt
 * ID comes from the FDT and only GIC specifiers are read; without one the
 * port stays output only (-ENODEV).
 */
int pl011_irq_init(void)
{
	const struct arm64_board_boot_info *boot = arm64_board_boot_info();
	int rc;

	if (!g_pl011_base || !boot || boot->console_uart != ARM64_UART_PL011 ||
	    boot->console_irq == 0 ||
	    (boot->irq_controller != ARM64_IRQ_CONTROLLER_GIC_V2 &&
	     boot->irq_controller != ARM64_IRQ_CONTROLLER_GIC_V3))
		return -ENODEV;
	rc = irq_request(boot->console_irq, pl011_irq, NULL, "ttyAMA0");
	if (rc != 0)
		return rc;
	/* Drop stale bytes, then interrupt on received data. */
	while (!(*pl011_reg(PL011_FR) & PL011_FR_RXFE))
		(void)*pl011_reg(PL011_DR);
	*pl011_reg(PL011_ICR) = PL011_INT_ALL;
	*pl011_reg(PL011_IMSC) = PL011_INT_RX | PL011_INT_RT;
	return 0;
}

/* The PL011 tty driver: raw bytes, the line discipline already did ONLCR. */
static void pl011_tty_write(const char *buf, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		pl011_putc(buf[i]);
}

struct tty_driver pl011_tty_driver = {
	.name = "ttyAMA",
	.major = 204,
	.minor_start = 64,
	.write = pl011_tty_write,
};
