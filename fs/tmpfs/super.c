/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: super.c
 * Description: tmpfs mount, options and the filesystem types
 */

#include "tmpfs_internal.h"

tmpfs_data_t *tmpfs_instances[TMPFS_MAX_DIRS] = {NULL};
int num_tmpfs_instances = 0;

/*
 * Inode numbers are unique across mounts, so a regular file is found by
 * number alone (vfs_inode_ops) until mounts carry a super_block. Every
 * regular file, named or orphaned, is in tmpfs_files. The fs-op lock
 * guards both, like every other tmpfs structure.
 */
uint32_t tmpfs_last_ino = 1; /* 1 is every mount's root */
tmpfs_file_t *tmpfs_files[TMPFS_FILE_BUCKETS];
/* Every directory but the mount roots (ino 1), by number, for lookup. */
tmpfs_inode_t *tmpfs_dirs[TMPFS_FILE_BUCKETS];

int tmpfs_copy_path(char *dest, size_t dest_size, const char *src)
{
    size_t len;

    if (!dest || dest_size == 0 || !src)
        return -EINVAL;
    len = strlen(src);
    if (len >= dest_size)
        return -ENAMETOOLONG;
    memcpy(dest, src, len + 1);
    return 0;
}

/* Get TMPFS instance for a given mount point */
void tmpfs_default_limits(tmpfs_data_t *tmpfs)
{
    size_t total = 0;
    size_t used = 0;
    size_t free_frames = 0;

    ir0_mm_pmm_stats(&total, &used, &free_frames);
    tmpfs->max_pages = total / 2;
    tmpfs->max_inodes = total / 2;
    if (tmpfs->max_inodes < 1)
        tmpfs->max_inodes = 1;
}

int tmpfs_mount(const char *dev_name __attribute__((unused)),
                       const char *dir_name)
{
    if (!dir_name)
        return -EINVAL;

    if (strlen(dir_name) >= sizeof(((tmpfs_data_t *)0)->mount_point))
        return -ENAMETOOLONG;

    if (tmpfs_get_instance(dir_name))
        return 0;

    if (num_tmpfs_instances >= TMPFS_MAX_DIRS)
        return -ENOSPC;

    tmpfs_data_t *tmpfs = (tmpfs_data_t *)kmalloc(sizeof(tmpfs_data_t));
    if (!tmpfs)
        return -ENOMEM;

    memset(tmpfs, 0, sizeof(tmpfs_data_t));
    tmpfs_default_limits(tmpfs);
    strncpy(tmpfs->mount_point, dir_name, sizeof(tmpfs->mount_point) - 1);
    tmpfs->mount_point[sizeof(tmpfs->mount_point) - 1] = '\0';

    tmpfs_inode_t *root_inode = tmpfs_alloc_inode(tmpfs);
    if (!root_inode) {
        kfree(tmpfs);
        return -ENOMEM;
    }

    root_inode->mode = S_IFDIR | 0755;
    root_inode->uid = ROOT_UID;
    root_inode->gid = ROOT_GID;
    root_inode->is_dir = true;
    strncpy(root_inode->name, "/", TMPFS_MAX_NAME_LEN);
    root_inode->name[TMPFS_MAX_NAME_LEN] = '\0';
    root_inode->parent = NULL;
    root_inode->ino = 1;
    tmpfs->root = root_inode;

    tmpfs_instances[num_tmpfs_instances++] = tmpfs;
    return 0;
}

/*
 * Linux memparse(): a number in any base strtoul(3) reads, then k, m, g, t,
 * p or e for that many KiB, MiB... -EINVAL for anything else after it.
 */
int tmpfs_memparse(const char *val, uint64_t *out)
{
    static const char units[] = "kmgtpe";
    const char *u;
    char *end;
    uint64_t n;

    if (*val < '0' || *val > '9')
        return -EINVAL;
    n = strtoul(val, &end, 0);
    if (*end)
    {
        u = strchr(units, *end | 0x20);
        if (!u || end[1])
            return -EINVAL;
        n <<= 10 * (unsigned int)(u - units + 1);
    }
    *out = n;
    return 0;
}

