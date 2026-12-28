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
 * Description: The cgroup v2 hierarchy (Linux cgroup2): one tree of groups.
 *              Each task keeps its group in the process registry (Linux
 *              task->cgroups); the Rust core (kernel/cgroup/cgroup.rs) holds
 *              the tree and how many tasks each group has, and
 *              fs/cgroup/cgroup.c shows it as the cgroup2 filesystem.
 */

#pragma once

#include <stddef.h>
#include <ir0/types.h>

struct process;

/*
 * The task hooks (Linux cgroup_post_fork(), cgroup_exit()), under the process
 * registry lock: a task published in the registry is counted in its group
 * (copied from its parent at fork), and uncounted once when it leaves.
 */
void cgroup_task_link(struct process *p);
void cgroup_task_unlink(struct process *p);

/* /proc/<pid>/cgroup: "0::<path>\n" into @buf, its length or -errno. */
int cgroup_proc_show(pid_t pid, char *buf, size_t cap);

/*
 * The Rust core. Groups are numbered, 0 the root. charge() counts a task in
 * @group, or in the root when @group is gone, and says which; migrate() moves
 * one from @from to @to (-ENOENT when @to is gone).
 */
unsigned int cgroup_charge(unsigned int group);
void cgroup_uncharge(unsigned int group);
int cgroup_migrate(unsigned int from, unsigned int to);
int cgroup_group_show(unsigned int group, char *buf, size_t cap);

/*
 * Paths below the mount (@rel, @len bytes, no leading or trailing '/').
 * cgroup_node_tasks() gives the group of a cgroup.procs (*threads 0) or
 * cgroup.threads (*threads 1) file, -ENOMSG for another file: the caller lists
 * and moves the tasks. The others return 0 / a length / a mode, or -errno.
 */
int cgroup_node_tasks(const char *rel, size_t len, int *threads);
int cgroup_node_stat(const char *rel, size_t len);
/* Its inode number, never used again for another group; 0 if it is gone. */
unsigned int cgroup_node_ino(const char *rel, size_t len);
/* Times a cgroup.events file changed, -1 for another file. */
int64_t cgroup_node_events(const char *rel, size_t len);
int cgroup_node_ids(const char *rel, size_t len, uid_t *uid, gid_t *gid);
int cgroup_node_chmod(const char *rel, size_t len, mode_t mode);
int cgroup_node_chown(const char *rel, size_t len, uid_t owner, gid_t group);
int cgroup_node_dir(const char *rel, size_t len);
int cgroup_node_readdir(const char *rel, size_t len, unsigned int index,
			char *name, size_t cap, int *is_dir);
int cgroup_node_show(const char *rel, size_t len, char *buf, size_t cap);
int cgroup_node_store(const char *rel, size_t len, const char *data,
		      size_t dlen);
int cgroup_node_mkdir(const char *rel, size_t len);
int cgroup_node_rmdir(const char *rel, size_t len);

/*
 * The core says that cgroup.events, inode @file of the group whose directory
 * is inode @dir, changed (Linux cgroup_file_notify()): inotify and poll(2).
 * Called with the core's lock held, maybe under the process registry lock.
 */
void cgroup_events_notify(unsigned int dir, unsigned int file);

/*
 * clone3(CLONE_INTO_CGROUP): @fd names a cgroup2 directory, as Linux
 * cgroup_get_from_file(). begin() records the group on the caller; the
 * next child is born there (fork copies it before the child runs). end()
 * clears the record. begin() returns 0 or -errno (EBADF if @fd is not a
 * cgroup directory, EACCES if the caller may not write the destination
 * or the common ancestor, as Linux cgroup_css_set_fork()).
 */
int cgroup_clone_into_begin(int fd);
void cgroup_clone_into_end(void);
