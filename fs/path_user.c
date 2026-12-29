// SPDX-License-Identifier: GPL-3.0-only
/**
 * IR0 Kernel — userspace path copy + resolve for syscall facades.
 */

#include <ir0/capability.h>
#include <ir0/path_user.h>
#include <ir0/copy_user.h>
#include <ir0/path.h>
#include <ir0/errno.h>
#include <ir0/fs_struct.h>
#include <ir0/kmem.h>
#include <ir0/percpu.h>
#include <ir0/cred.h>
#include <ir0/utimens.h>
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

/* @base, a slash and @rel, nothing removed: ".." is the walk's business. */
static int path_concat(const char *base, const char *rel, char *out,
                       size_t size)
{
    size_t blen = strlen(base);
    size_t rlen = strlen(rel);
    size_t sep = (blen && base[blen - 1] == '/') || rel[0] == '/' ? 0 : 1;

    if (blen && base[blen - 1] == '/' && rel[0] == '/')
        blen--;
    if (blen + sep + rlen >= size)
        return -ENAMETOOLONG;
    memcpy(out, base, blen);
    if (sep)
        out[blen] = '/';
    memcpy(out + blen + sep, rel, rlen + 1);
    return 0;
}

/*
 * "name/" names a directory: the walk follows a symlink there and wants a
 * directory (Linux LOOKUP_DIRECTORY), so the resolved name keeps the slash.
 */
static int keep_trailing_slash(const char *path, char *resolved,
                               size_t resolved_sz)
{
    size_t len = strlen(resolved);

    if (path[strlen(path) - 1] != '/' || len <= 1 || resolved[len - 1] == '/')
        return 0;
    if (len + 2 > resolved_sz)
        return -ENAMETOOLONG;
    memcpy(resolved + len, "/", 2);
    return 0;
}

int ir0_name_at(const char *dir, const char *path, char *name, size_t size)
{
    char *base __free(putname) = NULL;
    int rc;

    if (!path || !name || size == 0)
        return -EINVAL;

    /* Linux getname(): an empty name is ENOENT unless AT_EMPTY_PATH. */
    if (path[0] == '\0')
        return -ENOENT;

    /*
     * Linux nd_jump_root() and path_init(): an absolute name starts at the
     * task's root, a relative one at @dir or at its cwd. The VFS takes
     * names, so the start is the name of the fs_struct's reference.
     */
    if (path[0] == '/' || !dir)
    {
        base = __getname();
        if (!base)
            return -ENOMEM;
        rc = path[0] == '/' ? fs_root_name(base, VFS_PATH_MAX)
                            : fs_pwd_name(base, VFS_PATH_MAX);
        if (rc < 0)
            return rc;
        dir = base;
    }
    return path_concat(dir, path, name, size);
}

int ir0_resolve_name(const char *name, char *resolved, size_t resolved_sz)
{
    /* ".." and symlinks are resolved by the path walk (Linux follow_dotdot()). */
    int rc = vfs_resolve_dirs(name, resolved, resolved_sz);

    return rc ? rc : keep_trailing_slash(name, resolved, resolved_sz);
}

int ir0_resolve_kpath_at(const char *dir, const char *path, char *resolved,
                         size_t resolved_sz)
{
    char *name __free(putname) = __getname();
    int rc;

    if (!name)
        return -ENOMEM;
    if (!resolved || resolved_sz == 0)
        return -EINVAL;
    rc = ir0_name_at(dir, path, name, VFS_PATH_MAX);
    return rc ? rc : ir0_resolve_name(name, resolved, resolved_sz);
}

/*
 * Linux link_path_walk()/may_lookup(): search permission on every
 * directory before the last component, checked before anything about the
 * last name, so a denied walk is EACCES and never leaks EEXIST or ENOENT.
 */
int ir0_path_walk_search(const char *path)
{
    if (!path || path[0] != '/' || !ir0_current_cred() ||
        capable(CAP_DAC_READ_SEARCH))
        return 0;
    return vfs_check_dir_traverse(path);
}

int ir0_resolve_user_path(const char *user_path, char *resolved,
                          size_t resolved_sz)
{
    char *path_copy __free(putname) = __getname();
    if (!path_copy)
        return -ENOMEM;
    long len;
    int rc;

    if (!user_path || !resolved || resolved_sz == 0)
        return -EFAULT;

    len = copy_path_from_user(path_copy, user_path, IR0_PATH_MAX);
    if (len < 0)
        return (int)len;

    rc = ir0_resolve_kpath_at(NULL, path_copy, resolved, resolved_sz);
    if (rc != 0)
        return rc;
    return ir0_path_walk_search(resolved);
}

