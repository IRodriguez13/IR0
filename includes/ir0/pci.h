/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — PCI configuration space.
 *
 * Portable callers read a dword of config space through this facade.
 * The PC backend owns the mechanism (today, configuration mechanism #1).
 */

#pragma once

#include <stdint.h>

/*
 * pci_config_read - Read one aligned dword from PCI configuration space.
 * @offset: byte offset; the low two bits are ignored, as the hardware does.
 *
 * Returns the dword. A missing function reads as 0xffffffff.
 */
uint32_t pci_config_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset);

/*
 * pci_config_write - Write one aligned dword of PCI configuration space.
 * @offset: byte offset; the low two bits are ignored.
 */
void pci_config_write(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset,
		      uint32_t value);
