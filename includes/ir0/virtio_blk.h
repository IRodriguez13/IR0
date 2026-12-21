/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — virtio-blk
 *
 * Registers the virtio-mmio block devices as the portable block
 * devices "vda", "vdb", ... by address. The transport probe lives in virtio_mmio.h.
 */

#pragma once

/** Bring the disks up and register them. -ENODEV when none works. */
int virtio_blk_init(void);

/**
 * Read back a pattern written to the last sector through ir0_block_*.
 * Debug boot only. 0 when the bytes match.
 */
int virtio_blk_facade_probe(void);
