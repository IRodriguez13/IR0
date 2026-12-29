/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_xattr.c
 * Description: xattr(2) and POSIX access ACLs on tmpfs (Linux fs/xattr.c,
 *              fs/posix_acl.c). systemd-logind grants a session user
 *              /dev/dri/card0 with system.posix_acl_access; ENOSYS there
 *              leaves Xorg with Permission denied.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <stdint.h>
#include <sys/stat.h>

#define ACL_USER_OBJ_ 0x01
#define ACL_USER_     0x02
#define ACL_GROUP_OBJ_ 0x04
#define ACL_MASK_     0x10
#define ACL_OTHER_    0x20
#define ACL_RW_       0x06
#define ACL_VERSION_  2

/* Linux little-endian posix_acl_xattr: header plus five entries. */
struct acl_blob
{
	uint32_t version;
	struct
	{
		uint16_t tag;
		uint16_t perm;
		uint32_t id;
	} e[5];
} __attribute__((packed));

static void acl_fill(struct acl_blob *acl, uint32_t uid)
{
	acl->version = ACL_VERSION_;
	acl->e[0].tag = ACL_USER_OBJ_;
	acl->e[0].perm = ACL_RW_;
	acl->e[0].id = 0xffffffffu;
	acl->e[1].tag = ACL_USER_;
	acl->e[1].perm = ACL_RW_;
	acl->e[1].id = uid;
	acl->e[2].tag = ACL_GROUP_OBJ_;
	acl->e[2].perm = ACL_RW_;
	acl->e[2].id = 0xffffffffu;
	acl->e[3].tag = ACL_MASK_;
	acl->e[3].perm = ACL_RW_;
	acl->e[3].id = 0xffffffffu;
	acl->e[4].tag = ACL_OTHER_;
	acl->e[4].perm = 0;
	acl->e[4].id = 0xffffffffu;
}

/*
 * A named user on a 0660 root-owned tmpfs file may open it for read and
 * write. The unpatched kernel returns ENOSYS from setxattr; that is a
 * gap, not TCONF, because logind and udev treat the call as real.
 */
int fs_posix_acl_named_user(void)
{
	struct acl_blob acl;
	struct stat st;
	char got[128];
	long r;
	long pid;
	int status;
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "acl", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "acl", "tmpfs", 0, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "acl/node", O_RDWR | O_CREAT | O_TRUNC, 0660));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "acl/node", 0660), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "acl/node", &st, 0), 0);
	CHECK((st.st_mode & 07777) == 0660);

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S2(SYS_setgroups, 0, 0) != 0 ||
		    S3(SYS_setresgid, 1000, 1000, 1000) != 0 ||
		    S3(SYS_setresuid, 1000, 1000, 1000) != 0)
			rt_exit(1);
		rt_exit(S4(SYS_openat, AT_FDCWD, "acl/node", O_RDWR, 0) == -EACCES ?
			0 : 2);
	}
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);

	acl_fill(&acl, 1000);
	r = S5(SYS_setxattr, "acl/node", "system.posix_acl_access",
	       &acl, (long)sizeof(acl), 0);
	CHECK(r != -ENOSYS);
	EXPECT(r, 0);

	r = S4(SYS_getxattr, "acl/node", "system.posix_acl_access",
	       got, (long)sizeof(got));
	CHECK(r != -ENOSYS);
	EXPECT(r, (long)sizeof(acl));

	OK(pid, rt_fork());
	if (pid == 0)
	{
		long nfd;

		if (S2(SYS_setgroups, 0, 0) != 0 ||
		    S3(SYS_setresgid, 1000, 1000, 1000) != 0 ||
		    S3(SYS_setresuid, 1000, 1000, 1000) != 0)
			rt_exit(1);
		nfd = S4(SYS_openat, AT_FDCWD, "acl/node", O_RDWR, 0);
		if (nfd < 0)
			rt_exit(2);
		rt_exit(S1(SYS_close, nfd) == 0 ? 0 : 3);
	}
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);

	EXPECT(S2(SYS_umount2, "acl", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "acl", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/* The errno user 1000 gets for a stat of @path, 0 for none. */
static int stat_as_user(const char *path)
{
	struct stat st;
	int status = 0;
	long pid = rt_fork();
	int i;

	if (pid == 0)
	{
		long ret = 0;

		if (S2(SYS_setgroups, 0, 0) != 0 ||
		    S3(SYS_setresgid, 1000, 1000, 1000) != 0 ||
		    S3(SYS_setresuid, 1000, 1000, 1000) != 0)
			rt_exit(255);
		/* The second time the kernel may know the answer. */
		for (i = 0; i < 2; i++)
			ret = S4(SYS_newfstatat, AT_FDCWD, path, &st, 0);
		rt_exit((int)-ret);
	}
	if (pid < 0 || conf_child_status(pid, &status, 5000) != pid || !RT_EXITED(status))
		return 255;
	return RT_EXITCODE(status);
}

/*
 * A directory that anyone could search, and did, stops being one the moment
 * its mode or its ACL says so, and is one again after.
 */
static int search_revoked(const char *dir, const char *file)
{
	struct acl_blob acl;
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, dir, 0755), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, dir, 0755), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, file, O_RDWR | O_CREAT, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(stat_as_user(file), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, dir, 0700), 0);
	EXPECT(stat_as_user(file), EACCES);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, dir, 0755), 0);
	EXPECT(stat_as_user(file), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, dir, O_RDONLY, 0));
	EXPECT(S2(SYS_fchmod, fd, 0700), 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(stat_as_user(file), EACCES);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, dir, 0755), 0);
	EXPECT(stat_as_user(file), 0);

	/* The mode says that all may; the ACL, not user 1000. */
	acl_fill(&acl, 1000);
	acl.e[0].perm = 7;
	acl.e[1].perm = 0;
	acl.e[2].perm = 5;
	acl.e[3].perm = 7;
	acl.e[4].perm = 5;
	if (S5(SYS_setxattr, dir, "system.posix_acl_access", &acl, (long)sizeof(acl), 0) == 0)
		EXPECT(stat_as_user(file), EACCES);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, file, 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, dir, AT_REMOVEDIR), 0);
	return CONF_PASS;
}

int fs_search_revoked(void)
{
	int ret = search_revoked("srch", "srch/f");

	if (ret != CONF_PASS || S3(SYS_mkdirat, AT_FDCWD, "ram", 0755) != 0)
		return ret;
	if (S5(SYS_mount, "none", "ram", "tmpfs", 0, 0) == 0)
	{
		ret = search_revoked("ram/srch", "ram/srch/f");
		EXPECT(S2(SYS_umount2, "ram", 0), 0);
	}
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "ram", AT_REMOVEDIR), 0);
	return ret;
}
