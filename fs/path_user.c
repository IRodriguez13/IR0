// SPDX-License-Identifier: GPL-3.0-only
/**
 * IR0 Kernel — userspace path copy + resolve for syscall facades.
 */

#include <ir0/path_user.h>
#include <ir0/copy_user.h>
#include <ir0/dcache.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/inode.h>
#include <ir0/process.h>
#include <ir0/path.h>
#include <ir0/errno.h>
#include <ir0/fs_struct.h>
#include <ir0/kmem.h>
#include <ir0/percpu.h>
#include <fs/vfs.h>
#include <string.h>

/* What a system call with two names has at once, and a walk inside. */
#define NAMES_PER_CPU 8

/*
 * The CPU's own, with no lock: a task is not preempted, and interrupts have no
 * names. Aligned so that no two share a cache line.
 */
static struct
{
    char *names[NAMES_PER_CPU];
    unsigned int count;
} __attribute__((aligned(64))) names_cache[NR_CPUS];

char *__getname(void)
{
    unsigned int cpu = cpu_id();

    if (names_cache[cpu].count)
        return names_cache[cpu].names[--names_cache[cpu].count];
    return kmalloc(VFS_PATH_MAX);
}

void __putname(char *name)
{
    unsigned int cpu = cpu_id();

    if (name && names_cache[cpu].count < NAMES_PER_CPU)
        names_cache[cpu].names[names_cache[cpu].count++] = name;
    else
        kfree(name);
}

long copy_path_from_user(char *dst, const char *user_path, size_t size)
{
    long len;

    if (!dst || !user_path || size == 0)
        return -EFAULT;

    /* strncpy_from_user() returns its limit when the name has no NUL in it. */
    len = strncpy_from_user(dst, user_path, (long)size);
    if (len < 0)
        return len;
    if ((size_t)len == size)
        return -ENAMETOOLONG;
    return len;
}

int file_get_path(const struct file *f, struct path *out)
{
    const struct vfs_file *vf = file_vfs(f);

    out->mnt = NULL;
    out->dentry = NULL;
    if (vf && vf->f_dentry)
    {
        out->mnt = vf->f_mnt;
        out->dentry = vf->f_dentry;
        path_get(out);
        return 0;
    }
    if (f->f_dentry)
    {
        out->mnt = f->f_mnt;
        out->dentry = f->f_dentry;
        path_get(out);
        return 0;
    }
    /* A device the kernel opened itself, maybe before its node was there. */
    if (!f->dev_node || file_path(f)[0] != '/')
        return -EBADF;
    return kern_path(file_path(f), out);
}

void file_set_path(struct file *f, const struct path *path)
{
    path_get(path);
    f->f_mnt = path->mnt;
    f->f_dentry = path->dentry;
}

/* The directory @un begins at when that is @dirfd (Linux path_init()). */
static int name_from_dirfd(int dirfd, struct user_name *un)
{
    struct file *f __free(fput) = fget(dirfd);
    int ret;

    if (!f)
        return -EBADF;
    ret = file_get_path(f, &un->at);
    if (ret != 0)
        return un->name[0] ? -ENOTDIR : ret;
    un->dir = &un->at;
    return un->name[0] && !S_ISDIR(un->at.dentry->d_inode->i_mode) ? -ENOTDIR
                                                                   : 0;
}

int user_name_get(int dirfd, const char *uname, int flags,
                  struct user_name *un)
{
    long len;

    memset(un, 0, sizeof(*un));
    if (!process_get_current())
        return -ESRCH;
    if (!uname)
        return -EFAULT;
    un->name = __getname();
    if (!un->name)
        return -ENOMEM;
    len = copy_path_from_user(un->name, uname, IR0_PATH_MAX);
    if (len < 0)
        return (int)len;
    /* Linux getname(): an empty name is ENOENT unless AT_EMPTY_PATH. */
    if (len == 0 && !(flags & IR0_AT_EMPTY_PATH))
        return -ENOENT;
    un->dir = TASK_PATH;
    return (un->name[0] == '/' && !(flags & USER_NAME_IN_ROOT)) ||
                   dirfd == IR0_AT_FDCWD
               ? 0 : name_from_dirfd(dirfd, un);
}

void user_name_put(struct user_name *un)
{
    path_put(&un->at);
    __putname(un->name);
    un->name = NULL;
}

int user_path_at(int dirfd, const char *uname, int flags, struct path *out)
{
    struct user_name un;
    int ret = user_name_get(dirfd, uname, flags, &un);

    memset(out, 0, sizeof(*out));
    if (ret == 0)
        ret = filename_lookup(un.dir, un.name,
                              LOOKUP_PERM | ((flags & IR0_AT_SYMLINK_NOFOLLOW)
                                                 ? 0 : LOOKUP_FOLLOW),
                              out);
    user_name_put(&un);
    return ret;
}
