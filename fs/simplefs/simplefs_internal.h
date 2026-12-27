
/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <fs/vfs.h>
#include <ir0/inode.h>
#include <config.h>
#include <ir0/kmem.h>
#include <ir0/errno.h>
#include <ir0/mount_prefix.h>
#include <ir0/stat.h>
#include <ir0/clock.h>
#include <ir0/cred.h>
#include <string.h>

#define SIMPLEFS_MAX_STORES 16
#define SIMPLEFS_MAX_MOUNTS 32
#define SIMPLEFS_MAX_ENTRIES 128
#define SIMPLEFS_MAX_NAME_LEN 63
#define SIMPLEFS_MAX_FILE_SIZE 65536

typedef struct simplefs_entry
{
    int in_use;
    int is_dir;
    char name[SIMPLEFS_MAX_NAME_LEN + 1];
    mode_t mode;
    uid_t uid;
    gid_t gid;
    uint32_t ino;
    uint8_t *data;
    size_t size;
    time_t mtime;
} simplefs_entry_t;

typedef struct simplefs_store
{
    int in_use;
    int mount_refcount;
    char dev[64];
    uint32_t next_ino;
    simplefs_entry_t entries[SIMPLEFS_MAX_ENTRIES];
} simplefs_store_t;

typedef struct simplefs_mount
{
    int in_use;
    char mount_path[256];
    simplefs_store_t *store;
    struct super_block *sb; /* the VFS mount (fill_super) */
} simplefs_mount_t;

/*
 * A slot is allocated the first time a store needs it and then reused,
 * never freed: a released store is only cleared, as before, so nothing
 * that still points at it reads freed memory. Unused slots cost no RAM
 * and the image carries no 230 KiB array.
 */
extern simplefs_store_t *g_stores[SIMPLEFS_MAX_STORES];
extern simplefs_mount_t g_mounts[SIMPLEFS_MAX_MOUNTS];


extern const struct vfs_inode_ops simplefs_inode_ops;
simplefs_store_t *simplefs_find_store(const char *dev);
void simplefs_store_release(simplefs_store_t *store);
simplefs_store_t *simplefs_get_or_create_store(const char *dev);
void simplefs_normalize_mount(const char *src, char *dst, size_t dst_sz);
simplefs_mount_t *simplefs_find_mount_for_path(const char *path);
int simplefs_umount(const char *dir);
int simplefs_mount(const char *dev, const char *dir);
simplefs_mount_t *simplefs_context_mount(const char *path, char *name, int *at_root, int *rc);
int simplefs_fill_super(struct super_block *sb, const char *dir);
int simplefs_validate_entry_name(const char *name);
int simplefs_relname(const char *mount_path, const char *full_path, char *name, size_t name_sz, int *at_root);
simplefs_entry_t *simplefs_find_entry(simplefs_store_t *store, const char *name);
simplefs_entry_t *simplefs_alloc_entry(simplefs_store_t *store);
int simplefs_mkdir(const char *path, mode_t mode);
int simplefs_create(const char *path, mode_t mode);
void simplefs_entry_free(simplefs_entry_t *e);
int simplefs_unlink(const char *path);
int simplefs_rmdir(const char *path);
int simplefs_readdir(const char *path, struct vfs_dirent *entries, int max_entries);
int simplefs_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max);
int simplefs_iname(struct inode *dir, const char *name, char *out, size_t out_sz);
int simplefs_imkdir(struct inode *dir, const char *name, mode_t mode);
int simplefs_icreate(struct inode *dir, const char *name, mode_t mode);
int simplefs_iunlink(struct inode *dir, const char *name);
int simplefs_irmdir(struct inode *dir, const char *name);
int simplefs_stat_entry(simplefs_entry_t *e, stat_t *buf);
void simplefs_root_stat(stat_t *buf);
int simplefs_stat(const char *path, stat_t *buf);
int simplefs_read_entry(simplefs_entry_t *e, void *buf, size_t count, size_t *bytes_read, off_t offset);
int simplefs_read(const char *path, void *buf, size_t count, size_t *bytes_read, off_t offset);
int simplefs_write_entry(simplefs_entry_t *e, const void *buf, size_t count, size_t *bytes_written, off_t offset);
int simplefs_write(const char *path, const void *buf, size_t count, size_t *bytes_written, off_t offset);
int simplefs_chown(const char *path, uid_t owner, gid_t group);
int simplefs_chmod(const char *path, mode_t mode);
int simplefs_truncate_entry(simplefs_entry_t *e, size_t length);
int simplefs_truncate(const char *path, size_t length);
simplefs_entry_t *simplefs_entry_by_ino(struct inode *inode);
int simplefs_istat(struct inode *inode, stat_t *buf);
int simplefs_ilookup(struct inode *dir, const char *name, stat_t *buf);
void simplefs_ievict(struct inode *inode);
int simplefs_iread(struct inode *inode, void *buf, size_t count, size_t *done, off_t offset);
int simplefs_iwrite(struct inode *inode, const void *buf, size_t count, size_t *done, off_t offset);
int simplefs_itruncate(struct inode *inode, size_t length);
