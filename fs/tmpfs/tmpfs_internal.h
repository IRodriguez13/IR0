/* SPDX-License-Identifier: GPL-3.0-only */
/* Private tmpfs state shared by the operation files. */
#pragma once

#include <fs/vfs.h>
#include "tmpfs.h"
#include <errno.h>
#include <linux/limits.h>
#include <linux/xattr.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <ir0/clock.h>
#include <ir0/cred.h>
#include <ir0/errno.h>
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <ir0/mm_alloc.h>
#include <ir0/mm_port.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/posix_acl.h>
#include <ir0/stat.h>
#include <ir0/statfs.h>
#include <ir0/vmstat.h>

#define TMPFS_MAX_NAME_LEN 255
#define TMPFS_MAX_DIRS 32
#define TMPFS_PAGE ((size_t)IR0_MM_PAGE_SIZE)
/* Linux FALLOC_FL_KEEP_SIZE and FALLOC_FL_PUNCH_HOLE. */
#define TMPFS_FALLOC_KEEP_SIZE 0x1
#define TMPFS_FALLOC_PUNCH_HOLE 0x2
/* Largest file size a write may reach (the page table is one array). */
#define TMPFS_MAX_WRITE_PAGES ((size_t)1 << 20)

/* The times of inode(7). */
struct tmpfs_times
{
    time_t atime;
    time_t mtime;
    time_t ctime;
};

/* One extended attribute (Linux simple_xattr). */
struct tmpfs_xattr
{
    char *name;
    void *value;
    size_t size;
    struct tmpfs_xattr *next;
};

/*
 * Regular-file contents live in whole pages (Linux shmem): pages[i] is the
 * physical frame holding bytes [i * TMPFS_PAGE, (i + 1) * TMPFS_PAGE), or 0
 * for a hole that reads as zeros. Only written pages are allocated.
 */
typedef struct tmpfs_file
{
    uint32_t ino;
    uint16_t mode;
    uint32_t uid;
    uint32_t gid;
    size_t size;
    size_t npages;     /* slots in pages[] */
    uintptr_t *pages;
    size_t nr_frames;  /* allocated frames, for st_blocks */
    dev_t rdev;        /* device nodes */
    struct tmpfs_times times;
    uint32_t nlink;
    struct tmpfs_data *sb; /* the mount it is charged to */
    struct tmpfs_file *hnext;
    struct tmpfs_xattr *xattrs;
} tmpfs_file_t;

typedef struct tmpfs_inode
{
    uint32_t ino;
    uint16_t mode;
    uint32_t uid;
    uint32_t gid;
    bool is_dir;
    char name[TMPFS_MAX_NAME_LEN + 1];
    tmpfs_file_t *file; /* shared regular-file inode; NULL for directories */
    struct tmpfs_inode *parent;
    struct tmpfs_inode *children;
    struct tmpfs_inode *sibling;
    struct tmpfs_inode *hnext; /* tmpfs_dirs chain (directories) */
    struct tmpfs_times times;
    struct tmpfs_xattr *xattrs;
} tmpfs_inode_t;

/*
 * One mount. Linux shmem limits: size and nr_inodes both default to half
 * of RAM (in pages); every name counts as an inode, as in shmem_link().
 */
typedef struct tmpfs_data
{
    struct super_block *vsb; /* the VFS mount (fill_super) */
    tmpfs_inode_t *root;
    size_t nr_inodes;
    size_t max_inodes;
    size_t nr_pages;
    size_t max_pages;
    char mount_point[256];  /* Mount point path (e.g., "/tmp") */
} tmpfs_data_t;

void tmpfs_del_child(tmpfs_inode_t *inode);
int tmpfs_file_read(tmpfs_file_t *file, void *buf, size_t count,
                    size_t *read_count, off_t offset);
int tmpfs_file_write(tmpfs_file_t *file, const void *buf, size_t count,
                     size_t *written_count, off_t offset);

static inline void tmpfs_xattrs_free(struct tmpfs_xattr **list)
{
    struct tmpfs_xattr *x;

    if (!list)
        return;
    while ((x = *list) != NULL)
    {
        *list = x->next;
        kfree(x->name);
        kfree(x->value);
        kfree(x);
    }
}

