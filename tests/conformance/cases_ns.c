/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_ns.c
 * Description: Linux namespaces: unshare(2), clone(2) and clone3(2) with
 *              CLONE_NEWUTS, CLONE_NEWNS and CLONE_NEWPID, and setns(2)
 *              through /proc/<pid>/ns.
 */

#include "conf.h"
#include <sys/utsname.h>

#define WAIT_MS 5000L
#define CHILD_UID 1000
#define CHILD_OK 7
/* include/uapi/linux/sched.h */
#define CONF_CLONE_NEWNS 0x00020000UL
#define CONF_CLONE_NEWUTS 0x04000000UL
#define CONF_CLONE_NEWIPC 0x08000000UL
#define CONF_CLONE_NEWUSER 0x10000000UL
#define CONF_CLONE_NEWPID 0x20000000UL
#define CONF_CLONE_FS 0x00000200UL
#define CONF_CLONE_THREAD 0x00010000UL
#define CLONE_ARGS_SIZE_VER0 64
/* include/uapi/linux/mount.h */
#define CONF_MS_REC 16384UL
#define CONF_MS_PRIVATE (1UL << 18)
#define CONF_MS_SHARED (1UL << 20)
#define NS_BUF 8192

struct ns_clone_args
{
	unsigned long long flags;
	unsigned long long pidfd;
	unsigned long long child_tid;
	unsigned long long parent_tid;
	unsigned long long exit_signal;
	unsigned long long stack;
	unsigned long long stack_size;
	unsigned long long tls;
};

/* A fork with the CLONE_NEW* @flags: clone(2) with no stack. */
static long ns_clone(unsigned long flags)
{
	return S5(SYS_clone, flags | SIGCHLD, 0, 0, 0, 0);
}

static long ns_clone3(unsigned long flags)
{
	struct ns_clone_args args;

	rt_fill(&args, 0, sizeof(args));
	args.flags = flags;
	args.exit_signal = SIGCHLD;
	return S2(SYS_clone3, &args, CLONE_ARGS_SIZE_VER0);
}

/* The exit code of the child @pid, -(its signal), or -1000 - the wait error. */
static long ns_exit_code(long pid)
{
	int status = 0;
	long ret = conf_child_status(pid, &status, WAIT_MS);

	if (ret != pid)
		return -1000 + ret;
	return RT_EXITED(status) ? RT_EXITCODE(status) : -RT_TERMSIG(status);
}

static int uts_is(const char *name)
{
	struct utsname u;

	return S1(SYS_uname, &u) == 0 && rt_streq(u.nodename, name);
}

/* In a new UTS namespace: it starts with @old, and @new stays in it. */
static int uts_child(const char *old, const char *new)
{
	if (!uts_is(old))
		return 10;
	if (S2(SYS_sethostname, new, rt_strlen(new)) != 0)
		return 11;
	return uts_is(new) ? CHILD_OK : 12;
}

/* CLONE_NEWUTS: sethostname(2) in the new namespace stays there. */
int ns_uts(void)
{
	struct utsname u;
	char host[sizeof(u.nodename)];
	long pid;

	EXPECT(S1(SYS_uname, &u), 0);
	rt_copy(host, u.nodename, sizeof(host));
	EXPECT_ERR(S1(SYS_unshare, CONF_CLONE_NEWUSER), EINVAL);
	EXPECT_ERR(S1(SYS_unshare, 1), EINVAL);
	EXPECT_ERR(ns_clone(CONF_CLONE_NEWUSER), EINVAL);

	/* Without CAP_SYS_ADMIN no namespace is made. */
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresuid, CHILD_UID, CHILD_UID, CHILD_UID) != 0)
			rt_exit(20);
		if (S1(SYS_unshare, CONF_CLONE_NEWUTS) != -EPERM)
			rt_exit(21);
		rt_exit(ns_clone(CONF_CLONE_NEWUTS) == -EPERM ? CHILD_OK : 22);
	}
	EXPECT(ns_exit_code(pid), CHILD_OK);

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S1(SYS_unshare, CONF_CLONE_NEWUTS) != 0)
			rt_exit(30);
		rt_exit(uts_child(host, "ns-unshare"));
	}
	EXPECT(ns_exit_code(pid), CHILD_OK);
	CHECK(uts_is(host));

	OK(pid, ns_clone(CONF_CLONE_NEWUTS));
	if (pid == 0)
		rt_exit(uts_child(host, "ns-clone"));
	EXPECT(ns_exit_code(pid), CHILD_OK);
	CHECK(uts_is(host));

	OK(pid, ns_clone3(CONF_CLONE_NEWUTS));
	if (pid == 0)
		rt_exit(uts_child(host, "ns-clone3"));
	EXPECT(ns_exit_code(pid), CHILD_OK);
	CHECK(uts_is(host));
	return CONF_PASS;
}

