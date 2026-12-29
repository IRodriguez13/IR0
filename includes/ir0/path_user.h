/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — path helpers for syscall entry (userspace path strings).
 */

#ifndef _IR0_PATH_USER_H
#define _IR0_PATH_USER_H

#include <stddef.h>
#include <ir0/cleanup.h>
#include <ir0/fs_struct.h>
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
 * A name from user space and the directory it begins at, for what makes,
 * removes or moves a name: get it, then vfs_*(un.dir, un.name). A dirfd's
 * directory is held, whatever it is called by now.
 */
struct user_name
{
	const struct path *dir; /* &at or TASK_PATH */
	struct path at;
	char *name;
};

/* For user_name_get(): "/name" too begins at the directory given. */
#define USER_NAME_IN_ROOT 0x40000000

/*
 * @dirfd is an open directory (-EBADF, -ENOTDIR) or AT_FDCWD. An empty name
 * is -ENOENT but with AT_EMPTY_PATH in @flags: @dirfd itself, any file.
 * user_name_put() after an error too.
 */
int user_name_get(int dirfd, const char *uname, int flags,
		  struct user_name *un);
void user_name_put(struct user_name *un);

/*
 * The file a user name reaches in one walk, with search permission asked on
 * the way (Linux user_path_at()); AT_SYMLINK_NOFOLLOW and AT_EMPTY_PATH in
 * @flags. path_put() it, after an error too.
 */
int user_path_at(int dirfd, const char *uname, int flags, struct path *out);

struct file;
/*
 * The place of the open file @f in the tree, with a reference; or -EBADF for
 * one that has none (a pipe, a socket). file_set_path(): @f, new, is an open
 * of the device or FIFO at @path.
 */
int file_get_path(const struct file *f, struct path *out);
void file_set_path(struct file *f, const struct path *path);

#endif /* _IR0_PATH_USER_H */
