/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: tmpfs.c
 * Description: IR0 kernel source/header file
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <fs/vfs.h>
#include "tmpfs.h"
#include <errno.h>
#include <linux/limits.h>
#include <linux/xattr.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <ir0/clock.h>
#include <ir0/cred.h>
#include <ir0/errno.h>
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <ir0/mm_alloc.h>
#include <ir0/mm_port.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/posix_acl.h>
#include <ir0/stat.h>
#include <ir0/statfs.h>
#include <ir0/vmstat.h>

static int tmpfs_stat(const char *path, stat_t *buf);
static int tmpfs_mkdir(const char *path, mode_t mode);
static int tmpfs_link(const char *oldpath, const char *newpath);
static int tmpfs_unlink(const char *path);
static int tmpfs_mknod(const char *path, mode_t mode, dev_t rdev);
static int tmpfs_symlink(const char *target, const char *linkpath);
static int tmpfs_readlink(const char *path, char *buf, size_t buflen);
static int tmpfs_rename(const char *oldpath, const char *newpath);
static int tmpfs_rmdir(const char *path);
static int tmpfs_chown(const char *path, uid_t owner, gid_t group);
static int tmpfs_truncate(const char *path, size_t length);
static int tmpfs_readdir(const char *path, struct vfs_dirent *entries, int max_entries);
static int tmpfs_fill_super(struct super_block *vsb, const char *dir);
static const struct vfs_inode_ops tmpfs_inode_ops;

#define TMPFS_MAX_NAME_LEN 255
#define TMPFS_MAX_DIRS 32
#define TMPFS_PAGE ((size_t)IR0_MM_PAGE_SIZE)
/* Linux FALLOC_FL_KEEP_SIZE and FALLOC_FL_PUNCH_HOLE. */
#define TMPFS_FALLOC_KEEP_SIZE 0x1
#define TMPFS_FALLOC_PUNCH_HOLE 0x2
/* Largest file size a write may reach (the page table is one array). */
#define TMPFS_MAX_WRITE_PAGES ((size_t)1 << 20)

/* The times of inode(7). */
struct tmpfs_times
{
    time_t atime;
    time_t mtime;
    time_t ctime;
};

/* One extended attribute (Linux simple_xattr). */
struct tmpfs_xattr
{
    char *name;
    void *value;
    size_t size;
    struct tmpfs_xattr *next;
};

/*
 * Regular-file contents live in whole pages (Linux shmem): pages[i] is the
 * physical frame holding bytes [i * TMPFS_PAGE, (i + 1) * TMPFS_PAGE), or 0
 * for a hole that reads as zeros. Only written pages are allocated.
 */
typedef struct tmpfs_file
{
    uint32_t ino;
    uint16_t mode;
    uint32_t uid;
    uint32_t gid;
    size_t size;
    size_t npages;     /* slots in pages[] */
    uintptr_t *pages;
    size_t nr_frames;  /* allocated frames, for st_blocks */
    dev_t rdev;        /* device nodes */
    struct tmpfs_times times;
    uint32_t nlink;
    struct tmpfs_data *sb; /* the mount it is charged to */
    struct tmpfs_file *hnext;
    struct tmpfs_xattr *xattrs;
} tmpfs_file_t;

typedef struct tmpfs_inode
{
    uint32_t ino;
    uint16_t mode;
    uint32_t uid;
    uint32_t gid;
    bool is_dir;
    char name[TMPFS_MAX_NAME_LEN + 1];
    tmpfs_file_t *file; /* shared regular-file inode; NULL for directories */
    struct tmpfs_inode *parent;
    struct tmpfs_inode *children;
    struct tmpfs_inode *sibling;
    struct tmpfs_inode *hnext; /* tmpfs_dirs chain (directories) */
    struct tmpfs_times times;
    struct tmpfs_xattr *xattrs;
} tmpfs_inode_t;

/*
 * One mount. Linux shmem limits: size and nr_inodes both default to half
 * of RAM (in pages); every name counts as an inode, as in shmem_link().
 */
typedef struct tmpfs_data
{
    struct super_block *vsb; /* the VFS mount (fill_super) */
    tmpfs_inode_t *root;
    size_t nr_inodes;
    size_t max_inodes;
    size_t nr_pages;
    size_t max_pages;
    char mount_point[256];  /* Mount point path (e.g., "/tmp") */
} tmpfs_data_t;

static void tmpfs_del_child(tmpfs_inode_t *inode);
static int tmpfs_file_read(tmpfs_file_t *file, void *buf, size_t count,
                           size_t *read_count, off_t offset);
static int tmpfs_file_write(tmpfs_file_t *file, const void *buf, size_t count,
                            size_t *written_count, off_t offset);

static void tmpfs_xattrs_free(struct tmpfs_xattr **list)
{
    struct tmpfs_xattr *x;

    if (!list)
        return;
    while ((x = *list) != NULL)
    {
        *list = x->next;
        kfree(x->name);
        kfree(x->value);
        kfree(x);
    }
}

static struct tmpfs_xattr **tmpfs_xattr_slot(tmpfs_inode_t *inode)
{
    if (inode->file)
        return &inode->file->xattrs;
    return &inode->xattrs;
}

static struct tmpfs_xattr *tmpfs_xattr_find(struct tmpfs_xattr *list,
                                           const char *name)
{
    for (; list; list = list->next)
    {
        if (strcmp(list->name, name) == 0)
            return list;
    }
    return NULL;
}

static void tmpfs_acl_chmod_list(struct tmpfs_xattr **list, mode_t mode)
{
    struct tmpfs_xattr *x;

    if (!list)
        return;
    x = tmpfs_xattr_find(*list, XATTR_NAME_POSIX_ACL_ACCESS);
    if (x)
        (void)posix_acl_chmod_masq(x->value, x->size, mode);
}

static void tmpfs_acl_chmod(tmpfs_inode_t *inode, mode_t mode)
{
    tmpfs_acl_chmod_list(tmpfs_xattr_slot(inode), mode);
}

/* Multiple TMPFS instances supported (one per mount point) */
static tmpfs_data_t *tmpfs_instances[TMPFS_MAX_DIRS] = {NULL};
static int num_tmpfs_instances = 0;

/*
 * Inode numbers are unique across mounts, so a regular file is found by
 * number alone (vfs_inode_ops) until mounts carry a super_block. Every
 * regular file, named or orphaned, is in tmpfs_files. The fs-op lock
 * guards both, like every other tmpfs structure.
 */
#define TMPFS_FILE_BUCKETS 64
static uint32_t tmpfs_last_ino = 1; /* 1 is every mount's root */
static tmpfs_file_t *tmpfs_files[TMPFS_FILE_BUCKETS];
/* Every directory but the mount roots (ino 1), by number, for lookup. */
static tmpfs_inode_t *tmpfs_dirs[TMPFS_FILE_BUCKETS];


static int tmpfs_copy_path(char *dest, size_t dest_size, const char *src)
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
static tmpfs_data_t *tmpfs_get_instance(const char *mount_point)
{
    for (int i = 0; i < num_tmpfs_instances; i++)
    {
        if (tmpfs_instances[i] && strcmp(tmpfs_instances[i]->mount_point, mount_point) == 0)
        {
            return tmpfs_instances[i];
        }
    }
    return NULL;
}

