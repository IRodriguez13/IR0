/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: devfs_char.c
 * Description: null, zero, full, random, urandom and kmsg device nodes
 */

#include "devfs_internal.h"
#include <ir0/memdev.h>
#include <ir0/printk.h>
#include <ir0/random.h>

devfs_node_t dev_null = {
	.entry = { .name = "null", .mode = 0666, .device_id = 1,
		   .rdev = IR0_MKDEV(1, 3) },
	.file_ops = &null_fops,
};

devfs_node_t dev_zero = {
	.entry = { .name = "zero", .mode = 0666, .device_id = 2,
		   .rdev = IR0_MKDEV(1, 5) },
	.file_ops = &zero_fops,
};

devfs_node_t dev_full = {
	.entry = { .name = "full", .mode = 0666, .device_id = 12,
		   .rdev = IR0_MKDEV(1, 7) },
	.file_ops = &full_fops,
};

devfs_node_t dev_random = {
	.entry = { .name = "random", .mode = 0666, .device_id = 10,
		   .rdev = IR0_MKDEV(1, 8) },
	.file_ops = &random_fops,
};

devfs_node_t dev_urandom = {
	.entry = { .name = "urandom", .mode = 0666, .device_id = 11,
		   .rdev = IR0_MKDEV(1, 9) },
	.file_ops = &random_fops,
};

devfs_node_t dev_kmsg = {
	.entry = { .name = "kmsg", .mode = 0644, .device_id = 5,
		   .rdev = IR0_MKDEV(1, 11) },
	.file_ops = &kmsg_fops,
};
