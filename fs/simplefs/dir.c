/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dir.c
 * Description: simplefs: the entries of a directory.
 */

#include "simplefs_internal.h"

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

void simplefs_entry_free(simplefs_entry_t *e)
{
    if (e->data)
        kfree(e->data);
    memset(e, 0, sizeof(*e));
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
