/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: procfs_userns.c
 * Description: /proc/<pid>/uid_map, gid_map and setgroups, of the user
 *              namespace the task is in when they are read or written, and
 *              /proc/sys/user.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "procfs_internal.h"
#include <ir0/errno.h>
#include <ir0/process.h>
#include <ir0/user_namespace.h>
#include <string.h>

/* A write is one whole map (Linux map_write()), setgroups a word. */
#define USERNS_MAP_WRITE_MAX 4095
#define USERNS_SETGROUPS_WRITE_MAX 7

static struct user_namespace *proc_user_ns(pid_t pid)
{
	process_t *p __free(put_task) = proc_get_task(pid);

	return p ? task_get_user_ns(p) : NULL;
}

static int proc_map_read(char *buf, size_t count, pid_t pid,
			 enum userns_map which)
{
	struct user_namespace *ns = proc_user_ns(pid);
	int ret;

	if (!ns)
		return -ESRCH;
	ret = userns_map_show(ns, which, buf, count);
	put_user_ns(ns);
	return ret;
}

int proc_pid_uid_map_read(char *buf, size_t count, pid_t pid)
{
	return proc_map_read(buf, count, pid, USERNS_UID_MAP);
}

int proc_pid_gid_map_read(char *buf, size_t count, pid_t pid)
{
	return proc_map_read(buf, count, pid, USERNS_GID_MAP);
}

int proc_pid_setgroups_read(char *buf, size_t count, pid_t pid)
{
	struct user_namespace *ns = proc_user_ns(pid);
	int ret;

	if (!ns)
		return -ESRCH;
	ret = snprintf(buf, count, "%s\n",
		       ns->setgroups_allowed ? "allow" : "deny");
	put_user_ns(ns);
	return ret;
}

static int proc_map_write(pid_t pid, const struct ns_cred *opener,
			  const char *buf, size_t count, off_t offset,
			  enum userns_map which)
{
	struct user_namespace *ns;
	int ret;

	if (offset != 0 || count > USERNS_MAP_WRITE_MAX)
		return -EINVAL;
	ns = proc_user_ns(pid);
	if (!ns)
		return -ESRCH;
	ret = userns_map_write(ns, which, opener, buf, count);
	put_user_ns(ns);
	return ret;
}

int proc_pid_uid_map_write(pid_t pid, const struct ns_cred *opener,
			   const char *buf, size_t count, off_t offset)
{
	return proc_map_write(pid, opener, buf, count, offset, USERNS_UID_MAP);
}

int proc_pid_gid_map_write(pid_t pid, const struct ns_cred *opener,
			   const char *buf, size_t count, off_t offset)
{
	return proc_map_write(pid, opener, buf, count, offset, USERNS_GID_MAP);
}

int proc_pid_setgroups_write(pid_t pid, const struct ns_cred *opener,
			     const char *buf, size_t count, off_t offset)
{
	struct user_namespace *ns;
	int ret;

	if (offset != 0 || count > USERNS_SETGROUPS_WRITE_MAX)
		return -EINVAL;
	ns = proc_user_ns(pid);
	if (!ns)
		return -ESRCH;
	ret = userns_setgroups_write(ns, opener, buf, count);
	put_user_ns(ns);
	return ret;
}

int proc_sys_user_max_user_namespaces_read(char *buf, size_t count)
{
	return snprintf(buf, count, "%d\n", max_user_namespaces);
}

int proc_sys_user_max_user_namespaces_write(const char *buf, size_t count)
{
	unsigned long v;
	int err = proc_sys_parse_ulong(buf, count, &v);

	if (err)
		return err;
	if (v > INT32_MAX)
		return -EINVAL;
	max_user_namespaces = (int)v;
	return (int)count;
}
