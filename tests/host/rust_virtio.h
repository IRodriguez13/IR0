/* SPDX-License-Identifier: GPL-3.0-only */
/* What rust_drivers.c and its simulated virtio-blk disk share. */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* Where the disk sits on bus 0. */
#define VIRTIO_PCI_SLOT 5
#define VIRTIO_IRQ 12

uint32_t virtio_pci_config(uint8_t off);
void virtio_pci_write(uint8_t off, uint32_t value);
/* NULL: not an address of it. */
void *virtio_ioremap(uintptr_t phys, size_t size);
int virtio_irq_request(void (*fn)(uint32_t, void *), void *data);
int rust_virtio_test(void);
void virtio_step(void);
