/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dir.c
 * Description: simplefs names and directories
 */

#include "simplefs_internal.h"


int simplefs_validate_entry_name(const char *name)
{
    size_t len = strlen(name);

    if (len == 0 || len > SIMPLEFS_MAX_NAME_LEN)
        return -EINVAL;
    return 0;
}

int simplefs_relname(const char *mount_path, const char *full_path, char *name, size_t name_sz, int *at_root)
{
    const char *rel;
    const char *slash;

    *at_root = 0;
    if (strcmp(full_path, mount_path) == 0)
    {
        *at_root = 1;
        name[0] = '\0';
        return 0;
    }

    rel = full_path + strlen(mount_path);
    if (rel[0] == '/')
        rel++;
    if (rel[0] == '\0')
    {
        *at_root = 1;
        name[0] = '\0';
        return 0;
    }

    slash = strchr(rel, '/');
    if (slash)
        return -ENOTSUPP;
    if (strlen(rel) >= name_sz)
        return -ENAMETOOLONG;
    strncpy(name, rel, name_sz - 1);
    name[name_sz - 1] = '\0';
    return 0;
}

simplefs_entry_t *simplefs_find_entry(simplefs_store_t *store, const char *name)
{
    for (int i = 0; i < SIMPLEFS_MAX_ENTRIES; i++)
    {
        if (!store->entries[i].in_use)
            continue;
        if (strcmp(store->entries[i].name, name) == 0)
            return &store->entries[i];
    }
    return NULL;
}

simplefs_entry_t *simplefs_alloc_entry(simplefs_store_t *store)
{
    for (int i = 0; i < SIMPLEFS_MAX_ENTRIES; i++)
    {
        if (store->entries[i].in_use)
            continue;
        memset(&store->entries[i], 0, sizeof(store->entries[i]));
        store->entries[i].in_use = 1;
        store->entries[i].ino = ++store->next_ino;
        store->entries[i].mtime = (time_t)(clock_get_uptime_milliseconds() / 1000);
        return &store->entries[i];
    }
    return NULL;
}

int simplefs_mkdir(const char *path, mode_t mode)
{
    char name[SIMPLEFS_MAX_NAME_LEN + 1];
    int at_root = 0;
    int rc = 0;
    simplefs_mount_t *mnt;
    simplefs_entry_t *e;
    const struct ir0_task_cred *cr = ir0_current_cred();
    mode_t umask_value = (mode_t)(cr ? cr->umask : DEFAULT_UMASK);

    mnt = simplefs_context_mount(path, name, &at_root, &rc);
    if (!mnt)
        return rc;
    if (at_root)
        return -EEXIST;
    if (simplefs_validate_entry_name(name) != 0)
        return -EINVAL;
    if (simplefs_find_entry(mnt->store, name))
        return -EEXIST;

    e = simplefs_alloc_entry(mnt->store);
    if (!e)
        return -ENOSPC;
    e->is_dir = 1;
    e->mode = S_IFDIR | ((mode & 0777) & ~umask_value);
    e->uid = cr ? cr->euid : ROOT_UID;
    e->gid = cr ? cr->egid : ROOT_GID;
    strncpy(e->name, name, sizeof(e->name) - 1);
    e->name[sizeof(e->name) - 1] = '\0';
    return 0;
}

int simplefs_create(const char *path, mode_t mode)
{
    char name[SIMPLEFS_MAX_NAME_LEN + 1];
    int at_root = 0;
    int rc = 0;
    simplefs_mount_t *mnt;
    simplefs_entry_t *e;
    const struct ir0_task_cred *cr = ir0_current_cred();
    mode_t umask_value = (mode_t)(cr ? cr->umask : DEFAULT_UMASK);

    mnt = simplefs_context_mount(path, name, &at_root, &rc);
    if (!mnt)
        return rc;
    if (at_root)
        return -EEXIST;
    if (simplefs_validate_entry_name(name) != 0)
        return -EINVAL;

    e = simplefs_find_entry(mnt->store, name);
    if (e)
    {
        if (e->is_dir)
            return -EISDIR;
        return 0;
    }

    e = simplefs_alloc_entry(mnt->store);
    if (!e)
        return -ENOSPC;
    e->is_dir = 0;
    e->mode = S_IFREG | ((mode & 0777) & ~umask_value);
    e->uid = cr ? cr->euid : ROOT_UID;
    e->gid = cr ? cr->egid : ROOT_GID;
    strncpy(e->name, name, sizeof(e->name) - 1);
    e->name[sizeof(e->name) - 1] = '\0';
    return 0;
}

void simplefs_entry_free(simplefs_entry_t *e)
{
    if (e->data)
        kfree(e->data);
    memset(e, 0, sizeof(*e));
}

