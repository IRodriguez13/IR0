/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: super.c
 * Description: simplefs: mounting, its options and the tables.
 */

#include "simplefs_internal.h"

simplefs_store_t *g_stores[SIMPLEFS_MAX_STORES];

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

static int simplefs_fill_super(struct super_block *sb,
                               const struct fs_context *fc)
{
    simplefs_mount_t *mnt = kcalloc(1, sizeof(*mnt));

    if (!mnt)
        return -ENOMEM;
    mnt->store = simplefs_get_or_create_store(fc->source ? fc->source : "none");
    if (!mnt->store)
    {
        kfree(mnt);
        return -ENOMEM;
    }
    mnt->store->mount_refcount++;
    mnt->sb = sb;
    sb->s_fs_info = mnt;
    return 0;
}

static void simplefs_kill_sb(struct super_block *sb)
{
    simplefs_mount_t *mnt = sb->s_fs_info;

    if (!mnt)
        return;
    if (--mnt->store->mount_refcount == 0)
        simplefs_store_release(mnt->store);
    kfree(mnt);
}

static const struct super_operations simplefs_super_ops = {
    .evict_inode = simplefs_ievict,
};

struct file_system_type simplefs_fs_type = {
    .name = "simplefs",
    .s_op = &simplefs_super_ops,
    .i_op = &simplefs_inode_ops,
    .io_op = &simplefs_io_ops,
    .fill_super = simplefs_fill_super,
    .kill_sb = simplefs_kill_sb,
};