/* Get TMPFS instance for a given path */
static tmpfs_data_t *tmpfs_get_instance_for_path(const char *path)
{
    tmpfs_data_t *best = NULL;
    size_t best_len = 0;

    if (!path)
        return NULL;
    
    /* Find the mount point that matches this path */
    for (int i = 0; i < num_tmpfs_instances; i++)
    {
        if (!tmpfs_instances[i])
            continue;

        size_t mp_len = strlen(tmpfs_instances[i]->mount_point);
        if (mp_len <= best_len)
            continue;
        if (strncmp(path, tmpfs_instances[i]->mount_point, mp_len) != 0)
            continue;
        if (!(mp_len == 1 && tmpfs_instances[i]->mount_point[0] == '/') &&
            path[mp_len] != '\0' && path[mp_len] != '/')
            continue;
        best = tmpfs_instances[i];
        best_len = mp_len;
    }

    return best;
}

/* Extract relative path from full path */
static const char *tmpfs_get_relative_path(const char *full_path, const char *mount_point)
{
    if (!full_path || !mount_point)
        return NULL;
    
    size_t mp_len = strlen(mount_point);
    if (strncmp(full_path, mount_point, mp_len) != 0)
        return NULL;
    
    const char *rel_path = full_path + mp_len;
    
    /* Skip leading slashes */
    while (*rel_path == '/')
        rel_path++;
    
    /* If empty, return "/" for root */
    if (*rel_path == '\0')
        return "/";
    
    return rel_path;
}

/* A new file or directory: the three times are now. */
static void tmpfs_times_new(struct tmpfs_times *t)
{
    t->atime = clock_get_current_time();
    t->mtime = t->atime;
    t->ctime = t->atime;
}

/* The contents changed, and the inode with them. */
static void tmpfs_times_modified(struct tmpfs_times *t)
{
    t->mtime = clock_get_current_time();
    t->ctime = t->mtime;
}

static void tmpfs_times_to_stat(const struct tmpfs_times *t, stat_t *buf)
{
    buf->st_atime = t->atime;
    buf->st_mtime = t->mtime;
    buf->st_ctime = t->ctime;
}

static tmpfs_inode_t *tmpfs_alloc_inode(tmpfs_data_t *tmpfs)
{
    tmpfs_inode_t *inode;

    if (!tmpfs || tmpfs->nr_inodes >= tmpfs->max_inodes)
        return NULL;
    inode = (tmpfs_inode_t *)kmalloc(sizeof(*inode));
    if (!inode)
        return NULL;
    memset(inode, 0, sizeof(*inode));
    inode->ino = ++tmpfs_last_ino;
    tmpfs_times_new(&inode->times);
    tmpfs->nr_inodes++;
    return inode;
}

static void tmpfs_dir_hash(tmpfs_inode_t *dir)
{
    tmpfs_inode_t **slot = &tmpfs_dirs[dir->ino % TMPFS_FILE_BUCKETS];

    dir->hnext = *slot;
    *slot = dir;
}

static void tmpfs_dir_unhash(tmpfs_inode_t *dir)
{
    tmpfs_inode_t **link = &tmpfs_dirs[dir->ino % TMPFS_FILE_BUCKETS];

    for (; *link; link = &(*link)->hnext)
    {
        if (*link == dir)
        {
            *link = dir->hnext;
            return;
        }
    }
}

/* The directory of mount @tmpfs numbered @ino, or NULL. */
static tmpfs_inode_t *tmpfs_dir_by_ino(tmpfs_data_t *tmpfs, ino_t ino)
{
    tmpfs_inode_t *dir;

    if (ino == 1)
        return tmpfs ? tmpfs->root : NULL;
    for (dir = tmpfs_dirs[ino % TMPFS_FILE_BUCKETS]; dir; dir = dir->hnext)
    {
        if (dir->ino == ino)
            return dir;
    }
    return NULL;
}

/* Give back an inode that was never linked into a directory. */
static void tmpfs_drop_inode(tmpfs_data_t *tmpfs, tmpfs_inode_t *inode)
{
    if (inode->is_dir)
        tmpfs_dir_unhash(inode);
    tmpfs_xattrs_free(&inode->xattrs);
    kfree(inode);
    if (tmpfs->nr_inodes > 0)
        tmpfs->nr_inodes--;
}

/* Free the frames of pages [first, npages) and uncharge them. */
static void tmpfs_free_pages_from(tmpfs_file_t *file, size_t first)
{
    tmpfs_data_t *tmpfs = file->sb;

    for (size_t i = first; i < file->npages; i++)
    {
        if (!file->pages[i])
            continue;
        pmm_free_frame(file->pages[i]);
        file->pages[i] = 0;
        file->nr_frames--;
        shmem_account_page(-1);
        if (tmpfs && tmpfs->nr_pages > 0)
            tmpfs->nr_pages--;
    }
}

static tmpfs_file_t **tmpfs_file_slot(uint32_t ino)
{
    return &tmpfs_files[ino % TMPFS_FILE_BUCKETS];
}

static tmpfs_file_t *tmpfs_file_by_ino(ino_t ino)
{
    tmpfs_file_t *file;

    for (file = *tmpfs_file_slot((uint32_t)ino); file; file = file->hnext)
    {
        if (file->ino == ino)
            return file;
    }
    return NULL;
}

static void tmpfs_file_free(tmpfs_file_t *file)
{
    tmpfs_file_t **link;

    for (link = tmpfs_file_slot(file->ino); *link; link = &(*link)->hnext)
    {
        if (*link == file)
        {
            *link = file->hnext;
            break;
        }
    }
    tmpfs_free_pages_from(file, 0);
    kfree(file->pages);
    tmpfs_xattrs_free(&file->xattrs);
    kfree(file);
}

/*
 * A name of @file went. The last one frees it, unless the VFS still holds
 * it: then tmpfs_ievict() does at the last close (Linux evict()).
 */
static void tmpfs_file_unlink(tmpfs_file_t *file)
{
    if (file->nlink > 0)
        file->nlink--;
    if (file->nlink == 0 && !inode_orphan(file->sb->vsb, file->ino))
        tmpfs_file_free(file);
}

static void tmpfs_free_inode(tmpfs_data_t *tmpfs, tmpfs_inode_t *inode)
{
    if (!tmpfs || !inode)
        return;
    
    /* Regular-file contents and metadata are shared by hardlinks. */
    if (inode->file)
        tmpfs_file_unlink(inode->file);
    
    tmpfs_del_child(inode);
    
    /* Free children recursively */
    tmpfs_inode_t *child = inode->children;
    while (child)
    {
        tmpfs_inode_t *next = child->sibling;
        tmpfs_free_inode(tmpfs, child);
        child = next;
    }
    
    tmpfs_drop_inode(tmpfs, inode);
}

/*
 * Append @inode to @parent's list. Inode numbers only grow, so the list
 * stays in inode order and readdir can hand out the inode number as a
 * stable position cookie (vfs_dirent.off).
 */
static void tmpfs_add_child(tmpfs_inode_t *parent, tmpfs_inode_t *inode)
{
    tmpfs_inode_t **link = &parent->children;

    /* A renamed name keeps its number: it goes to its place by it. */
    while (*link && (*link)->ino < inode->ino)
        link = &(*link)->sibling;
    inode->parent = parent;
    inode->sibling = *link;
    *link = inode;
    tmpfs_times_modified(&parent->times);
}

