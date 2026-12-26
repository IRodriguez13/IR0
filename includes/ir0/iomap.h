/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — registers behind I/O ports (Linux <asm-generic/iomap.h>).
 *
 * A driver of a device whose registers are I/O ports maps them once and then
 * reads and writes through the cookie, without the ISA's port instructions.
 * Only platforms with I/O ports have these.
 */

#pragma once

#include <stdint.h>

/* The cookie of the @nr ports from @port on, or NULL when there are none. */
void *ioport_map(unsigned long port, unsigned int nr);

/* @addr is a cookie of ioport_map(), or an offset into its ports. */
uint8_t ioread8(const void *addr);
void iowrite8(uint8_t value, void *addr);
void iowrite32(uint32_t value, void *addr);
/* @count 16-bit words between one port and memory. */
void ioread16_rep(const void *addr, void *buf, unsigned long count);
void iowrite16_rep(void *addr, const void *buf, unsigned long count);
