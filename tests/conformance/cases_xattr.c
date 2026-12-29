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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#define ACL_USER_OBJ_ 0x01
#define ACL_USER_     0x02
#define ACL_GROUP_OBJ_ 0x04
#define ACL_MASK_     0x10
#define ACL_OTHER_    0x20
#define ACL_RW_       0x06
#define ACL_VERSION_  2

#define HARDLINKS "/proc/sys/fs/protected_hardlinks"
#define LINK_FROM ((int)(sizeof(link_from) / sizeof(link_from[0])))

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

/* What user 1000 gets, one bit for each thing the ACL should have refused. */
static int acl_user_gets(void)
{
	struct sockaddr_un to = { .sun_family = AF_UNIX, .sun_path = "acl/sock" };
	char *argv[] = { "acl/prog", 0 };
	int got = 0;
	long fd;

	if (S2(SYS_setgroups, 0, 0) != 0 || S3(SYS_setresgid, 1000, 1000, 1000) != 0 ||
	    S3(SYS_setresuid, 1000, 1000, 1000) != 0)
		return 255;
	if (S3(SYS_execve, "acl/prog", argv, 0) != -EACCES)
		got |= 1;
	if (S4(SYS_openat, AT_FDCWD, "acl/dir", O_TMPFILE | O_RDWR, 0600) != -EACCES)
		got |= 2;
	if (S4(SYS_utimensat, AT_FDCWD, "acl/prog", 0, 0) != -EACCES)
		got |= 4;
	fd = S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0);
	if (S3(SYS_connect, fd, &to, sizeof(to)) != -EACCES)
		got |= 8;
	if (S4(SYS_openat, AT_FDCWD, "acl/dir", O_RDONLY | O_DIRECTORY, 0) != -EACCES)
		got |= 16;
	return got;
}

