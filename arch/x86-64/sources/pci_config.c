/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — PCI configuration mechanism #1 (ports 0xCF8 / 0xCFC).
 */

#include <ir0/pci.h>
#include <asm/io.h>
#include <stdint.h>

#define PCI_CONFIG_ADDRESS 0xCF8
#define PCI_CONFIG_DATA    0xCFC
#define PCI_ENABLE_BIT     0x80000000u

uint32_t pci_config_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset)
{
	uint32_t address = PCI_ENABLE_BIT |
			   ((uint32_t)bus << 16) |
			   ((uint32_t)slot << 11) |
			   ((uint32_t)func << 8) |
			   ((uint32_t)offset & 0xfcu);

	outl(PCI_CONFIG_ADDRESS, address);
	return inl(PCI_CONFIG_DATA);
}

void pci_config_write(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset,
		      uint32_t value)
{
	uint32_t address = PCI_ENABLE_BIT |
			   ((uint32_t)bus << 16) |
			   ((uint32_t)slot << 11) |
			   ((uint32_t)func << 8) |
			   ((uint32_t)offset & 0xfcu);

	outl(PCI_CONFIG_ADDRESS, address);
	outl(PCI_CONFIG_DATA, value);
}
