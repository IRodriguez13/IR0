/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: virtgpu_internal.h
 * Description: virtio-gpu capset table shared by the device state and the
 * DRM ioctls. Not a public facade.
 */

#pragma once

#include <stdint.h>

int virtgpu_capset_lookup(uint32_t id, uint32_t version, uint32_t *max_size);
const void *virtgpu_capset_cached(int idx, uint32_t version, uint32_t *size);
int virtgpu_capset_store(int idx, uint32_t version, const void *blob, uint32_t size);