static inline struct tmpfs_xattr **tmpfs_xattr_slot(tmpfs_inode_t *inode)
{
    if (inode->file)
        return &inode->file->xattrs;
    return &inode->xattrs;
}

static inline struct tmpfs_xattr *tmpfs_xattr_find(struct tmpfs_xattr *list,
                                           const char *name)
{
    for (; list; list = list->next)
    {
        if (strcmp(list->name, name) == 0)
            return list;
    }
    return NULL;
}

static inline void tmpfs_acl_chmod_list(struct tmpfs_xattr **list, mode_t mode)
{
    struct tmpfs_xattr *x;

    if (!list)
        return;
    x = tmpfs_xattr_find(*list, XATTR_NAME_POSIX_ACL_ACCESS);
    if (x)
        (void)posix_acl_chmod_masq(x->value, x->size, mode);
}

static inline void tmpfs_acl_chmod(tmpfs_inode_t *inode, mode_t mode)
{
    tmpfs_acl_chmod_list(tmpfs_xattr_slot(inode), mode);
}


#define TMPFS_FILE_BUCKETS 64
extern tmpfs_data_t *tmpfs_instances[TMPFS_MAX_DIRS];
extern int num_tmpfs_instances;
extern uint32_t tmpfs_last_ino;
extern tmpfs_file_t *tmpfs_files[TMPFS_FILE_BUCKETS];
extern tmpfs_inode_t *tmpfs_dirs[TMPFS_FILE_BUCKETS];
extern struct vfs_ops tmpfs_fs_ops;
extern const struct vfs_inode_ops tmpfs_inode_ops;
const char *tmpfs_get_relative_path(const char *full_path, const char *mount_point);
uint8_t *tmpfs_page_for_write(tmpfs_file_t *file, size_t idx, int *err);

int tmpfs_copy_path(char *dest, size_t dest_size, const char *src);
tmpfs_data_t *tmpfs_get_instance(const char *mount_point);
tmpfs_data_t *tmpfs_get_instance_for_path(const char *path);
void tmpfs_times_new(struct tmpfs_times *t);
void tmpfs_times_modified(struct tmpfs_times *t);
void tmpfs_times_to_stat(const struct tmpfs_times *t, stat_t *buf);
tmpfs_inode_t *tmpfs_alloc_inode(tmpfs_data_t *tmpfs);
void tmpfs_dir_hash(tmpfs_inode_t *dir);
void tmpfs_dir_unhash(tmpfs_inode_t *dir);
tmpfs_inode_t *tmpfs_dir_by_ino(tmpfs_data_t *tmpfs, ino_t ino);
void tmpfs_drop_inode(tmpfs_data_t *tmpfs, tmpfs_inode_t *inode);
void tmpfs_free_pages_from(tmpfs_file_t *file, size_t first);
tmpfs_file_t **tmpfs_file_slot(uint32_t ino);
tmpfs_file_t *tmpfs_file_by_ino(ino_t ino);
void tmpfs_file_free(tmpfs_file_t *file);
void tmpfs_file_unlink(tmpfs_file_t *file);
void tmpfs_free_inode(tmpfs_data_t *tmpfs, tmpfs_inode_t *inode);
void tmpfs_add_child(tmpfs_inode_t *parent, tmpfs_inode_t *inode);
void tmpfs_del_child(tmpfs_inode_t *inode);
tmpfs_inode_t *tmpfs_lookup_inode(tmpfs_data_t *tmpfs, const char *rel_path);
void tmpfs_default_limits(tmpfs_data_t *tmpfs);
int tmpfs_mount(const char *dev_name __attribute__((unused)),
                       const char *dir_name);
int tmpfs_memparse(const char *val, uint64_t *out);
int tmpfs_parse_one(tmpfs_data_t *tmpfs, const char *key, const char *val);
int tmpfs_parse_options(const char *dir, const char *data);
int tmpfs_umount(const char *dir_name);
int tmpfs_utimens(const char *path, const struct timespec times[2]);
int tmpfs_setxattr(const char *path, const char *name, const void *value,
			  size_t size, int flags);
ssize_t tmpfs_getxattr(const char *path, const char *name, void *value,
			      size_t size);
