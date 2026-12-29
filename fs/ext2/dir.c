/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: dir.c
 * Description: ext2: the entries of a directory.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "ext2.h"
#include <ir0/errno.h>
#include <string.h>
#include <ir0/kmem.h>
#include <ir0/rbtree.h>

/*
 * In-memory index of one directory. The on-disk hashed index is not kept
 * (a change clears EXT2_INDEX_FL), so a lookup used to scan every block.
 * The names sit in an rb tree; the array keeps the order getdents walks.
 * A directory past DIR_INDEX_MAX is not indexed and is scanned as before.
 */
#define DIR_INDEX_SLOTS 8

#define DIR_INDEX_MAX 8192
#define EXT2_DIRENT_HEAD ((uint32_t)sizeof(struct ext2_dirent))

struct dir_name
{
	struct rb_node rb;
	uint32_t ino;
	uint8_t type;
	char name[];
};

struct dir_index
{
	uint32_t ino;
	int count;
	int cap;
	struct dir_name **names;
	struct rb_root by_name;
};

/* ext2_vol.dir_lock guards it, and every index from its find to its last use. */
struct ext2_dir_cache
{
	unsigned clock;
	struct dir_index slot[DIR_INDEX_SLOTS];
};

/* A directory and one of its blocks, checked: its entries end at its end. */
struct ext2_dir
{
	struct ext2_inode inode;
	uint32_t ino;
	uint32_t blocks;
	uint32_t block;
	uint8_t *buf;
};

static uint32_t ext2_rec_len(size_t name_len)
{
	return (EXT2_DIRENT_HEAD + (uint32_t)name_len + 3U) & ~3U;
}

static struct ext2_dirent *ext2_entry(const struct ext2_dir *d, uint32_t off)
{
	return (struct ext2_dirent *)(d->buf + off);
}

/* Linux ext2_set_de_type(). */
static uint8_t ext2_type_of_mode(mode_t mode)
{
	static const uint8_t type[16] = {
		[S_IFREG >> 12] = 1, [S_IFDIR >> 12] = 2, [S_IFCHR >> 12] = 3,
		[S_IFBLK >> 12] = 4, [S_IFIFO >> 12] = 5, [S_IFSOCK >> 12] = 6,
		[S_IFLNK >> 12] = 7,
	};

	return type[(mode & S_IFMT) >> 12];
}

static uint8_t ext2_entry_dtype(const struct ext2_vol *v,
				const struct ext2_dirent *de)
{
	static const uint8_t dt[8] = {
		DT_UNKNOWN, DT_REG, DT_DIR, DT_CHR, DT_BLK, DT_FIFO, DT_SOCK,
		DT_LNK,
	};

	if (!(v->super.s_feature_incompat & EXT2_FEATURE_INCOMPAT_FILETYPE) ||
	    de->file_type >= sizeof(dt))
		return DT_UNKNOWN;
	return dt[de->file_type];
}

/* ext2_dir_close() it also after an error. */
static int ext2_dir_open(struct ext2_vol *v, uint32_t ino, struct ext2_dir *d)
{
	int ret;

	d->buf = NULL;
	d->ino = ino;
	ret = ext2_read_inode(v, ino, &d->inode);
	if (ret != 0)
		return ret;
	if (!S_ISDIR(d->inode.i_mode))
		return -ENOTDIR;
	d->blocks = d->inode.i_size / v->block_size;
	d->buf = kmalloc(v->block_size);
	return d->buf ? 0 : -ENOMEM;
}

static void ext2_dir_close(struct ext2_dir *d)
{
	kfree(d->buf);
}

/* Read block @index of @d. -EIO for entries that do not fit in it. */
static int ext2_dir_load(struct ext2_vol *v, struct ext2_dir *d, uint32_t index)
{
	uint32_t off;
	int ret;

	ret = ext2_bmap(v, d->ino, &d->inode, index, NULL, &d->block, NULL);
	if (ret == 0 && d->block == 0)
		ret = -EIO;
	if (ret == 0)
		ret = ext2_dev_read(v, ext2_block_pos(v, d->block), d->buf,
				    v->block_size);
	if (ret != 0)
		return ret;
	for (off = 0; off < v->block_size; off += ext2_entry(d, off)->rec_len)
	{
		const struct ext2_dirent *de = ext2_entry(d, off);

		if (v->block_size - off < EXT2_DIRENT_HEAD ||
		    de->rec_len < ext2_rec_len(de->name_len) ||
		    de->rec_len % 4 != 0 || de->rec_len > v->block_size - off ||
		    de->inode > v->super.s_inodes_count)
			return -EIO;
	}
	return 0;
}

