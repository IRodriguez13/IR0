/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: PCI configuration space
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: pci.c
 * Description: A process has no PCI bus (User Mode Linux has none either):
 *              every function reads as missing and writes are lost.
 */

#include <ir0/pci.h>

#define PCI_NO_FUNCTION 0xffffffffU

uint32_t pci_config_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset)
{
	(void)bus;
	(void)slot;
	(void)func;
	(void)offset;
	return PCI_NO_FUNCTION;
}

void pci_config_write(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset,
		      uint32_t value)
{
	(void)bus;
	(void)slot;
	(void)func;
	(void)offset;
	(void)value;
}
