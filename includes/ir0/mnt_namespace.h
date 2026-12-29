/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: mnt_namespace.h
 * Description: Mount namespaces (Linux include/linux/mnt_namespace.h): what
 *              kernel/nsproxy/ does with them; fs/vfs_mount.c has the rest.
 */

#ifndef _IR0_MNT_NAMESPACE_H
#define _IR0_MNT_NAMESPACE_H

struct user_namespace;
struct fs_struct;
struct mnt_namespace;
struct proc_ns_operations;

extern struct mnt_namespace init_mnt_ns;
extern const struct proc_ns_operations mntns_operations;

/*
 * Linux copy_mnt_ns(): *@out is @old with one more reference or, with
 * CLONE_NEWNS in @flags, a copy of its mount table. The root and cwd of
 * @new_fs, which only the new namespace's task uses, move to the copies of
 * their mounts. 0, -ENOMEM or -ENOSPC.
 */
int copy_mnt_ns(unsigned long flags, struct user_namespace *user_ns,
		struct mnt_namespace *old,
		struct fs_struct *new_fs, struct mnt_namespace **out);
void get_mnt_ns(struct mnt_namespace *ns);
/* The last reference unmounts every mount of @ns. */
void put_mnt_ns(struct mnt_namespace *ns);

#endif /* _IR0_MNT_NAMESPACE_H */