int simplefs_unlink(const char *path)
{
    char name[SIMPLEFS_MAX_NAME_LEN + 1];
    int at_root = 0;
    int rc = 0;
    simplefs_mount_t *mnt;
    simplefs_entry_t *e;

    mnt = simplefs_context_mount(path, name, &at_root, &rc);
    if (!mnt)
        return rc;
    if (at_root)
        return -EBUSY;

    e = simplefs_find_entry(mnt->store, name);
    if (!e)
        return -ENOENT;
    if (e->is_dir)
        return -EISDIR;
    /* A file still open keeps its data, nameless, until simplefs_ievict(). */
    if (inode_orphan(mnt->sb, e->ino))
    {
        e->name[0] = '\0';
        return 0;
    }
    simplefs_entry_free(e);
    return 0;
}

int simplefs_rmdir(const char *path)
{
    char name[SIMPLEFS_MAX_NAME_LEN + 1];
    int at_root = 0;
    int rc = 0;
    simplefs_mount_t *mnt;
    simplefs_entry_t *e;

    mnt = simplefs_context_mount(path, name, &at_root, &rc);
    if (!mnt)
        return rc;
    if (at_root)
        return -EBUSY;

    e = simplefs_find_entry(mnt->store, name);
    if (!e)
        return -ENOENT;
    if (!e->is_dir)
        return -ENOTDIR;
    memset(e, 0, sizeof(*e));
    return 0;
}

int simplefs_readdir(const char *path, struct vfs_dirent *entries, int max_entries)
{
    char name[SIMPLEFS_MAX_NAME_LEN + 1];
    int at_root = 0;
    int rc = 0;
    int out = 0;
    simplefs_mount_t *mnt;
    simplefs_entry_t *e;

    if (!entries || max_entries <= 0)
        return -EINVAL;
    mnt = simplefs_context_mount(path, name, &at_root, &rc);
    if (!mnt)
        return rc;
    /*
     * The store is flat: an entry's name is its whole path relative to the
     * mount point, so nesting is expressed by '/' inside that name. A
     * directory listing is therefore the set of entries under "<dir>/" whose
     * remainder holds no further separator.
     *
     * Subdirectories used to return 0 here, reporting every one of them as
     * empty: ls showed nothing below the mount root and a recursive rmdir
     * saw no children, so it failed with ENOTEMPTY on a tree it had just
     * been asked to delete. The mount root had the mirror problem, listing
     * nested entries under their full relative name.
     */
    size_t plen = 0;
    char prefix[SIMPLEFS_MAX_NAME_LEN + 2];

    if (!at_root)
    {
        e = simplefs_find_entry(mnt->store, name);
        if (!e)
            return -ENOENT;
        if (!e->is_dir)
            return -ENOTDIR;

        plen = strlen(name);
        if (plen + 2 > sizeof(prefix))
            return -ENAMETOOLONG;
        memcpy(prefix, name, plen);
        prefix[plen++] = '/';
        prefix[plen] = '\0';
    }

    for (int i = 0; i < SIMPLEFS_MAX_ENTRIES && out < max_entries; i++)
    {
        const char *ename;
        const char *child;

        /* An orphan (unlinked, still open) has no name to list. */
        if (!mnt->store->entries[i].in_use ||
            !mnt->store->entries[i].name[0])
            continue;

        ename = mnt->store->entries[i].name;
        if (plen != 0)
        {
            if (strncmp(ename, prefix, plen) != 0)
                continue;
            child = ename + plen;
        }
        else
        {
            child = ename;
        }

        if (child[0] == '\0')
            continue;
        /* Deeper descendant, not an immediate child. */
        if (strchr(child, '/') != NULL)
            continue;

        strncpy(entries[out].name, child, sizeof(entries[out].name) - 1);
        entries[out].name[sizeof(entries[out].name) - 1] = '\0';
        entries[out].type = mnt->store->entries[i].is_dir ? DT_DIR : DT_REG;
        out++;
    }
    return out;
}

int simplefs_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max)
{
    simplefs_mount_t *mnt = dir->i_sb->s_fs_info;
    simplefs_entry_t *e;
    const char *prefix = "";
    size_t plen = 0;
    int out = 0;

    if (!mnt || !mnt->store || !entries || max <= 0)
        return -EINVAL;
    if (dir->i_ino != 0)
    {
        e = simplefs_entry_by_ino(dir);
        if (!e)
            return -ENOENT;
        if (!e->is_dir)
            return -ENOTDIR;
        prefix = e->name;
        plen = strlen(prefix);
    }
    for (int i = 0; i < SIMPLEFS_MAX_ENTRIES && out < max; i++)
    {
        const char *ename;
        const char *child;

        if (!mnt->store->entries[i].in_use || !mnt->store->entries[i].name[0])
            continue;
        ename = mnt->store->entries[i].name;
        if (plen != 0)
        {
            if (strncmp(ename, prefix, plen) != 0 || ename[plen] != '/')
                continue;
            child = ename + plen + 1;
        }
        else
            child = ename;
        if (child[0] == '\0' || strchr(child, '/') != NULL)
            continue;
        strncpy(entries[out].name, child, sizeof(entries[out].name) - 1);
        entries[out].name[sizeof(entries[out].name) - 1] = '\0';
        entries[out].type = mnt->store->entries[i].is_dir ? DT_DIR : DT_REG;
        out++;
    }
    return out;
}

