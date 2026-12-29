/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — path helpers for syscall entry (userspace path strings).
 */

#ifndef _IR0_PATH_USER_H
#define _IR0_PATH_USER_H

#include <stddef.h>
#include <ir0/cleanup.h>
#include <ir0/utimens.h>

/*
 * A buffer for a name, VFS_PATH_MAX bytes that hold whatever the last one
 * left, or NULL. Each CPU keeps some (Linux names_cachep): with one or more to
 * a system call, asking the page allocator shows. For tasks.
 */
char *__getname(void);
void __putname(char *name);
/* "char *name __free(putname) = __getname();" is released at scope exit. */
DEFINE_FREE(putname, char *, __putname(_T))

/*
 * copy_path_from_user - Copy a NUL-terminated path from userspace, the IR0
 * analogue of Linux getname().
 * @dst: kernel buffer of @size bytes
 * @user_path: userspace source
 * @size: capacity of @dst, including the NUL
 *
 * Returns: the path length (without the NUL); -EFAULT on a bad or unmapped
 * source; -ENAMETOOLONG when no NUL fits in @size bytes.
 */
long copy_path_from_user(char *dst, const char *user_path, size_t size);

/*
 * ir0_name_at - The global name of @path, nothing looked up: links and ".."
 * stay in it for the path walk. @dir is as below.
 */
int ir0_name_at(const char *dir, const char *path, char *name, size_t size);

/* The directories of the global @name resolved; its last part is kept. */
int ir0_resolve_name(const char *name, char *resolved, size_t resolved_sz);

/*
 * ir0_resolve_kpath_at - Resolve the kernel-side name @path: an absolute
 * one from the calling task's root (chroot), a relative one from @dir (a
 * resolved directory name, e.g. a dirfd's) or, when @dir is NULL, from the
 * task's current directory (its fs_struct pwd).
 */
int ir0_resolve_kpath_at(const char *dir, const char *path, char *resolved,
                         size_t resolved_sz);

/* Search permission on the directories of the resolved @path (may_lookup). */
int ir0_path_walk_search(const char *path);

/*
 * ir0_resolve_user_path - Copy the user name @user_path, resolve it with
 * ir0_resolve_kpath_at(NULL, ...) and check search permission on its
 * directories.
 */
int ir0_resolve_user_path(const char *user_path, char *resolved,
                          size_t resolved_sz);

#endif /* _IR0_PATH_USER_H */
