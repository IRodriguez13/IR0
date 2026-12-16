/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * File: devfs_block.c
 * Description: The /dev/hd* nodes: disks present and their partitions.
 */

#include "devfs_internal.h"

static struct bdev_node disk_ctx_whole_slots[MAX_DISKS];
static devfs_node_t disk_node_whole_slots[MAX_DISKS];

#define DEV_PART_MAX_NODES 148
static struct bdev_node disk_part_ctx[DEV_PART_MAX_NODES];
static devfs_node_t disk_part_nodes[DEV_PART_MAX_NODES];

static unsigned disk_part_ctx_used;

static const char *const disk_whole_name[MAX_DISKS] = { "hda", "hdb", "hdc", "hdd" };

void devfs_register_disk_topology(void)
{
    uint32_t next_dyn_dev = DEVFS_DISK_BASE_ID + (uint32_t)MAX_DISKS;

    disk_part_ctx_used = 0;
    memset(disk_part_ctx, 0, sizeof(disk_part_ctx));
    memset(disk_part_nodes, 0, sizeof(disk_part_nodes));

    /*
     * Present whole-disk nodes only (/dev/hda …) — stable IDs remain 20..23.
     */
    for (unsigned d = 0; d < (unsigned)MAX_DISKS; d++)
    {
        const char *dn = ir0_block_legacy_name((uint8_t)d);
        dev_t dev = dn ? ir0_block_lookup_by_name(dn) : 0;

        if (!ir0_block_is_present(dev))
            continue;

        memset(&disk_ctx_whole_slots[d], 0, sizeof(disk_ctx_whole_slots[d]));
        disk_ctx_whole_slots[d].disk_id = (uint8_t)d;
        disk_ctx_whole_slots[d].is_whole = 1;
        memset(&disk_node_whole_slots[d], 0, sizeof(disk_node_whole_slots[d]));
        disk_node_whole_slots[d].entry.name = disk_whole_name[d];
        disk_node_whole_slots[d].entry.mode = S_IFBLK | 0660;
        disk_node_whole_slots[d].entry.rdev = ir0_block_legacy_rdev((uint8_t)d, 0);
        disk_node_whole_slots[d].entry.device_id = (uint32_t)(DEVFS_DISK_BASE_ID + d);
        disk_node_whole_slots[d].entry.driver_data = &disk_ctx_whole_slots[d];
        disk_node_whole_slots[d].file_ops = &bdev_fops;
        devfs_register_node(&disk_node_whole_slots[d]);

        int pc = get_partition_count((uint8_t)d);
        if (pc <= 0)
            continue;

        for (unsigned ord = 0; ord < (unsigned)pc; ord++)
        {
            partition_info_t pi;
            if (partition_nth_on_disk((uint8_t)d, ord, &pi) != 0)
                break;
            if (disk_part_ctx_used >= DEV_PART_MAX_NODES)
                return;

            char *nm = kmalloc(28);
            if (!nm)
                break;
            snprintf(nm, 28u, "hd%c%u",
                     'a' + (int)d, (int)(pi.partition_number + 1u));

            unsigned ix = disk_part_ctx_used;
            memset(&disk_part_ctx[ix], 0, sizeof(disk_part_ctx[ix]));
            disk_part_ctx[ix].disk_id = (uint8_t)d;
            disk_part_ctx[ix].is_whole = 0;
            disk_part_ctx[ix].partition_number = pi.partition_number;

            memset(&disk_part_nodes[ix], 0, sizeof(disk_part_nodes[ix]));
            disk_part_nodes[ix].entry.name = nm;
            disk_part_nodes[ix].entry.mode = S_IFBLK | 0660;
            disk_part_nodes[ix].entry.rdev =
                ir0_block_legacy_rdev((uint8_t)d,
                                      pi.partition_number + 1u);
            disk_part_nodes[ix].entry.device_id = next_dyn_dev++;
            disk_part_nodes[ix].entry.driver_data = &disk_part_ctx[ix];
            disk_part_nodes[ix].file_ops = &bdev_fops;
            devfs_register_node(&disk_part_nodes[ix]);
            disk_part_ctx_used++;
        }
    }
}