int simplefs_iname(struct inode *dir, const char *name, char *out, size_t out_sz)
{
    simplefs_entry_t *e;
    size_t plen;

    if (!name || !name[0] || strchr(name, '/'))
        return -EINVAL;
    if (dir->i_ino == 0)
    {
        if (strlen(name) >= out_sz)
            return -ENAMETOOLONG;
        memcpy(out, name, strlen(name) + 1);
        return 0;
    }
    e = simplefs_entry_by_ino(dir);
    if (!e || !e->is_dir)
        return -ENOTDIR;
    plen = strlen(e->name);
    if (plen + 1 + strlen(name) >= out_sz)
        return -ENAMETOOLONG;
    memcpy(out, e->name, plen);
    out[plen] = '/';
    memcpy(out + plen + 1, name, strlen(name) + 1);
    return 0;
}

int simplefs_imkdir(struct inode *dir, const char *name, mode_t mode)
{
    simplefs_mount_t *mnt = dir->i_sb->s_fs_info;
    simplefs_entry_t *e;
    char full[SIMPLEFS_MAX_NAME_LEN + 1];
    const struct ir0_task_cred *cr = ir0_current_cred();
    int ret = simplefs_iname(dir, name, full, sizeof(full));

    if (ret != 0)
        return ret;
    if (!mnt || !mnt->store)
        return -ENODEV;
    if (simplefs_find_entry(mnt->store, full))
        return -EEXIST;
    e = simplefs_alloc_entry(mnt->store);
    if (!e)
        return -ENOSPC;
    e->is_dir = 1;
    e->mode = S_IFDIR | ((mode & 0777) & ~(cr ? cr->umask : 0));
    e->uid = cr ? cr->euid : ROOT_UID;
    e->gid = cr ? cr->egid : ROOT_GID;
    strncpy(e->name, full, sizeof(e->name) - 1);
    e->name[sizeof(e->name) - 1] = '\0';
    return 0;
}

int simplefs_icreate(struct inode *dir, const char *name, mode_t mode)
{
    simplefs_mount_t *mnt = dir->i_sb->s_fs_info;
    simplefs_entry_t *e;
    char full[SIMPLEFS_MAX_NAME_LEN + 1];
    const struct ir0_task_cred *cr = ir0_current_cred();
    int ret = simplefs_iname(dir, name, full, sizeof(full));

    if (ret != 0)
        return ret;
    if (!mnt || !mnt->store)
        return -ENODEV;
    e = simplefs_find_entry(mnt->store, full);
    if (e)
        return e->is_dir ? -EISDIR : 0;
    e = simplefs_alloc_entry(mnt->store);
    if (!e)
        return -ENOSPC;
    e->mode = S_IFREG | ((mode & 0777) & ~(cr ? cr->umask : 0));
    e->uid = cr ? cr->euid : ROOT_UID;
    e->gid = cr ? cr->egid : ROOT_GID;
    strncpy(e->name, full, sizeof(e->name) - 1);
    e->name[sizeof(e->name) - 1] = '\0';
    return 0;
}

int simplefs_iunlink(struct inode *dir, const char *name)
{
    simplefs_mount_t *mnt = dir->i_sb->s_fs_info;
    simplefs_entry_t *e;
    char full[SIMPLEFS_MAX_NAME_LEN + 1];
    int ret = simplefs_iname(dir, name, full, sizeof(full));

    if (ret != 0)
        return ret;
    e = mnt && mnt->store ? simplefs_find_entry(mnt->store, full) : NULL;
    if (!e)
        return -ENOENT;
    if (e->is_dir)
        return -EISDIR;
    if (inode_orphan(mnt->sb, e->ino))
    {
        e->name[0] = '\0';
        return 0;
    }
    simplefs_entry_free(e);
    return 0;
}

int simplefs_irmdir(struct inode *dir, const char *name)
{
    simplefs_mount_t *mnt = dir->i_sb->s_fs_info;
    simplefs_entry_t *e;
    char full[SIMPLEFS_MAX_NAME_LEN + 1];
    int ret = simplefs_iname(dir, name, full, sizeof(full));

    if (ret != 0)
        return ret;
    e = mnt && mnt->store ? simplefs_find_entry(mnt->store, full) : NULL;
    if (!e)
        return -ENOENT;
    if (!e->is_dir)
        return -ENOTDIR;
    memset(e, 0, sizeof(*e));
    return 0;
}
