/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: iomap.c
 * Description: I/O ports behind a cookie (Linux lib/iomap.c).
 */

#include <ir0/iomap.h>
#include <asm/io.h>
#include <stddef.h>

/* A cookie is the port plus this: never NULL, never a kernel pointer. */
#define PIO_OFFSET	0x10000UL
#define PIO_PORTS	0x10000UL

static uint16_t cookie_port(const void *addr)
{
	return (uint16_t)((uintptr_t)addr - PIO_OFFSET);
}

void *ioport_map(unsigned long port, unsigned int nr)
{
	if (nr == 0 || port >= PIO_PORTS || nr > PIO_PORTS - port)
		return NULL;
	return (void *)(port + PIO_OFFSET);
}

uint8_t ioread8(const void *addr)
{
	return inb(cookie_port(addr));
}

void iowrite8(uint8_t value, void *addr)
{
	outb(cookie_port(addr), value);
}

void iowrite32(uint32_t value, void *addr)
{
	outl(cookie_port(addr), value);
}

void ioread16_rep(const void *addr, void *buf, unsigned long count)
{
	insw(cookie_port(addr), buf, count);
}

void iowrite16_rep(void *addr, const void *buf, unsigned long count)
{
	outsw(cookie_port(addr), buf, count);
}