ssize_t tmpfs_listxattr(const char *path, char *list, size_t size);
int tmpfs_removexattr(const char *path, const char *name);
tmpfs_inode_t *tmpfs_find_inode(const char *path);
void tmpfs_file_stat(const tmpfs_file_t *file, stat_t *buf);
void tmpfs_node_stat(const tmpfs_inode_t *inode, stat_t *buf);
int tmpfs_stat(const char *path, stat_t *buf);
int tmpfs_mkdir(const char *path, mode_t mode);
int tmpfs_new_file(const char *path, mode_t mode, dev_t rdev,
                          tmpfs_file_t **out);
int tmpfs_mknod(const char *path, mode_t mode, dev_t rdev);
int tmpfs_symlink(const char *target, const char *linkpath);
int tmpfs_readlink(const char *path, char *buf, size_t buflen);
tmpfs_file_t *tmpfs_file_at(const char *path, int *err);
int tmpfs_file_read(tmpfs_file_t *file, void *buf, size_t count,
                           size_t *read_count, off_t offset);
int tmpfs_reserve_slots(tmpfs_file_t *file, size_t need);
int tmpfs_file_write(tmpfs_file_t *file, const void *buf, size_t count,
                            size_t *written_count, off_t offset);
int tmpfs_link(const char *oldpath, const char *newpath);
int tmpfs_unlink(const char *path);
int tmpfs_rename(const char *oldpath, const char *newpath);
int tmpfs_rmdir(const char *path);
int tmpfs_utimens(const char *path, const struct timespec times[2]);
int tmpfs_acl_apply(tmpfs_inode_t *inode, const char *name,
                           const void *value, size_t size);
int tmpfs_setxattr(const char *path, const char *name, const void *value,
                          size_t size, int flags);
ssize_t tmpfs_getxattr(const char *path, const char *name, void *value,
			      size_t size);
ssize_t tmpfs_listxattr(const char *path, char *list, size_t size);
int tmpfs_removexattr(const char *path, const char *name);
int tmpfs_chown(const char *path, uid_t owner, gid_t group);
void tmpfs_file_truncate(tmpfs_file_t *file, size_t length);
int tmpfs_truncate(const char *path, size_t length);
int tmpfs_istat(struct inode *inode, stat_t *buf);
int tmpfs_ilookup(struct inode *dir, const char *name, stat_t *buf);
int tmpfs_iread(struct inode *inode, void *buf, size_t count, size_t *done,
                       off_t offset);
int tmpfs_iwrite(struct inode *inode, const void *buf, size_t count,
                        size_t *done, off_t offset);
int tmpfs_itruncate(struct inode *inode, size_t length);
int tmpfs_ifallocate(struct inode *inode, int mode, uint64_t offset,
                            uint64_t len);
void tmpfs_ievict(struct inode *inode);
int tmpfs_itmpfile(struct inode *dir, mode_t mode, stat_t *st);
int tmpfs_ilink(struct inode *inode, struct inode *dir,
                       const char *name);
int tmpfs_fill_super(struct super_block *vsb, const char *dir);
void tmpfs_apply_attr(uint16_t *mode, uint32_t *uid, uint32_t *gid,
                             struct tmpfs_times *times, const struct iattr *ia);
int tmpfs_isetattr(struct inode *inode, const struct iattr *ia);
int devpts_statfs(const char *path, struct ir0_statfs *buf);
int tmpfs_list_dir(tmpfs_inode_t *inode, struct vfs_dirent *entries,
			  int max_entries);
int tmpfs_readdir(const char *path, struct vfs_dirent *entries, int max_entries);
int tmpfs_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max);
tmpfs_inode_t *tmpfs_child_named(tmpfs_inode_t *dir, const char *name);
int tmpfs_imkdir(struct inode *dir, const char *name, mode_t mode);
int tmpfs_new_in(struct inode *dir, const char *name, mode_t mode,
			dev_t rdev, tmpfs_file_t **out);
int tmpfs_icreate(struct inode *dir, const char *name, mode_t mode);
int tmpfs_imknod(struct inode *dir, const char *name, mode_t mode, dev_t rdev);
int tmpfs_iunlink(struct inode *dir, const char *name);
int tmpfs_irmdir(struct inode *dir, const char *name);
int tmpfs_irename(struct inode *old_dir, const char *old_name,
			 struct inode *new_dir, const char *new_name);
int tmpfs_isymlink(struct inode *dir, const char *name, const char *target);
int tmpfs_ireadlink(struct inode *inode, char *buf, size_t buflen);