/* Take @inode out of its parent's list. */
static void tmpfs_del_child(tmpfs_inode_t *inode)
{
    tmpfs_inode_t **link;

    if (!inode->parent)
        return;
    tmpfs_times_modified(&inode->parent->times);
    for (link = &inode->parent->children; *link; link = &(*link)->sibling)
    {
        if (*link == inode)
        {
            *link = inode->sibling;
            break;
        }
    }
    inode->parent = NULL;
    inode->sibling = NULL;
}

static tmpfs_inode_t *tmpfs_lookup_inode(tmpfs_data_t *tmpfs, const char *rel_path)
{
    if (!tmpfs || !rel_path)
        return NULL;
    
    /* Root path */
    if (strcmp(rel_path, "/") == 0 || rel_path[0] == '\0')
        return tmpfs->root;
    
    /* Split path into components */
    char *path_copy __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!path_copy)
        return NULL;
    if (tmpfs_copy_path(path_copy, VFS_PATH_MAX, rel_path) != 0)
        return NULL;
    
    tmpfs_inode_t *current = tmpfs->root;
    char *token = path_copy;
    char *next_token;
    
    while (*token == '/')
        token++;
    
    while (token && *token != '\0')
    {
        /* Extract next component */
        next_token = strchr(token, '/');
        if (next_token)
        {
            *next_token = '\0';
            next_token++;
        }
        
        /* Find inode in current directory */
        if (!current->is_dir)
            return NULL;
        
        tmpfs_inode_t *found = NULL;
        tmpfs_inode_t *child = current->children;
        while (child)
        {
            if (strcmp(child->name, token) == 0)
            {
                found = child;
                break;
            }
            child = child->sibling;
        }
        
        if (!found)
            return NULL;
        
        current = found;
        
        /* Skip leading slashes in next token */
        token = next_token;
        while (token && *token == '/')
            token++;
    }
    
    return current;
}

/* Linux shmem_default_max_blocks/_inodes: half of RAM, in pages. */
static void tmpfs_default_limits(tmpfs_data_t *tmpfs)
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

static int tmpfs_mount(const char *dev_name __attribute__((unused)),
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
static int tmpfs_memparse(const char *val, uint64_t *out)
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
static int tmpfs_parse_one(tmpfs_data_t *tmpfs, const char *key, const char *val)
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
static int tmpfs_parse_options(const char *dir, const char *data)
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

static int tmpfs_umount(const char *dir_name)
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

static int tmpfs_utimens(const char *path, const struct timespec times[2]);
static int tmpfs_setxattr(const char *path, const char *name, const void *value,
			  size_t size, int flags);
static ssize_t tmpfs_getxattr(const char *path, const char *name, void *value,
			      size_t size);
static ssize_t tmpfs_listxattr(const char *path, char *list, size_t size);
static int tmpfs_removexattr(const char *path, const char *name);

static struct vfs_ops tmpfs_fs_ops = {
    .stat    = tmpfs_stat,
    .mkdir   = tmpfs_mkdir,
    .create  = tmpfs_create_file,
    .unlink  = tmpfs_unlink,
    .link    = tmpfs_link,
    .mknod   = tmpfs_mknod,
    .symlink = tmpfs_symlink,
    .readlink = tmpfs_readlink,
    .rmdir   = tmpfs_rmdir,
    .rename  = tmpfs_rename,
    .readdir = tmpfs_readdir,
    .read    = tmpfs_read_file,
    .write   = tmpfs_write_file,
    .chown   = tmpfs_chown,
    .chmod   = tmpfs_chmod,
    .utimens = tmpfs_utimens,
    .setxattr = tmpfs_setxattr,
    .getxattr = tmpfs_getxattr,
    .listxattr = tmpfs_listxattr,
    .removexattr = tmpfs_removexattr,
    .truncate = tmpfs_truncate,
    .iops    = &tmpfs_inode_ops,
};

/* ramfs is an alias of tmpfs: the same in-memory driver under both names. */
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

tmpfs_inode_t *tmpfs_find_inode(const char *path)
{
    tmpfs_data_t *tmpfs = tmpfs_get_instance_for_path(path);
    if (!tmpfs)
        return NULL;
    
    const char *rel_path = tmpfs_get_relative_path(path, tmpfs->mount_point);
    return tmpfs_lookup_inode(tmpfs, rel_path);
}
static void tmpfs_file_stat(const tmpfs_file_t *file, stat_t *buf)
{
    memset(buf, 0, sizeof(stat_t));
    buf->st_ino = file->ino;
    buf->st_mode = file->mode;
    buf->st_size = file->size;
    buf->st_nlink = file->nlink;
    buf->st_uid = file->uid;
    buf->st_gid = file->gid;
    tmpfs_times_to_stat(&file->times, buf);
    buf->st_blocks = file->nr_frames * (TMPFS_PAGE / 512);
    buf->st_rdev = file->rdev;
}

/* stat of the name @inode: its file, or the directory itself. */
static void tmpfs_node_stat(const tmpfs_inode_t *inode, stat_t *buf)
{
    memset(buf, 0, sizeof(stat_t));
    if (inode->file)
    {
        tmpfs_file_stat(inode->file, buf);
        return;
    }
    buf->st_ino = inode->ino;
    buf->st_mode = inode->mode;
    buf->st_size = 0;
    /* "." and the name in the parent, plus the ".." of each subdirectory. */
    buf->st_nlink = 2;
    for (const tmpfs_inode_t *c = inode->children; c; c = c->sibling)
        if (c->is_dir)
            buf->st_nlink++;
    buf->st_uid = inode->uid;
    buf->st_gid = inode->gid;
    tmpfs_times_to_stat(&inode->times, buf);
}

static int tmpfs_stat(const char *path, stat_t *buf)
{
    if (!path || !buf)
        return -EINVAL;
    
    tmpfs_inode_t *inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;
    tmpfs_node_stat(inode, buf);
    return 0;
}

static int tmpfs_mkdir(const char *path, mode_t mode)
{
    if (!path)
        return -EINVAL;
    
    tmpfs_data_t *tmpfs = tmpfs_get_instance_for_path(path);
    if (!tmpfs)
        return -ENODEV;
    
    const char *rel_path = tmpfs_get_relative_path(path, tmpfs->mount_point);
    if (!rel_path)
        return -EINVAL;
    
    /* Check if already exists */
    if (tmpfs_lookup_inode(tmpfs, rel_path))
        return -EEXIST;
    
    /* Split into parent and name */
    char *path_copy __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!path_copy)
        return -ENOMEM;
    if (tmpfs_copy_path(path_copy, VFS_PATH_MAX, rel_path) != 0)
        return -ENAMETOOLONG;
    
    char *last_slash = strrchr(path_copy, '/');
    const char *dirname = NULL;
    const char *parent_path = NULL;
    if (!last_slash)
    {
        dirname = path_copy;
        parent_path = "/";
    }
    else
    {
        *last_slash = '\0';
        dirname = last_slash + 1;
        parent_path = (path_copy[0] == '\0') ? "/" : path_copy;
    }
    
    if (strlen(dirname) == 0)
        return -EINVAL;
    if (strlen(dirname) > TMPFS_MAX_NAME_LEN)
        return -ENAMETOOLONG;
    
    /* Find parent */
    tmpfs_inode_t *parent = tmpfs_lookup_inode(tmpfs, parent_path);
    if (!parent || !parent->is_dir)
        return -ENOENT;
    
    /* Allocate new inode */
    tmpfs_inode_t *new_inode = tmpfs_alloc_inode(tmpfs);
    if (!new_inode)
        return -ENOSPC;

    {
        const struct ir0_task_cred *cr = ir0_current_cred();
        mode_t umask_value = (mode_t)(cr ? cr->umask : DEFAULT_UMASK);
        mode_t effective_mode = mode & ~umask_value;

        /* Linux vfs_mkdir(): S_IRWXUGO | S_ISVTX of the requested mode. */
        new_inode->mode = S_IFDIR | (effective_mode & 01777);
        new_inode->uid = cr ? cr->euid : ROOT_UID;
        new_inode->gid = cr ? cr->egid : ROOT_GID;
    }
    new_inode->is_dir = true;
    strncpy(new_inode->name, dirname, TMPFS_MAX_NAME_LEN);
    new_inode->name[TMPFS_MAX_NAME_LEN] = '\0';
    tmpfs_add_child(parent, new_inode);
    tmpfs_dir_hash(new_inode);
    
    return 0;
}

