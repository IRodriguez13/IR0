/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: xattr.c
 * Description: setxattr/getxattr/listxattr/removexattr (Linux fs/xattr.c).
 */

#include <fs/fs_path_syscalls.h>

#include <fs/vfs.h>
#include <fs/vfs_internal.h>
#include <ir0/capability.h>
#include <ir0/copy_user.h>
#include <ir0/cred.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <ir0/path_user.h>
#include <ir0/posix_acl.h>
#include <ir0/process.h>
#include <ir0/stat.h>
#include <ir0/types.h>
#include <ir0/user_namespace.h>
#include <linux/limits.h>
#include <linux/xattr.h>
#include <string.h>

static int name_copy(const char *uname, char *kname)
{
	long n;

	if (!uname)
		return -EFAULT;
	n = strncpy_from_user(kname, uname, XATTR_NAME_MAX + 1);
	if (n < 0)
		return (int)n;
	if (n == 0 || n > XATTR_NAME_MAX)
		return -ERANGE;
	return 0;
}

static int path_resolve(const char *upath, int follow, char *resolved)
{
	int ret;

	ret = ir0_resolve_user_path(upath, resolved, VFS_PATH_MAX);
	if (ret != 0)
		return ret;
	if (follow)
		return vfs_follow_symlinks(resolved, VFS_PATH_MAX);
	return 0;
}

static int xattr_may_write(struct inode *inode, const char *name)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	stat_t st;
	int ret;

	if (!cred)
		return -ESRCH;
	ret = inode_stat(inode, &st);
	if (ret != 0)
		return ret;
	if (!strncmp(name, XATTR_SYSTEM_PREFIX, XATTR_SYSTEM_PREFIX_LEN) ||
	    !strncmp(name, XATTR_SECURITY_PREFIX, XATTR_SECURITY_PREFIX_LEN))
		return inode_owner_or_capable(cred, st.st_uid) ? 0 : -EPERM;
	if (!strncmp(name, XATTR_TRUSTED_PREFIX, XATTR_TRUSTED_PREFIX_LEN))
		return capable(CAP_SYS_ADMIN) ? 0 : -EPERM;
	if (!inode_owner_or_capable(cred, st.st_uid) &&
	    inode_permission(inode, cred, &st, ACCESS_WRITE) != 0)
		return -EACCES;
	return 0;
}

static bool xattr_is_acl(const char *name)
{
	return !strcmp(name, XATTR_NAME_POSIX_ACL_ACCESS) ||
	       !strcmp(name, XATTR_NAME_POSIX_ACL_DEFAULT);
}

static uint32_t acl_uid_in(uint32_t id)
{
	return make_kuid(current_user_ns(), id);
}

static uint32_t acl_gid_in(uint32_t id)
{
	return make_kgid(current_user_ns(), id);
}

static uint32_t acl_uid_out(uint32_t id)
{
	return from_kuid(current_user_ns(), id);
}

static uint32_t acl_gid_out(uint32_t id)
{
	return from_kgid(current_user_ns(), id);
}

static int xattr_may_read(const char *path, const char *name)
{
	const struct ir0_task_cred *cred = ir0_current_cred();

	if (!cred)
		return -ESRCH;
	if (!strncmp(name, XATTR_SYSTEM_PREFIX, XATTR_SYSTEM_PREFIX_LEN) ||
	    !strncmp(name, XATTR_SECURITY_PREFIX, XATTR_SECURITY_PREFIX_LEN))
		return 0;
	if (!strncmp(name, XATTR_TRUSTED_PREFIX, XATTR_TRUSTED_PREFIX_LEN))
		return capable(CAP_SYS_ADMIN) ? 0 : -ENODATA;
	return vfs_permission(path, ACCESS_READ, cred);
}

ssize_t vfs_getxattr_kernel(const char *path, const char *name, void *value,
			    size_t size)
{
	struct inode *inode;
	ssize_t ret = vfs_lookup_inode(path, &inode);

	if (ret != 0)
		return ret;
	ret = inode_getxattr(inode, name, value, size);
	iput(inode);
	return ret;
}

