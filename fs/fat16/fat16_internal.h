
/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include "fat16_disk.h"
#include <fs/vfs.h>
#include <ir0/blockdev.h>
#include <ir0/buffer.h>
#include <ir0/kmem.h>
#include <ir0/errno.h>
#include <ir0/inode.h>
#include <ir0/mount_prefix.h>
#include <ir0/stat.h>
#include <string.h>

#define FAT16_MAX_MOUNTS      4
#define FAT16_MAX_PATH        256
#define FAT16_MAX_NAME          12
#define FAT16_ROOT_MAX        512
#define FAT16_CLUSTER_EOF   0xFFF8U
#define FAT16_CLUSTER_FREE  0x0000U
#define FAT16_CLUSTER_BAD   0xFFF7U

struct fat16_vol
{
	int in_use;
	dev_t dev;
	char mount_path[FAT16_MAX_PATH];
	uint32_t base_lba;
	uint16_t bytes_per_sector;
	uint8_t sectors_per_cluster;
	uint16_t reserved_sectors;
	uint8_t num_fats;
	uint16_t root_entry_count;
	uint16_t fat_sectors;
	uint32_t root_dir_sectors;
	uint32_t first_data_sector;
	uint32_t total_sectors;
	uint32_t data_clusters;
	struct super_block *sb; /* the VFS mount (fill_super) */
};

extern struct fat16_vol g_vols[FAT16_MAX_MOUNTS];

struct fat16_dirent
{
	uint8_t name[11];
	uint8_t attr;
	uint8_t reserved;
	uint8_t ctime_tenth;
	uint16_t ctime;
	uint16_t cdate;
	uint16_t adate;
	uint16_t cluster_hi;
	uint16_t mtime;
	uint16_t mdate;
	uint16_t cluster_lo;
	uint32_t size;
} __attribute__((packed));

#define FAT_ATTR_RO    0x01U
#define FAT_ATTR_DIR   0x10U
#define FAT_ATTR_LFN   0x0FU
#define FAT_ATTR_ARCH  0x20U


struct fat16_ent_ref
{
	int at_root;
	uint16_t dir_cluster; /* start cluster of containing dir if !at_root */
	uint32_t index;       /* entry index within that directory */
	int detached;         /* the slot is gone (unlinked, still open) */
	struct fat16_dirent de;
};

/*
 * i_private of a FAT16 inode (Linux msdos_inode_info): where its directory
 * entry is, and, once it is unlinked, the last copy of that entry.
 */
struct fat16_inode
{
	struct fat16_vol *v;
	int root; /* the root directory, which has no entry (ino 0) */
	struct fat16_ent_ref ref;
};

int fat16_read_sector(struct fat16_vol *v, uint32_t rel_lba, void *buf);
int fat16_write_sector(struct fat16_vol *v, uint32_t rel_lba, const void *buf);
int fat16_disk_probe_bpb(const uint8_t sector[512], uint16_t *bytes_per_sector_out);
int fat16_load_bpb(struct fat16_vol *v, const uint8_t *sector);
int fat16_find_fat16_partition(dev_t dev, uint32_t *lba_out);
int fat16_bad_83_char(char c);
uint32_t fat16_cluster_lba(struct fat16_vol *v, uint16_t cluster);
uint16_t fat16_get_fat(struct fat16_vol *v, uint16_t cluster);
int fat16_set_fat(struct fat16_vol *v, uint16_t cluster, uint16_t value);
uint16_t fat16_next_cluster(struct fat16_vol *v, uint16_t cluster);
int fat16_alloc_cluster(struct fat16_vol *v, uint16_t *out);
int fat16_free_chain(struct fat16_vol *v, uint16_t start);
int fat16_zero_cluster(struct fat16_vol *v, uint16_t cluster);
ino_t fat16_ref_ino(const struct fat16_ent_ref *ref);
void fat16_format_dirent_name(const struct fat16_dirent *de, char *out, size_t out_sz);
int fat16_name_match(const char *want, const struct fat16_dirent *de);
int fat16_encode_83(const char *name, uint8_t out[11]);
int fat16_read_root_raw(struct fat16_vol *v, uint8_t **buf_out, uint32_t *bytes_out);
int fat16_write_root_raw(struct fat16_vol *v, const uint8_t *buf);
int fat16_write_dirent_at(struct fat16_vol *v, const struct fat16_ent_ref *ref);
int fat16_dir_is_empty(struct fat16_vol *v, uint16_t dir_cluster);
char *fat16_strtok(char *s, char **save);
int fat16_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max);
int fat16_dir_where(struct fat16_inode *fi, int *at_root, uint16_t *cluster);
int fat16_icreate(struct inode *dir, const char *name, mode_t mode);
int fat16_imkdir(struct inode *dir, const char *name, mode_t mode);
int fat16_iunlink(struct inode *dir, const char *name);
int fat16_irmdir(struct inode *dir, const char *name);
int fat16_irename(struct inode *old_dir, const char *old_name,
		  struct inode *new_dir, const char *new_name);
int fat16_ensure_size(struct fat16_vol *v, struct fat16_ent_ref *ref, size_t need);
void fat16_fill_stat(const struct fat16_ent_ref *ref, stat_t *buf);
int fat16_inode_ref(struct fat16_inode *fi);
int fat16_iopen(struct inode *inode, const char *path);
int fat16_istat(struct inode *inode, stat_t *buf);
int fat16_itruncate(struct inode *inode, size_t length);
int fat16_ilookup(struct inode *dir, const char *name, stat_t *st);
void fat16_ievict(struct inode *inode);
void fat16_irelease(struct inode *inode);
struct fat16_vol *fat16_find_mount(const char *vfs_path, char *rel, size_t rel_sz, int *at_root);
int fat16_read_sectors(struct fat16_vol *v, uint32_t rel_lba, uint8_t count, void *buf);
int fat16_write_sectors(struct fat16_vol *v, uint32_t rel_lba, uint8_t count, const void *buf);
int fat16_bad_83_char(char c);
int fat16_resolve_path(struct fat16_vol *v, const char *rel, int want_parent, char *leaf_out, size_t leaf_sz, struct fat16_ent_ref *out, int *parent_at_root, uint16_t *parent_cluster);
ino_t fat16_ref_ino(const struct fat16_ent_ref *ref);
int fat16_load_dir_buf(struct fat16_vol *v, int at_root, uint16_t dir_cluster, uint8_t **buf_out, uint32_t *bytes_out);
int fat16_store_dir_buf(struct fat16_vol *v, int at_root, uint16_t dir_cluster, const uint8_t *buf, uint32_t bytes);
int fat16_find_in_dir(struct fat16_vol *v, int at_root, uint16_t dir_cluster, const char *name, struct fat16_ent_ref *out);
int fat16_find_free_slot(struct fat16_vol *v, int at_root, uint16_t dir_cluster, struct fat16_ent_ref *out);
int fat16_init_subdir(struct fat16_vol *v, uint16_t cluster, uint16_t parent_cluster, int parent_at_root);
int fat16_read_file(struct fat16_vol *v, const struct fat16_dirent *de, void *buf, size_t count, size_t *nread, off_t offset);
int fat16_write_file(struct fat16_vol *v, struct fat16_ent_ref *ref, const void *buf, size_t count, size_t *nwrote, off_t offset);
int fat16_iread(struct inode *inode, void *buf, size_t count, size_t *done, off_t offset);
int fat16_iwrite(struct inode *inode, const void *buf, size_t count, size_t *done, off_t offset);