/* @path's contents (NUL-terminated, cut to @cap - 1 bytes): length or -errno. */
static long ns_read(const char *path, char *buf, long cap)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	long n = 0;
	long r;

	if (fd < 0)
		return fd;
	while (n < cap - 1 && (r = S3(SYS_read, fd, buf + n, cap - 1 - n)) > 0)
		n += r;
	S1(SYS_close, fd);
	buf[n] = '\0';
	return n;
}

static int ns_contains(const char *hay, const char *needle)
{
	size_t n = rt_strlen(needle);

	for (; *hay; hay++)
		if (rt_memeq(hay, needle, n))
			return 1;
	return 0;
}

/* The mount table @file has a mount at @dir. */
static int ns_mounted(const char *file, const char *dir)
{
	static char buf[NS_BUF];
	char needle[200] = " ";

	rt_cat(needle, sizeof(needle), dir);
	rt_cat(needle, sizeof(needle), " ");
	return ns_read(file, buf, sizeof(buf)) > 0 && ns_contains(buf, needle);
}

/* Create @path: 0 or -errno. */
static long ns_touch(const char *path)
{
	long fd = conf_creat(path, "x");

	if (fd < 0)
		return fd;
	S1(SYS_close, fd);
	return 0;
}

static int ns_exists(const char *path)
{
	return S4(SYS_faccessat, AT_FDCWD, path, F_OK, 0) == 0;
}

static void ns_post(int fd)
{
	(void)S3(SYS_write, fd, "x", 1);
}

static int ns_wait(int fd)
{
	char c;

	return S3(SYS_read, fd, &c, 1) == 1;
}

/*
 * After a fork, the parent keeps the read end of @up and the write end of
 * @down: a child that ends early makes its next ns_wait() fail.
 */
static void ns_parent_ends(int up[2], int down[2])
{
	S1(SYS_close, up[1]);
	S1(SYS_close, down[0]);
}

static void ns_close_pipes(int up[2], int down[2])
{
	S1(SYS_close, up[0]);
	S1(SYS_close, down[1]);
}

/* @dir/@name into @out. */
static char *ns_path(char *out, size_t cap, const char *dir, const char *name)
{
	out[0] = '\0';
	rt_cat(out, cap, dir);
	rt_cat(out, cap, "/");
	return rt_cat(out, cap, name);
}

/* In a new mount namespace: mount at @a (absolute @abs_a), hold it while the parent looks. */
static int mnt_child_mount(int up, int down, const char *abs_a)
{
	if (S1(SYS_unshare, CONF_CLONE_NEWNS) != 0)
		return 40;
	if (S5(SYS_mount, "none", "a", "tmpfs", 0, 0) != 0)
		return 41;
	if (ns_touch("a/inner") != 0 ||
	    !ns_mounted("/proc/self/mounts", abs_a))
		return 42;
	ns_post(up);
	return ns_wait(down) ? CHILD_OK : 43;
}

/* In a new mount namespace with its cwd in "c": the parent unmounts its "c". */
static int mnt_child_cwd(int up, int down)
{
	if (S1(SYS_chdir, "c") != 0 || S1(SYS_unshare, CONF_CLONE_NEWNS) != 0)
		return 50;
	/* Its own copy of "b" goes; the parent's stays. */
	if (S2(SYS_umount2, "../b", 0) != 0 || ns_exists("../b/file"))
		return 51;
	ns_post(up);
	if (!ns_wait(down))
		return 52;
	/* The parent's umount left this copy, and its files, alone. */
	return ns_exists("file") ? CHILD_OK : 53;
}

/*
 * CLONE_NEWNS: the child gets a copy of the mount table; mounts and umounts
 * on either side stay there, and /proc/<pid>/mounts shows each task's.
 */
