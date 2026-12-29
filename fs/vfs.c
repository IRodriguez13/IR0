/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: vfs.c
 * Description: VFS core — backend path
 *              translation and the path helpers the vfs_*.c units
 *              share.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/chmod.h>
#include <ir0/cred.h>
#include <ir0/cpu.h>
#include <ir0/dcache.h>
#include <ir0/filemap.h>
#include <ir0/fsnotify.h>
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/problems.h>
#include <ir0/process.h>
#include <string.h>
#include "vfs_internal.h"

/* ------------------------------------------------------------------ */
/*  Internal helpers                                                   */
/* ------------------------------------------------------------------ */

int vfs_validate_path(const char *path)
{
    if (!path)
        return -EINVAL;
    size_t len = strlen(path);
    if (len == 0)
        return -EINVAL;
    if (len >= VFS_PATH_MAX)
        return -ENAMETOOLONG;

    /*
     * A name may hold any byte but '/' and NUL (Linux path_resolution(7));
     * a filesystem with a narrower alphabet refuses the rest itself.
     */
    int comp = 0;
    for (const char *p = path; *p; p++) {
        if (*p == '/')
            comp = 0;
        else if (++comp > 255)
            return -ENAMETOOLONG;
    }
    return 0;
}

int vfs_path_in_fs(const char *path, char *out, size_t size)
{
    struct vfs_mount *m = path ? vfs_find_mount(path) : NULL;
    const char *below;
    int n;

    if (!m)
        return -ENODEV;
    below = strcmp(m->path, "/") == 0 ? path : path + strlen(m->path);
    if (strcmp(below, "/") == 0)
        below = "";
    if (strcmp(m->root_path, "/") != 0)
        n = snprintf(out, size, "%s%s", m->root_path, below);
    else
        n = snprintf(out, size, "%s", *below ? below : "/");
    mntput(m);
    return n < 0 || (size_t)n >= size ? -ENAMETOOLONG : 0;
}

/**
 * Check that the current process has execute on every directory on the
 * way to the last component of @path, as the Linux path walk
 * (may_lookup()) does: a missing component is ENOENT, one that is not a
 * directory ENOTDIR, and a directory without search permission EACCES.
 * Symlinks on the way are followed and their targets checked too.
 */
int vfs_check_dir_traverse(const char *path)
{
    struct nameidata nd;
    int ret;

    if (!ir0_current_cred())
        return -EINVAL;
    ret = vfs_path_walk(path, LOOKUP_PARENT | LOOKUP_PERM, &nd);
    vfs_path_release(&nd);
    return ret;
}

int vfs_map_swap_extents(const char *path, struct ir0_swap_extents *out,
			 dev_t *dev)
{
	struct inode *inode;
	int ret = vfs_lookup_inode(path, &inode);

	if (ret != 0)
		return ret;
	ret = inode_map_swap_extents(inode, out, dev);
	iput(inode);
	return ret;
}
