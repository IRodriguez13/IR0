/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: test_path_chroot.c
 * Description: Host test — chroot root apply, parent of a long name
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "test_harness_ir0.h"
#include <ir0/path.h>

void test_path_chroot(void)
{
	char out[256];
	int rc;

	TEST_BEGIN("path_chroot_apply_identity_root");
	rc = ir0_path_apply_root("/", "/etc/passwd", out, sizeof(out));
	ASSERT_EQ(rc, 0);
	ASSERT_STR_EQ(out, "/etc/passwd");
	rc = ir0_path_apply_root(NULL, "/tmp", out, sizeof(out));
	ASSERT_EQ(rc, 0);
	ASSERT_STR_EQ(out, "/tmp");
	TEST_END();

	TEST_BEGIN("path_chroot_apply_jail");
	rc = ir0_path_apply_root("/jail", "/etc/passwd", out, sizeof(out));
	ASSERT_EQ(rc, 0);
	ASSERT_STR_EQ(out, "/jail/etc/passwd");
	rc = ir0_path_apply_root("/jail", "/", out, sizeof(out));
	ASSERT_EQ(rc, 0);
	ASSERT_STR_EQ(out, "/jail");
	rc = ir0_path_apply_root("/jail", "/./tmp/../etc", out, sizeof(out));
	ASSERT_EQ(rc, 0);
	ASSERT_STR_EQ(out, "/jail/etc");
	TEST_END();

	TEST_BEGIN("path_parent_long_name");
	{
		static char longp[1024];
		static char parent[1024];
		size_t i;

		/* 100 levels of "/dir_" (500 bytes): no 256-byte copy on the way. */
		for (i = 0; i < 100; i++)
			memcpy(longp + i * 5, "/dir_", 5);
		memcpy(longp + 500, "/f", 3);
		ASSERT_EQ(get_parent_path(longp, parent, sizeof(parent)), 0);
		ASSERT_EQ((int)strlen(parent), 500);
		ASSERT_EQ(get_parent_path(longp, parent, 100), -1);
		ASSERT_EQ(get_parent_path("/a/b//", parent, sizeof(parent)), 0);
		ASSERT_STR_EQ(parent, "/a");
		ASSERT_EQ(get_parent_path("/a", parent, sizeof(parent)), 0);
		ASSERT_STR_EQ(parent, "/");
		ASSERT_EQ(get_parent_path("a", parent, sizeof(parent)), 0);
		ASSERT_STR_EQ(parent, ".");
	}
	TEST_END();
}
