/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dir.c
 * Description: tmpfs: the entries of a directory.
 */

#include "tmpfs_internal.h"

void tmpfs_add_child(tmpfs_inode_t *parent, tmpfs_inode_t *inode)
{
    tmpfs_inode_t **link = &parent->children;

    /* A renamed name keeps its number: it goes to its place by it. */
    while (*link && (*link)->ino < inode->ino)
        link = &(*link)->sibling;
    inode->parent = parent;
    inode->sibling = *link;
    *link = inode;
    parent->nr_subdirs += inode->is_dir;
    tmpfs_times_modified(&parent->times);
}

/* Take @inode out of its parent's list. */
void tmpfs_del_child(tmpfs_inode_t *inode)
{
    tmpfs_inode_t **link;

    if (!inode->parent)
        return;
    tmpfs_times_modified(&inode->parent->times);
    inode->parent->nr_subdirs -= inode->is_dir;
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

int tmpfs_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max)
{
    tmpfs_inode_t *node = tmpfs_dir_of(dir);

    if (!node)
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