/* The mode gives everything to all, the ACL nothing to user 1000. */
int fs_acl_refuses(void)
{
	static const char *const names[] = { "acl/prog", "acl/dir", "acl/sock" };
	struct sockaddr_un at = { .sun_family = AF_UNIX, .sun_path = "acl/sock" };
	struct acl_blob acl;
	int status = 0;
	long pid;
	long fd;
	long lst;
	int i;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "acl", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "acl", "tmpfs", 0, 0), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "acl", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "acl/dir", 0777), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "acl/prog", O_RDWR | O_CREAT, 0777));
	EXPECT(S1(SYS_close, fd), 0);
	OK(lst, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, lst, &at, sizeof(at)), 0);
	EXPECT(S2(SYS_listen, lst, 4), 0);
	acl_fill(&acl, 1000);
	for (i = 0; i < 5; i++)
		acl.e[i].perm = i == 1 ? 0 : 7;
	for (i = 0; i < 3; i++)
	{
		EXPECT(S3(SYS_fchmodat, AT_FDCWD, names[i], 0777), 0);
		EXPECT(S5(SYS_setxattr, names[i], "system.posix_acl_access",
			  &acl, (long)sizeof(acl), 0), 0);
	}
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(acl_user_gets());
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	EXPECT(S1(SYS_close, lst), 0);
	EXPECT(S2(SYS_umount2, "acl", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "acl", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/* What user 1000 does not get, one bit for each thing the ACL gives. */
static int acl_user_lacks(void)
{
	static char names[1024];
	int lacks = 0;
	int found = 0;
	long at;
	long fd;
	long n;

	if (S2(SYS_setgroups, 0, 0) != 0 || S3(SYS_setresgid, 1000, 1000, 1000) != 0 ||
	    S3(SYS_setresuid, 1000, 1000, 1000) != 0)
		return 255;
	fd = S4(SYS_openat, AT_FDCWD, "acl/dir", O_RDONLY | O_DIRECTORY, 0);
	if (fd < 0)
		lacks |= 1;
	n = S3(SYS_getdents64, fd, names, sizeof(names));
	/* struct linux_dirent64: ino, off, reclen, type, name. */
	for (at = 0; at < n; at += *(unsigned short *)(names + at + 16))
		found |= names[at + 19] == 'i' && names[at + 20] == '\0';
	if (!found)
		lacks |= 2;
	if (S5(SYS_linkat, AT_FDCWD, "acl/file", AT_FDCWD, "acl/out/link", 0) != 0)
		lacks |= 4;
	return lacks;
}

/* The mode gives nothing to anyone but root, the ACL all to user 1000. */
int fs_acl_grants(void)
{
	struct acl_blob acl;
	struct stat st;
	int status = 0;
	long pid;
	long fd;
	int i;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "acl", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "acl", "tmpfs", 0, 0), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "acl", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "acl/out", 0777), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "acl/out", 0777), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "acl/dir", 0700), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "acl/dir/i", O_RDWR | O_CREAT, 0600));
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "acl/file", O_RDWR | O_CREAT, 0600));
	EXPECT(S1(SYS_close, fd), 0);
	acl_fill(&acl, 1000);
	for (i = 0; i < 5; i++)
		acl.e[i].perm = i == 2 || i == 4 ? 0 : 7;
	EXPECT(S5(SYS_setxattr, "acl/dir", "system.posix_acl_access",
		  &acl, (long)sizeof(acl), 0), 0);
	EXPECT(S5(SYS_setxattr, "acl/file", "system.posix_acl_access",
		  &acl, (long)sizeof(acl), 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(acl_user_lacks());
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "acl/file", &st, 0), 0);
	EXPECT(st.st_nlink, 2);
	EXPECT(S2(SYS_umount2, "acl", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "acl", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/* The files of fs_protected_hardlinks(), and what 1 answers for each. */
static const struct
{
	const char *name;
	unsigned int mode;
	int acl;	/* of user 1000: -1 for none */
	int ret;
} link_from[] = {
	{ "acl/plain", 0666, -1, 0 },
	{ "acl/read", 0644, -1, -EPERM },
	{ "acl/none", 0600, -1, -EPERM },
	{ "acl/suid", 04666, -1, -EPERM },
	{ "acl/sgid", 02676, -1, -EPERM },
	{ "acl/sgidnox", 02666, -1, 0 },
	{ "acl/refused", 0666, 0, -EPERM },
	{ "acl/granted", 0600, 6, 0 },
	{ "acl/mine", 0, -1, 0 },
};

/* As user 1000: 0, or 1 + the first file whose link(2) answered otherwise. */
static int links_as_user(int on)
{
	const char *to = "acl/out/link";
	long ret;
	int i;

	if (S2(SYS_setgroups, 0, 0) != 0 || S3(SYS_setresgid, 1000, 1000, 1000) != 0 ||
	    S3(SYS_setresuid, 1000, 1000, 1000) != 0)
		return 255;
	for (i = 0; i < LINK_FROM; i++)
	{
		ret = S5(SYS_linkat, AT_FDCWD, link_from[i].name, AT_FDCWD, to, 0);
		if (ret != (on ? link_from[i].ret : 0))
			return 1 + i;
		if (ret == 0 && S3(SYS_unlinkat, AT_FDCWD, to, 0) != 0)
			return 254;
	}
	/* A link is not a plain file. */
	ret = S5(SYS_linkat, AT_FDCWD, "acl/sym", AT_FDCWD, to, 0);
	if (ret != (on ? -EPERM : 0))
		return 100;
	return ret == 0 && S3(SYS_unlinkat, AT_FDCWD, to, 0) != 0 ? 254 : 0;
}

static long hardlinks_set(const char *value)
{
	long fd = S4(SYS_openat, AT_FDCWD, HARDLINKS, O_WRONLY, 0);
	long ret;

	if (fd < 0)
		return fd;
	ret = S3(SYS_write, fd, value, 1);
	(void)S1(SYS_close, fd);
	return ret;
}

static int hardlinks_try(int on)
{
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(links_as_user(on));
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}

/*
 * proc(5) protected_hardlinks: with 0 anybody links any file; with 1 only its
 * owner, or who may read and write it when it is a plain one, else EPERM.
 */
int fs_protected_hardlinks(void)
{
	struct acl_blob acl;
	char was = 0;
	long fd;
	int ret;
	int i;

	OK(fd, S4(SYS_openat, AT_FDCWD, HARDLINKS, O_RDONLY, 0));
	EXPECT(S3(SYS_read, fd, &was, 1), 1);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(was, '0');
	EXPECT_ERR(hardlinks_set("2"), EINVAL);

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "acl", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "acl", "tmpfs", 0, 0), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "acl", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "acl/out", 0777), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "acl/out", 0777), 0);
	EXPECT(S3(SYS_symlinkat, "plain", AT_FDCWD, "acl/sym"), 0);
	for (i = 0; i < LINK_FROM; i++)
	{
		OK(fd, S4(SYS_openat, AT_FDCWD, link_from[i].name, O_RDWR | O_CREAT, 0600));
		if (i == LINK_FROM - 1)
			EXPECT(S3(SYS_fchown, fd, 1000, 1000), 0);
		EXPECT(S2(SYS_fchmod, fd, link_from[i].mode), 0);
		EXPECT(S1(SYS_close, fd), 0);
		if (link_from[i].acl < 0)
			continue;
		acl_fill(&acl, 1000);
		acl.e[1].perm = (uint16_t)link_from[i].acl;
		acl.e[4].perm = link_from[i].mode & 7;
		EXPECT(S5(SYS_setxattr, link_from[i].name, "system.posix_acl_access",
			  &acl, (long)sizeof(acl), 0), 0);
	}
	ret = hardlinks_try(0);
	if (ret == CONF_PASS)
	{
		EXPECT(hardlinks_set("1"), 1);
		ret = hardlinks_try(1);
	}
	EXPECT(hardlinks_set("0"), 1);
	EXPECT(S2(SYS_umount2, "acl", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "acl", AT_REMOVEDIR), 0);
	return ret;
}
