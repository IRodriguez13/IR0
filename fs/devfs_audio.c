/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: devfs_audio.c
 * Description: The /dev/audio node of the sound class.
 */

#include "devfs_internal.h"
#include <ir0/audio.h>

devfs_node_t dev_audio = {
	.entry = { .name = "audio", .mode = 0660, .device_id = 6 },
	.file_ops = &audio_fops,
};
