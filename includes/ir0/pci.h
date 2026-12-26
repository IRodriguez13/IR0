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

/*
 * pci_intx - Let a function raise its INTx line, or not (Linux pci_intx()).
 * A driver that polls turns it off: the line may be another card's too, and
 * nobody would lower what this one raises.
 */
void pci_intx(uint8_t bus, uint8_t slot, uint8_t func, int enable);

struct device;

/*
 * Scan every bus once, before the drivers start: each function gets its
 * device in /sys/bus/pci/devices, with its BARs sized (drivers/pci/probe.c).
 */
int pci_init(void);
/* The device of function @bus:@slot.@func in /sys; NULL if the scan saw none. */
struct device *pci_get_device(uint8_t bus, uint8_t slot, uint8_t func);
/*
 * pci_get_class - Linux pci_get_class(): the function after @from (NULL: the
 * first) whose 24-bit class code is @class, its location in *@bus, *@slot
 * and *@func; NULL when there is no other.
 */
struct device *pci_get_class(uint32_t class, struct device *from, uint8_t *bus,
			     uint8_t *slot, uint8_t *func);
