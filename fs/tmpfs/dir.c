/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dir.c
 * Description: tmpfs names: create, unlink, rename and readdir
 */

#include "tmpfs_internal.h"



tmpfs_data_t *tmpfs_get_instance(const char *mount_point)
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
tmpfs_data_t *tmpfs_get_instance_for_path(const char *path)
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
const char *tmpfs_get_relative_path(const char *full_path, const char *mount_point)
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
tmpfs_inode_t *tmpfs_alloc_inode(tmpfs_data_t *tmpfs)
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

tmpfs_inode_t *tmpfs_dir_by_ino(tmpfs_data_t *tmpfs, ino_t ino)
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
tmpfs_file_t **tmpfs_file_slot(uint32_t ino)
{
    return &tmpfs_files[ino % TMPFS_FILE_BUCKETS];
}

tmpfs_file_t *tmpfs_file_by_ino(ino_t ino)
{
    tmpfs_file_t *file;

    for (file = *tmpfs_file_slot((uint32_t)ino); file; file = file->hnext)
    {
        if (file->ino == ino)
            return file;
    }
    return NULL;
}

void tmpfs_add_child(tmpfs_inode_t *parent, tmpfs_inode_t *inode)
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
void tmpfs_del_child(tmpfs_inode_t *inode)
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

