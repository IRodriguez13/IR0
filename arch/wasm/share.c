/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - WebAssembly: host folder
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: share.c
 * Description: The host folder as the 9P2000.L share. The client in
 *              drivers/virtio/virtio_9p.c stays; the transport is the host,
 *              as the disks are, because this machine has no bus.
 */

#include "wasm.h"

#include <ir0/errno.h>
#include <ir0/virtio_9p.h>
#include <stddef.h>
#include <stdint.h>

extern __typeof__(virtio_9p_exchange) __real_virtio_9p_exchange;

int __wrap_virtio_9p_exchange(const uint8_t *in, size_t in_len, uint8_t *out,
			      size_t out_len)
{
	if (!host_share_present())
		return __real_virtio_9p_exchange(in, in_len, out, out_len);
	if (!in || !out || in_len == 0 || out_len == 0)
		return -EINVAL;
	return host_p9_exchange(in, in_len, out, out_len);
}

int wasm_share_init(void)
{
	if (!host_share_present())
		return 0;
	/* A share that does not answer leaves the disk boot going. */
	(void)virtio_9p_start();
	return 0;
}