int ns_mnt(void)
{
	char cwd[160];
	char abs_a[200];
	char other[64];
	int up[2];
	int down[2];
	long pid;

	OK(pid, S2(SYS_getcwd, cwd, sizeof(cwd)));
	ns_path(abs_a, sizeof(abs_a), cwd, "a");
	EXPECT_ERR(ns_clone(CONF_CLONE_NEWNS | CONF_CLONE_FS), EINVAL);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "a", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "b", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "c", 0755), 0);

	/* A mount in the child: not in the parent, and gone with the child. */
	EXPECT(S2(SYS_pipe2, up, 0), 0);
	EXPECT(S2(SYS_pipe2, down, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(mnt_child_mount(up[1], down[0], abs_a));
	ns_parent_ends(up, down);
	if (!ns_wait(up[0]))
		EXPECT(ns_exit_code(pid), CHILD_OK);
	CHECK(!ns_mounted("/proc/self/mounts", abs_a));
	CHECK(!ns_exists("a/inner"));
	other[0] = '\0';
	rt_cat(other, sizeof(other), "/proc/");
	rt_catn(other, sizeof(other), pid);
	rt_cat(other, sizeof(other), "/mountinfo");
	CHECK(ns_mounted(other, abs_a));
	ns_post(down[1]);
	EXPECT(ns_exit_code(pid), CHILD_OK);
	ns_close_pipes(up, down);
	CHECK(!ns_exists("a/inner"));

	/* umount in the child, of a mount made before it; and its cwd's copy. */
	EXPECT(S5(SYS_mount, "none", "b", "tmpfs", 0, 0), 0);
	EXPECT(ns_touch("b/file"), 0);
	EXPECT(S5(SYS_mount, "none", "c", "tmpfs", 0, 0), 0);
	EXPECT(ns_touch("c/file"), 0);
	EXPECT(S2(SYS_pipe2, up, 0), 0);
	EXPECT(S2(SYS_pipe2, down, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(mnt_child_cwd(up[1], down[0]));
	ns_parent_ends(up, down);
	if (!ns_wait(up[0]))
		EXPECT(ns_exit_code(pid), CHILD_OK);
	CHECK(ns_exists("b/file"));
	/* The child's cwd holds its copy of "c", not the parent's. */
	EXPECT(S2(SYS_umount2, "c", 0), 0);
	ns_post(down[1]);
	EXPECT(ns_exit_code(pid), CHILD_OK);
	ns_close_pipes(up, down);
	CHECK(!ns_exists("c/file"));
	EXPECT(S2(SYS_umount2, "b", 0), 0);
	CHECK(!ns_exists("b/file"));

	/* clone(CLONE_NEWNS): a mount the parent makes later is not the child's. */
	EXPECT(S2(SYS_pipe2, up, 0), 0);
	EXPECT(S2(SYS_pipe2, down, 0), 0);
	OK(pid, ns_clone(CONF_CLONE_NEWNS));
	if (pid == 0)
	{
		ns_post(up[1]);
		if (!ns_wait(down[0]))
			rt_exit(60);
		rt_exit(!ns_exists("a/later") &&
			!ns_mounted("/proc/self/mounts", abs_a) ? CHILD_OK : 61);
	}
	ns_parent_ends(up, down);
	if (!ns_wait(up[0]))
		EXPECT(ns_exit_code(pid), CHILD_OK);
	EXPECT(S5(SYS_mount, "none", "a", "tmpfs", 0, 0), 0);
	EXPECT(ns_touch("a/later"), 0);
	ns_post(down[1]);
	EXPECT(ns_exit_code(pid), CHILD_OK);
	ns_close_pipes(up, down);
	EXPECT(S2(SYS_umount2, "a", 0), 0);
	return CONF_PASS;
}

/* The mountinfo line of the mount at @dir has @field. */
static int ns_mountinfo_has(const char *dir, const char *field)
{
	static char buf[NS_BUF];
	char needle[200] = " ";
	const char *line;
	size_t n;

	rt_cat(needle, sizeof(needle), dir);
	rt_cat(needle, sizeof(needle), " ");
	n = rt_strlen(needle);
	if (ns_read("/proc/self/mountinfo", buf, sizeof(buf)) <= 0)
		return 0;
	for (line = buf; *line; line++)
	{
		const char *end = line;

		if (!rt_memeq(line, needle, n))
			continue;
		while (*end && *end != '\n')
			end++;
		for (; line < end; line++)
			if (rt_memeq(line, field, rt_strlen(field)))
				return 1;
		return 0;
	}
	return 0;
}

/* mount --make-shared, --make-private: kept and shown in mountinfo. */
int ns_mnt_propagation(void)
{
	char cwd[160];
	char abs_d[200];
	long pid;

	OK(pid, S2(SYS_getcwd, cwd, sizeof(cwd)));
	ns_path(abs_d, sizeof(abs_d), cwd, "d");
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	EXPECT(S1(SYS_unshare, CONF_CLONE_NEWNS), 0);
	/* Only the root of a mount, and exactly one type. */
	EXPECT_ERR(S5(SYS_mount, 0, "d", 0, CONF_MS_SHARED, 0), EINVAL);
	EXPECT(S5(SYS_mount, "none", "d", "tmpfs", 0, 0), 0);
	EXPECT_ERR(S5(SYS_mount, 0, "d", 0, CONF_MS_SHARED | CONF_MS_PRIVATE, 0),
		   EINVAL);
	EXPECT(S5(SYS_mount, 0, "d", 0, CONF_MS_SHARED, 0), 0);
	CHECK(ns_mountinfo_has(abs_d, " shared:"));
	EXPECT(S5(SYS_mount, 0, "/", 0, CONF_MS_REC | CONF_MS_PRIVATE, 0), 0);
	CHECK(!ns_mountinfo_has(abs_d, " shared:"));
	CHECK(!ns_mountinfo_has("/", " shared:"));

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresuid, CHILD_UID, CHILD_UID, CHILD_UID) != 0)
			rt_exit(20);
		rt_exit(S5(SYS_mount, 0, "d", 0, CONF_MS_SHARED, 0) == -EPERM ?
				CHILD_OK : 21);
	}
	EXPECT(ns_exit_code(pid), CHILD_OK);
	EXPECT(S2(SYS_umount2, "d", 0), 0);
	return CONF_PASS;
}
