/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: namei.c
 * Description: FAT16: names, made, moved and removed.
 */

#include "fat16_internal.h"

int fat16_icreate(struct inode *dir, const char *name, mode_t mode)
{
	struct fat16_inode *fi = dir->i_private;
	struct fat16_ent_ref slot;
	struct fat16_ent_ref existing;
	int at_root;
	uint16_t cluster;
	int ret;

	(void)mode;
	ret = fat16_dir_where(fi, &at_root, &cluster);
	if (ret != 0)
		return ret;
	if (fat16_find_in_dir(fi->v, at_root, cluster, name, &existing) == 0)
		return -EEXIST;
	ret = fat16_find_free_slot(fi->v, at_root, cluster, &slot);
	if (ret != 0)
		return ret;
	memset(&slot.de, 0, sizeof(slot.de));
	ret = fat16_encode_83(name, slot.de.name);
	if (ret != 0)
		return ret;
	slot.de.attr = FAT_ATTR_ARCH;
	return fat16_write_dirent_at(fi->v, &slot);
}

int fat16_imkdir(struct inode *dir, const char *name, mode_t mode)
{
	struct fat16_inode *fi = dir->i_private;
	struct fat16_ent_ref slot;
	struct fat16_ent_ref existing;
	int at_root;
	uint16_t cluster;
	uint16_t neu;
	int ret;

	(void)mode;
	ret = fat16_dir_where(fi, &at_root, &cluster);
	if (ret != 0)
		return ret;
	if (fat16_find_in_dir(fi->v, at_root, cluster, name, &existing) == 0)
		return -EEXIST;
	ret = fat16_alloc_cluster(fi->v, &neu);
	if (ret != 0)
		return ret;
	ret = fat16_init_subdir(fi->v, neu, cluster, at_root);
	if (ret != 0)
	{
		fat16_free_chain(fi->v, neu);
		return ret;
	}
	ret = fat16_find_free_slot(fi->v, at_root, cluster, &slot);
	if (ret == 0)
	{
		memset(&slot.de, 0, sizeof(slot.de));
		ret = fat16_encode_83(name, slot.de.name);
	}
	if (ret != 0)
	{
		fat16_free_chain(fi->v, neu);
		return ret;
	}
	slot.de.attr = FAT_ATTR_DIR;
	slot.de.cluster_lo = neu;
	return fat16_write_dirent_at(fi->v, &slot);
}

/* The entry @ref lost its name: its clusters go, or when its last user does. */
static int fat16_lost_name(struct fat16_inode *fi, const struct fat16_ent_ref *ref)
{
	struct inode *held = inode_orphan(fi->v->sb, fat16_ref_ino(ref));

	if (held)
	{
		struct fat16_inode *open = held->i_private;

		open->ref = *ref;
		open->ref.detached = 1;
		return 0;
	}
	return ref->de.cluster_lo >= 2 ? fat16_free_chain(fi->v, ref->de.cluster_lo)
				       : 0;
}

int fat16_iunlink(struct inode *dir, const char *name)
{
	struct fat16_inode *fi = dir->i_private;
	struct fat16_ent_ref ref;
	int at_root;
	uint16_t cluster;
	int ret = fat16_dir_where(fi, &at_root, &cluster);

	if (ret != 0)
		return ret;
	ret = fat16_find_in_dir(fi->v, at_root, cluster, name, &ref);
	if (ret != 0)
		return ret;
	if (ref.de.attr & FAT_ATTR_DIR)
		return -EISDIR;
	ret = fat16_lost_name(fi, &ref);
	if (ret != 0)
		return ret;
	ref.de.name[0] = 0xE5;
	return fat16_write_dirent_at(fi->v, &ref);
}

int fat16_irmdir(struct inode *dir, const char *name)
{
	struct fat16_inode *fi = dir->i_private;
	struct fat16_ent_ref ref;
	int at_root;
	uint16_t cluster;
	int empty;
	int ret = fat16_dir_where(fi, &at_root, &cluster);

	if (ret != 0)
		return ret;
	ret = fat16_find_in_dir(fi->v, at_root, cluster, name, &ref);
	if (ret != 0)
		return ret;
	if (!(ref.de.attr & FAT_ATTR_DIR))
		return -ENOTDIR;
	empty = fat16_dir_is_empty(fi->v, ref.de.cluster_lo);
	if (empty < 0)
		return empty;
	if (!empty)
		return -ENOTEMPTY;
	ret = fat16_free_chain(fi->v, ref.de.cluster_lo);
	if (ret != 0)
		return ret;
	ref.de.name[0] = 0xE5;
	return fat16_write_dirent_at(fi->v, &ref);
}

