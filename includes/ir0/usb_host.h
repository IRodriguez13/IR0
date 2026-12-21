/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — USB host facade.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

int ir0_usb_host_init(void);
int ir0_usb_host_controller_count(void);
int ir0_usb_host_describe(int idx, char *buf, size_t len);

/* 1 after a device descriptor was read. 0 otherwise. */
int ir0_usb_device_enumerated(void);

/*
 * Linux topology name of the enumerated device, "bus-port" (for example "1-1").
 * Returns the length, or -ENODEV.
 */
int ir0_usb_topology_name(char *buf, size_t count);

/* Linux sysfs text for the enumerated device. -ENODEV when none. */
int ir0_usb_sysfs_id_vendor(char *buf, size_t count);
int ir0_usb_sysfs_id_product(char *buf, size_t count);
int ir0_usb_sysfs_busnum(char *buf, size_t count);
int ir0_usb_sysfs_devnum(char *buf, size_t count);

/* The 18-byte device descriptor. -ENODEV when none. */
int ir0_usb_device_descriptor(uint8_t *buf, size_t len);

/* Register /dev/bus/usb/001/001 when a descriptor was read. */
void ir0_usb_publish_node(void);