/*
 * Make the file @path of type and permissions @mode (the umask applied),
 * device number @rdev: a regular file, symlink, FIFO, socket or device
 * node (Linux shmem_mknod()). *@out, when given, is the new file.
 */
static int tmpfs_new_file(const char *path, mode_t mode, dev_t rdev,
                          tmpfs_file_t **out)
{
    if (!path)
        return -EINVAL;
    
    tmpfs_data_t *tmpfs = tmpfs_get_instance_for_path(path);
    if (!tmpfs)
        return -ENODEV;
    
    const char *rel_path = tmpfs_get_relative_path(path, tmpfs->mount_point);
    if (!rel_path)
        return -EINVAL;
    
    /* Check if already exists */
    if (tmpfs_lookup_inode(tmpfs, rel_path))
        return -EEXIST;
    
    /* Split into parent and name */
    char *path_copy __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!path_copy)
        return -ENOMEM;
    if (tmpfs_copy_path(path_copy, VFS_PATH_MAX, rel_path) != 0)
        return -ENAMETOOLONG;
    
    char *last_slash = strrchr(path_copy, '/');
    const char *filename = NULL;
    const char *parent_path = NULL;
    if (!last_slash)
    {
        filename = path_copy;
        parent_path = "/";
    }
    else
    {
        *last_slash = '\0';
        filename = last_slash + 1;
        parent_path = (path_copy[0] == '\0') ? "/" : path_copy;
    }
    
    if (strlen(filename) == 0)
        return -EINVAL;
    if (strlen(filename) > TMPFS_MAX_NAME_LEN)
        return -ENAMETOOLONG;
    
    /* Find parent */
    tmpfs_inode_t *parent = tmpfs_lookup_inode(tmpfs, parent_path);
    if (!parent || !parent->is_dir)
        return -ENOENT;
    
    /* Allocate new inode */
    tmpfs_inode_t *new_inode = tmpfs_alloc_inode(tmpfs);
    if (!new_inode)
        return -ENOSPC;

    {
        const struct ir0_task_cred *cr = ir0_current_cred();
        tmpfs_file_t *file = (tmpfs_file_t *)kmalloc(sizeof(*file));

        if (!file)
        {
            tmpfs_drop_inode(tmpfs, new_inode);
            return -ENOMEM;
        }
        memset(file, 0, sizeof(*file));
        file->ino = new_inode->ino;
        file->mode = (uint16_t)((mode & S_IFMT) | (mode & 07777));
        file->rdev = rdev;
        file->uid = cr ? cr->euid : ROOT_UID;
        file->gid = cr ? cr->egid : ROOT_GID;
        tmpfs_times_new(&file->times);
        file->nlink = 1;
        file->sb = tmpfs;
        file->hnext = *tmpfs_file_slot(file->ino);
        *tmpfs_file_slot(file->ino) = file;
        new_inode->file = file;
        if (out)
            *out = file;
    }
    new_inode->is_dir = false;
    strncpy(new_inode->name, filename, TMPFS_MAX_NAME_LEN);
    new_inode->name[TMPFS_MAX_NAME_LEN] = '\0';
    tmpfs_add_child(parent, new_inode);
    
    return 0;
}

int tmpfs_create_file(const char *path, mode_t mode)
{
    const struct ir0_task_cred *cr = ir0_current_cred();
    mode_t umask_value = (mode_t)(cr ? cr->umask : DEFAULT_UMASK);

    /* S_ISUID, S_ISGID and S_ISVTX survive (Linux S_IALLUGO). */
    return tmpfs_new_file(path, S_IFREG | (mode & ~umask_value & 07777), 0,
                          NULL);
}

/* vfs_ops.mknod: a regular file, FIFO, socket or device node. */
static int tmpfs_mknod(const char *path, mode_t mode, dev_t rdev)
{
    return tmpfs_new_file(path, mode, rdev, NULL);
}

/* vfs_ops.symlink: the target is the file's contents (Linux shmem). */
static int tmpfs_symlink(const char *target, const char *linkpath)
{
    tmpfs_file_t *file = NULL;
    size_t len = strlen(target);
    size_t done = 0;
    int ret;

    ret = tmpfs_new_file(linkpath, S_IFLNK | 0777, 0, &file);
    if (ret != 0 || len == 0)
        return ret;
    ret = tmpfs_file_write(file, target, len, &done, 0);
    if (ret == 0 && done != len)
        ret = -ENOSPC;
    if (ret != 0)
        (void)tmpfs_unlink(linkpath);
    return ret;
}

static int tmpfs_readlink(const char *path, char *buf, size_t buflen)
{
    tmpfs_inode_t *node = tmpfs_find_inode(path);
    size_t done = 0;
    int ret;

    if (!node)
        return -ENOENT;
    if (!node->file || !S_ISLNK(node->file->mode))
        return -EINVAL;
    ret = tmpfs_file_read(node->file, buf, buflen - 1, &done, 0);
    if (ret != 0)
        return ret;
    buf[done] = '\0';
    return (int)node->file->size;
}

/* The regular file @path names, or NULL with *err set. */
static tmpfs_file_t *tmpfs_file_at(const char *path, int *err)
{
    tmpfs_inode_t *inode = tmpfs_find_inode(path);

    *err = -ENOENT;
    if (!inode)
        return NULL;
    *err = inode->is_dir ? -EISDIR : -EIO;
    return inode->file;
}