static int ext2_dir_store(struct ext2_vol *v, struct ext2_dir *d)
{
	int ret = ext2_dev_write(v, ext2_block_pos(v, d->block), d->buf,
				 v->block_size);

	if (ret != 0)
		return ret;
	d->inode.i_mtime = ext2_now();
	d->inode.i_ctime = d->inode.i_mtime;
	return ext2_write_inode_data(v, d->ino, &d->inode);
}

static int ext2_entry_is(const struct ext2_dirent *de, const char *name,
			 size_t len)
{
	return de->inode != 0 && de->name_len == len &&
	       memcmp(de->name, name, len) == 0;
}

static void ext2_entry_set(struct ext2_vol *v, struct ext2_dirent *de,
			   uint32_t rec_len, const char *name, uint32_t ino,
			   mode_t mode)
{
	size_t len = strlen(name);

	de->inode = ino;
	de->rec_len = (uint16_t)rec_len;
	de->name_len = (uint8_t)len;
	de->file_type = 0;
	if (v->super.s_feature_incompat & EXT2_FEATURE_INCOMPAT_FILETYPE)
		de->file_type = ext2_type_of_mode(mode);
	memcpy(de->name, name, len);
}

static int dir_name_cmp(const char *name, size_t len, const struct dir_name *ent)
{
	size_t n = strlen(ent->name);
	int cmp = memcmp(name, ent->name, len < n ? len : n);

	if (cmp != 0)
		return cmp;
	return len < n ? -1 : len > n;
}

static struct dir_name *dir_name_find(const struct dir_index *idx,
				      const char *name, size_t len)
{
	struct rb_node *node = idx->by_name.rb_node;

	while (node)
	{
		struct dir_name *ent = rb_entry(node, struct dir_name, rb);
		int cmp = dir_name_cmp(name, len, ent);

		if (cmp == 0)
			return ent;
		node = cmp < 0 ? node->rb_left : node->rb_right;
	}
	return NULL;
}

static void dir_name_insert(struct dir_index *idx, struct dir_name *ent)
{
	struct rb_node **link = &idx->by_name.rb_node;
	struct rb_node *parent = NULL;

	while (*link)
	{
		struct dir_name *at = rb_entry(*link, struct dir_name, rb);

		parent = *link;
		link = dir_name_cmp(ent->name, strlen(ent->name), at) < 0 ?
		       &(*link)->rb_left : &(*link)->rb_right;
	}
	rb_link_node(&ent->rb, parent, link);
	rb_insert(&ent->rb, &idx->by_name);
}

static void dir_index_drop(struct dir_index *idx)
{
	int i;

	for (i = 0; i < idx->count; i++)
		kfree(idx->names[i]);
	kfree(idx->names);
	idx->names = NULL;
	idx->count = 0;
	idx->cap = 0;
	idx->ino = 0;
	idx->by_name.rb_node = NULL;
}

/* Room for one more name. The nodes already in the tree do not move. */
static int dir_index_room(struct dir_index *idx)
{
	struct dir_name **grown;
	int cap = idx->cap ? idx->cap * 2 : 16;
	int i;

	if (idx->count < idx->cap)
		return 0;
	grown = kmalloc((size_t)cap * sizeof(*grown));
	if (!grown)
		return -ENOMEM;
	for (i = 0; i < idx->count; i++)
		grown[i] = idx->names[i];
	kfree(idx->names);
	idx->names = grown;
	idx->cap = cap;
	return 0;
}

static struct dir_index *dir_index_slot(struct ext2_dir_cache *dirs,
					uint32_t ino)
{
	unsigned i;

	for (i = 0; i < DIR_INDEX_SLOTS; i++)
	{
		if (dirs->slot[i].ino == ino)
			return &dirs->slot[i];
	}
	return NULL;
}

