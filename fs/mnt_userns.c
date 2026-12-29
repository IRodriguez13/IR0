/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: mnt_userns.c
 * Description: What a user namespace may do with mounts (Linux
 *              fs/namespace.c): which types it may mount, and what the
 *              mounts it was given keep from it.
 */

#include "vfs_internal.h"
#include <ir0/capability.h>
#include <ir0/inode.h>
#include <ir0/process.h>
#include <ir0/user_namespace.h>
#include <string.h>

bool may_mount(void)
{
	return ns_capable(current_mnt_ns()->ns.user_ns, CAP_SYS_ADMIN);
}

struct user_namespace *mount_user_ns(const struct file_system_type *ft)
{
	/* A type that reads a disk trusts what is on it. */
	return ft->mount_user_ns && process_get_current() ? ft->mount_user_ns() :
							    &init_user_ns;
}

bool sb_admin(const struct super_block *sb)
{
	return sb && ns_capable(sb->s_user_ns, CAP_SYS_ADMIN);
}

void lock_mnt_flags(struct vfs_mount *m)
{
	if (m->flags & IR0_MS_RDONLY)
		m->mnt_locked |= MNT_LOCK_READONLY;
	if (m->flags & IR0_MS_NOSUID)
		m->mnt_locked |= MNT_LOCK_NOSUID;
}

void lock_mnt_tree(struct mnt_namespace *ns)
{
	struct vfs_mount *m;

	for (m = ns->mounts; m; m = m->next)
	{
		if (m->mnt_group_id)
			m->mnt_master = m->mnt_group_id;
		m->mnt_group_id = 0;
		lock_mnt_flags(m);
		if (m->mnt_parent)
			m->mnt_locked |= MNT_LOCKED;
	}
}

bool can_change_locked_flags(const struct vfs_mount *m, unsigned long flags)
{
	return !((m->mnt_locked & MNT_LOCK_READONLY) &&
		 !(flags & IR0_MS_RDONLY)) &&
	       !((m->mnt_locked & MNT_LOCK_NOSUID) && !(flags & IR0_MS_NOSUID));
}

/*
 * Is all of @m to be seen? A locked mount on an empty directory hides
 * nothing.
 */
static bool mnt_fully_visible(const struct mnt_namespace *ns,
			      const struct vfs_mount *m)
{
	size_t len = strcmp(m->path, "/") == 0 ? 0 : strlen(m->path);
	const struct vfs_mount *c;

	if (strcmp(m->root_path, "/") != 0 || !m->mnt_root)
		return false;
	for (c = ns->mounts; c; c = c->next)
		if (c->mnt_parent == m && (c->mnt_locked & MNT_LOCKED) &&
		    !vfs_dir_is_empty(m->mnt_root, c->path + len))
			return false;
	return true;
}

int mount_too_revealing(const struct file_system_type *ft, struct vfs_mount *new)
{
	const struct mnt_namespace *ns = current_mnt_ns();
	const struct vfs_mount *m;

	if (!(ft->fs_flags & FS_USERNS_VISIBLE) ||
	    ns->ns.user_ns == &init_user_ns)
		return 0;
	for (m = ns->mounts; m; m = m->next)
	{
		if (m->fs != ft || !mnt_fully_visible(ns, m))
			continue;
		if ((m->mnt_locked & MNT_LOCK_READONLY) ||
		    (m->sb->s_flags & SB_RDONLY))
		{
			new->flags |= IR0_MS_RDONLY;
			new->mnt_locked |= MNT_LOCK_READONLY;
		}
		return 0;
	}
	return -EPERM;
}