static int tmpfs_file_read(tmpfs_file_t *file, void *buf, size_t count,
                           size_t *read_count, off_t offset)
{
    size_t pos;
    size_t to_read;
    size_t done = 0;

    if (read_count)
        *read_count = 0;
    if (!buf || offset < 0)
        return -EINVAL;

    pos = (size_t)offset;
    if (pos >= file->size)
        return 0;  /* EOF */
    to_read = file->size - pos;
    if (count < to_read)
        to_read = count;

    while (done < to_read)
    {
        size_t idx = (pos + done) / TMPFS_PAGE;
        size_t in_page = (pos + done) % TMPFS_PAGE;
        size_t chunk = TMPFS_PAGE - in_page;

        if (chunk > to_read - done)
            chunk = to_read - done;
        if (idx < file->npages && file->pages[idx])
            memcpy((uint8_t *)buf + done,
                   (const uint8_t *)phys_to_virt(file->pages[idx]) + in_page,
                   chunk);
        else
            memset((uint8_t *)buf + done, 0, chunk);
        done += chunk;
    }
    
    /* Linux relatime: the first read after a change, not every one. */
    if (done && file->times.atime <= file->times.mtime)
        file->times.atime = clock_get_current_time();
    if (read_count)
        *read_count = done;
    
    return 0;
}

int tmpfs_read_file(const char *path, void *buf, size_t count, size_t *read_count, off_t offset)
{
    tmpfs_file_t *file;
    int err;

    if (read_count)
        *read_count = 0;
    if (!path)
        return -EINVAL;
    file = tmpfs_file_at(path, &err);
    if (!file)
        return err;
    return tmpfs_file_read(file, buf, count, read_count, offset);
}

/* Make pages[] hold at least @need slots (geometric growth). */
static int tmpfs_reserve_slots(tmpfs_file_t *file, size_t need)
{
    size_t cap;
    uintptr_t *slots;

    if (need <= file->npages)
        return 0;
    if (need > TMPFS_MAX_WRITE_PAGES)
        return -EFBIG;
    cap = file->npages ? file->npages : 4;
    while (cap < need)
        cap *= 2;
    if (cap > TMPFS_MAX_WRITE_PAGES)
        cap = TMPFS_MAX_WRITE_PAGES;
    slots = (uintptr_t *)kcalloc(cap, sizeof(*slots));
    if (!slots)
        return -ENOMEM;
    if (file->pages)
    {
        memcpy(slots, file->pages, file->npages * sizeof(*slots));
        kfree(file->pages);
    }
    file->pages = slots;
    file->npages = cap;
    return 0;
}

/* The frame for page @idx, allocated (zeroed and charged) on first use. */
static uint8_t *tmpfs_page_for_write(tmpfs_file_t *file, size_t idx, int *err)
{
    tmpfs_data_t *tmpfs = file->sb;
    uintptr_t phys;

    if (file->pages[idx])
        return (uint8_t *)phys_to_virt(file->pages[idx]);
    if (tmpfs && tmpfs->nr_pages >= tmpfs->max_pages)
    {
        *err = -ENOSPC;
        return NULL;
    }
    /* The fs-op lock is held: reclaim may not come back into a filesystem. */
    phys = mm_alloc_frame(GFP_NOFS);
    if (!phys)
    {
        *err = -ENOSPC;
        return NULL;
    }
    paging_zero_phys_page(phys);
    file->pages[idx] = phys;
    file->nr_frames++;
    shmem_account_page(1);
    if (tmpfs)
        tmpfs->nr_pages++;
    return (uint8_t *)phys_to_virt(phys);
}

static int tmpfs_file_write(tmpfs_file_t *file, const void *buf, size_t count,
                            size_t *written_count, off_t offset)
{
    size_t pos;
    size_t done = 0;
    int ret;

    if (written_count)
        *written_count = 0;
    if (!buf || offset < 0)
        return -EINVAL;

    if (count == 0)
        return 0;

    pos = (size_t)offset;
    if (pos > TMPFS_MAX_WRITE_PAGES * TMPFS_PAGE ||
        count > TMPFS_MAX_WRITE_PAGES * TMPFS_PAGE - pos)
        return -EFBIG;
    ret = tmpfs_reserve_slots(file, (pos + count + TMPFS_PAGE - 1) / TMPFS_PAGE);
    if (ret != 0)
        return ret;

    /* Linux generic_perform_write: a short write stops at the first error. */
    while (done < count)
    {
        size_t idx = (pos + done) / TMPFS_PAGE;
        size_t in_page = (pos + done) % TMPFS_PAGE;
        size_t chunk = TMPFS_PAGE - in_page;
        uint8_t *page;
        int err = 0;

        if (chunk > count - done)
            chunk = count - done;
        page = tmpfs_page_for_write(file, idx, &err);
        if (!page)
        {
            if (done == 0)
                return err;
            break;
        }
        memcpy(page + in_page, (const uint8_t *)buf + done, chunk);
        done += chunk;
    }

    if (pos + done > file->size)
        file->size = pos + done;
    tmpfs_times_modified(&file->times);
    if (written_count)
        *written_count = done;
    
    return 0;
}

int tmpfs_write_file(const char *path, const void *buf, size_t count, size_t *written_count, off_t offset)
{
    tmpfs_file_t *file;
    int err;

    if (written_count)
        *written_count = 0;
    if (!path)
        return -EINVAL;
    file = tmpfs_file_at(path, &err);
    if (!file)
        return err;
    return tmpfs_file_write(file, buf, count, written_count, offset);
}

static int tmpfs_link(const char *oldpath, const char *newpath)
{
    if (!oldpath || !newpath)
        return -EINVAL;

    tmpfs_data_t *tmpfs = tmpfs_get_instance_for_path(oldpath);
    if (!tmpfs || tmpfs_get_instance_for_path(newpath) != tmpfs)
        return -EXDEV;

    const char *old_rel = tmpfs_get_relative_path(oldpath, tmpfs->mount_point);
    const char *new_rel = tmpfs_get_relative_path(newpath, tmpfs->mount_point);
    if (!old_rel || !new_rel)
        return -EINVAL;

    tmpfs_inode_t *src = tmpfs_lookup_inode(tmpfs, old_rel);
    if (!src)
        return -ENOENT;
    if (src->is_dir)
        return -EPERM;
    if (!src->file)
        return -EIO;
    if (tmpfs_lookup_inode(tmpfs, new_rel))
        return -EEXIST;

    char *path_copy __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!path_copy)
        return -ENOMEM;
    if (tmpfs_copy_path(path_copy, VFS_PATH_MAX, new_rel) != 0)
        return -ENAMETOOLONG;

    char *last_slash = strrchr(path_copy, '/');
    const char *linkname = NULL;
    const char *parent_path = NULL;
    if (!last_slash)
    {
        linkname = path_copy;
        parent_path = "/";
    }
    else
    {
        *last_slash = '\0';
        linkname = last_slash + 1;
        parent_path = (path_copy[0] == '\0') ? "/" : path_copy;
    }

    if (strlen(linkname) == 0)
        return -EINVAL;
    if (strlen(linkname) > TMPFS_MAX_NAME_LEN)
        return -ENAMETOOLONG;

    tmpfs_inode_t *parent = tmpfs_lookup_inode(tmpfs, parent_path);
    if (!parent || !parent->is_dir)
        return -ENOENT;

    tmpfs_inode_t *dst = tmpfs_alloc_inode(tmpfs);
    if (!dst)
        return -ENOSPC;

    dst->is_dir = false;
    dst->file = src->file;
    dst->file->nlink++;
    dst->file->times.ctime = clock_get_current_time();
    strncpy(dst->name, linkname, TMPFS_MAX_NAME_LEN);
    dst->name[TMPFS_MAX_NAME_LEN] = '\0';
    tmpfs_add_child(parent, dst);

    return 0;
}

