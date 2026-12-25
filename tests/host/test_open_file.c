/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_open_file.c
 * Description: Reference contract of struct file (fs/file_table.c).
 */

#include "test_harness_ir0.h"
#include <ir0/file.h>
#include <ir0/fcntl.h>
#include <ir0/poll.h>
#include <string.h>

static int released;

static void mock_release(struct file *f)
{
	ASSERT(f->private_data == &released);
	released++;
}

void test_open_file(void)
{
	static const struct file_operations ops = {
		.type = FILE_EVENTFD,
		.name = "mock",
		.release = mock_release,
	};
	struct file *f;

	TEST_BEGIN("open_file_references");
	f = file_alloc(&ops, &released, O_RDWR | O_CLOEXEC, "/mock");
	ASSERT(f != NULL);
	/* FD_CLOEXEC belongs to the descriptor, not to the open file. */
	ASSERT((f->flags & O_CLOEXEC) == 0);
	ASSERT(file_is(f, FILE_EVENTFD) && file_vfs(f) == NULL);
	ASSERT(strcmp(file_path(f), "/mock") == 0);
	ASSERT(file_poll(f, NULL) == (POLL_READABLE | POLL_WRITABLE));
	ASSERT(get_file(f) == f);
	fput(f);
	ASSERT(released == 0);
	fput(f);
	ASSERT(released == 1);
	TEST_END();
}