static int64_t do_setxattr_path(const char *path, const char *uname,
				const void *uvalue, size_t size, int flags)
{
	char kname[XATTR_NAME_MAX + 1];
	struct vfs_mount *mnt;
	struct inode *inode;
	void *kvalue = NULL;
	int ret;

	if (flags & ~(XATTR_CREATE | XATTR_REPLACE))
		return -EINVAL;
	if (size > XATTR_SIZE_MAX)
		return -E2BIG;
	ret = name_copy(uname, kname);
	if (ret != 0)
		return ret;
	if (size)
	{
		if (!uvalue)
			return -EFAULT;
		kvalue = kmalloc(size);
		if (!kvalue)
			return -ENOMEM;
		if (copy_from_user(kvalue, uvalue, size) != 0)
		{
			kfree(kvalue);
			return -EFAULT;
		}
	}
	ret = xattr_is_acl(kname) ? posix_acl_map_ids(kvalue, size, acl_uid_in,
						      acl_gid_in) : 0;
	if (ret == 0)
		ret = vfs_lookup_inode_write(path, &inode, &mnt);
	if (ret == 0)
	{
		inode_lock(inode);
		ret = xattr_may_write(inode, kname);
		if (ret == 0)
			ret = inode_setxattr(inode, kname, kvalue, size, flags);
		inode_unlock(inode);
		iput(inode);
		mnt_drop_write(mnt);
	}
	kfree(kvalue);
	return ret;
}

static int64_t do_getxattr_path(const char *path, const char *uname,
				void *uvalue, size_t size)
{
	char kname[XATTR_NAME_MAX + 1];
	void *kvalue = NULL;
	ssize_t n;
	int ret;

	if (size > XATTR_SIZE_MAX)
		return -E2BIG;
	ret = name_copy(uname, kname);
	if (ret != 0)
		return ret;
	ret = xattr_may_read(path, kname);
	if (ret != 0)
		return ret;
	if (size)
	{
		kvalue = kmalloc(size);
		if (!kvalue)
			return -ENOMEM;
	}
	n = vfs_getxattr_kernel(path, kname, kvalue, size);
	if (n > 0 && size)
	{
		/* An id its namespace does not have reads as -1 (Linux). */
		if ((size_t)n <= size && xattr_is_acl(kname))
			(void)posix_acl_map_ids(kvalue, (size_t)n, acl_uid_out,
						acl_gid_out);
		if ((size_t)n > size)
			n = -ERANGE;
		else if (copy_to_user(uvalue, kvalue, (size_t)n) != 0)
			n = -EFAULT;
	}
	kfree(kvalue);
	return n;
}

static int64_t do_listxattr_path(const char *path, char *ulist, size_t size)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	struct inode *inode;
	char *klist = NULL;
	ssize_t n;
	int ret;

	if (!cred)
		return -ESRCH;
	if (size > XATTR_LIST_MAX)
		return -E2BIG;
	ret = vfs_permission(path, ACCESS_READ, cred);
	if (ret != 0)
		return ret;
	if (size)
	{
		klist = kmalloc(size);
		if (!klist)
			return -ENOMEM;
	}
	n = vfs_lookup_inode(path, &inode);
	if (n == 0)
	{
		n = inode_listxattr(inode, klist, size);
		iput(inode);
	}
	if (n > 0 && size)
	{
		if ((size_t)n > size)
			n = -ERANGE;
		else if (copy_to_user(ulist, klist, (size_t)n) != 0)
			n = -EFAULT;
	}
	kfree(klist);
	return n;
}

static int64_t do_removexattr_path(const char *path, const char *uname)
{
	char kname[XATTR_NAME_MAX + 1];
	struct vfs_mount *mnt;
	struct inode *inode;
	int ret;

	ret = name_copy(uname, kname);
	if (ret != 0)
		return ret;
	ret = vfs_lookup_inode_write(path, &inode, &mnt);
	if (ret != 0)
		return ret;
	inode_lock(inode);
	ret = xattr_may_write(inode, kname);
	if (ret == 0)
		ret = inode_removexattr(inode, kname);
	inode_unlock(inode);
	iput(inode);
	mnt_drop_write(mnt);
	return ret;
}

