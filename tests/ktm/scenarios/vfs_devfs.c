/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: vfs_devfs.c
 * Description: KTM scenario — devfs null node open/close lifecycle.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ktm_internal.h>
#include <ir0/devfs.h>
#include <ir0/file.h>
#include "scenarios.h"

static int scenario_vfs_devfs_run(ktm_context_t *ctx)
{
	ktm_system_snapshot_t before;
	ktm_system_snapshot_t after;
	devfs_node_t *node;
	struct file *f;

	(void)ctx;
	KTM_REQUIRE(ktm_snapshot_take(&before) == 0);

	KTM_CHECKPOINT(KTM_CP_VFS_MOUNT);
	node = devfs_find_node("/dev/null");
	KTM_REQUIRE(node != NULL);
	KTM_REQUIRE(devfs_file_open("/dev/null", node, 0, &f) == 0);
	fput(f);
	KTM_CHECKPOINT(KTM_CP_VFS_UMOUNT);

	KTM_REQUIRE(ktm_snapshot_take(&after) == 0);
	KTM_ASSERT_NO_PROCESS_LEAK(&before, &after);
	KTM_ASSERT_NO_FRAME_LEAK(&before, &after);
	return KTM_OK;
}

static const ktm_scenario_t scenario_vfs_devfs = {
	.name = "vfs.devfs",
	.flags = 0,
	.setup = NULL,
	.run = scenario_vfs_devfs_run,
	.teardown = NULL,
};

void ktm_scenario_register_vfs_devfs(void)
{
	(void)ktm_scenario_register(&scenario_vfs_devfs);
}
