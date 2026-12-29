/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: heartfs.c
 * Description: heartfs — the /heart filesystem: IR0 kernel meta, /heart/src
 *              and read views of /proc and /sys
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <fs/vfs.h>
#include <ir0/cred.h>
#include <ir0/errno.h>
#include <ir0/fs_struct.h>
#include <ir0/heartfs.h>
#include <ir0/kmem.h>
#include <ir0/libfs.h>
#include <ir0/open_flags.h>
#include <ir0/pseudo_fs.h>
#include <ir0/stat.h>
#include <ir0/statfs.h>
#include <ir0/version.h>
#include <string.h>

/* Generated at build time by scripts/gen_heart_src_blob.py */
#include <generated/heart_src_blob.h>

#define HEART_ROOT "/heart"
#define HEART_ROOT_LEN (sizeof(HEART_ROOT) - 1)
#define HEART_DENNIS HEART_ROOT "/dennis"
#define HEART_SRC_DIR "src"
#define HEART_SRC_DIR_LEN (sizeof(HEART_SRC_DIR) - 1)

static const char heart_readme_text[] =
    "IR0 /heart — unified read-only view of kernel identity and pseudo-fs.\n"
    "Does not replace /proc or /sys; those mounts remain authoritative.\n"
    "Layout: README, MANIFESTO, proc/, sys/, kernel/, src/, dennis/\n"
    "Start with: cat /heart/MANIFESTO\n"
    "Sources to edit: /heart/dennis/src (mount -t 9p dennis /heart/dennis/src)\n";

/*
 * Brief identity for guests (cat /heart/MANIFESTO). Keep short — serial TTY.
 */
static const char heart_manifesto_text[] =
    "IR0 — Independent Research Operating system\n"
    "\n"
    "A Unix-like research kernel with a Linux-compatible userspace ABI\n"
    "goal: unmodified Linux userspace and simple desktop clients on x86-64\n"
    "(ARM64"
    "bring-up in progress).\n"
    "\n"
    "What you are running:\n"
    "  - Kernel: IR0 (syscalls, VFS, MM, sched, /proc /sys /dev /heart)\n"
    "  - Userspace: ISD (IR0 Software Distribution)\n"
    "  - Philosophy: honest surfaces, no fake success, Linux as ground\n"
    "    truth for ABI contracts when claimed.\n"
    "\n"
    "Explore:\n"
    "  cat /heart/MANIFESTO   this text\n"
    "  cat /heart/README      /heart layout\n"
    "  cat /heart/kernel/version\n"
    "  man IR0-boot           guest manual pages (cat7)\n"
    "  ls /usr/ken/games      Ken Thompson nod — small games\n"
    "  ls /heart/dennis/src   Dennis Ritchie nod — IR0 sources (9p/writable)\n"
    "\n"
    "Home: Documentation/ in the source tree; SETUP.md for QEMU.\n";

static char g_heart_version_buf[128];
static char g_heart_build_buf[256];
static char g_heart_features_buf[256];

/* Files with fixed text, by path below /heart, in listing order. */
static const struct
{
    const char *rel;
    const char *text;
} heart_text_files[] = {
    { "README", heart_readme_text },
    { "MANIFESTO", heart_manifesto_text },
    { "kernel/version", g_heart_version_buf },
    { "kernel/build", g_heart_build_buf },
    { "kernel/features", g_heart_features_buf },
};

#define HEART_TEXT_FILE_COUNT \
    (sizeof(heart_text_files) / sizeof(heart_text_files[0]))

/* Entries of /heart itself, in listing order. */
static const struct
{
    const char *name;
    unsigned char type;
} heart_root_entries[] = {
    { "README", DT_REG },
    { "MANIFESTO", DT_REG },
    { "proc", DT_DIR },
    { "sys", DT_DIR },
    { "kernel", DT_DIR },
    { "src", DT_DIR },
    { "dennis", DT_DIR },
};

static void heart_fill_meta_buffers(void)
{
    snprintf(g_heart_version_buf, sizeof(g_heart_version_buf), "%s\n",
             IR0_VERSION_STRING);
    snprintf(g_heart_build_buf, sizeof(g_heart_build_buf),
             "%s %s by %s@%s with %s\n", IR0_BUILD_DATE, IR0_BUILD_TIME,
             IR0_BUILD_USER, IR0_BUILD_HOST, IR0_BUILD_CC);
    snprintf(g_heart_features_buf, sizeof(g_heart_features_buf),
             "pseudo_fs_registry\nheart_facade\nheart_src\nfd_table_pseudo\n");
}

