/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: exec_environ.c
 * Description: Exec-time environ/cmdline cache for /proc/<pid>/environ and cmdline.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/process.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/vfs.h>
#include <string.h>

#define PROCESS_ENVIRON_MAX (128U * 1024U)
#define PROCESS_CMDLINE_MAX (128U * 1024U) /* execve argument space */

/* Make @blob, or NULL, what @slot of @p holds; the old block is freed. */
static void task_blob_replace(process_t *p, char **slot, size_t *slot_len,
			      char *blob, size_t len)
{
	unsigned long flags = task_lock(p);
	char *old = *slot;

	*slot = blob;
	if (slot_len)
		*slot_len = len;
	task_unlock(p, flags);
	kfree(old);
}

/* A copy of the @slot_len bytes in @slot of @p, which may change meanwhile. */
static char *task_blob_dup(process_t *p, char *const *slot,
			   const size_t *slot_len, size_t *len)
{
	size_t size = *slot_len;
	unsigned long flags;
	char *copy;

	*len = 0;
	if (size == 0)
		return NULL;
	copy = kmalloc(size);
	if (!copy)
		return NULL;
	flags = task_lock(p);
	if (*slot && *slot_len < size)
		size = *slot_len;
	if (*slot && size)
	{
		memcpy(copy, *slot, size);
		*len = size;
	}
	task_unlock(p, flags);
	if (*len == 0)
	{
		kfree(copy);
		return NULL;
	}
	return copy;
}

/* The strings of @items, NUL-separated, in one block: *@out of *@out_len. */
static int nul_blob_build(char *const items[], size_t max_bytes, char **out,
			  size_t *out_len)
{
	size_t total = 0;
	int count = 0;
	char *blob;
	int i;

	*out = NULL;
	*out_len = 0;
	if (!items)
		return 0;
	while (items[count])
	{
		size_t len = strlen(items[count]) + 1;

		if (total + len > max_bytes)
			return -E2BIG;
		total += len;
		count++;
	}
	if (total == 0)
		return 0;
	blob = kmalloc(total);
	if (!blob)
		return -ENOMEM;
	total = 0;
	for (i = 0; i < count; i++)
	{
		size_t len = strlen(items[i]) + 1;

		memcpy(blob + total, items[i], len);
		total += len;
	}
	*out = blob;
	*out_len = total;
	return 0;
}

void process_exe_path_replace(process_t *p, char *name)
{
	task_blob_replace(p, &p->exe_path, NULL, name, 0);
}

char *process_exe_path_dup(process_t *p)
{
	char *copy = kmalloc(IR0_VFS_PATH_MAX);
	unsigned long flags;
	int found;

	if (!copy)
		return NULL;
	flags = task_lock(p);
	found = p->exe_path != NULL;
	if (found)
		snprintf(copy, IR0_VFS_PATH_MAX, "%s", p->exe_path);
	task_unlock(p, flags);
	if (found)
		return copy;
	kfree(copy);
	return NULL;
}

int process_set_exe_path(process_t *p, const char *path)
{
	char *name = NULL;

	if (!p)
		return -EINVAL;
	if (path)
	{
		name = kmalloc(strlen(path) + 1);
		if (!name)
			return -ENOMEM;
		memcpy(name, path, strlen(path) + 1);
	}
	process_exe_path_replace(p, name);
	return 0;
}

void process_saved_environ_clear(process_t *p)
{
	if (!p)
		return;
	task_blob_replace(p, &p->saved_environ, &p->saved_environ_len, NULL, 0);
	p->exec_envp_user = 0;
}

int process_saved_environ_set(process_t *p, char *const envp[])
{
	char *blob;
	size_t len;
	int ret;

	if (!p)
		return -EINVAL;
	ret = nul_blob_build(envp, PROCESS_ENVIRON_MAX, &blob, &len);
	process_saved_environ_clear(p);
	if (ret == 0)
		task_blob_replace(p, &p->saved_environ, &p->saved_environ_len,
				  blob, len);
	return ret;
}

char *process_saved_environ_dup(process_t *p, size_t *len)
{
	return task_blob_dup(p, &p->saved_environ, &p->saved_environ_len, len);
}

int process_saved_environ_clone(process_t *dst, const process_t *src)
{
	if (!dst || !src)
		return -EINVAL;

	process_saved_environ_clear(dst);
	if (!src->saved_environ || src->saved_environ_len == 0)
		return 0;

	dst->saved_environ = kmalloc(src->saved_environ_len);
	if (!dst->saved_environ)
		return -ENOMEM;

	memcpy(dst->saved_environ, src->saved_environ, src->saved_environ_len);
	dst->saved_environ_len = src->saved_environ_len;
	dst->exec_envp_user = src->exec_envp_user;
	return 0;
}

void process_saved_cmdline_clear(process_t *p)
{
	if (!p)
		return;
	task_blob_replace(p, &p->saved_cmdline, &p->saved_cmdline_len, NULL, 0);
}

int process_saved_cmdline_set(process_t *p, char *const argv[])
{
	char *blob;
	size_t len;
	int ret;

	if (!p)
		return -EINVAL;
	ret = nul_blob_build(argv, PROCESS_CMDLINE_MAX, &blob, &len);
	process_saved_cmdline_clear(p);
	if (ret == 0)
		task_blob_replace(p, &p->saved_cmdline, &p->saved_cmdline_len,
				  blob, len);
	return ret;
}

char *process_saved_cmdline_dup(process_t *p, size_t *len)
{
	return task_blob_dup(p, &p->saved_cmdline, &p->saved_cmdline_len, len);
}

int process_saved_cmdline_clone(process_t *dst, const process_t *src)
{
	if (!dst || !src)
		return -EINVAL;

	process_saved_cmdline_clear(dst);
	if (!src->saved_cmdline || src->saved_cmdline_len == 0)
		return 0;

	dst->saved_cmdline = kmalloc(src->saved_cmdline_len);
	if (!dst->saved_cmdline)
		return -ENOMEM;

	memcpy(dst->saved_cmdline, src->saved_cmdline, src->saved_cmdline_len);
	dst->saved_cmdline_len = src->saved_cmdline_len;
	return 0;
}
