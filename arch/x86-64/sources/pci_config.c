/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — PCI configuration mechanism #1 (ports 0xCF8 / 0xCFC).
 */

#include <ir0/pci.h>
#include <asm/io.h>
#include <ir0/spinlock.h>
#include <stdint.h>

#define PCI_CONFIG_ADDRESS 0xCF8
#define PCI_CONFIG_DATA    0xCFC
#define PCI_ENABLE_BIT     0x80000000u

/*
 * The address and data ports are one pair for every CPU: each access
 * holds them, as Linux's pci_config_lock does for type 1 accesses.
 */
static ir0_spinlock_t pci_config_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

uint32_t pci_config_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset)
{
	uint32_t address = PCI_ENABLE_BIT |
			   ((uint32_t)bus << 16) |
			   ((uint32_t)slot << 11) |
			   ((uint32_t)func << 8) |
			   ((uint32_t)offset & 0xfcu);

	unsigned long flags = ir0_spin_lock_irqsave(&pci_config_lock);
	uint32_t value;

	outl(PCI_CONFIG_ADDRESS, address);
	value = inl(PCI_CONFIG_DATA);
	ir0_spin_unlock_irqrestore(&pci_config_lock, flags);
	return value;
}

void pci_config_write(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset,
		      uint32_t value)
{
	uint32_t address = PCI_ENABLE_BIT |
			   ((uint32_t)bus << 16) |
			   ((uint32_t)slot << 11) |
			   ((uint32_t)func << 8) |
			   ((uint32_t)offset & 0xfcu);

	unsigned long flags = ir0_spin_lock_irqsave(&pci_config_lock);

	outl(PCI_CONFIG_ADDRESS, address);
	outl(PCI_CONFIG_DATA, value);
	ir0_spin_unlock_irqrestore(&pci_config_lock, flags);
}
