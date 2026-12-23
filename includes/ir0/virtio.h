/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — the virtio bus (drivers/virtio, in Rust).
 *
 * Platform code says where virtio devices are; the bus gives each one to
 * the driver of its type.
 */

#pragma once

#include <stdint.h>

/* Bind every virtio PCI function that has a driver. Returns how many. */
int virtio_pci_probe(void);

/*
 * A virtio-mmio device the platform found (device tree "virtio,mmio"):
 * registers at @base, @size bytes, raising @irq. 0 or a negative errno;
 * -ENODEV for an empty slot or a type without a driver.
 */
int virtio_mmio_add(uint64_t base, uint64_t size, uint32_t irq);

struct device;

/*
 * The virtioN device of a virtio function in /sys, below @parent (its PCI
 * function; NULL for MMIO), which @transport ("virtio-pci") then drives.
 * NULL if it cannot be made.
 */
struct device *virtio_device_register(struct device *parent, uint32_t device_id,
				      uint32_t vendor_id, const char *transport);