tmpfs_inode_t *tmpfs_lookup_inode(tmpfs_data_t *tmpfs, const char *rel_path)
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
struct vfs_ops tmpfs_fs_ops = {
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
tmpfs_inode_t *tmpfs_find_inode(const char *path)
{
    tmpfs_data_t *tmpfs = tmpfs_get_instance_for_path(path);
    if (!tmpfs)
        return NULL;
    
    const char *rel_path = tmpfs_get_relative_path(path, tmpfs->mount_point);
    return tmpfs_lookup_inode(tmpfs, rel_path);
}
int tmpfs_mkdir(const char *path, mode_t mode)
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
int tmpfs_new_file(const char *path, mode_t mode, dev_t rdev,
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
int tmpfs_mknod(const char *path, mode_t mode, dev_t rdev)
{
    return tmpfs_new_file(path, mode, rdev, NULL);
}

/* vfs_ops.symlink: the target is the file's contents (Linux shmem). */
int tmpfs_symlink(const char *target, const char *linkpath)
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

int tmpfs_readlink(const char *path, char *buf, size_t buflen)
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
tmpfs_file_t *tmpfs_file_at(const char *path, int *err)
{
    tmpfs_inode_t *inode = tmpfs_find_inode(path);

    *err = -ENOENT;
    if (!inode)
        return NULL;
    *err = inode->is_dir ? -EISDIR : -EIO;
    return inode->file;
}

int tmpfs_link(const char *oldpath, const char *newpath)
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

int tmpfs_unlink(const char *path)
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
int tmpfs_rename(const char *oldpath, const char *newpath)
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

int tmpfs_rmdir(const char *path)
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
int tmpfs_list_dir(tmpfs_inode_t *inode, struct vfs_dirent *entries,
			  int max_entries)
{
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

int tmpfs_readdir(const char *path, struct vfs_dirent *entries, int max_entries)
{
    tmpfs_inode_t *inode;

    if (!path || !entries || max_entries <= 0)
        return -EINVAL;
    inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;
    if (!inode->is_dir)
        return -ENOTDIR;
    return tmpfs_list_dir(inode, entries, max_entries);
}

int tmpfs_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max)
{
    tmpfs_inode_t *node = tmpfs_dir_by_ino(dir->i_sb->s_fs_info, dir->i_ino);

    if (!node)
        return -ENOENT;
    if (!node->is_dir)
        return -ENOTDIR;
    return tmpfs_list_dir(node, entries, max);
}

tmpfs_inode_t *tmpfs_child_named(tmpfs_inode_t *dir, const char *name)
{
    tmpfs_inode_t *child;

    for (child = dir->children; child; child = child->sibling)
    {
        if (strcmp(child->name, name) == 0)
            return child;
    }
    return NULL;
}

int tmpfs_imkdir(struct inode *dir, const char *name, mode_t mode)
{
    tmpfs_data_t *tmpfs = dir->i_sb->s_fs_info;
    tmpfs_inode_t *parent = tmpfs_dir_by_ino(tmpfs, dir->i_ino);
    tmpfs_inode_t *node;
    const struct ir0_task_cred *cr = ir0_current_cred();
    mode_t umask_value = (mode_t)(cr ? cr->umask : DEFAULT_UMASK);

    if (!parent || !parent->is_dir)
        return -ENOTDIR;
    if (!name[0] || strlen(name) > TMPFS_MAX_NAME_LEN)
        return -EINVAL;
    if (tmpfs_child_named(parent, name))
        return -EEXIST;
    node = tmpfs_alloc_inode(tmpfs);
    if (!node)
        return -ENOSPC;
    node->mode = S_IFDIR | ((mode & 01777) & ~umask_value);
    node->uid = cr ? cr->euid : ROOT_UID;
    node->gid = cr ? cr->egid : ROOT_GID;
    node->is_dir = true;
    strncpy(node->name, name, TMPFS_MAX_NAME_LEN);
    node->name[TMPFS_MAX_NAME_LEN] = '\0';
    tmpfs_add_child(parent, node);
    tmpfs_dir_hash(node);
    return 0;
}

int tmpfs_new_in(struct inode *dir, const char *name, mode_t mode,
			dev_t rdev, tmpfs_file_t **out)
{
    tmpfs_data_t *tmpfs = dir->i_sb->s_fs_info;
    tmpfs_inode_t *parent = tmpfs_dir_by_ino(tmpfs, dir->i_ino);
    tmpfs_inode_t *node;
    tmpfs_file_t *file;
    const struct ir0_task_cred *cr = ir0_current_cred();

    if (!parent || !parent->is_dir)
        return -ENOTDIR;
    if (!name[0] || strlen(name) > TMPFS_MAX_NAME_LEN)
        return -EINVAL;
    if (tmpfs_child_named(parent, name))
        return -EEXIST;
    node = tmpfs_alloc_inode(tmpfs);
    if (!node)
        return -ENOSPC;
    file = kmalloc(sizeof(*file));
    if (!file)
    {
        tmpfs_drop_inode(tmpfs, node);
        return -ENOMEM;
    }
    memset(file, 0, sizeof(*file));
    file->ino = node->ino;
    file->mode = (uint16_t)((mode & S_IFMT) | (mode & 07777));
    file->rdev = rdev;
    file->uid = cr ? cr->euid : ROOT_UID;
    file->gid = cr ? cr->egid : ROOT_GID;
    tmpfs_times_new(&file->times);
    file->nlink = 1;
    file->sb = tmpfs;
    file->hnext = *tmpfs_file_slot(file->ino);
    *tmpfs_file_slot(file->ino) = file;
    node->file = file;
    node->is_dir = false;
    strncpy(node->name, name, TMPFS_MAX_NAME_LEN);
    node->name[TMPFS_MAX_NAME_LEN] = '\0';
    tmpfs_add_child(parent, node);
    if (out)
        *out = file;
    return 0;
}

int tmpfs_icreate(struct inode *dir, const char *name, mode_t mode)
{
    const struct ir0_task_cred *cr = ir0_current_cred();
    mode_t umask_value = (mode_t)(cr ? cr->umask : DEFAULT_UMASK);

    return tmpfs_new_in(dir, name, S_IFREG | (mode & ~umask_value & 07777), 0,
			NULL);
}

int tmpfs_imknod(struct inode *dir, const char *name, mode_t mode, dev_t rdev)
{
    return tmpfs_new_in(dir, name, mode, rdev, NULL);
}

int tmpfs_iunlink(struct inode *dir, const char *name)
{
    tmpfs_data_t *tmpfs = dir->i_sb->s_fs_info;
    tmpfs_inode_t *parent = tmpfs_dir_by_ino(tmpfs, dir->i_ino);
    tmpfs_inode_t *node;

    if (!parent || !parent->is_dir)
        return -ENOTDIR;
    node = tmpfs_child_named(parent, name);
    if (!node)
        return -ENOENT;
    if (node->is_dir)
        return -EISDIR;
    if (node == tmpfs->root)
        return -EINVAL;
    tmpfs_free_inode(tmpfs, node);
    return 0;
}

int tmpfs_irmdir(struct inode *dir, const char *name)
{
    tmpfs_data_t *tmpfs = dir->i_sb->s_fs_info;
    tmpfs_inode_t *parent = tmpfs_dir_by_ino(tmpfs, dir->i_ino);
    tmpfs_inode_t *node;

    if (!parent || !parent->is_dir)
        return -ENOTDIR;
    node = tmpfs_child_named(parent, name);
    if (!node)
        return -ENOENT;
    if (!node->is_dir)
        return -ENOTDIR;
    if (node == tmpfs->root)
        return -EINVAL;
    if (node->children)
        return -ENOTEMPTY;
    tmpfs_free_inode(tmpfs, node);
    return 0;
}

int tmpfs_irename(struct inode *old_dir, const char *old_name,
			 struct inode *new_dir, const char *new_name)
{
    tmpfs_data_t *tmpfs = old_dir->i_sb->s_fs_info;
    tmpfs_inode_t *oparent;
    tmpfs_inode_t *nparent;
    tmpfs_inode_t *node;
    tmpfs_inode_t *up;

    if (new_dir->i_sb != old_dir->i_sb)
        return -EXDEV;
    oparent = tmpfs_dir_by_ino(tmpfs, old_dir->i_ino);
    nparent = tmpfs_dir_by_ino(tmpfs, new_dir->i_ino);
    if (!oparent || !nparent || !oparent->is_dir || !nparent->is_dir)
        return -ENOTDIR;
    node = tmpfs_child_named(oparent, old_name);
    if (!node)
        return -ENOENT;
    if (node == tmpfs->root)
        return -EBUSY;
    if (!new_name[0] || strlen(new_name) > TMPFS_MAX_NAME_LEN)
        return -EINVAL;
    if (tmpfs_child_named(nparent, new_name))
        return -EEXIST;
    for (up = nparent; up; up = up->parent)
    {
        if (up == node)
            return -EINVAL;
    }
    tmpfs_del_child(node);
    strncpy(node->name, new_name, TMPFS_MAX_NAME_LEN);
    node->name[TMPFS_MAX_NAME_LEN] = '\0';
    tmpfs_add_child(nparent, node);
    return 0;
}

int tmpfs_isymlink(struct inode *dir, const char *name, const char *target)
{
    tmpfs_file_t *file = NULL;
    size_t len = strlen(target);
    size_t done = 0;
    int ret = tmpfs_new_in(dir, name, S_IFLNK | 0777, 0, &file);

    if (ret != 0 || len == 0)
        return ret;
    ret = tmpfs_file_write(file, target, len, &done, 0);
    if (ret == 0 && done != len)
        ret = -ENOSPC;
    if (ret != 0)
        (void)tmpfs_iunlink(dir, name);
    return ret;
}

int tmpfs_ireadlink(struct inode *inode, char *buf, size_t buflen)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);
    size_t done = 0;
    int ret;

    if (!file || !S_ISLNK(file->mode))
        return -EINVAL;
    ret = tmpfs_file_read(file, buf, buflen - 1, &done, 0);
    if (ret != 0)
        return ret;
    buf[done] = '\0';
    return (int)file->size;
}