/*
 * Copy the path below /heart of @path into @rel, without trailing slashes
 * ("" for /heart itself). -ENOENT if @path is not under /heart.
 */
static int heart_rel_path(const char *path, char *rel, size_t rel_sz)
{
    size_t len;

    if (!path || strncmp(path, HEART_ROOT, HEART_ROOT_LEN) != 0)
        return -ENOENT;
    path += HEART_ROOT_LEN;
    if (path[0] != '\0' && path[0] != '/')
        return -ENOENT;
    while (path[0] == '/')
        path++;
    len = strlen(path);
    while (len > 0 && path[len - 1] == '/')
        len--;
    if (len >= rel_sz)
        return -ENAMETOOLONG;
    memcpy(rel, path, len);
    rel[len] = '\0';
    return 0;
}

/* /heart/proc/X → /proc/X and /heart/sys/X → /sys/X; 0 if @rel is neither. */
static int heart_alias_canonical(const char *rel, char *out, size_t out_sz)
{
    if (strncmp(rel, "proc/", 5) == 0 && rel[5] != '\0')
    {
        snprintf(out, out_sz, "/proc/%s", rel + 5);
        return 1;
    }
    if (strncmp(rel, "sys/", 4) == 0 && rel[4] != '\0')
    {
        snprintf(out, out_sz, "/sys/%s", rel + 4);
        return 1;
    }
    return 0;
}

/* The /heart/src blob file at @rel ("src/<path>"), or NULL. */
static const heart_src_file_t *heart_src_find(const char *rel)
{
    if (strncmp(rel, HEART_SRC_DIR "/", HEART_SRC_DIR_LEN + 1) != 0)
        return NULL;
    rel += HEART_SRC_DIR_LEN + 1;
    for (unsigned i = 0; i < HEART_SRC_FILE_COUNT; i++)
    {
        if (strcmp(heart_src_files[i].rel_path, rel) == 0)
            return &heart_src_files[i];
    }
    return NULL;
}

/* The bytes of the file at @rel; -ENOENT if @rel is not a heartfs file. */
static int heart_file_data(const char *rel, const char **data, size_t *size)
{
    const heart_src_file_t *src;

    for (size_t i = 0; i < HEART_TEXT_FILE_COUNT; i++)
    {
        if (strcmp(heart_text_files[i].rel, rel) == 0)
        {
            *data = heart_text_files[i].text;
            *size = strlen(heart_text_files[i].text);
            return 0;
        }
    }
    src = heart_src_find(rel);
    if (!src)
        return -ENOENT;
    *data = (const char *)src->data;
    *size = src->size;
    return 0;
}

#define HEART_FILE_COUNT (HEART_TEXT_FILE_COUNT + HEART_SRC_FILE_COUNT)

/*
 * The rest of the path of file @idx below the directory @dir (@len bytes),
 * or NULL if the file is not below it. Files are numbered text files
 * first, then the /heart/src blob, which fixes the listing order.
 */
static const char *heart_file_below(unsigned idx, const char *dir, size_t len)
{
    const char *rel;

    if (idx < HEART_TEXT_FILE_COUNT)
    {
        rel = heart_text_files[idx].rel;
    }
    else
    {
        if (strncmp(dir, HEART_SRC_DIR, HEART_SRC_DIR_LEN) != 0)
            return NULL;
        rel = heart_src_files[idx - HEART_TEXT_FILE_COUNT].rel_path;
        if (len == HEART_SRC_DIR_LEN)
            return rel;
        if (dir[HEART_SRC_DIR_LEN] != '/')
            return NULL;
        dir += HEART_SRC_DIR_LEN + 1;
        len -= HEART_SRC_DIR_LEN + 1;
    }
    if (strncmp(rel, dir, len) != 0 || rel[len] != '/')
        return NULL;
    return rel + len + 1;
}

/* 1 if some heartfs file lives below the directory @dir. */
static int heart_has_children(const char *dir)
{
    size_t len = strlen(dir);

    for (unsigned i = 0; i < HEART_FILE_COUNT; i++)
    {
        if (heart_file_below(i, dir, len))
            return 1;
    }
    return 0;
}

static int heart_is_dir(const char *rel)
{
    if (rel[0] == '\0' || strcmp(rel, "proc") == 0 ||
        strcmp(rel, "sys") == 0 || strcmp(rel, "dennis") == 0)
        return 1;
    return heart_has_children(rel);
}