static int64_t fd_path(int fd, char *resolved)
{
	struct file *f __free(fput) = fget(fd);
	const char *path;

	if (!f)
		return -EBADF;
	path = file_path(f);
	if (!path || path[0] != '/')
		return -EBADF;
	if (strlen(path) >= VFS_PATH_MAX)
		return -ENAMETOOLONG;
	memcpy(resolved, path, strlen(path) + 1);
	return 0;
}

int64_t sys_setxattr(const char *path, const char *name, const void *value,
		     size_t size, int flags)
{
	char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
	int ret;

	if (!resolved)
		return -ENOMEM;
	ret = path_resolve(path, 1, resolved);
	if (ret != 0)
		return ret;
	return do_setxattr_path(resolved, name, value, size, flags);
}

int64_t sys_lsetxattr(const char *path, const char *name, const void *value,
		      size_t size, int flags)
{
	char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
	int ret;

	if (!resolved)
		return -ENOMEM;
	ret = path_resolve(path, 0, resolved);
	if (ret != 0)
		return ret;
	return do_setxattr_path(resolved, name, value, size, flags);
}

int64_t sys_fsetxattr(int fd, const char *name, const void *value, size_t size,
		      int flags)
{
	char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
	int ret;

	if (!resolved)
		return -ENOMEM;
	ret = (int)fd_path(fd, resolved);
	if (ret != 0)
		return ret;
	return do_setxattr_path(resolved, name, value, size, flags);
}

int64_t sys_getxattr(const char *path, const char *name, void *value,
		     size_t size)
{
	char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
	int ret;

	if (!resolved)
		return -ENOMEM;
	ret = path_resolve(path, 1, resolved);
	if (ret != 0)
		return ret;
	return do_getxattr_path(resolved, name, value, size);
}

int64_t sys_lgetxattr(const char *path, const char *name, void *value,
		      size_t size)
{
	char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
	int ret;

	if (!resolved)
		return -ENOMEM;
	ret = path_resolve(path, 0, resolved);
	if (ret != 0)
		return ret;
	return do_getxattr_path(resolved, name, value, size);
}

int64_t sys_fgetxattr(int fd, const char *name, void *value, size_t size)
{
	char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
	int ret;

	if (!resolved)
		return -ENOMEM;
	ret = (int)fd_path(fd, resolved);
	if (ret != 0)
		return ret;
	return do_getxattr_path(resolved, name, value, size);
}

int64_t sys_listxattr(const char *path, char *list, size_t size)
{
	char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
	int ret;

	if (!resolved)
		return -ENOMEM;
	ret = path_resolve(path, 1, resolved);
	if (ret != 0)
		return ret;
	return do_listxattr_path(resolved, list, size);
}

int64_t sys_llistxattr(const char *path, char *list, size_t size)
{
	char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
	int ret;

	if (!resolved)
		return -ENOMEM;
	ret = path_resolve(path, 0, resolved);
	if (ret != 0)
		return ret;
	return do_listxattr_path(resolved, list, size);
}

int64_t sys_flistxattr(int fd, char *list, size_t size)
{
	char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
	int ret;

	if (!resolved)
		return -ENOMEM;
	ret = (int)fd_path(fd, resolved);
	if (ret != 0)
		return ret;
	return do_listxattr_path(resolved, list, size);
}

int64_t sys_removexattr(const char *path, const char *name)
{
	char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
	int ret;

	if (!resolved)
		return -ENOMEM;
	ret = path_resolve(path, 1, resolved);
	if (ret != 0)
		return ret;
	return do_removexattr_path(resolved, name);
}

int64_t sys_lremovexattr(const char *path, const char *name)
{
	char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
	int ret;

	if (!resolved)
		return -ENOMEM;
	ret = path_resolve(path, 0, resolved);
	if (ret != 0)
		return ret;
	return do_removexattr_path(resolved, name);
}

int64_t sys_fremovexattr(int fd, const char *name)
{
	char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
	int ret;

	if (!resolved)
		return -ENOMEM;
	ret = (int)fd_path(fd, resolved);
	if (ret != 0)
		return ret;
	return do_removexattr_path(resolved, name);
}