/*
 * The index of @dir, built by one scan. NULL: scan the disk. dir_lock held,
 * and the names of @dir do not change.
 */
static struct dir_index *dir_index_get(struct ext2_vol *v, uint32_t dir)
{
	struct ext2_dir_cache *dirs = v->dirs;
	struct dir_index *idx;
	struct ext2_dir d;
	uint32_t index;
	int ret;

	if (!dirs)
	{
		dirs = kcalloc(1, sizeof(*dirs));
		if (!dirs)
			return NULL;
		v->dirs = dirs;
	}
	idx = dir_index_slot(dirs, dir);
	if (idx)
		return idx;
	idx = &dirs->slot[dirs->clock++ % DIR_INDEX_SLOTS];
	dir_index_drop(idx);
	ret = ext2_dir_open(v, dir, &d);
	for (index = 0; ret == 0 && index < d.blocks; index++)
	{
		uint32_t off;

		ret = ext2_dir_load(v, &d, index);
		for (off = 0; ret == 0 && off < v->block_size;
		     off += ext2_entry(&d, off)->rec_len)
		{
			const struct ext2_dirent *de = ext2_entry(&d, off);
			struct dir_name *ent;

			if (de->inode == 0)
				continue;
			if (idx->count == DIR_INDEX_MAX)
			{
				ret = -E2BIG;
				break;
			}
			ret = dir_index_room(idx);
			if (ret != 0)
				break;
			ent = kmalloc(sizeof(*ent) + de->name_len + 1);
			if (!ent)
			{
				ret = -ENOMEM;
				break;
			}
			memcpy(ent->name, de->name, de->name_len);
			ent->name[de->name_len] = '\0';
			ent->ino = de->inode;
			ent->type = ext2_entry_dtype(v, de);
			idx->names[idx->count++] = ent;
			if (!dir_name_find(idx, ent->name, de->name_len))
				dir_name_insert(idx, ent);
		}
	}
	ext2_dir_close(&d);
	if (ret != 0)
	{
		dir_index_drop(idx);
		return NULL;
	}
	idx->ino = dir;
	return idx;
}

void ext2_dir_forget(struct ext2_vol *v, uint32_t dir)
{
	struct dir_index *idx;

	mutex_lock(&v->dir_lock);
	idx = v->dirs ? dir_index_slot(v->dirs, dir) : NULL;
	if (idx)
		dir_index_drop(idx);
	mutex_unlock(&v->dir_lock);
}

void ext2_dir_cache_free(struct ext2_vol *v)
{
	unsigned i;

	if (!v->dirs)
		return;
	for (i = 0; i < DIR_INDEX_SLOTS; i++)
		dir_index_drop(&v->dirs->slot[i]);
	kfree(v->dirs);
	v->dirs = NULL;
}

/* ext2_dir_find() in the index: 1 when there is none of @dir. */
static int dir_index_find(struct ext2_vol *v, uint32_t dir, const char *name,
			  size_t len, uint32_t *ino)
{
	const struct dir_index *idx;
	const struct dir_name *ent;
	int ret = 1;

	mutex_lock(&v->dir_lock);
	idx = dir_index_get(v, dir);
	if (idx)
	{
		ent = dir_name_find(idx, name, len);
		ret = ent ? 0 : -ENOENT;
		if (ent)
			*ino = ent->ino;
	}
	mutex_unlock(&v->dir_lock);
	return ret;
}

int ext2_dir_find(struct ext2_vol *v, uint32_t dir, const char *name,
		  size_t len, uint32_t *ino)
{
	struct ext2_dir d;
	uint32_t index;
	uint32_t off;
	int ret = dir_index_find(v, dir, name, len, ino);

	if (ret <= 0)
		return ret;
	ret = ext2_dir_open(v, dir, &d);
	for (index = 0; ret == 0 && index < d.blocks; index++)
	{
		ret = ext2_dir_load(v, &d, index);
		for (off = 0; ret == 0 && off < v->block_size;
		     off += ext2_entry(&d, off)->rec_len)
		{
			if (!ext2_entry_is(ext2_entry(&d, off), name, len))
				continue;
			*ino = ext2_entry(&d, off)->inode;
			ext2_dir_close(&d);
			return 0;
		}
	}
	ext2_dir_close(&d);
	return ret != 0 ? ret : -ENOENT;
}

