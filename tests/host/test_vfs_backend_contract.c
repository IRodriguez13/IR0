/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_vfs_backend_contract.c
 * Description: Host-side mock backend exercising the inode I/O contract
 *              (docs/fs-vfs-contract.md). Does not link fs/vfs.c.
 */

#include "test_harness_ir0.h"
#include <ir0/vfs_backend.h>
#include <ir0/errno.h>
#include <ir0/inode.h>
#include <ir0/overflow.h>
#include <ir0/stat.h>
#include <stdint.h>
#include <string.h>

#define MOCK_PATH "/mockfile"
#define MOCK_CAP  4096

typedef struct
{
	char data[MOCK_CAP];
	size_t size;
	mode_t mode;
} mock_file_t;

static mock_file_t mock_file;
static int mock_stat_fresh;
static struct inode mock_inode = { .i_private = MOCK_PATH };

static int mock_stat(struct inode *inode, stat_t *buf)
{
	const char *path = inode->i_private;
	if (!path || !buf)
		return -EINVAL;
	if (strcmp(path, MOCK_PATH) != 0)
		return -ENOENT;

	buf->st_mode = mock_file.mode;
	buf->st_size = (off_t)mock_file.size;
	buf->st_ino = 1;
	mock_stat_fresh = 1;
	return 0;
}

static int mock_read(struct inode *inode, void *buf, size_t count,
		     size_t *bytes_read, off_t offset)
{
	const char *path = inode->i_private;
	size_t n;

	if (!path || !buf)
		return -EINVAL;
	if (offset < 0)
		return -EINVAL;
	if (strcmp(path, MOCK_PATH) != 0)
		return -ENOENT;
	if (S_ISDIR(mock_file.mode))
		return -EISDIR;
	if ((size_t)offset >= mock_file.size)
	{
		if (bytes_read)
			*bytes_read = 0;
		return 0;
	}

	n = mock_file.size - (size_t)offset;
	if (n > count)
		n = count;
	memcpy(buf, mock_file.data + (size_t)offset, n);
	if (bytes_read)
		*bytes_read = n;
	return 0;
}

static int mock_write(struct inode *inode, const void *buf, size_t count,
		      size_t *bytes_written, off_t offset)
{
	const char *path = inode->i_private;
	size_t end;
	size_t i;

	if (!path || !buf)
		return -EINVAL;
	if (offset < 0)
		return -EINVAL;
	if (strcmp(path, MOCK_PATH) != 0)
		return -ENOENT;
	if (S_ISDIR(mock_file.mode))
		return -EISDIR;

	end = (size_t)offset + count;
	if (end > MOCK_CAP)
		return -EFBIG;

	if (end > mock_file.size)
	{
		for (i = mock_file.size; i < (size_t)offset; i++)
			mock_file.data[i] = 0;
		mock_file.size = end;
	}

	memcpy(mock_file.data + (size_t)offset, buf, count);
	if (bytes_written)
		*bytes_written = count;
	mock_stat_fresh = 0;
	return 0;
}

static int mock_truncate(struct inode *inode, size_t length)
{
	const char *path = inode->i_private;
	if (!path)
		return -EINVAL;
	if (strcmp(path, MOCK_PATH) != 0)
		return -ENOENT;
	if (S_ISDIR(mock_file.mode))
		return -EISDIR;
	if (length > MOCK_CAP)
		return -EFBIG;
	if (length > mock_file.size)
		return -ENOSYS;

	mock_file.size = length;
	mock_stat_fresh = 0;
	return 0;
}

static const struct inode_operations mock_inode_ops = {
	.stat = mock_stat,
};

static const struct inode_io_operations mock_io_ops = {
	.read = mock_read,
	.write = mock_write,
	.truncate = mock_truncate,
};

static void mock_reset(void)
{
	memset(&mock_file, 0, sizeof(mock_file));
	mock_file.mode = S_IFREG | 0644;
	memcpy(mock_file.data, "hello", 5);
	mock_file.size = 5;
	mock_stat_fresh = 0;
}

void test_vfs_backend_contract(void)
{
	char buf[32];
	size_t n;
	stat_t st;
	int rc;
	off_t pos;
	size_t size_result;

	TEST_BEGIN("vfs_checked_offset_arithmetic");

	ASSERT(!ir0_add_overflow((off_t)4, (off_t)-2, &pos));
	ASSERT_EQ(pos, 2);
	ASSERT(ir0_add_overflow((off_t)INT64_MAX, (off_t)1, &pos));
	ASSERT(ir0_add_overflow((off_t)INT64_MIN, (off_t)-1, &pos));
	ASSERT(!ir0_off_add_size_overflow((off_t)8, (size_t)4, &pos));
	ASSERT_EQ(pos, 12);
	ASSERT(ir0_off_add_size_overflow((off_t)INT64_MAX, (size_t)1, &pos));
	ASSERT(!ir0_add_overflow((size_t)8, (size_t)4, &size_result));
	ASSERT_EQ(size_result, (size_t)12);
	ASSERT(ir0_add_overflow((size_t)SIZE_MAX, (size_t)1, &size_result));

	TEST_END();

	TEST_BEGIN("vfs_backend_contract_pread_eof");

	mock_reset();

	/* read() returns a length; it does not promise a trailing NUL. */
	memset(buf, 0, sizeof(buf));
	n = 999;
	rc = mock_io_ops.read(&mock_inode, buf, sizeof(buf), &n, 0);
	ASSERT_EQ(rc, 0);
	ASSERT_EQ(n, (size_t)5);
	ASSERT_STR_EQ(buf, "hello");

	n = 999;
	rc = mock_io_ops.read(&mock_inode, buf, 4, &n, 2);
	ASSERT_EQ(rc, 0);
	ASSERT_EQ(n, (size_t)3);
	ASSERT(memcmp(buf, "llo", 3) == 0);

	n = 999;
	rc = mock_io_ops.read(&mock_inode, buf, 4, &n, 100);
	ASSERT_EQ(rc, 0);
	ASSERT_EQ(n, (size_t)0);

	TEST_END();

	TEST_BEGIN("vfs_backend_contract_pwrite_hole");

	mock_reset();

	n = 0;
	rc = mock_io_ops.write(&mock_inode, "X", 1, &n, 10);
	ASSERT_EQ(rc, 0);
	ASSERT_EQ(n, (size_t)1);
	ASSERT_EQ(mock_file.size, (size_t)11);
	ASSERT_EQ(mock_file.data[10], 'X');
	ASSERT_EQ(mock_file.data[5], 0);

	TEST_END();

	TEST_BEGIN("vfs_backend_contract_truncate_stat");

	mock_reset();
	mock_stat_fresh = 1;

	rc = mock_io_ops.truncate(&mock_inode, 3);
	ASSERT_EQ(rc, 0);
	ASSERT_EQ(mock_file.size, (size_t)3);

	rc = mock_inode_ops.stat(&mock_inode, &st);
	ASSERT_EQ(rc, 0);
	ASSERT_EQ(st.st_size, 3);
	ASSERT(mock_stat_fresh);

	rc = mock_io_ops.truncate(&mock_inode, 10);
	ASSERT_EQ(rc, -ENOSYS);

	TEST_END();

	fprintf(stderr, "[TEST] CLASSIFY VFS_FS_CONTRACT_DOCUMENTED\n");
}