static int tmpfs_unlink(const char *path)
{
    if (!path)
        return -EINVAL;
    
    tmpfs_data_t *tmpfs = tmpfs_get_instance_for_path(path);
    if (!tmpfs)
        return -ENODEV;
    
    const char *rel_path = tmpfs_get_relative_path(path, tmpfs->mount_point);
    if (!rel_path)
        return -EINVAL;
    
    tmpfs_inode_t *inode = tmpfs_lookup_inode(tmpfs, rel_path);
    if (!inode)
        return -ENOENT;
    
    if (inode->is_dir)
        return -EISDIR;
    
    /* Cannot unlink root */
    if (inode == tmpfs->root)
        return -EINVAL;
    
    tmpfs_free_inode(tmpfs, inode);
    return 0;
}

/*
 * vfs_ops.rename: move the name @oldpath, a file or a directory with
 * everything below it, to @newpath, which the VFS has made free (Linux
 * shmem_rename2()). The inode keeps its number.
 */
static int tmpfs_rename(const char *oldpath, const char *newpath)
{
    tmpfs_data_t *tmpfs = tmpfs_get_instance_for_path(oldpath);
    const char *old_rel;
    const char *new_rel;
    char *path_copy __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!path_copy)
        return -ENOMEM;
    tmpfs_inode_t *node;
    tmpfs_inode_t *parent;
    tmpfs_inode_t *up;
    char *slash;
    const char *name;

    if (!tmpfs || tmpfs_get_instance_for_path(newpath) != tmpfs)
        return -EXDEV;
    old_rel = tmpfs_get_relative_path(oldpath, tmpfs->mount_point);
    new_rel = tmpfs_get_relative_path(newpath, tmpfs->mount_point);
    if (!old_rel || !new_rel)
        return -EINVAL;
    node = tmpfs_lookup_inode(tmpfs, old_rel);
    if (!node)
        return -ENOENT;
    if (node == tmpfs->root)
        return -EBUSY;
    if (tmpfs_lookup_inode(tmpfs, new_rel))
        return -EEXIST;
    if (tmpfs_copy_path(path_copy, VFS_PATH_MAX, new_rel) != 0)
        return -ENAMETOOLONG;
    slash = strrchr(path_copy, '/');
    if (slash)
    {
        *slash = '\0';
        name = slash + 1;
        parent = tmpfs_lookup_inode(tmpfs, path_copy[0] ? path_copy : "/");
    }
    else
    {
        name = path_copy;
        parent = tmpfs->root;
    }
    if (name[0] == '\0')
        return -EINVAL;
    if (strlen(name) > TMPFS_MAX_NAME_LEN)
        return -ENAMETOOLONG;
    if (!parent || !parent->is_dir)
        return -ENOENT;
    /* A directory never moves below itself. */
    for (up = parent; up; up = up->parent)
    {
        if (up == node)
            return -EINVAL;
    }
    tmpfs_del_child(node);
    strncpy(node->name, name, TMPFS_MAX_NAME_LEN);
    node->name[TMPFS_MAX_NAME_LEN] = '\0';
    tmpfs_add_child(parent, node);
    return 0;
}

static int tmpfs_rmdir(const char *path)
{
    if (!path)
        return -EINVAL;
    
    tmpfs_data_t *tmpfs = tmpfs_get_instance_for_path(path);
    if (!tmpfs)
        return -ENODEV;
    
    const char *rel_path = tmpfs_get_relative_path(path, tmpfs->mount_point);
    if (!rel_path)
        return -EINVAL;
    
    tmpfs_inode_t *inode = tmpfs_lookup_inode(tmpfs, rel_path);
    if (!inode)
        return -ENOENT;
    
    if (!inode->is_dir)
        return -ENOTDIR;
    
    /* Cannot remove root */
    if (inode == tmpfs->root)
        return -EINVAL;
    
    /* Directory must be empty */
    if (inode->children)
        return -ENOTEMPTY;
    
    tmpfs_free_inode(tmpfs, inode);
    return 0;
}

/*
 * tmpfs_chmod - Replace permission bits; keep file type bits in st_mode.
 */
int tmpfs_chmod(const char *path, mode_t mode)
{
    if (!path)
        return -EINVAL;

    tmpfs_inode_t *inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;

    if (inode->file)
        inode->file->mode = (uint16_t)(((uint32_t)inode->file->mode & ~07777U) |
                           ((uint32_t)mode & 07777U));
    else
        inode->mode = (uint16_t)(((uint32_t)inode->mode & ~07777U) |
                     ((uint32_t)mode & 07777U));
    tmpfs_acl_chmod(inode, mode);
    (inode->file ? &inode->file->times : &inode->times)->ctime =
        clock_get_current_time();
    return 0;
}

/*
 * tmpfs_utimens - Set the access and modification times, to now when
 * @times is NULL. vfs_utimens() checked who may.
 */
static int tmpfs_utimens(const char *path, const struct timespec times[2])
{
    tmpfs_inode_t *inode;
    struct tmpfs_times *t;

    if (!path)
        return -EINVAL;
    inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;
    t = inode->file ? &inode->file->times : &inode->times;
    t->ctime = clock_get_current_time();
    t->atime = times ? times[0].tv_sec : t->ctime;
    t->mtime = times ? times[1].tv_sec : t->ctime;
    return 0;
}

static int tmpfs_acl_apply(tmpfs_inode_t *inode, const char *name,
                           const void *value, size_t size)
{
    mode_t mode;
    int not_equiv = 0;
    int ret;

    if (strcmp(name, XATTR_NAME_POSIX_ACL_DEFAULT) == 0)
    {
        if (!inode->is_dir)
            return -EACCES;
        return posix_acl_xattr_valid(value, size);
    }
    if (strcmp(name, XATTR_NAME_POSIX_ACL_ACCESS) != 0)
        return 0;
    ret = posix_acl_xattr_valid(value, size);
    if (ret != 0)
        return ret;
    mode = inode->file ? inode->file->mode : inode->mode;
    ret = posix_acl_equiv_mode(value, size, &mode, &not_equiv);
    if (ret != 0)
        return ret;
    if (inode->file)
        inode->file->mode = (uint16_t)mode;
    else
        inode->mode = (uint16_t)mode;
    (void)not_equiv;
    return 0;
}

static int tmpfs_setxattr(const char *path, const char *name, const void *value,
                          size_t size, int flags)
{
    tmpfs_inode_t *inode;
    struct tmpfs_xattr **slot;
    struct tmpfs_xattr *x;
    int ret;

    if (!path || !name)
        return -EINVAL;
    inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;
    slot = tmpfs_xattr_slot(inode);
    x = tmpfs_xattr_find(*slot, name);
    if ((flags & XATTR_CREATE) && x)
        return -EEXIST;
    if ((flags & XATTR_REPLACE) && !x)
        return -ENODATA;
    ret = tmpfs_acl_apply(inode, name, value, size);
    if (ret != 0)
        return ret;
    if (!x)
    {
        x = kmalloc(sizeof(*x));
        if (!x)
            return -ENOMEM;
        x->name = kmalloc(strlen(name) + 1);
        if (!x->name)
        {
            kfree(x);
            return -ENOMEM;
        }
        memcpy(x->name, name, strlen(name) + 1);
        x->value = NULL;
        x->size = 0;
        x->next = *slot;
        *slot = x;
    }
    else
    {
        kfree(x->value);
        x->value = NULL;
        x->size = 0;
    }
    if (size)
    {
        x->value = kmalloc(size);
        if (!x->value)
            return -ENOMEM;
        memcpy(x->value, value, size);
        x->size = size;
    }
    (inode->file ? &inode->file->times : &inode->times)->ctime =
        clock_get_current_time();
    return 0;
}