static void heart_fill_dir_stat(stat_t *st)
{
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFDIR | 0555;
    st->st_nlink = 2;
    pseudo_fs_stat_now(st);
}

/*
 * An alias reaches the /proc or /sys node through the VFS, as any other
 * path: heartfs does not know which filesystem serves it.
 */
static int heart_alias_stat(const char *canon, stat_t *st)
{
    return vfs_stat(canon, st);
}

static int heart_stat(struct inode *inode, stat_t *st)
{
    const char *path = simple_name(inode);
    char *rel __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rel)
        return -ENOMEM;
    char *canon __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!canon)
        return -ENOMEM;
    const char *data;
    size_t size;
    int ret;

    ret = heart_rel_path(path, rel, VFS_PATH_MAX);
    if (ret != 0)
        return ret;
    if (heart_is_dir(rel))
    {
        heart_fill_dir_stat(st);
        return 0;
    }
    if (heart_alias_canonical(rel, canon, VFS_PATH_MAX))
        return heart_alias_stat(canon, st);

    ret = heart_file_data(rel, &data, &size);
    if (ret != 0)
        return ret;
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    st->st_nlink = 1;
    st->st_size = (off_t)size;
    pseudo_fs_stat_now(st);
    return 0;
}

static int heart_add_dirent(struct vfs_dirent *entries, int max, int n,
                            const char *name, size_t len, unsigned char type)
{
    if (n >= max || len == 0 || len >= sizeof(entries[n].name))
        return n;
    for (int i = 0; i < n; i++)
    {
        if (strncmp(entries[i].name, name, len) == 0 &&
            entries[i].name[len] == '\0')
            return n;
    }
    memcpy(entries[n].name, name, len);
    entries[n].name[len] = '\0';
    entries[n].type = type;
    return n + 1;
}

static int heart_readdir(struct inode *inode, struct vfs_dirent *entries, int max)
{
    const char *path = simple_name(inode);
    char *rel __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rel)
        return -ENOMEM;
    size_t len;
    int n = 0;
    int ret;

    ret = heart_rel_path(path, rel, VFS_PATH_MAX);
    if (ret != 0)
        return ret;

    if (rel[0] == '\0')
    {
        for (size_t i = 0;
             i < sizeof(heart_root_entries) / sizeof(heart_root_entries[0]); i++)
            n = heart_add_dirent(entries, max, n, heart_root_entries[i].name,
                                 strlen(heart_root_entries[i].name),
                                 heart_root_entries[i].type);
        return n;
    }
    if (strcmp(rel, "proc") == 0)
        return vfs_readdir("/proc", entries, max);
    if (strcmp(rel, "sys") == 0)
        return vfs_readdir("/sys", entries, max);
    if (strcmp(rel, "dennis") == 0)
        return 0;
    if (!heart_has_children(rel))
        return -ENOTDIR;

    len = strlen(rel);
    for (unsigned i = 0; i < HEART_FILE_COUNT; i++)
    {
        const char *name = heart_file_below(i, rel, len);
        const char *slash;

        if (!name)
            continue;
        slash = strchr(name, '/');
        n = heart_add_dirent(entries, max, n, name,
                             slash ? (size_t)(slash - name) : strlen(name),
                             slash ? DT_DIR : DT_REG);
    }
    return n;
}

static int heart_open(struct inode *inode, struct vfs_file *file)
{
    const char *path = simple_name(inode);
    char *rel __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rel)
        return -ENOMEM;
    char *canon __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!canon)
        return -ENOMEM;
    struct vfs_file *f;
    int ret;

    ret = heart_rel_path(path, rel, VFS_PATH_MAX);
    if (ret != 0)
        return ret;
    if (!heart_alias_canonical(rel, canon, VFS_PATH_MAX))
        return 0;
    ret = vfs_open(NULL, canon, file->flags & ~IR0_O_CREAT, 0, &f, NULL);
    if (ret != 0)
        return ret;
    return vfs_close(f);
}

