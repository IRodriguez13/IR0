/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: super.c
 * Description: simplefs stores and mounts
 */

#include "simplefs_internal.h"

simplefs_store_t *g_stores[SIMPLEFS_MAX_STORES];
simplefs_mount_t g_mounts[SIMPLEFS_MAX_MOUNTS];


simplefs_store_t *simplefs_find_store(const char *dev)
{
    for (int i = 0; i < SIMPLEFS_MAX_STORES; i++)
    {
        if (!g_stores[i] || !g_stores[i]->in_use)
            continue;
        if (strcmp(g_stores[i]->dev, dev) == 0)
            return g_stores[i];
    }
    return NULL;
}

void simplefs_store_release(simplefs_store_t *store)
{
    int j;

    if (!store || !store->in_use)
        return;

    for (j = 0; j < SIMPLEFS_MAX_ENTRIES; j++)
    {
        if (!store->entries[j].in_use)
            continue;
        if (store->entries[j].data)
        {
            kfree(store->entries[j].data);
            store->entries[j].data = NULL;
        }
    }

    memset(store, 0, sizeof(*store));
}

simplefs_store_t *simplefs_get_or_create_store(const char *dev)
{
    simplefs_store_t *store = simplefs_find_store(dev);
    if (store)
        return store;

    for (int i = 0; i < SIMPLEFS_MAX_STORES; i++)
    {
        simplefs_store_t *st = g_stores[i];

        if (st && st->in_use)
            continue;
        if (!st)
        {
            st = kmalloc(sizeof(*st));
            if (!st)
                return NULL;
            g_stores[i] = st;
        }
        memset(st, 0, sizeof(*st));
        st->in_use = 1;
        st->next_ino = 1;
        strncpy(st->dev, dev, sizeof(st->dev) - 1);
        st->dev[sizeof(st->dev) - 1] = '\0';
        return st;
    }
    return NULL;
}

void simplefs_normalize_mount(const char *src, char *dst, size_t dst_sz)
{
    size_t len;

    strncpy(dst, src, dst_sz - 1);
    dst[dst_sz - 1] = '\0';
    len = strlen(dst);
    while (len > 1 && dst[len - 1] == '/')
    {
        dst[len - 1] = '\0';
        len--;
    }
}

simplefs_mount_t *simplefs_find_mount_for_path(const char *path)
{
    simplefs_mount_t *best = NULL;
    size_t best_len = 0;

    for (int i = 0; i < SIMPLEFS_MAX_MOUNTS; i++)
    {
        size_t mlen;

        if (!g_mounts[i].in_use)
            continue;
        mlen = strlen(g_mounts[i].mount_path);
        if (strncmp(path, g_mounts[i].mount_path, mlen) != 0)
            continue;
        if (!ir0_mount_prefix_boundary_ok(path, g_mounts[i].mount_path, mlen))
            continue;
        if (mlen > best_len)
        {
            best_len = mlen;
            best = &g_mounts[i];
        }
    }
    return best;
}

int simplefs_umount(const char *dir)
{
    char mount_norm[256];

    if (!dir)
        return -EINVAL;

    simplefs_normalize_mount(dir, mount_norm, sizeof(mount_norm));

    for (int i = 0; i < SIMPLEFS_MAX_MOUNTS; i++)
    {
        if (!g_mounts[i].in_use)
            continue;
        if (strcmp(g_mounts[i].mount_path, mount_norm) != 0)
            continue;

        {
            simplefs_store_t *stor = g_mounts[i].store;

            g_mounts[i].in_use = 0;
            g_mounts[i].store = NULL;
            g_mounts[i].mount_path[0] = '\0';

            if (stor)
            {
                if (stor->mount_refcount > 0)
                    stor->mount_refcount--;
                if (stor->mount_refcount == 0)
                    simplefs_store_release(stor);
            }
        }
        return 0;
    }

    return -EINVAL;
}

int simplefs_mount(const char *dev, const char *dir)
{
    char mount_norm[256];
    simplefs_store_t *store;
    simplefs_mount_t *slot = NULL;

    if (!dir)
        return -EINVAL;

    simplefs_normalize_mount(dir, mount_norm, sizeof(mount_norm));

    for (int i = 0; i < SIMPLEFS_MAX_MOUNTS; i++)
    {
        if (g_mounts[i].in_use && strcmp(g_mounts[i].mount_path, mount_norm) == 0)
            return -EBUSY;
        if (!g_mounts[i].in_use && !slot)
            slot = &g_mounts[i];
    }

    /* Do not allocate a store until a mount slot is definitely available.
     * Otherwise EBUSY/ENOSPC leaves an unowned store in the global registry. */
    if (!slot)
        return -ENOSPC;

    store = simplefs_get_or_create_store(dev ? dev : "none");
    if (!store)
        return -ENOMEM;

    memset(slot, 0, sizeof(*slot));
    slot->in_use = 1;
    slot->store = store;
    strncpy(slot->mount_path, mount_norm, sizeof(slot->mount_path) - 1);
    slot->mount_path[sizeof(slot->mount_path) - 1] = '\0';
    store->mount_refcount++;
    return 0;

}

simplefs_mount_t *simplefs_context_mount(const char *path, char *name, int *at_root, int *rc)
{
    simplefs_mount_t *mnt = simplefs_find_mount_for_path(path);
    if (!mnt)
    {
        *rc = -ENODEV;
        return NULL;
    }
    *rc = simplefs_relname(mnt->mount_path, path, name, SIMPLEFS_MAX_NAME_LEN + 1, at_root);
    if (*rc != 0)
        return NULL;
    return mnt;
}

int simplefs_fill_super(struct super_block *sb, const char *dir)
{
    char norm[256];

    simplefs_normalize_mount(dir, norm, sizeof(norm));
    for (int i = 0; i < SIMPLEFS_MAX_MOUNTS; i++)
    {
        if (g_mounts[i].in_use && strcmp(g_mounts[i].mount_path, norm) == 0)
        {
            g_mounts[i].sb = sb;
            sb->s_fs_info = &g_mounts[i];
            return 0;
        }
    }
    return -ENODEV;
}

struct vfs_ops simplefs_ops = {
    .stat = simplefs_stat,
    .mkdir = simplefs_mkdir,
    .create = simplefs_create,
    .unlink = simplefs_unlink,
    .rmdir = simplefs_rmdir,
    .chown = simplefs_chown,
    .chmod = simplefs_chmod,
    .readdir = simplefs_readdir,
    .read = simplefs_read,
    .write = simplefs_write,
    .truncate = simplefs_truncate,
    .iops = &simplefs_inode_ops,
};

struct vfs_fstype simplefs_fs_type = {
    .name = "simplefs",
    .ops = &simplefs_ops,
    .mount = simplefs_mount,
    .umount = simplefs_umount,
    .fill_super = simplefs_fill_super,
    .next = NULL,
};