/* An option of @tmpfs, @key=@val or a bare @key (@val NULL). */
int tmpfs_parse_one(tmpfs_data_t *tmpfs, const char *key, const char *val)
{
    /* Options Linux takes that change nothing in IR0's tmpfs. */
    static const char *const passed[] = { "huge", "mpol", "noswap", "inode32",
                                          "inode64", "quota", "usrquota",
                                          "grpquota", NULL };
    size_t total = 0;
    size_t used = 0;
    size_t free_frames = 0;
    uint64_t n;
    char *end;
    int i;

    for (i = 0; passed[i]; i++)
    {
        if (strcmp(key, passed[i]) == 0)
            return 0;
    }
    if (!val || !*val)
        return -EINVAL;
    if (strcmp(key, "mode") == 0 || strcmp(key, "uid") == 0 ||
        strcmp(key, "gid") == 0)
    {
        n = strtoul(val, &end, key[0] == 'm' ? 8 : 10);
        if (*end || (key[0] == 'm' && n > 07777) || n > UINT32_MAX)
            return -EINVAL;
        if (key[0] == 'm')
            tmpfs->root->mode = (uint16_t)(S_IFDIR | n);
        else if (key[0] == 'u')
            tmpfs->root->uid = (uint32_t)n;
        else
            tmpfs->root->gid = (uint32_t)n;
        return 0;
    }
    if (strcmp(key, "size") == 0 && val[strlen(val) - 1] == '%')
    {
        n = strtoul(val, &end, 10);
        if (*end != '%' || end == val)
            return -EINVAL;
        ir0_mm_pmm_stats(&total, &used, &free_frames);
        tmpfs->max_pages = (size_t)(total * n / 100);
        return 0;
    }
    if (tmpfs_memparse(val, &n) != 0)
        return -EINVAL;
    /* 0 is no limit (Linux sbinfo->max_blocks, max_inodes). */
    if (strcmp(key, "size") == 0)
        tmpfs->max_pages = n ? (size_t)((n + TMPFS_PAGE - 1) / TMPFS_PAGE) : SIZE_MAX;
    else if (strcmp(key, "nr_blocks") == 0)
        tmpfs->max_pages = n ? (size_t)n : SIZE_MAX;
    else if (strcmp(key, "nr_inodes") == 0)
        tmpfs->max_inodes = n ? (size_t)n : SIZE_MAX;
    else
        return -EINVAL;
    return 0;
}

/* Linux shmem_parse_options(): comma-separated, each one checked. */
int tmpfs_parse_options(const char *dir, const char *data)
{
    tmpfs_data_t *tmpfs = tmpfs_get_instance(dir);
    char opt[64];
    const char *p = data;

    if (!tmpfs)
        return -ENODEV;
    while (*p)
    {
        size_t len = 0;
        char *eq;
        int ret;

        while (p[len] && p[len] != ',')
            len++;

        if (len >= sizeof(opt))
            return -EINVAL;
        memcpy(opt, p, len);
        opt[len] = '\0';
        p += len + (p[len] == ',');
        if (!len)
            continue;
        eq = strchr(opt, '=');
        if (eq)
            *eq++ = '\0';
        ret = tmpfs_parse_one(tmpfs, opt, eq);
        if (ret != 0)
            return ret;
    }
    return 0;
}