static ssize_t tmpfs_getxattr(const char *path, const char *name, void *value,
			      size_t size)
{
    tmpfs_inode_t *inode;
    struct tmpfs_xattr *x;

    if (!path || !name)
        return -EINVAL;
    inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;
    x = tmpfs_xattr_find(*tmpfs_xattr_slot(inode), name);
    if (!x)
        return -ENODATA;
    if (size == 0)
        return (ssize_t)x->size;
    if (size < x->size)
        return -ERANGE;
    if (x->size && value)
        memcpy(value, x->value, x->size);
    return (ssize_t)x->size;
}

static ssize_t tmpfs_listxattr(const char *path, char *list, size_t size)
{
    tmpfs_inode_t *inode;
    struct tmpfs_xattr *x;
    size_t need = 0;
    size_t off = 0;

    if (!path)
        return -EINVAL;
    inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;
    for (x = *tmpfs_xattr_slot(inode); x; x = x->next)
        need += strlen(x->name) + 1;
    if (size == 0)
        return (ssize_t)need;
    if (size < need)
        return -ERANGE;
    for (x = *tmpfs_xattr_slot(inode); x; x = x->next)
    {
        size_t n = strlen(x->name) + 1;

        memcpy(list + off, x->name, n);
        off += n;
    }
    return (ssize_t)need;
}

static int tmpfs_removexattr(const char *path, const char *name)
{
    tmpfs_inode_t *inode;
    struct tmpfs_xattr **slot;
    struct tmpfs_xattr *x;

    if (!path || !name)
        return -EINVAL;
    inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;
    slot = tmpfs_xattr_slot(inode);
    for (; (x = *slot) != NULL; slot = &x->next)
    {
        if (strcmp(x->name, name) != 0)
            continue;
        *slot = x->next;
        kfree(x->name);
        kfree(x->value);
        kfree(x);
        (inode->file ? &inode->file->times : &inode->times)->ctime =
            clock_get_current_time();
        return 0;
    }
    return -ENODATA;
}

static int tmpfs_chown(const char *path, uid_t owner, gid_t group)
{
    if (!path)
        return -EINVAL;

    tmpfs_inode_t *inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;

    if (inode->file)
    {
        if (owner != (uid_t)-1)
            inode->file->uid = (uint32_t)owner;
        if (group != (gid_t)-1)
            inode->file->gid = (uint32_t)group;
        inode->file->times.ctime = clock_get_current_time();
    }
    else
    {
        if (owner != (uid_t)-1)
            inode->uid = (uint32_t)owner;
        if (group != (gid_t)-1)
            inode->gid = (uint32_t)group;
        inode->times.ctime = clock_get_current_time();
    }
    return 0;
}

/*
 * tmpfs_truncate - Set a regular file's length (Linux shmem_setattr). A
 * longer file reads zeros past the old end without allocating; a shorter
 * one frees whole pages past the new end and zeroes the rest of the last
 * page, so growing it again shows zeros.
 */
static void tmpfs_file_truncate(tmpfs_file_t *file, size_t length)
{
    if (length < file->size)
    {
        size_t keep = (length + TMPFS_PAGE - 1) / TMPFS_PAGE;
        size_t tail = length % TMPFS_PAGE;

        tmpfs_free_pages_from(file, keep);
        if (tail != 0 && keep - 1 < file->npages && file->pages[keep - 1])
            memset((uint8_t *)phys_to_virt(file->pages[keep - 1]) + tail, 0,
                   TMPFS_PAGE - tail);
    }
    file->size = length;
    tmpfs_times_modified(&file->times);
}

static int tmpfs_truncate(const char *path, size_t length)
{
    tmpfs_file_t *file;
    int err;

    if (!path)
        return -EINVAL;
    file = tmpfs_file_at(path, &err);
    if (!file)
        return err;
    tmpfs_file_truncate(file, length);
    return 0;
}

/* vfs_inode_ops: a file by number, named or orphaned, or a directory. */
static int tmpfs_istat(struct inode *inode, stat_t *buf)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);
    tmpfs_inode_t *dir;

    if (!buf)
        return -ENOENT;
    if (file)
    {
        tmpfs_file_stat(file, buf);
        return 0;
    }
    dir = tmpfs_dir_by_ino(inode->i_sb->s_fs_info, inode->i_ino);
    if (!dir)
        return -ENOENT;
    tmpfs_node_stat(dir, buf);
    return 0;
}

/* vfs_inode_ops.lookup: the name @name in directory @dir. */
static int tmpfs_ilookup(struct inode *dir, const char *name, stat_t *buf)
{
    tmpfs_inode_t *node = tmpfs_dir_by_ino(dir->i_sb->s_fs_info, dir->i_ino);
    tmpfs_inode_t *child;

    if (!node || !node->is_dir)
        return -ENOTDIR;
    for (child = node->children; child; child = child->sibling)
    {
        if (strcmp(child->name, name) == 0)
        {
            tmpfs_node_stat(child, buf);
            return 0;
        }
    }
    return -ENOENT;
}

static int tmpfs_iread(struct inode *inode, void *buf, size_t count, size_t *done,
                       off_t offset)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);

    if (!file)
        return -ENOENT;
    return tmpfs_file_read(file, buf, count, done, offset);
}

static int tmpfs_iwrite(struct inode *inode, const void *buf, size_t count,
                        size_t *done, off_t offset)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);

    if (!file)
        return -ENOENT;
    return tmpfs_file_write(file, buf, count, done, offset);
}

static int tmpfs_itruncate(struct inode *inode, size_t length)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);

    if (!file)
        return -ENOENT;
    tmpfs_file_truncate(file, length);
    return 0;
}

/*
 * Linux shmem_fallocate(): the pages of the range are allocated (ENOSPC
 * past the mount's size), and the file grows to its end unless
 * FALLOC_FL_KEEP_SIZE; a punched hole reads as zeros from then on, its
 * pages kept, so that every mapping of them sees it.
 */