static int heart_read(struct inode *inode, void *buf, size_t count,
                      size_t *bytes_read, off_t offset)
{
    const char *path = simple_name(inode);
    char *rel __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rel)
        return -ENOMEM;
    char *canon __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!canon)
        return -ENOMEM;
    const char *data;
    size_t size;
    int ret;

    *bytes_read = 0;
    if (offset < 0)
        return -EINVAL;
    ret = heart_rel_path(path, rel, VFS_PATH_MAX);
    if (ret != 0)
        return ret;
    if (heart_is_dir(rel))
        return -EISDIR;

    if (heart_alias_canonical(rel, canon, VFS_PATH_MAX))
    {
        struct vfs_file *f;
        int n;

        ret = vfs_open(NULL, canon, IR0_O_RDONLY, 0, &f, NULL);
        if (ret != 0)
            return ret;
        n = vfs_pread(f, (char *)buf, count, offset);
        (void)vfs_close(f);
        if (n < 0)
            return n;
        *bytes_read = (size_t)n;
        return 0;
    }

    ret = heart_file_data(rel, &data, &size);
    if (ret != 0)
        return ret;
    if ((size_t)offset >= size)
        return 0;
    size -= (size_t)offset;
    *bytes_read = size < count ? size : count;
    memcpy(buf, data + offset, *bytes_read);
    return 0;
}

/*
 * Only the /proc|/sys nodes behind an alias take writes, without an
 * offset; heartfs files have no write method, which Linux reports as
 * EINVAL.
 */
static int heart_write(struct inode *inode, const void *buf, size_t count,
                       size_t *bytes_written, off_t offset)
{
    const char *path = simple_name(inode);
    char *rel __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rel)
        return -ENOMEM;
    char *canon __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!canon)
        return -ENOMEM;
    struct vfs_file *f;
    int n;
    int ret;

    *bytes_written = 0;
    ret = heart_rel_path(path, rel, VFS_PATH_MAX);
    if (ret != 0)
        return ret;
    if (!heart_alias_canonical(rel, canon, VFS_PATH_MAX))
        return -EINVAL;
    ret = vfs_open(NULL, canon, IR0_O_WRONLY, 0, &f, NULL);
    if (ret != 0)
        return ret;
    n = vfs_pwrite(f, (const char *)buf, count, offset);
    (void)vfs_close(f);
    if (n < 0)
        return n;
    *bytes_written = (size_t)n;
    return 0;
}

/*
 * The files are generated, with no stored size to cut: like sysfs, an
 * O_TRUNC open is accepted and changes nothing.
 */
static int heart_truncate(struct inode *inode, size_t length)
{
    stat_t st;
    int ret;

    (void)length;
    ret = heart_stat(inode, &st);
    if (ret != 0)
        return ret;
    return S_ISDIR(st.st_mode) ? -EISDIR : 0;
}

static const struct inode_operations heartfs_inode_ops = {
    .own_locks = true,
    .lookup = simple_name_lookup,
    .stat = heart_stat,
    .readdir = heart_readdir,
};

static const struct inode_io_operations heartfs_io_ops = {
    .own_locks = true,
    .unlocked_read = true,
    .open = heart_open,
    .read = heart_read,
    .write = heart_write,
    .truncate = heart_truncate,
};

static int heartfs_fill_super(struct super_block *sb, const struct fs_context *fc)
{
    (void)fc;
    sb->s_root_name = HEART_ROOT;
    heart_fill_meta_buffers();
    return 0;
}

static int heartfs_statfs(struct super_block *sb, struct ir0_statfs *buf)
{
    (void)sb;
    buf->f_type = IR0_HEARTFS_MAGIC;
    buf->f_bsize = 4096;
    buf->f_frsize = 4096;
    buf->f_namelen = 255;
    return 0;
}

static const struct super_operations heartfs_super_ops = {
    .open_inode = simple_name_open_inode,
    .free_inode = simple_name_release,
    .statfs = heartfs_statfs,
};

struct file_system_type heartfs_fs_type = {
    .name = "heartfs",
    .fs_flags = FS_NOSUID_DEFAULT | FS_SINGLE_INSTANCE | FS_NO_DCACHE,
    .s_op = &heartfs_super_ops,
    .i_op = &heartfs_inode_ops,
    .io_op = &heartfs_io_ops,
    .fill_super = heartfs_fill_super,
};

/*
 * /heart/dennis is a directory of the disk, if that has one (with an optional
 * 9p share at /heart/dennis/src): looked up before /heart covers it, and then
 * shown on the one of heartfs.
 */
int heartfs_mount(void)
{
    struct path disk = { 0 };
    int kept = kern_path(HEART_DENNIS, &disk) == 0;
    int ret = vfs_mount("heartfs", HEART_ROOT, "heartfs", NULL);

    if (ret == 0 && kept)
        ret = vfs_bind_path(&disk, HEART_DENNIS);
    path_put(&disk);
    return ret;
}