/*
 * inode_operations.rename (Linux vfat_rename()). In one directory the entry
 * stays where it is with another name; to another one it takes a new slot, and
 * over a file the slot of that one,
 * which is the inode number too: an open file goes along.
 */
int fat16_irename(struct inode *old_dir, const char *old_name,
		  struct inode *new_dir, const char *new_name)
{
	struct fat16_inode *from = old_dir->i_private;
	struct fat16_inode *to = new_dir->i_private;
	struct fat16_ent_ref ref;
	struct fat16_ent_ref slot;
	struct fat16_ent_ref gone;
	struct inode *held;
	uint8_t name[sizeof(ref.de.name)];
	uint16_t old_cluster;
	uint16_t new_cluster;
	int old_root;
	int new_root;
	int replaces;
	int ret = fat16_dir_where(from, &old_root, &old_cluster);

	if (ret == 0)
		ret = fat16_dir_where(to, &new_root, &new_cluster);
	if (ret == 0)
		ret = fat16_find_in_dir(from->v, old_root, old_cluster, old_name, &ref);
	if (ret == 0)
		ret = fat16_encode_83(new_name, name);
	if (ret != 0)
		return ret;
	ret = fat16_find_in_dir(to->v, new_root, new_cluster, new_name, &gone);
	if (ret != 0 && ret != -ENOENT)
		return ret;
	replaces = ret == 0;
	if (replaces && fat16_ref_ino(&gone) == fat16_ref_ino(&ref))
		return 0;
	if (replaces && (gone.de.attr & FAT_ATTR_DIR))
	{
		ret = fat16_dir_is_empty(to->v, gone.de.cluster_lo);
		if (ret <= 0)
			return ret < 0 ? ret : -ENOTEMPTY;
	}
	if (!replaces && old_root == new_root && old_cluster == new_cluster)
	{
		memcpy(ref.de.name, name, sizeof(name));
		return fat16_write_dirent_at(from->v, &ref);
	}
	/* A replaced name keeps its entry: one write changes its file. */
	slot = gone;
	ret = replaces ? 0 : fat16_find_free_slot(to->v, new_root, new_cluster, &slot);
	if (ret != 0)
		return ret;
	slot.de = ref.de;
	memcpy(slot.de.name, name, sizeof(name));
	ret = fat16_write_dirent_at(to->v, &slot);
	if (ret == 0 && (ref.de.attr & FAT_ATTR_DIR))
		ret = fat16_set_parent(to->v, ref.de.cluster_lo, new_root, new_cluster);
	if (ret != 0)
		return ret;
	/* First the inode of the old file leaves the number. */
	if (replaces)
		ret = fat16_lost_name(to, &gone);
	if (ret != 0)
		return ret;
	held = inode_renumber(from->v->sb, fat16_ref_ino(&ref), fat16_ref_ino(&slot));
	if (held)
		((struct fat16_inode *)held->i_private)->ref = slot;
	ref.de.name[0] = 0xE5;
	return fat16_write_dirent_at(from->v, &ref);
}

/* inode_operations.lookup: the entry @name of directory @dir. */
int fat16_ilookup(struct inode *dir, const char *name, stat_t *st)
{
	struct fat16_inode *fi = dir->i_private;
	struct fat16_ent_ref ref;
	int ret;

	if (!fi)
		return -ENOENT;
	if (fi->root)
	{
		ret = fat16_find_in_dir(fi->v, 1, 0, name, &ref);
	}
	else
	{
		ret = fat16_inode_ref(fi);
		if (ret != 0)
			return ret;
		if (!(fi->ref.de.attr & FAT_ATTR_DIR))
			return -ENOTDIR;
		ret = fat16_find_in_dir(fi->v, 0, fi->ref.de.cluster_lo, name, &ref);
	}
	if (ret != 0)
		return -ENOENT;
	fat16_fill_stat(&ref, st);
	return 0;
}

const struct inode_operations fat16_inode_ops = {
	.lookup = fat16_ilookup,
	.stat = fat16_istat,
	.readdir = fat16_ireaddir,
	.create = fat16_icreate,
	.mkdir = fat16_imkdir,
	.unlink = fat16_iunlink,
	.rmdir = fat16_irmdir,
	.setattr = fat16_isetattr,
	.rename = fat16_irename,
};