static int tmpfs_ifallocate(struct inode *inode, int mode, uint64_t offset,
                            uint64_t len)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);
    uint64_t end = offset + len;
    size_t idx;
    int ret;

    if (!file)
        return -ENOENT;
    if (mode & ~(TMPFS_FALLOC_KEEP_SIZE | TMPFS_FALLOC_PUNCH_HOLE))
        return -EOPNOTSUPP;
    if (end > (uint64_t)TMPFS_MAX_WRITE_PAGES * TMPFS_PAGE)
        return -EFBIG;
    if (mode & TMPFS_FALLOC_PUNCH_HOLE)
    {
        for (idx = offset / TMPFS_PAGE; idx < file->npages && idx * TMPFS_PAGE < end; idx++)
        {
            uint64_t from = idx * TMPFS_PAGE > offset ? idx * TMPFS_PAGE : offset;
            uint64_t to = (idx + 1) * TMPFS_PAGE < end ? (idx + 1) * TMPFS_PAGE : end;

            if (file->pages[idx])
                memset((uint8_t *)phys_to_virt(file->pages[idx]) + from % TMPFS_PAGE,
                       0, to - from);
        }
        tmpfs_times_modified(&file->times);
        return 0;
    }
    ret = tmpfs_reserve_slots(file, (size_t)((end + TMPFS_PAGE - 1) / TMPFS_PAGE));
    if (ret != 0)
        return ret;
    for (idx = offset / TMPFS_PAGE; idx * TMPFS_PAGE < end; idx++)
    {
        if (!tmpfs_page_for_write(file, idx, &ret))
            return ret;
    }
    if (!(mode & TMPFS_FALLOC_KEEP_SIZE) && end > file->size)
    {
        file->size = (size_t)end;
        tmpfs_times_modified(&file->times);
    }
    return 0;
}

static void tmpfs_ievict(struct inode *inode)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);

    if (file && file->nlink == 0)
        tmpfs_file_free(file);
}

/*
 * vfs_inode_ops.tmpfile (Linux shmem_tmpfile()): a file in no directory,
 * link count 0, freed by tmpfs_ievict() unless tmpfs_ilink() names it.
 */
static int tmpfs_itmpfile(struct inode *dir, mode_t mode, stat_t *st)
{
    tmpfs_data_t *tmpfs = dir->i_sb->s_fs_info;
    tmpfs_inode_t *node = tmpfs_dir_by_ino(tmpfs, dir->i_ino);
    const struct ir0_task_cred *cr = ir0_current_cred();
    tmpfs_file_t *file;

    if (!node || !node->is_dir)
        return -ENOTDIR;
    file = kmalloc(sizeof(*file));
    if (!file)
        return -ENOMEM;
    file->ino = ++tmpfs_last_ino;
    file->mode = (uint16_t)(S_IFREG | (mode & 07777));
    file->uid = cr ? cr->euid : ROOT_UID;
    file->gid = cr ? cr->egid : ROOT_GID;
    tmpfs_times_new(&file->times);
    file->nlink = 0;
    file->sb = tmpfs;
    file->hnext = *tmpfs_file_slot(file->ino);
    *tmpfs_file_slot(file->ino) = file;
    tmpfs_file_stat(file, st);
    return 0;
}

/* vfs_inode_ops.link: the name @name in @dir for the open file @inode. */
static int tmpfs_ilink(struct inode *inode, struct inode *dir,
                       const char *name)
{
    tmpfs_data_t *tmpfs = dir->i_sb->s_fs_info;
    tmpfs_inode_t *parent = tmpfs_dir_by_ino(tmpfs, dir->i_ino);
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);
    tmpfs_inode_t *dst;

    if (!parent || !parent->is_dir)
        return -ENOTDIR;
    if (!file)
        return -EPERM;
    if (strlen(name) > TMPFS_MAX_NAME_LEN)
        return -ENAMETOOLONG;
    dst = tmpfs_alloc_inode(tmpfs);
    if (!dst)
        return -ENOSPC;
    dst->is_dir = false;
    dst->file = file;
    file->nlink++;
    file->times.ctime = clock_get_current_time();
    strncpy(dst->name, name, TMPFS_MAX_NAME_LEN);
    dst->name[TMPFS_MAX_NAME_LEN] = '\0';
    tmpfs_add_child(parent, dst);
    return 0;
}

static int tmpfs_fill_super(struct super_block *vsb, const char *dir)
{
    tmpfs_data_t *tmpfs = tmpfs_get_instance(dir);

    if (!tmpfs)
        return -ENODEV;
    tmpfs->vsb = vsb;
    vsb->s_fs_info = tmpfs;
    return 0;
}

/* What @ia names, and the change time (Linux shmem_setattr()). */
static void tmpfs_apply_attr(uint16_t *mode, uint32_t *uid, uint32_t *gid,
                             struct tmpfs_times *times, const struct iattr *ia)
{
    if (ia->ia_valid & ATTR_MODE)
        *mode = (uint16_t)(((uint32_t)*mode & ~07777U) | ((uint32_t)ia->ia_mode & 07777U));
    if (ia->ia_valid & ATTR_UID)
        *uid = (uint32_t)ia->ia_uid;
    if (ia->ia_valid & ATTR_GID)
        *gid = (uint32_t)ia->ia_gid;
    times->ctime = clock_get_current_time();
}

static int tmpfs_isetattr(struct inode *inode, const struct iattr *ia)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);
    tmpfs_inode_t *dir;

    if (file)
    {
        tmpfs_apply_attr(&file->mode, &file->uid, &file->gid, &file->times, ia);
        if (ia->ia_valid & ATTR_MODE)
            tmpfs_acl_chmod_list(&file->xattrs, ia->ia_mode);
        return 0;
    }
    dir = tmpfs_dir_by_ino(inode->i_sb->s_fs_info, inode->i_ino);
    if (!dir)
        return -ENOENT;
    tmpfs_apply_attr(&dir->mode, &dir->uid, &dir->gid, &dir->times, ia);
    if (ia->ia_valid & ATTR_MODE)
        tmpfs_acl_chmod_list(&dir->xattrs, ia->ia_mode);
    return 0;
}

static const struct vfs_inode_ops tmpfs_inode_ops = {
    .lookup   = tmpfs_ilookup,
    .stat     = tmpfs_istat,
    .read     = tmpfs_iread,
    .write    = tmpfs_iwrite,
    .truncate = tmpfs_itruncate,
    .fallocate = tmpfs_ifallocate,
    .evict    = tmpfs_ievict,
    .tmpfile  = tmpfs_itmpfile,
    .link     = tmpfs_ilink,
    .setattr  = tmpfs_isetattr,
};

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
static int devpts_statfs(const char *path, struct ir0_statfs *buf)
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

static int tmpfs_readdir(const char *path, struct vfs_dirent *entries, int max_entries)
{
    if (!path || !entries || max_entries <= 0)
        return -EINVAL;

    tmpfs_inode_t *inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;

    if (!inode->is_dir)
        return -ENOTDIR;

    int count = 0;

    /* Standard "." and ".." first (DT_DIR), then children */
    if (count < max_entries) {
        strncpy(entries[count].name, ".", sizeof(entries[count].name) - 1);
        entries[count].name[sizeof(entries[count].name) - 1] = '\0';
        entries[count].type = DT_DIR;
        count++;
    }
    if (count < max_entries) {
        strncpy(entries[count].name, "..", sizeof(entries[count].name) - 1);
        entries[count].name[sizeof(entries[count].name) - 1] = '\0';
        entries[count].type = DT_DIR;
        count++;
    }

    tmpfs_inode_t *child = inode->children;

    while (child && count < max_entries) {
        strncpy(entries[count].name, child->name, sizeof(entries[count].name) - 1);
        entries[count].name[sizeof(entries[count].name) - 1] = '\0';
        entries[count].type = child->file ? S_DT(child->file->mode) : DT_DIR;
        entries[count].off = child->ino;
        entries[count].ino = child->file ? child->file->ino : child->ino;
        count++;
        child = child->sibling;
    }

    return count;
}
