/* SPDX-License-Identifier: GPL-3.0-only */
/* What rust_drivers.c and its simulated xHCI share. */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Where the controller sits on bus 0. */
#define USB_PCI_SLOT 3
#define USB_IRQ 10

/* The controller looks at its registers: whenever the driver asks the time. */
void usb_step(void);
uint32_t usb_pci_config(uint8_t off);
/* NULL: not an address of it. */
void *usb_ioremap(uintptr_t phys, size_t size);
int usb_irq_request(void (*fn)(uint32_t, void *), void *data);
int rust_usb_test(void);

/* The driver frees @len bytes at @block. */
void usb_freed(const void *block, size_t len);

/* Blocks of kernel memory in use (rust_drivers.c). */
long rust_test_blocks(void);
/*
 * Allocation number @after from now on fails, once; negative: none. Returns
 * whether the one before has failed.
 */
bool rust_test_fail_alloc(long after);
void rust_test_phys_offset(uintptr_t offset);