int tmpfs_umount(const char *dir_name)
{
    tmpfs_data_t *tmpfs = NULL;
    int idx = -1;

    if (!dir_name)
        return -EINVAL;

    for (int i = 0; i < num_tmpfs_instances; i++)
    {
        if (tmpfs_instances[i] &&
            strcmp(tmpfs_instances[i]->mount_point, dir_name) == 0)
        {
            idx = i;
            tmpfs = tmpfs_instances[i];
            break;
        }
    }

    if (!tmpfs)
        return -ENOENT;

    if (tmpfs->root)
        tmpfs_free_inode(tmpfs, tmpfs->root);

    kfree(tmpfs);

    for (int i = idx; i < num_tmpfs_instances - 1; i++)
        tmpfs_instances[i] = tmpfs_instances[i + 1];

    tmpfs_instances[num_tmpfs_instances - 1] = NULL;
    num_tmpfs_instances--;
    return 0;
}

struct vfs_fstype tmpfs_fs_type = {
    .name  = "tmpfs",
    .alias = "ramfs",
    .fs_flags = FS_NOSUID_DEFAULT,
    .ops   = &tmpfs_fs_ops,
    .mount = tmpfs_mount,
    .umount = tmpfs_umount,
    .fill_super = tmpfs_fill_super,
    .parse_options = tmpfs_parse_options,
    .statfs = tmpfs_statfs,
    .next  = NULL,
};

/*
 * devtmpfs (Linux drivers/base/devtmpfs.c over shmem): the tmpfs the
 * kernel mounts on /dev and fills with the registered device nodes. One
 * tree: mounting it again where it is changes nothing.
 */
struct vfs_fstype devtmpfs_fs_type = {
    .name  = "devtmpfs",
    .fs_flags = FS_NOSUID_DEFAULT | FS_SINGLE_INSTANCE,
    .ops   = &tmpfs_fs_ops,
    .mount = tmpfs_mount,
    .umount = tmpfs_umount,
    .fill_super = tmpfs_fill_super,
    .statfs = tmpfs_statfs,
    .next  = NULL,
};

/* TMPFS API functions for VFS integration */

int tmpfs_fill_super(struct super_block *vsb, const char *dir)
{
    tmpfs_data_t *tmpfs = tmpfs_get_instance(dir);

    if (!tmpfs)
        return -ENODEV;
    tmpfs->vsb = vsb;
    vsb->s_fs_info = tmpfs;
    return 0;
}

/* What @ia names, and the change time (Linux shmem_setattr()). */
int tmpfs_statfs(const char *path, struct ir0_statfs *buf)
{
    tmpfs_data_t *tmpfs;

    if (!path || !buf)
        return -EINVAL;

    tmpfs = tmpfs_get_instance_for_path(path);
    if (!tmpfs)
        return -ENODEV;

    memset(buf, 0, sizeof(*buf));
    buf->f_type = IR0_TMPFS_MAGIC;
    buf->f_bsize = TMPFS_PAGE;
    buf->f_frsize = TMPFS_PAGE;
    buf->f_blocks = tmpfs->max_pages;
    buf->f_bfree = tmpfs->max_pages - tmpfs->nr_pages;
    buf->f_bavail = buf->f_bfree;
    buf->f_files = tmpfs->max_inodes;
    buf->f_ffree = tmpfs->max_inodes - tmpfs->nr_inodes;
    buf->f_namelen = TMPFS_MAX_NAME_LEN;
    return 0;
}

/* devpts reports its own magic (Linux DEVPTS_SUPER_MAGIC). */
int devpts_statfs(const char *path, struct ir0_statfs *buf)
{
    int ret = tmpfs_statfs(path, buf);

    if (ret == 0)
        buf->f_type = IR0_DEVPTS_MAGIC;
    return ret;
}

/*
 * devpts (Linux fs/devpts, single instance): the pty slaves and ptmx that
 * devtmpfs holds under /dev/pts, shown wherever it is mounted.
 */
struct vfs_fstype devpts_fs_type = {
    .name  = "devpts",
    .fs_flags = FS_NOSUID_DEFAULT,
    .ops   = &tmpfs_fs_ops,
    .statfs = devpts_statfs,
    .view_of = "/dev/pts",
    .next  = NULL,
};