/* Put the entry in the block in @d if it has room: 1 when it has. */
static int ext2_dir_fit(struct ext2_vol *v, struct ext2_dir *d,
			const char *name, uint32_t child, mode_t mode)
{
	uint32_t need = ext2_rec_len(strlen(name));
	uint32_t off;

	for (off = 0; off < v->block_size; off += ext2_entry(d, off)->rec_len)
	{
		struct ext2_dirent *de = ext2_entry(d, off);
		uint32_t used = de->inode ? ext2_rec_len(de->name_len) : 0;
		uint32_t room = de->rec_len - used;

		if (room < need)
			continue;
		if (used != 0)
			de->rec_len = (uint16_t)used;
		ext2_entry_set(v, ext2_entry(d, off + used), room, name, child,
			       mode);
		return 1;
	}
	return 0;
}

int ext2_dir_add(struct ext2_vol *v, uint32_t dir, const char *name,
		 uint32_t child, mode_t mode)
{
	struct ext2_dir d;
	struct ext2_ahead one = { .want = 1 };
	uint32_t index;
	int ret = ext2_dir_open(v, dir, &d);

	for (index = 0; ret == 0 && index < d.blocks; index++)
	{
		ret = ext2_dir_load(v, &d, index);
		if (ret == 0 && ext2_dir_fit(v, &d, name, child, mode))
		{
			ret = ext2_dir_store(v, &d);
			ext2_dir_close(&d);
			if (ret == 0)
				ext2_dir_forget(v, dir);
			return ret;
		}
	}
	if (ret == 0)
		ret = ext2_bmap(v, dir, &d.inode, d.blocks, &one, &d.block, NULL);
	if (ret == 0)
	{
		memset(d.buf, 0, v->block_size);
		ext2_entry_set(v, ext2_entry(&d, 0), v->block_size, name, child,
			       mode);
		d.inode.i_size += v->block_size;
		ret = ext2_dir_store(v, &d);
	}
	ext2_dir_close(&d);
	if (ret == 0)
		ext2_dir_forget(v, dir);
	return ret;
}

int ext2_dir_remove(struct ext2_vol *v, uint32_t dir, const char *name)
{
	struct ext2_dir d;
	size_t len = strlen(name);
	uint32_t index;
	int ret = ext2_dir_open(v, dir, &d);

	for (index = 0; ret == 0 && index < d.blocks; index++)
	{
		struct ext2_dirent *before = NULL;
		uint32_t off;

		ret = ext2_dir_load(v, &d, index);
		for (off = 0; ret == 0 && off < v->block_size;
		     off += ext2_entry(&d, off)->rec_len)
		{
			struct ext2_dirent *de = ext2_entry(&d, off);

			if (!ext2_entry_is(de, name, len))
			{
				before = de;
				continue;
			}
			if (before)
				before->rec_len += de->rec_len;
			de->inode = 0;
			ret = ext2_dir_store(v, &d);
			ext2_dir_close(&d);
			if (ret == 0)
				ext2_dir_forget(v, dir);
			return ret;
		}
	}
	ext2_dir_close(&d);
	return ret != 0 ? ret : -ENOENT;
}

int ext2_dir_init(struct ext2_vol *v, uint32_t dir, struct ext2_inode *inode,
		  uint32_t parent)
{
	struct ext2_dir d = { .ino = dir };
	struct ext2_ahead one = { .want = 1 };
	uint32_t dot = ext2_rec_len(1);
	int ret;

	d.buf = kmalloc(v->block_size);
	if (!d.buf)
		return -ENOMEM;
	ret = ext2_bmap(v, dir, inode, 0, &one, &d.block, NULL);
	if (ret == 0)
	{
		memset(d.buf, 0, v->block_size);
		ext2_entry_set(v, ext2_entry(&d, 0), dot, ".", dir, S_IFDIR);
		ext2_entry_set(v, ext2_entry(&d, dot), v->block_size - dot, "..",
			       parent, S_IFDIR);
		inode->i_size = v->block_size;
		ret = ext2_dev_write(v, ext2_block_pos(v, d.block), d.buf,
				     v->block_size);
	}
	ext2_dir_close(&d);
	return ret;
}

