/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — routed pseudo-fs/VFS path helpers for syscall layer.
 */

#include <ir0/path_routed.h>
#include <string.h>
#include <ir0/devfs.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/named_fifo.h>
#include <ir0/named_socket.h>
#include <ir0/named_devnode.h>
#include <ir0/named_symlink.h>
#include <ir0/cred.h>
#include <fs/vfs.h>

static int ir0_access_mode_from_linux(int mode)
{
    int access_mode;

    access_mode = 0;
    if (mode & 4)
        access_mode |= ACCESS_READ;
    if (mode & 2)
        access_mode |= ACCESS_WRITE;
    if (mode & 1)
        access_mode |= ACCESS_EXEC;

    return access_mode;
}

int ir0_is_dev_path(const char *path)
{
    if (!path)
        return 0;

    return strcmp(path, "/dev") == 0 ||
           strcmp(path, "/dev/") == 0 ||
           strncmp(path, "/dev/", 5) == 0;
}

int ir0_stat_path_routed(const char *path, stat_t *st)
{
    int rc;

    if (!path || !st)
        return -EINVAL;

    if (ir0_is_dev_path(path))
    {
        ensure_devfs_init();
        return devfs_stat_path(path, st);
    }

    /* Bound pathname sockets are visible filesystem nodes. */
    rc = named_socket_stat(path, st);
    if (rc == 0)
        return 0;
    if (rc != -ENOENT)
        return rc;

    /* In-memory FIFOs (mknod S_IFIFO) are not VFS nodes. */
    rc = named_fifo_stat(path, st);
    if (rc == 0)
        return 0;
    if (rc != -ENOENT)
        return rc;

    /* Likewise for mknod device nodes created outside /dev. */
    rc = named_devnode_stat(path, st);
    if (rc == 0)
        return 0;
    if (rc != -ENOENT)
        return rc;

    /* Symlinks on filesystems without a symlink op (lstat semantics). */
    rc = named_symlink_stat(path, st);
    if (rc == 0)
        return 0;
    if (rc != -ENOENT)
        return rc;

    return vfs_stat(path, st);
}

int ir0_stat_path_routed_follow(const char *path, stat_t *st)
{
    char resolved[256];
    int rc;

    if (!path || !st)
        return -EINVAL;

    strncpy(resolved, path, sizeof(resolved) - 1);
    resolved[sizeof(resolved) - 1] = '\0';
    rc = vfs_follow_symlinks(resolved, sizeof(resolved));
    if (rc < 0)
        return rc;
    return ir0_stat_path_routed(resolved, st);
}

int ir0_chown_path_routed(const char *path, uid_t owner, gid_t group)
{
    if (!path)
        return -EINVAL;
    if (ir0_is_dev_path(path))
    {
        ensure_devfs_init();
        return devfs_chown_path(path, owner, group);
    }
    return vfs_chown(path, owner, group);
}

int64_t ir0_access_path_routed(const char *resolved_path, int mode,
                               const struct ir0_task_cred *cred)
{
    stat_t st;
    int rc;
    int access_mode;

    if (!resolved_path)
        return -EFAULT;
    if (mode & ~7)
        return -EINVAL;

    rc = ir0_stat_path_routed(resolved_path, &st);
    if (rc != 0)
        return rc;

    if (mode == 0)
        return 0;

    access_mode = ir0_access_mode_from_linux(mode);
    if (access_mode == 0)
        return 0;

    return generic_permission(cred, &st, access_mode);
}

int ir0_open_access_path_routed(const char *resolved_path, int open_flags,
                                const struct ir0_task_cred *cred)
{
    stat_t st;
    int access_mode;
    int accmode;
    int rc;

    if (!resolved_path || !cred)
        return -EFAULT;

    rc = ir0_stat_path_routed(resolved_path, &st);
    if (rc != 0)
        return rc;


    access_mode = 0;
    accmode = open_flags & O_ACCMODE;
    if (accmode == O_RDONLY || accmode == O_RDWR)
        access_mode |= ACCESS_READ;
    if (accmode == O_WRONLY || accmode == O_RDWR)
        access_mode |= ACCESS_WRITE;

    if (access_mode != 0)
        return generic_permission(cred, &st, access_mode);

    return 0;
}

int ir0_getdents_path_routed(const char *path, struct vfs_dirent *entries,
                             int max_entries)
{
    if (!path || !entries || max_entries <= 0)
        return -EINVAL;

    if (strcmp(path, "/dev") == 0 || strcmp(path, "/dev/") == 0)
    {
        ensure_devfs_init();
        return devfs_readdir_root(entries, max_entries);
    }

    if (ir0_is_dev_path(path) && devfs_is_virtual_subdir(path))
    {
        ensure_devfs_init();
        return devfs_readdir_subdir(path, entries, max_entries);
    }

    return vfs_readdir(path, entries, max_entries);
}

/*
 * Linux link_path_walk()/may_lookup(): the caller needs search permission
 * on every directory before the last component, checked before anything
 * about the last name, so a denied walk is EACCES and never leaks EEXIST
 * or ENOENT. A missing component is ENOENT and a non-directory ENOTDIR.
 * The VFS path walk checks it, following every symlink on the way and
 * checking the directories of its target too. /dev and the in-memory
 * nodes are not VFS names: their paths, and a walk that found a name
 * missing, are walked again with the routed stat.
 */
int ir0_path_walk_search(const char *path)
{
    const struct ir0_task_cred *cred = ir0_current_cred();
    char dir[256];
    const char *p;
    int rc;

    if (!path || path[0] != '/' || !cred || ir0_cred_is_root())
        return 0;
    if (!ir0_is_dev_path(path))
    {
        rc = vfs_check_dir_traverse(path);
        if (rc != -ENOENT)
            return rc;
    }
    for (p = strchr(path + 1, '/'); p; p = strchr(p + 1, '/'))
    {
        size_t len = (size_t)(p - path);
        stat_t st;

        if (len >= sizeof(dir))
            return -ENAMETOOLONG;
        memcpy(dir, path, len);
        dir[len] = '\0';
        if (p[1] == '\0')
            break;
        rc = ir0_stat_path_routed(dir, &st);
        if (rc != 0)
            return rc;
        /*
         * An intermediate symlink (/proc/self) is resolved by the
         * filesystem that holds it, not here; its target is not known to
         * this walk, so it is not checked.
         */
        if (S_ISLNK(st.st_mode))
            continue;
        if (!S_ISDIR(st.st_mode))
            return -ENOTDIR;
        if (generic_permission(cred, &st, ACCESS_EXEC) != 0)
            return -EACCES;
    }
    return 0;
}
