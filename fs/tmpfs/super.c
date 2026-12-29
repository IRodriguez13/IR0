/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: super.c
 * Description: tmpfs: mounting, its options and the tables.
 */

#include "tmpfs_internal.h"
#include <ir0/user_namespace.h>

/*
 * Inode numbers are unique across mounts, so a regular file is found by
 * number alone (inode_operations) until mounts carry a super_block. Every
 * regular file, named or orphaned, is in tmpfs_files. The fs-op lock
 * guards both, like every other tmpfs structure.
 */
uint32_t tmpfs_last_ino = 1; /* 1 is every mount's root */

tmpfs_file_t *tmpfs_files[TMPFS_FILE_BUCKETS];

/* Every directory but the mount roots (ino 1), by number, for lookup. */
tmpfs_inode_t *tmpfs_dirs[TMPFS_FILE_BUCKETS];

/* Linux shmem_default_max_blocks/_inodes: half of RAM, in pages. */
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
    uint32_t id;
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
        id = key[0] == 'g' ? make_kgid(current_user_ns(), (uint32_t)n) :
                             make_kuid(current_user_ns(), (uint32_t)n);
        if (key[0] != 'm' && id == UINT32_MAX)
            return -EINVAL;
        if (key[0] == 'm')
            tmpfs->root->mode = (uint16_t)(S_IFDIR | n);
        else if (key[0] == 'u')
            tmpfs->root->uid = id;
        else
            tmpfs->root->gid = id;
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
static int tmpfs_parse_options(tmpfs_data_t *tmpfs, const char *data)
{
    char opt[64];
    const char *p = data;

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

static int tmpfs_fill_super(struct super_block *sb, const struct fs_context *fc)
{
    tmpfs_data_t *tmpfs = kcalloc(1, sizeof(*tmpfs));
    tmpfs_inode_t *root;

    if (!tmpfs)
        return -ENOMEM;
    tmpfs->vsb = sb;
    sb->s_fs_info = tmpfs;
    sb->s_root_ino = TMPFS_ROOT_INO;
    tmpfs_default_limits(tmpfs);
    root = tmpfs_alloc_inode(tmpfs);
    if (!root)
        return -ENOMEM;
    root->mode = S_IFDIR | 0755;
    root->uid = ir0_current_cred()->euid;
    root->gid = ROOT_GID;
    root->is_dir = true;
    strcpy(root->name, "/");
    root->ino = TMPFS_ROOT_INO;
    tmpfs->root = root;
    return fc->options ? tmpfs_parse_options(tmpfs, fc->options) : 0;
}

/* devtmpfs takes the options of mount(2) and has none of its own. */
static int devtmpfs_fill_super(struct super_block *sb,
                               const struct fs_context *fc)
{
    const struct fs_context plain = { .source = fc->source };

    return tmpfs_fill_super(sb, &plain);
}

static void tmpfs_kill_sb(struct super_block *sb)
{
    tmpfs_data_t *tmpfs = sb->s_fs_info;

    if (tmpfs && tmpfs->root)
        tmpfs_free_inode(tmpfs, tmpfs->root);
    kfree(tmpfs);
}

static int tmpfs_statfs(struct super_block *sb, struct ir0_statfs *buf)
{
    const tmpfs_data_t *tmpfs = sb->s_fs_info;
    /* A write that finds no room has counted its page for a moment. */
    size_t used = (size_t)atomic64_read(&tmpfs->nr_pages);

    buf->f_type = IR0_TMPFS_MAGIC;
    buf->f_bsize = TMPFS_PAGE;
    buf->f_frsize = TMPFS_PAGE;
    buf->f_blocks = tmpfs->max_pages;
    buf->f_bfree = used < tmpfs->max_pages ? tmpfs->max_pages - used : 0;
    buf->f_bavail = buf->f_bfree;
    buf->f_files = tmpfs->max_inodes;
    buf->f_ffree = tmpfs->max_inodes - tmpfs->nr_inodes;
    buf->f_namelen = TMPFS_MAX_NAME_LEN;
    return 0;
}

/* devpts reports its own magic (Linux DEVPTS_SUPER_MAGIC). */
static int devpts_statfs(struct super_block *sb, struct ir0_statfs *buf)
{
    int ret = tmpfs_statfs(sb, buf);

    if (ret == 0)
        buf->f_type = IR0_DEVPTS_MAGIC;
    return ret;
}

static const struct super_operations tmpfs_super_ops = {
    .open_inode = tmpfs_open_inode,
    .evict_inode = tmpfs_ievict,
    .statfs = tmpfs_statfs,
};

static const struct super_operations devpts_super_ops = {
    .open_inode = tmpfs_open_inode,
    .evict_inode = tmpfs_ievict,
    .statfs = devpts_statfs,
};

static struct user_namespace *tmpfs_mount_user_ns(void)
{
    return current_user_ns();
}

struct file_system_type tmpfs_fs_type = {
    .name  = "tmpfs",
    .alias = "ramfs",
    .fs_flags = FS_NOSUID_DEFAULT,
    .s_op = &tmpfs_super_ops,
    .i_op = &tmpfs_inode_ops,
    .io_op = &tmpfs_io_ops,
    .fill_super = tmpfs_fill_super,
    .kill_sb = tmpfs_kill_sb,
    .mount_user_ns = tmpfs_mount_user_ns,
};

/*
 * devtmpfs (Linux drivers/base/devtmpfs.c over shmem): the tmpfs the
 * kernel mounts on /dev and fills with the registered device nodes. One
 * tree: mounting it again where it is changes nothing.
 */
struct file_system_type devtmpfs_fs_type = {
    .name  = "devtmpfs",
    .fs_flags = FS_NOSUID_DEFAULT | FS_SINGLE_INSTANCE,
    .s_op = &tmpfs_super_ops,
    .i_op = &tmpfs_inode_ops,
    .io_op = &tmpfs_io_ops,
    .fill_super = devtmpfs_fill_super,
    .kill_sb = tmpfs_kill_sb,
};

/*
 * devpts (Linux fs/devpts, single instance): the pty slaves and ptmx that
 * devtmpfs holds under /dev/pts, shown wherever it is mounted.
 */
struct file_system_type devpts_fs_type = {
    .name  = "devpts",
    .fs_flags = FS_NOSUID_DEFAULT,
    .s_op = &devpts_super_ops,
    .i_op = &tmpfs_inode_ops,
    .io_op = &tmpfs_io_ops,
    .view_of = "/dev/pts",
};