int ext2_dir_set(struct ext2_vol *v, uint32_t dir, const char *name,
		 uint32_t child, mode_t mode)
{
	struct ext2_dir d;
	size_t len = strlen(name);
	uint32_t index;
	uint32_t off;
	int ret = ext2_dir_open(v, dir, &d);

	for (index = 0; ret == 0 && index < d.blocks; index++)
	{
		ret = ext2_dir_load(v, &d, index);
		for (off = 0; ret == 0 && off < v->block_size;
		     off += ext2_entry(&d, off)->rec_len)
		{
			struct ext2_dirent *de = ext2_entry(&d, off);

			if (!ext2_entry_is(de, name, len))
				continue;
			de->inode = child;
			if (v->super.s_feature_incompat &
			    EXT2_FEATURE_INCOMPAT_FILETYPE)
				de->file_type = ext2_type_of_mode(mode);
			ret = ext2_dir_store(v, &d);
			ext2_dir_close(&d);
			if (ret == 0)
				ext2_dir_forget(v, dir);
			return ret;
		}
	}
	ext2_dir_close(&d);
	return ret != 0 ? ret : -ENOENT;
}

int ext2_dir_empty(struct ext2_vol *v, uint32_t dir)
{
	struct ext2_dir d;
	uint32_t index;
	uint32_t off;
	int ret = ext2_dir_open(v, dir, &d);

	for (index = 0; ret == 0 && index < d.blocks; index++)
	{
		ret = ext2_dir_load(v, &d, index);
		for (off = 0; ret == 0 && off < v->block_size;
		     off += ext2_entry(&d, off)->rec_len)
		{
			const struct ext2_dirent *de = ext2_entry(&d, off);

			if (de->inode != 0 && !ext2_entry_is(de, ".", 1) &&
			    !ext2_entry_is(de, "..", 2))
				ret = -ENOTEMPTY;
		}
	}
	ext2_dir_close(&d);
	return ret;
}

/* ext2_dir_list() from the index: -ENOENT when there is none of @dir. */
static int dir_index_list(struct ext2_vol *v, uint32_t dir,
			  struct vfs_dirent *entries, int max)
{
	const struct dir_index *idx;
	int ret = -ENOENT;
	int i;

	mutex_lock(&v->dir_lock);
	idx = dir_index_get(v, dir);
	for (i = 0; idx && i < idx->count && i < max; i++)
	{
		const struct dir_name *ent = idx->names[i];

		memcpy(entries[i].name, ent->name, strlen(ent->name) + 1);
		entries[i].type = ent->type;
		entries[i].ino = ent->ino;
	}
	if (idx)
		ret = i;
	mutex_unlock(&v->dir_lock);
	return ret;
}

int ext2_dir_list(struct ext2_vol *v, uint32_t dir, struct vfs_dirent *entries,
		  int max)
{
	struct ext2_dir d;
	uint32_t index;
	uint32_t off;
	int count = 0;
	int ret = dir_index_list(v, dir, entries, max);

	if (ret >= 0)
		return ret;
	ret = ext2_dir_open(v, dir, &d);

	for (index = 0; ret == 0 && index < d.blocks && count < max; index++)
	{
		ret = ext2_dir_load(v, &d, index);
		for (off = 0; ret == 0 && off < v->block_size && count < max;
		     off += ext2_entry(&d, off)->rec_len)
		{
			const struct ext2_dirent *de = ext2_entry(&d, off);

			if (de->inode == 0)
				continue;
			memcpy(entries[count].name, de->name, de->name_len);
			entries[count].name[de->name_len] = '\0';
			entries[count].type = ext2_entry_dtype(v, de);
			entries[count].ino = de->inode;
			count++;
		}
	}
	ext2_dir_close(&d);
	return ret != 0 ? ret : count;
}

int ext2_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max)
{
	return ext2_dir_list(ext2_vol_of(dir), (uint32_t)dir->i_ino, entries, max);
}
