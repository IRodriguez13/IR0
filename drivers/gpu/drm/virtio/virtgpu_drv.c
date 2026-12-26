/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: virtgpu_drv.c
 * Description: virtio-gpu 3D device state (Linux virtgpu_kms.c): VIRGL
 * negotiated or not. The virtqueue stays in the Rust driver.
 */

#include <ir0/drm/virtgpu.h>

static int virtgpu_virgl;

void virtgpu_set_virgl(int has_virgl)
{
	virtgpu_virgl = has_virgl ? 1 : 0;
}

int virtgpu_has_virgl(void)
{
	return virtgpu_virgl;
}
