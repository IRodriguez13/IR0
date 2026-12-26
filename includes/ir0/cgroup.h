/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: cgroup.h
 * Description: The cgroup v2 hierarchy (Linux cgroup2): one tree of groups
 *              and which group every task is in. The core is Rust
 *              (kernel/cgroup/cgroup.rs); fs/cgroup/cgroup.c shows it as the
 *              cgroup2 filesystem.
 */

#pragma once

#include <stddef.h>
#include <ir0/types.h>

/*
 * The task hooks (Linux cgroup_fork(), cgroup_exit()). A new task joins the
 * group of the task @parent (0 or unknown: the root). The task @pid leaves its
 * group. Two tasks trade their pids (exec from a thread, fs/exec.c). Safe
 * under the process registry lock; they never sleep.
 */
void cgroup_fork(pid_t pid, pid_t tgid, pid_t parent);
void cgroup_exit(pid_t pid);
void cgroup_pid_swap(pid_t a, pid_t b);

/* /proc/<pid>/cgroup ("0::/path\n") into @buf: its length, or -errno. */
int cgroup_proc_show(pid_t pid, char *buf, size_t cap);

/*
 * The hierarchy by path, relative to its root ("" is the root, no leading
 * slash), @len bytes at @rel. -errno on failure.
 *
 * stat: the st_mode of the node. readdir: entry @index of a directory, its
 * name (NUL-terminated) in @name and whether it is a directory in @is_dir;
 * returns the name length, 0 past the last entry. show: the text of a file,
 * its length. store: what writing @data does; @self_pid is the writer's
 * process and @euid its effective user (moves check it).
 */
int cgroup_node_stat(const char *rel, size_t len);
int cgroup_node_readdir(const char *rel, size_t len, unsigned int index,
			char *name, size_t cap, int *is_dir);
int cgroup_node_show(const char *rel, size_t len, char *buf, size_t cap);
int cgroup_node_store(const char *rel, size_t len, const char *data,
		      size_t dlen, pid_t self_pid, uid_t euid);
int cgroup_node_mkdir(const char *rel, size_t len);
int cgroup_node_rmdir(const char *rel, size_t len);

/*
 * What the core asks of the process registry: the process (thread group)
 * of task @pid and its effective user. -ESRCH when there is no such task.
 */
int cgroup_task_lookup(pid_t pid, pid_t *tgid, uid_t *euid);
