/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * File: devfs_bluetooth.c
 * Description: The /dev/bluetooth/hci0 node; its class is in
 *              drivers/bluetooth/.
 */

#include "devfs_internal.h"

#if CONFIG_ENABLE_BLUETOOTH
devfs_node_t dev_bluetooth_hci0 = {
	.entry = { .name = "bluetooth/hci0", .mode = 0660, .device_id = 14 },
	.file_ops = &hci_fops,
};
#endif
