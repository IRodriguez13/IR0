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
#include <poll.h>
#include <signal.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/utsname.h>

#define WAIT_MS 5000L
#define CHILD_UID 1000
#define CHILD_OK 7
/* include/uapi/linux/sched.h */
#define CONF_CLONE_NEWNS 0x00020000UL
#define CONF_CLONE_NEWUTS 0x04000000UL
#define CONF_CLONE_NEWIPC 0x08000000UL
#define CONF_CLONE_NEWPID 0x20000000UL
#define CONF_CLONE_FS 0x00000200UL
#define CONF_CLONE_THREAD 0x00010000UL
#define CONF_CLONE_SYSVSEM 0x00040000UL
#define CLONE_ARGS_SIZE_VER0 64
/* include/uapi/linux/mount.h */
#define CONF_MNT_DETACH 2
#define CONF_DEV_NULL 0x103 /* 1:3 */
#define CONF_MS_BIND 4096UL
#define CONF_MS_REC 16384UL
#define CONF_MS_UNBINDABLE (1UL << 17)
#define CONF_MS_SLAVE (1UL << 19)
#define CONF_MS_PRIVATE (1UL << 18)
#define CONF_MS_SHARED (1UL << 20)
#define UMOUNT_NOFOLLOW_ 8
#define UMOUNT_DETACH 2
#define NS_BUF 8192
/* The first real-time signal of the kernel, whatever a libc reserves. */
#define NS_SIGRT 34
/* include/uapi/linux/prctl.h */
#define CONF_PR_SET_CHILD_SUBREAPER 36
/* struct statx: stx_ino at 32, stx_dev_major at 136, stx_dev_minor at 140. */
#define STATX_INO_OFF 32
#define STATX_DEV_OFF 136
#define PROC_IPC_INIT_INO 4026531839L
/* One key for a queue, a set and a segment in each namespace. */
#define NS_IPC_KEY 0x4e530001L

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
	EXPECT_ERR(S1(SYS_unshare, 1), EINVAL);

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

/*
 * mount(2) and umount2(2) follow a link at the end of the target, but for
 * UMOUNT_NOFOLLOW. systemd and elogind name it /proc/self/fd/<O_PATH fd>.
 */
int fs_mount_target_link(void)
{
	static const char fd_dir[] = "/proc/self/fd/";
	char link[32];
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "real", 0755), 0);
	EXPECT(S3(SYS_symlinkat, "real", AT_FDCWD, "link"), 0);

	OK(fd, S4(SYS_openat, AT_FDCWD, "real", O_PATH | O_NOFOLLOW, 0));
	CHECK(fd < 10);
	rt_copy(link, fd_dir, sizeof(fd_dir));
	link[sizeof(fd_dir) - 1] = (char)('0' + fd);
	link[sizeof(fd_dir)] = 0;
	EXPECT(S5(SYS_mount, "none", link, "tmpfs", 0, 0), 0);
	(void)S1(SYS_close, fd);
	OK(fd, S4(SYS_openat, AT_FDCWD, "real/a", O_CREAT | O_WRONLY, 0644));
	(void)S1(SYS_close, fd);
	EXPECT(S2(SYS_umount2, "real", 0), 0);
	CHECK(!ns_exists("real/a"));

	EXPECT(S5(SYS_mount, "none", "link", "tmpfs", 0, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "real/b", O_CREAT | O_WRONLY, 0644));
	(void)S1(SYS_close, fd);
	EXPECT_ERR(S2(SYS_umount2, "link", UMOUNT_NOFOLLOW_), EINVAL);
	EXPECT(S2(SYS_umount2, "link", 0), 0);
	CHECK(!ns_exists("real/b"));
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

/*
 * A mount hangs from its directory, not from a name: it goes along when one
 * above is renamed, and the table shows where it is now.
 */
int fs_mount_follows_rename(void)
{
	static char info[NS_BUF];
	char cwd[160];
	char abs[200];
	long n;

	OK(n, S2(SYS_getcwd, cwd, sizeof(cwd)));
	/* All of it on one tmpfs: what stays held keeps that busy at the end. */
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "p", "tmpfs", 0, 0), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/a", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/a/m", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/bind", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "p/a/m", "tmpfs", 0, 0), 0);
	EXPECT(ns_touch("p/a/m/f"), 0);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "p/a", AT_FDCWD, "p/b"), 0);
	CHECK(ns_exists("p/b/m/f"));
	CHECK(!ns_exists("p/a/m"));
	ns_path(abs, sizeof(abs), cwd, "p/b/m");
	CHECK(ns_mounted("/proc/self/mountinfo", abs));
	CHECK(ns_mounted("/proc/self/mounts", abs));
	ns_path(abs, sizeof(abs), cwd, "p/a/m");
	CHECK(!ns_mounted("/proc/self/mountinfo", abs));

	/* A new directory of the old name has no mount in it. */
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/a", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/a/m", 0755), 0);
	CHECK(!ns_exists("p/a/m/f"));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "p/a/m", AT_REMOVEDIR), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "p/a", AT_REMOVEDIR), 0);

	/* A bind shows the directory by its new name too, and not the mount. */
	EXPECT(S5(SYS_mount, "p/b", "p/bind", 0, CONF_MS_BIND, 0), 0);
	CHECK(ns_exists("p/bind/m"));
	CHECK(!ns_exists("p/bind/m/f"));
	EXPECT(S4(SYS_renameat, AT_FDCWD, "p/b", AT_FDCWD, "p/c"), 0);
	abs[0] = '\0';
	rt_cat(abs, sizeof(abs), " /c ");
	rt_cat(abs, sizeof(abs), cwd);
	rt_cat(abs, sizeof(abs), "/p/bind ");
	OK(n, ns_read("/proc/self/mountinfo", info, sizeof(info)));
	/* "ROOT POINT": of its filesystem, and in the tree. */
	CHECK(ns_contains(info, abs));
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "p/bind/m", AT_REMOVEDIR), EBUSY);
	EXPECT(S2(SYS_umount2, "p/bind", 0), 0);

	/* With MS_REC its copy is there, and another rename changes nothing. */
	EXPECT(S5(SYS_mount, "p/c", "p/bind", 0, CONF_MS_BIND | CONF_MS_REC, 0), 0);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "p/c", AT_FDCWD, "p/d"), 0);
	CHECK(ns_exists("p/bind/m/f"));
	CHECK(ns_exists("p/d/m/f"));
	EXPECT(S2(SYS_umount2, "p/bind/m", 0), 0);
	CHECK(ns_exists("p/d/m/f"));
	EXPECT(S2(SYS_umount2, "p/bind", 0), 0);

	/* The mountpoint itself neither goes nor moves. */
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "p/d/m", AT_REMOVEDIR), EBUSY);
	EXPECT_ERR(S4(SYS_renameat, AT_FDCWD, "p/d/m", AT_FDCWD, "p/n"), EBUSY);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/e", 0755), 0);
	EXPECT_ERR(S4(SYS_renameat, AT_FDCWD, "p/e", AT_FDCWD, "p/d/m"), EBUSY);
	EXPECT_ERR(S2(SYS_umount2, "p", 0), EBUSY);

	EXPECT_ERR(S2(SYS_umount2, "p/a/m", 0), ENOENT);
	EXPECT(S2(SYS_umount2, "p/d/m", 0), 0);
	CHECK(!ns_exists("p/d/m/f"));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "p/d/m", AT_REMOVEDIR), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "p/d", AT_REMOVEDIR), 0);
	EXPECT(S2(SYS_umount2, "p", 0), 0);
	return CONF_PASS;
}

/* A file is a mountpoint too, by the name it was mounted on and no other. */
int fs_mount_on_file_name(void)
{
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "p", "tmpfs", 0, 0), 0);
	EXPECT(ns_touch("p/src"), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/dir", 0755), 0);
	EXPECT(ns_touch("p/dir/one"), 0);
	EXPECT(S5(SYS_linkat, AT_FDCWD, "p/dir/one", AT_FDCWD, "p/dir/two", 0), 0);
	EXPECT(S5(SYS_mount, "p/src", "p/dir/one", 0, CONF_MS_BIND, 0), 0);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "p/dir/one", 0), EBUSY);
	/* The other name of the inode has nothing on it. */
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "p/dir/two", 0), 0);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "p/dir", AT_FDCWD, "p/new"), 0);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "p/new/one", 0), EBUSY);
	EXPECT(S2(SYS_umount2, "p/new/one", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "p/new/one", 0), 0);
	EXPECT(S2(SYS_umount2, "p", 0), 0);
	return CONF_PASS;
}

/*
 * A directory with a mount in another namespace can be removed; that mount goes
 * then (Linux __detach_mounts()). A namespace that ends lets go of its
 * mountpoints.
 */
int ns_mnt_removed_mountpoint(void)
{
	char cwd[160];
	char abs[200];
	int up[2];
	int down[2];
	long pid;
	int i;

	OK(pid, S2(SYS_getcwd, cwd, sizeof(cwd)));
	ns_path(abs, sizeof(abs), cwd, "p/x");
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "p", "tmpfs", 0, 0), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/x", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/y", 0755), 0);
	EXPECT(S2(SYS_pipe2, up, 0), 0);
	EXPECT(S2(SYS_pipe2, down, 0), 0);
	OK(pid, ns_clone(CONF_CLONE_NEWNS));
	if (pid == 0)
	{
		if (S5(SYS_mount, "none", "p/x", "tmpfs", 0, 0) != 0 ||
		    S3(SYS_mkdirat, AT_FDCWD, "p/x/in", 0755) != 0 ||
		    S5(SYS_mount, "none", "p/x/in", "tmpfs", 0, 0) != 0 ||
		    S5(SYS_mount, "none", "p/y", "tmpfs", 0, 0) != 0)
			rt_exit(70);
		ns_post(up[1]);
		if (!ns_wait(down[0]))
			rt_exit(71);
		if (ns_exists("p/x") || ns_mounted("/proc/self/mounts", abs))
			rt_exit(72);
		rt_exit(CHILD_OK);
	}
	ns_parent_ends(up, down);
	if (!ns_wait(up[0]))
		EXPECT(ns_exit_code(pid), CHILD_OK);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "p/x", AT_REMOVEDIR), 0);
	ns_post(down[1]);
	EXPECT(ns_exit_code(pid), CHILD_OK);
	ns_close_pipes(up, down);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "p/y", AT_REMOVEDIR), 0);
	/* The last of a task may go a moment after its wait(2). */
	for (i = 0; i < 100 && S2(SYS_umount2, "p", 0) != 0; i++)
		rt_sleep_ms(10);
	CHECK(i < 100);
	return CONF_PASS;
}

/* What is not cached has mountpoints as well: /sys and /proc. */
int fs_mount_on_pseudo_dir(void)
{
	struct stat st;

	EXPECT(S1(SYS_unshare, CONF_CLONE_NEWNS), 0);
	EXPECT(S5(SYS_mount, "none", "/sys/kernel", "tmpfs", 0, 0), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "/sys/kernel/d", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "/sys/kernel/d", "tmpfs", 0, 0), 0);
	EXPECT(ns_touch("/sys/kernel/d/f"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/sys/kernel/d/../d/f", &st, 0), 0);
	CHECK(ns_mounted("/proc/self/mounts", "/sys/kernel/d"));
	EXPECT(S5(SYS_mount, "none", "/proc/self/task", "tmpfs", 0, 0), 0);
	EXPECT(ns_touch("/proc/self/task/f"), 0);
	EXPECT(S2(SYS_umount2, "/proc/self/task", 0), 0);
	CHECK(!ns_exists("/proc/self/task/f"));
	EXPECT(S2(SYS_umount2, "/sys/kernel", UMOUNT_DETACH), 0);
	CHECK(!ns_exists("/sys/kernel/d"));
	CHECK(!ns_mounted("/proc/self/mounts", "/sys/kernel/d"));
	return CONF_PASS;
}

/*
 * /heart/dennis is the directory of the root filesystem (root_disk() of
 * ir0_conformance.py makes it), though /heart is mounted over the one that has
 * it; and it takes a mount, as "make run" does with a 9p share.
 */
int fs_heart_shows_the_disk(void)
{
	struct stat root;
	struct stat st;
	long r;

	if (!conf_guest)
		return CONF_TCONF;
	CHECK(ns_exists("/heart/README"));
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/heart/dennis", &st, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/", &root, 0), 0);
	EXPECT(st.st_dev, root.st_dev);
	CHECK(ns_exists("/heart/dennis/README"));
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "/heart/dennis/src", 0755), 0);
	r = S5(SYS_mount, "conf9p", "/heart/dennis/src", "9p", 0,
	       "trans=virtio,version=9p2000.L");
	/* A machine without the share. */
	if (r == -ENODEV || r == -ENOENT)
		r = S5(SYS_mount, "none", "/heart/dennis/src", "tmpfs", 0, 0);
	EXPECT(r, 0);
	EXPECT(ns_touch("/heart/dennis/src/f"), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/heart/dennis/src/f", 0), 0);
	EXPECT(S2(SYS_umount2, "/heart/dennis/src", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/heart/dennis/src", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/*
 * The *at() calls and the cwd begin at the directory itself: another task that
 * renames it, and puts another one under its old name, never sends them there.
 */
int fs_at_directory_renamed(void)
{
	struct stat st;
	struct stat want;
	long pid;
	long cwd_pid;
	long dir;
	long fd;
	int i;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "p", "tmpfs", 0, 0), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/a", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/other", 0755), 0);
	EXPECT(ns_touch("p/a/f"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "p/a/f", &want, 0), 0);
	OK(dir, S4(SYS_openat, AT_FDCWD, "p/a", O_RDONLY | O_DIRECTORY, 0));
	OK(pid, rt_fork());
	if (pid == 0)
	{
		/* p/a is now this directory, now the empty one. */
		for (;;)
		{
			(void)S4(SYS_renameat, AT_FDCWD, "p/a", AT_FDCWD, "p/b");
			(void)S4(SYS_renameat, AT_FDCWD, "p/other", AT_FDCWD, "p/a");
			(void)S4(SYS_renameat, AT_FDCWD, "p/a", AT_FDCWD, "p/other");
			(void)S4(SYS_renameat, AT_FDCWD, "p/b", AT_FDCWD, "p/a");
		}
	}
	OK(cwd_pid, rt_fork());
	if (cwd_pid == 0)
	{
		if (S1(SYS_fchdir, dir) != 0)
			rt_exit(80);
		/* "." and "f" is there but for the moment the parent moves it. */
		for (i = 0; i < 20000; i++)
		{
			long ret = S4(SYS_newfstatat, AT_FDCWD, "f", &st, 0);

			if (ret != -ENOENT && (ret != 0 || st.st_ino != want.st_ino))
				rt_exit(81);
		}
		rt_exit(CHILD_OK);
	}
	for (i = 0; i < 20000; i++)
	{
		fd = S4(SYS_openat, dir, "f", O_RDONLY, 0);
		if (fd < 0 || S2(SYS_fstat, fd, &st) != 0 ||
		    st.st_ino != want.st_ino)
			break;
		(void)S1(SYS_close, fd);
		if (S3(SYS_mkdirat, dir, "d", 0755) != 0 ||
		    S3(SYS_unlinkat, dir, "d", AT_REMOVEDIR) != 0 ||
		    S4(SYS_renameat, dir, "f", dir, "g") != 0 ||
		    S5(SYS_linkat, dir, "g", dir, "f", 0) != 0 ||
		    S3(SYS_unlinkat, dir, "g", 0) != 0)
			break;
	}
	EXPECT(ns_exit_code(cwd_pid), CHILD_OK);
	(void)S2(SYS_kill, pid, SIGKILL);
	EXPECT(ns_exit_code(pid), -SIGKILL);
	EXPECT(i, 20000);
	EXPECT(S1(SYS_close, dir), 0);
	EXPECT(S2(SYS_umount2, "p", 0), 0);
	return CONF_PASS;
}

/*
 * A directory serves whoever has it open where no name leads any more: below a
 * mount that was detached, and deeper than PATH_MAX.
 */
int fs_at_directory_without_name(void)
{
	static char name[201];
	static char ents[1024];
	struct stat st;
	long dir;
	long next;
	long fd;
	int i;

	for (i = 0; i < 200; i++)
		name[i] = 'd';
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "p", "tmpfs", 0, 0), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/a", 0755), 0);
	OK(dir, S4(SYS_openat, AT_FDCWD, "p/a", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(S2(SYS_umount2, "p", CONF_MNT_DETACH), 0);
	OK(fd, S4(SYS_openat, dir, "f", O_CREAT | O_EXCL | O_RDWR, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S4(SYS_newfstatat, dir, "../a/f", &st, 0), 0);

	for (i = 0; i < 30; i++)
	{
		EXPECT(S3(SYS_mkdirat, dir, name, 0755), 0);
		OK(next, S4(SYS_openat, dir, name, O_RDONLY | O_DIRECTORY, 0));
		EXPECT(S1(SYS_close, dir), 0);
		dir = next;
	}
	OK(fd, S4(SYS_openat, dir, "f", O_CREAT | O_EXCL | O_RDWR, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, S4(SYS_openat, dir, "f", O_RDONLY, 0));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_symlinkat, "f", dir, "l"), 0);
	EXPECT(S4(SYS_newfstatat, dir, "l", &st, 0), 0);
	OK(fd, S4(SYS_openat, dir, "l", O_RDONLY, 0));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, dir, "l", 0), 0);
	EXPECT(S4(SYS_mknodat, dir, "fifo", S_IFIFO | 0600, 0), 0);
	OK(fd, S4(SYS_openat, dir, "fifo", O_RDWR, 0));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, dir, "fifo", 0), 0);
	EXPECT(S4(SYS_mknodat, dir, "null", S_IFCHR | 0600, CONF_DEV_NULL), 0);
	OK(fd, S4(SYS_openat, dir, "null", O_RDWR, 0));
	EXPECT(S3(SYS_write, fd, "x", 1), 1);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, dir, "null", 0), 0);
	OK(fd, S4(SYS_openat, dir, ".", O_RDONLY | O_DIRECTORY, 0));
	CHECK(S3(SYS_getdents64, fd, ents, sizeof(ents)) > 0);
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, S4(SYS_openat, dir, ".", O_TMPFILE | O_RDWR, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S4(SYS_renameat, dir, "f", dir, "g"), 0);
	EXPECT(S3(SYS_unlinkat, dir, "g", 0), 0);
	EXPECT(S1(SYS_close, dir), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "p", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/* /proc/self/fd/@fd, then @rest. */
static const char *fd_link(long fd, const char *rest)
{
	static char name[64];

	name[0] = '\0';
	rt_cat(name, sizeof(name), "/proc/self/fd/");
	rt_catn(name, sizeof(name), fd);
	return rt_cat(name, sizeof(name), rest);
}

/*
 * A magic link leads to the open file itself (Linux nd_jump_link()): one that
 * was removed or never had a name opens again, a directory shows what is in it
 * wherever it is, and stat(2) of a pipe is the pipe's.
 */
int proc_magic_links_jump(void)
{
	struct stat st;
	int pipefd[2];
	char c = 0;
	long again;
	long dir;
	long fd;

	OK(fd, S4(SYS_openat, AT_FDCWD, "gone", O_CREAT | O_EXCL | O_RDWR, 0600));
	EXPECT(S3(SYS_write, fd, "g", 1), 1);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "gone", 0), 0);
	OK(again, S4(SYS_openat, AT_FDCWD, fd_link(fd, ""), O_RDONLY, 0));
	EXPECT(S3(SYS_read, again, &c, 1), 1);
	EXPECT(c, 'g');
	EXPECT(S1(SYS_close, again), 0);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, fd_link(fd, "/"), O_RDONLY, 0), ENOTDIR);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, fd_link(fd, ""), O_RDONLY | O_NOFOLLOW, 0), ELOOP);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, fd_link(fd, ""),
		      O_RDONLY | O_NOFOLLOW | O_DIRECTORY, 0), ENOTDIR);
	EXPECT_ERR(S5(SYS_linkat, AT_FDCWD, fd_link(fd, ""), AT_FDCWD, "back",
		      AT_SYMLINK_FOLLOW), ENOENT);
	EXPECT(S1(SYS_close, fd), 0);

	OK(fd, S4(SYS_openat, AT_FDCWD, ".", O_TMPFILE | O_RDWR, 0600));
	EXPECT(S3(SYS_write, fd, "t", 1), 1);
	OK(again, S4(SYS_openat, AT_FDCWD, fd_link(fd, ""), O_RDONLY, 0));
	EXPECT(S3(SYS_read, again, &c, 1), 1);
	EXPECT(c, 't');
	EXPECT(S1(SYS_close, again), 0);
	EXPECT(S5(SYS_linkat, AT_FDCWD, fd_link(fd, ""), AT_FDCWD, "named",
		  AT_SYMLINK_FOLLOW), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "named", 0), 0);
	EXPECT(S1(SYS_close, fd), 0);

	EXPECT(S4(SYS_mknodat, AT_FDCWD, "null", S_IFCHR | 0600, CONF_DEV_NULL), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "null", O_RDWR, 0));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "null", 0), 0);
	OK(again, S4(SYS_openat, AT_FDCWD, fd_link(fd, ""), O_WRONLY, 0));
	EXPECT(S3(SYS_write, again, "x", 1), 1);
	EXPECT(S1(SYS_close, again), 0);
	EXPECT(S1(SYS_close, fd), 0);

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "p", "tmpfs", 0, 0), 0);
	OK(dir, S4(SYS_openat, AT_FDCWD, "p", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(S2(SYS_umount2, "p", CONF_MNT_DETACH), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, fd_link(dir, "/in"), O_CREAT | O_EXCL | O_RDWR,
		  0600));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S4(SYS_newfstatat, dir, "in", &st, 0), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "p/in", &st, 0), ENOENT);
	EXPECT(S1(SYS_close, dir), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "p", AT_REMOVEDIR), 0);

	EXPECT(S2(SYS_pipe2, pipefd, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, fd_link(pipefd[0], ""), &st, 0), 0);
	CHECK(S_ISFIFO(st.st_mode));
	EXPECT(S1(SYS_close, pipefd[0]), 0);
	EXPECT(S1(SYS_close, pipefd[1]), 0);
	return CONF_PASS;
}

/*
 * What a bind mount shows ends at its root (Linux path_connected()): a
 * directory that was moved out of there has no ".." for who holds it through
 * the mount, or a container could climb to what is above.
 */
int ns_dotdot_stays_in_bind(void)
{
	long below;
	long home;
	long dir;
	long fd;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "a", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "a/b", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "a/b/c", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "a/b/c/d", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "m", 0755), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "a/secret", O_CREAT | O_RDWR, 0644));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S5(SYS_mount, "a/b", "m", 0, CONF_MS_BIND, 0), 0);
	OK(dir, S4(SYS_openat, AT_FDCWD, "m/c", O_RDONLY | O_DIRECTORY, 0));
	OK(below, S4(SYS_openat, AT_FDCWD, "m/c/d", O_RDONLY | O_DIRECTORY, 0));
	EXPECT_ERR(S4(SYS_openat, dir, "../secret", O_RDONLY, 0), ENOENT);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "a/b/c", AT_FDCWD, "a/c"), 0);
	EXPECT_ERR(S4(SYS_openat, dir, "../secret", O_RDONLY, 0), ENOENT);
	EXPECT_ERR(S4(SYS_openat, dir, "..", O_RDONLY, 0), ENOENT);
	EXPECT_ERR(S4(SYS_openat, below, "../../secret", O_RDONLY, 0), ENOENT);
	OK(home, S4(SYS_openat, AT_FDCWD, ".", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(S1(SYS_fchdir, dir), 0);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "../secret", O_RDONLY, 0), ENOENT);
	EXPECT(S1(SYS_fchdir, home), 0);
	EXPECT(S1(SYS_close, home), 0);
	/* Through the mount of the whole filesystem it goes on up. */
	OK(fd, S4(SYS_openat, AT_FDCWD, "a/c/../secret", O_RDONLY, 0));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "a/c", AT_FDCWD, "a/b/c"), 0);
	OK(fd, S4(SYS_openat, dir, "..", O_RDONLY, 0));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_close, below), 0);
	EXPECT(S1(SYS_close, dir), 0);
	EXPECT(S2(SYS_umount2, "m", 0), 0);
	return CONF_PASS;
}

/* ".." goes up the tree, not the name: at a root, in a bind, out of a mount. */
int fs_dotdot_walks_the_tree(void)
{
	struct stat st;
	struct stat a;
	struct stat p;
	struct stat root;
	long dir;
	long pid;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "p", "tmpfs", 0, 0), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/a", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/a/s", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/z", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/z/b", 0755), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "p", &p, 0), 0);
	OK(dir, S4(SYS_openat, AT_FDCWD, "p/a/s", O_PATH, 0));
	/* Moved while open: ".." is where it is now. */
	EXPECT(S4(SYS_renameat, AT_FDCWD, "p/a/s", AT_FDCWD, "p/s"), 0);
	EXPECT(S4(SYS_newfstatat, dir, "..", &st, 0), 0);
	EXPECT(st.st_ino, p.st_ino);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "p/s", AT_FDCWD, "p/a/s"), 0);
	EXPECT(S1(SYS_close, dir), 0);

	/* The root of a bind has its mountpoint's parent above it. */
	EXPECT(S5(SYS_mount, "p/a", "p/z/b", 0, CONF_MS_BIND, 0), 0);
	OK(dir, S4(SYS_openat, AT_FDCWD, "p/z/b", O_PATH, 0));
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "p/z", &a, 0), 0);
	EXPECT(S4(SYS_newfstatat, dir, "..", &st, 0), 0);
	EXPECT(st.st_ino, a.st_ino);
	EXPECT(S4(SYS_newfstatat, dir, "s/../..", &st, 0), 0);
	EXPECT(st.st_ino, a.st_ino);
	EXPECT(S1(SYS_close, dir), 0);
	EXPECT(S2(SYS_umount2, "p/z/b", 0), 0);

	/* The root of the task is its own parent; so is that of the tree. */
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/", &root, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/../..", &st, 0), 0);
	EXPECT(st.st_ino, root.st_ino);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S1(SYS_chroot, "p/z") != 0 || S1(SYS_chdir, "/b") != 0)
			rt_exit(82);
		if (S4(SYS_newfstatat, AT_FDCWD, "../../..", &st, 0) != 0 ||
		    st.st_ino != a.st_ino)
			rt_exit(83);
		rt_exit(ns_exists("/a") ? 84 : CHILD_OK);
	}
	EXPECT(ns_exit_code(pid), CHILD_OK);
	EXPECT(S2(SYS_umount2, "p", 0), 0);
	return CONF_PASS;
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

static long ns_tmpfs(const char *dir)
{
	return S5(SYS_mount, "none", dir, "tmpfs", 0, 0);
}

static long ns_make(const char *dir, unsigned long type)
{
	return S5(SYS_mount, 0, dir, 0, type, 0);
}

static long ns_bind(const char *src, const char *dst, unsigned long flags)
{
	return S5(SYS_mount, src, dst, 0, CONF_MS_BIND | flags, 0);
}

/*
 * In a copy of the parent's mount namespace, where "p" is a peer of the
 * parent's (or with @slave its slave): the parent's mount and umount at
 * "p/sub" reach it, and its own at "p/csub" reach the parent unless @slave.
 */
static int propagate_child(int up, int down, int slave)
{
	if (S1(SYS_unshare, CONF_CLONE_NEWNS) != 0)
		return 40;
	if (slave && ns_make("p", CONF_MS_SLAVE) != 0)
		return 41;
	ns_post(up);
	if (!ns_wait(down) || !ns_exists("p/sub/f"))
		return 42;
	ns_post(up);
	if (!ns_wait(down) || ns_exists("p/sub/f"))
		return 43;
	if (ns_tmpfs("p/csub") != 0 || ns_touch("p/csub/g") != 0)
		return 44;
	ns_post(up);
	if (!ns_wait(down) || S2(SYS_umount2, "p/csub", 0) != 0)
		return 45;
	ns_post(up);
	return ns_wait(down) ? CHILD_OK : 46;
}

/*
 * Mount events between the shared "p" and a peer (or slave) in a child. The
 * parent posts only to a child that is still waiting.
 */
static int propagate_with_child(int slave)
{
	int up[2];
	int down[2];
	long pid;
	int alive;
	int ok;

	if (S2(SYS_pipe2, up, 0) != 0 || S2(SYS_pipe2, down, 0) != 0)
		return 0;
	pid = rt_fork();
	if (pid == 0)
		rt_exit(propagate_child(up[1], down[0], slave));
	ns_parent_ends(up, down);
	alive = ns_wait(up[0]);
	ok = alive && ns_tmpfs("p/sub") == 0 && ns_touch("p/sub/f") == 0;
	if (alive)
		ns_post(down[1]);
	alive = alive && ns_wait(up[0]);
	ok = ok && alive && S2(SYS_umount2, "p/sub", 0) == 0;
	if (alive)
		ns_post(down[1]);
	alive = alive && ns_wait(up[0]);
	ok = ok && alive && ns_exists("p/csub/g") == !slave;
	if (alive)
		ns_post(down[1]);
	alive = alive && ns_wait(up[0]);
	ok = ok && alive && !ns_exists("p/csub/g");
	if (alive)
		ns_post(down[1]);
	ns_close_pipes(up, down);
	return ns_exit_code(pid) == CHILD_OK && ok;
}

/*
 * Mount propagation (Linux propagate_mnt(), propagate_umount()): events
 * between peers and to slaves, in other namespaces and through bind
 * mounts; MS_UNBINDABLE mounts are not bound, nor copied by MS_REC.
 */
int ns_mnt_propagate(void)
{
	static const char *const dirs[] = { "p", "q", "r", "u", "v" };
	size_t i;

	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		EXPECT(S3(SYS_mkdirat, AT_FDCWD, dirs[i], 0755), 0);
	EXPECT(S1(SYS_unshare, CONF_CLONE_NEWNS), 0);
	EXPECT(ns_make("/", CONF_MS_REC | CONF_MS_PRIVATE), 0);
	EXPECT(ns_tmpfs("p"), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/sub", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "p/csub", 0755), 0);
	EXPECT(ns_make("p", CONF_MS_SHARED), 0);
	CHECK(propagate_with_child(0));
	CHECK(propagate_with_child(1));

	/* A bind of a shared mount is its peer, in the same namespace too. */
	EXPECT(ns_bind("p", "q", 0), 0);
	EXPECT(ns_tmpfs("p/sub"), 0);
	EXPECT(ns_touch("p/sub/h"), 0);
	CHECK(ns_exists("q/sub/h"));
	EXPECT(S2(SYS_umount2, "q/sub", 0), 0);
	CHECK(!ns_exists("p/sub/h"));
	EXPECT(S2(SYS_umount2, "q", 0), 0);

	/* An unbindable mount is not bound, whatever directory of it. */
	EXPECT(ns_make("p", CONF_MS_UNBINDABLE), 0);
	EXPECT_ERR(ns_bind("p", "r", 0), EINVAL);
	EXPECT_ERR(ns_bind("p/sub", "r", CONF_MS_REC), EINVAL);
	EXPECT(S2(SYS_umount2, "p", 0), 0);

	/* MS_REC binds the mounts below, but the unbindable ones. */
	EXPECT(ns_tmpfs("u"), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "u/in", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "u/b", 0755), 0);
	EXPECT(ns_tmpfs("u/in"), 0);
	EXPECT(ns_touch("u/in/x"), 0);
	EXPECT(ns_tmpfs("u/b"), 0);
	EXPECT(ns_touch("u/b/y"), 0);
	EXPECT(ns_make("u/in", CONF_MS_UNBINDABLE), 0);
	EXPECT(ns_bind("u", "v", CONF_MS_REC), 0);
	CHECK(ns_exists("v/b/y"));
	CHECK(ns_exists("v/in"));
	CHECK(!ns_exists("v/in/x"));
	EXPECT(ns_bind("u", "r", 0), 0);
	CHECK(ns_exists("r/b"));
	CHECK(!ns_exists("r/b/y"));
	EXPECT(S2(SYS_umount2, "r", 0), 0);
	EXPECT(S2(SYS_umount2, "v/b", 0), 0);
	EXPECT(S2(SYS_umount2, "v", 0), 0);
	EXPECT(S2(SYS_umount2, "u/b", 0), 0);
	EXPECT(S2(SYS_umount2, "u/in", 0), 0);
	EXPECT(S2(SYS_umount2, "u", 0), 0);
	return CONF_PASS;
}

/* The number after @key ("Pid:") in the status file @path, or -1. */
static long ns_status_field(const char *path, const char *key)
{
	char buf[NS_BUF];
	size_t klen = rt_strlen(key);
	const char *at = buf;

	if (ns_read(path, buf, sizeof(buf)) <= 0)
		return -1;
	while (*at && !rt_memeq(at, key, klen))
	{
		while (*at && *at != '\n')
			at++;
		if (*at)
			at++;
	}
	if (!*at)
		return -1;
	at += klen;
	while (*at == '\t' || *at == ' ')
		at++;
	return rt_atol(at);
}

/* /proc/@pid exists. */
static int ns_proc_has(long pid)
{
	char path[48];

	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/");
	rt_catn(path, sizeof(path), pid);
	return ns_exists(path);
}

/* The number the /proc/self link names, or -1. */
static long ns_proc_self(void)
{
	char buf[24];
	long len = S4(SYS_readlinkat, AT_FDCWD, "/proc/self", buf,
		      sizeof(buf) - 1);

	if (len <= 0)
		return -1;
	buf[len] = '\0';
	return rt_atol(buf);
}

static void ns_sleep_forever(void)
{
	struct timespec ts = { .tv_sec = 100, .tv_nsec = 0 };

	for (;;)
		(void)S2(SYS_nanosleep, &ts, 0);
}

/*
 * The init of a new pid namespace (and mount namespace): pid 1 with no
 * parent in it, its child is 2, a /proc mounted here shows their numbers
 * only, and a signal init has no handler for does not reach it.
 */
static int pid_init_child(long outer)
{
	long pid;
	long r;

	if (S0(SYS_getpid) != 1 || S0(SYS_gettid) != 1)
		return 10;
	if (S0(SYS_getppid) != 0)
		return 11;
	if (S2(SYS_kill, outer, 0) != -ESRCH)
		return 12;
	if (S5(SYS_mount, "none", "/", 0, CONF_MS_REC | CONF_MS_PRIVATE, 0) != 0)
		return 13;
	if (S5(SYS_mount, "proc", "/proc", "proc", 0, 0) != 0)
		return 14;
	if (ns_proc_self() != 1 || !ns_proc_has(1) || ns_proc_has(outer))
		return 15;
	if (ns_status_field("/proc/self/status", "Pid:") != 1 ||
	    ns_status_field("/proc/self/status", "PPid:") != 0)
		return 16;
	pid = rt_fork();
	if (pid == 0)
	{
		if (S0(SYS_getpid) != 2 || S0(SYS_getppid) != 1)
			rt_exit(1);
		if (ns_proc_self() != 2 ||
		    ns_status_field("/proc/2/status", "PPid:") != 1)
			rt_exit(2);
		/* init has no SIGTERM handler: it is not killed. */
		rt_exit(S2(SYS_kill, 1, SIGTERM) == 0 ? CHILD_OK : 3);
	}
	if (pid != 2)
		return 17;
	r = ns_exit_code(pid);
	if (r != CHILD_OK)
		return 20 + (r > 0 && r < 10 ? r : 9);
	return CHILD_OK;
}

/* After unshare(CLONE_NEWPID) the caller's first child is pid 1 there. */
static int pid_unshare_child(void)
{
	long self = S0(SYS_getpid);
	long pid;

	if (S1(SYS_unshare, CONF_CLONE_NEWPID) != 0)
		return 40;
	if (S0(SYS_getpid) != self)
		return 41;
	/* Its children go to that namespace already: no second one. */
	if (S1(SYS_unshare, CONF_CLONE_NEWPID) != -EINVAL)
		return 42;
	pid = rt_fork();
	if (pid == 0)
		rt_exit(S0(SYS_getpid) == 1 && S0(SYS_getppid) == 0 ? CHILD_OK : 1);
	if (pid <= 1)
		return 43;
	return ns_exit_code(pid) == CHILD_OK ? CHILD_OK : 44;
}

/* CLONE_NEWPID: numbers of its own, a /proc of its own, and an init. */
int ns_pid(void)
{
	struct timespec wait = { .tv_sec = WAIT_MS / 1000, .tv_nsec = 0 };
	struct pollfd pf;
	char c;
	int up[2];
	long outer = S0(SYS_getpid);
	long pid;

	EXPECT_ERR(ns_clone(CONF_CLONE_NEWPID | CONF_CLONE_THREAD), EINVAL);

	OK(pid, ns_clone(CONF_CLONE_NEWPID | CONF_CLONE_NEWNS));
	if (pid == 0)
		rt_exit(pid_init_child(outer));
	CHECK(pid != 1);
	CHECK(ns_proc_has(pid));
	EXPECT(ns_exit_code(pid), CHILD_OK);

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(pid_unshare_child());
	EXPECT(ns_exit_code(pid), CHILD_OK);

	/* From outside the namespace its init takes SIGKILL. */
	OK(pid, ns_clone(CONF_CLONE_NEWPID));
	if (pid == 0)
		ns_sleep_forever();
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(ns_exit_code(pid), -SIGKILL);

	/*
	 * init leaves a child that never ends on its own: the namespace goes
	 * with init, and the pipe end the child held closes.
	 */
	EXPECT(S2(SYS_pipe2, up, 0), 0);
	OK(pid, ns_clone(CONF_CLONE_NEWPID));
	if (pid == 0)
	{
		S1(SYS_close, up[0]);
		if (rt_fork() == 0)
			ns_sleep_forever();
		rt_exit(CHILD_OK);
	}
	S1(SYS_close, up[1]);
	EXPECT(ns_exit_code(pid), CHILD_OK);
	pf.fd = up[0];
	pf.events = POLLIN;
	pf.revents = 0;
	EXPECT(S5(SYS_ppoll, &pf, 1, &wait, 0, 8), 1);
	EXPECT(S3(SYS_read, up[0], &c, 1), 0);
	S1(SYS_close, up[0]);
	return CONF_PASS;
}

#define PROC_UTS_INIT_INO 4026531838L

/* readlink of @path equals @want. */
static int ns_link_is(const char *path, const char *want)
{
	char buf[64];
	long len = S4(SYS_readlinkat, AT_FDCWD, path, buf, sizeof(buf) - 1);

	if (len <= 0)
		return 0;
	buf[len] = '\0';
	return rt_streq(buf, want);
}

/* /proc/@pid/ns/@kind into @out. */
static char *ns_link_path(char *out, size_t cap, long pid, const char *kind)
{
	out[0] = '\0';
	rt_cat(out, cap, "/proc/");
	rt_catn(out, cap, pid);
	rt_cat(out, cap, "/ns/");
	return rt_cat(out, cap, kind);
}

/*
 * New UTS, mount and pid namespaces with a hostname, a mount and an init
 * for the other side to join; they last until the parent posts @down.
 */
static int setns_owner(int up, int down, const char *abs_m)
{
	char file[220];
	long init;

	if (S1(SYS_unshare, CONF_CLONE_NEWUTS | CONF_CLONE_NEWNS |
				    CONF_CLONE_NEWPID) != 0)
		return 10;
	if (S2(SYS_sethostname, "ns-setns", 8) != 0)
		return 11;
	if (S5(SYS_mount, "none", abs_m, "tmpfs", 0, 0) != 0)
		return 12;
	if (ns_touch(ns_path(file, sizeof(file), abs_m, "f")) != 0)
		return 13;
	init = rt_fork();
	if (init == 0)
		ns_sleep_forever();
	if (init <= 0)
		return 14;
	ns_post(up);
	(void)ns_wait(down);
	(void)S2(SYS_kill, init, SIGKILL);
	return ns_exit_code(init) == -SIGKILL ? CHILD_OK : 15;
}

/* setns(2) into the namespaces of @owner, one kind at a time. */
static int setns_joiner(long owner, const char *abs_m)
{
	char path[64];
	char file[220];
	char cwd[8];
	long self = S0(SYS_getpid);
	long fd;
	long pid;

	fd = S3(SYS_openat, AT_FDCWD,
		   ns_link_path(path, sizeof(path), owner, "uts"), O_RDONLY);
	if (fd < 0)
		return 20;
	if (S2(SYS_setns, fd, CONF_CLONE_NEWNS) != -EINVAL)
		return 21;
	if (S2(SYS_setns, fd, CONF_CLONE_NEWUTS) != 0 || !uts_is("ns-setns"))
		return 22;
	S1(SYS_close, fd);

	fd = S3(SYS_openat, AT_FDCWD,
		   ns_link_path(path, sizeof(path), owner, "mnt"), O_RDONLY);
	if (fd < 0)
		return 30;
	if (S2(SYS_setns, fd, 0) != 0)
		return 31;
	S1(SYS_close, fd);
	if (!ns_exists(ns_path(file, sizeof(file), abs_m, "f")))
		return 32;
	/* The root and the cwd move to the root of the namespace joined. */
	if (S2(SYS_getcwd, cwd, sizeof(cwd)) != 2 || !rt_streq(cwd, "/"))
		return 33;

	fd = S3(SYS_openat, AT_FDCWD,
		     ns_link_path(path, sizeof(path), owner, "pid_for_children"),
		     O_RDONLY);
	if (fd < 0)
		return 40;
	if (S2(SYS_setns, fd, CONF_CLONE_NEWPID) != 0)
		return 41;
	S1(SYS_close, fd);
	if (S0(SYS_getpid) != self)
		return 42;
	/* The owner's first child is 1 there: the next one is 2. */
	pid = rt_fork();
	if (pid == 0)
		rt_exit(S0(SYS_getpid) == 2 && S0(SYS_getppid) == 0 ? CHILD_OK : 1);
	if (pid <= 0)
		return 43;
	return ns_exit_code(pid) == CHILD_OK ? CHILD_OK : 44;
}

/* /proc/<pid>/ns links and setns(2). */
int ns_setns(void)
{
	char cwd[160];
	char abs_m[200];
	struct stat st;
	int up[2];
	int down[2];
	long owner;
	long fd;
	long pid;

	CHECK(ns_link_is("/proc/self/ns/uts", "uts:[4026531838]"));
	CHECK(ns_link_is("/proc/self/ns/pid", "pid:[4026531836]"));
	CHECK(ns_link_is("/proc/self/ns/pid_for_children", "pid:[4026531836]"));
	CHECK(ns_link_is("/proc/self/ns/mnt", "mnt:[4026531840]"));
	OK(fd, S3(SYS_openat, AT_FDCWD, "/proc/self/ns/uts", O_RDONLY));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT((long)st.st_ino, PROC_UTS_INIT_INO);
	EXPECT_ERR(S2(SYS_setns, fd, CONF_CLONE_NEWPID), EINVAL);
	EXPECT_ERR(S2(SYS_setns, -1, 0), EBADF);
	EXPECT_ERR(S2(SYS_setns, 0, 0), EINVAL);

	/* Without CAP_SYS_ADMIN nothing is joined. */
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresuid, CHILD_UID, CHILD_UID, CHILD_UID) != 0)
			rt_exit(20);
		rt_exit(S2(SYS_setns, fd, 0) == -EPERM ? CHILD_OK : 21);
	}
	EXPECT(ns_exit_code(pid), CHILD_OK);
	S1(SYS_close, fd);

	OK(pid, S2(SYS_getcwd, cwd, sizeof(cwd)));
	ns_path(abs_m, sizeof(abs_m), cwd, "m");
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "m", 0755), 0);
	EXPECT(S2(SYS_pipe2, up, 0), 0);
	EXPECT(S2(SYS_pipe2, down, 0), 0);
	OK(owner, rt_fork());
	if (owner == 0)
		rt_exit(setns_owner(up[1], down[0], abs_m));
	ns_parent_ends(up, down);
	if (!ns_wait(up[0]))
		EXPECT(ns_exit_code(owner), CHILD_OK);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(setns_joiner(owner, abs_m));
	EXPECT(ns_exit_code(pid), CHILD_OK);
	CHECK(!ns_exists("m/f"));
	ns_post(down[1]);
	EXPECT(ns_exit_code(owner), CHILD_OK);
	ns_close_pipes(up, down);
	return CONF_PASS;
}

/* The queue, set and segment of NS_IPC_KEY in the caller's namespace: 0 or -errno. */
static long ipc_lookup(long ids[3])
{
	ids[0] = S2(SYS_msgget, NS_IPC_KEY, 0);
	ids[1] = S3(SYS_semget, NS_IPC_KEY, 0, 0);
	ids[2] = S3(SYS_shmget, NS_IPC_KEY, 0, 0);
	if (ids[0] < 0)
		return ids[0];
	if (ids[1] < 0)
		return ids[1];
	return ids[2] < 0 ? ids[2] : 0;
}

static long ipc_create(long ids[3])
{
	ids[0] = S2(SYS_msgget, NS_IPC_KEY, IPC_CREAT | IPC_EXCL | 0600);
	ids[1] = S3(SYS_semget, NS_IPC_KEY, 1, IPC_CREAT | IPC_EXCL | 0600);
	ids[2] = S3(SYS_shmget, NS_IPC_KEY, 4096, IPC_CREAT | IPC_EXCL | 0600);
	if (ids[0] < 0)
		return ids[0];
	if (ids[1] < 0)
		return ids[1];
	return ids[2] < 0 ? ids[2] : 0;
}

static void ipc_remove_all(const long ids[3])
{
	(void)S3(SYS_msgctl, ids[0], IPC_RMID, 0);
	(void)S4(SYS_semctl, ids[1], 0, IPC_RMID, 0);
	(void)S3(SYS_shmctl, ids[2], IPC_RMID, 0);
}

/* None of NS_IPC_KEY in this namespace. */
static int ipc_none(void)
{
	long ids[3];

	return S2(SYS_msgget, NS_IPC_KEY, 0) == -ENOENT &&
	       S3(SYS_semget, NS_IPC_KEY, 0, 0) == -ENOENT &&
	       S3(SYS_shmget, NS_IPC_KEY, 0, 0) == -ENOENT &&
	       ipc_lookup(ids) == -ENOENT;
}

static long ipc_sem_val(long id)
{
	return S4(SYS_semctl, id, 0, GETVAL, 0);
}

/*
 * In a new IPC namespace: none of the parent's objects, its own of the same
 * key, an attach that outlives the namespace's last task, and setns(2) back
 * to the parent's namespace through @fd.
 */
static int ipc_child(const long outer[3], long fd)
{
	struct sembuf up = { 0, 1, SEM_UNDO };
	long ids[3];
	char *at;

	/* The undo list stays with the namespace left (CLONE_SYSVSEM). */
	if (S3(SYS_semop, outer[1], &up, 1) != 0 || ipc_sem_val(outer[1]) != 1)
		return 10;
	if (S1(SYS_unshare, CONF_CLONE_NEWIPC) != 0)
		return 11;
	if (ns_link_is("/proc/self/ns/ipc", "ipc:[4026531839]"))
		return 12;
	if (!ipc_none())
		return 13;
	if (ipc_create(ids) != 0)
		return 14;
	at = (char *)S3(SYS_shmat, ids[2], 0, 0);
	if ((long)at < 0)
		return 15;
	at[0] = 'n';
	if (S2(SYS_setns, fd, CONF_CLONE_NEWIPC) != 0)
		return 16;
	if (!ns_link_is("/proc/self/ns/ipc", "ipc:[4026531839]"))
		return 17;
	if (ipc_lookup(ids) != 0 || ids[0] != outer[0] || ids[1] != outer[1] ||
	    ids[2] != outer[2])
		return 18;
	/* The attach keeps the segment of the namespace no task is in. */
	if (at[0] != 'n' || S1(SYS_shmdt, at) != 0)
		return 19;
	return CHILD_OK;
}

/* CLONE_NEWIPC: System V objects of each namespace, and the ipc ns link. */
int ns_ipc(void)
{
	struct stat st;
	long outer[3];
	long ids[3];
	long fd;
	long pid;

	CHECK(ns_link_is("/proc/self/ns/ipc", "ipc:[4026531839]"));
	OK(fd, S3(SYS_openat, AT_FDCWD, "/proc/self/ns/ipc", O_RDONLY));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT((long)st.st_ino, PROC_IPC_INIT_INO);
	EXPECT_ERR(ns_clone(CONF_CLONE_NEWIPC | CONF_CLONE_SYSVSEM), EINVAL);
	(void)ipc_lookup(ids);
	ipc_remove_all(ids);
	EXPECT(ipc_create(outer), 0);

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(ipc_child(outer, fd));
	EXPECT(ns_exit_code(pid), CHILD_OK);
	EXPECT(ipc_sem_val(outer[1]), 0);
	EXPECT(ipc_lookup(ids), 0);
	EXPECT(ids[0], outer[0]);
	EXPECT(ids[1], outer[1]);
	EXPECT(ids[2], outer[2]);

	OK(pid, ns_clone(CONF_CLONE_NEWIPC));
	if (pid == 0)
		rt_exit(ipc_none() ? CHILD_OK : 1);
	EXPECT(ns_exit_code(pid), CHILD_OK);
	OK(pid, ns_clone3(CONF_CLONE_NEWIPC));
	if (pid == 0)
		rt_exit(ipc_none() && ipc_create(ids) == 0 ? CHILD_OK : 1);
	EXPECT(ns_exit_code(pid), CHILD_OK);

	ipc_remove_all(outer);
	S1(SYS_close, fd);
	return CONF_PASS;
}

static void ns_sig_handler(int sig)
{
	(void)sig;
}

/* The next @sig, blocked, into @info: 0 or -1. */
static long ns_sigwait(int sig, siginfo_t *info)
{
	unsigned long set = SIGBIT(sig);
	struct timespec ts = { .tv_sec = WAIT_MS / 1000, .tv_nsec = 0 };

	return S4(SYS_rt_sigtimedwait, &set, info, &ts, sizeof(set)) == sig ?
		       0 : -1;
}

/*
 * The init of a new pid namespace: what the parent sends names no sender,
 * its own child's kill(2) and SIGCHLD name it 2.
 */
static int siginfo_init(int up)
{
	unsigned long set = SIGBIT(NS_SIGRT) | SIGBIT(SIGCHLD);
	siginfo_t info;
	long pid;

	/* An init takes only the signals it has a handler for. */
	if (rt_sigaction(NS_SIGRT, ns_sig_handler, 0, 0) != 0)
		return 10;
	if (S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, sizeof(set)) != 0)
		return 11;
	ns_post(up);
	if (ns_sigwait(NS_SIGRT, &info) != 0 || info.si_code != SI_USER ||
	    info.si_pid != 0 || info.si_uid != 0)
		return 12;
	if (ns_sigwait(NS_SIGRT, &info) != 0 || info.si_code != SI_QUEUE ||
	    info.si_pid != 0)
		return 13;
	pid = rt_fork();
	if (pid == 0)
		rt_exit(S2(SYS_kill, 1, NS_SIGRT) == 0 ? 0 : 1);
	if (ns_sigwait(NS_SIGRT, &info) != 0 || info.si_code != SI_USER ||
	    info.si_pid != 2)
		return 14;
	if (ns_sigwait(SIGCHLD, &info) != 0 || info.si_pid != 2)
		return 15;
	return ns_exit_code(pid) == 0 ? CHILD_OK : 16;
}

/*
 * si_pid as the receiver's pid namespace sees the sender (Linux
 * send_signal_locked(), __task_pid_nr_ns()): 0 from outside it.
 */
int ns_siginfo(void)
{
	unsigned long set = SIGBIT(SIGCHLD);
	siginfo_t info;
	int up[2];
	long pid;

	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, sizeof(set)), 0);
	EXPECT(S2(SYS_pipe2, up, 0), 0);
	OK(pid, ns_clone(CONF_CLONE_NEWPID));
	if (pid == 0)
	{
		S1(SYS_close, up[0]);
		rt_exit(siginfo_init(up[1]));
	}
	S1(SYS_close, up[1]);
	if (!ns_wait(up[0]))
		EXPECT(ns_exit_code(pid), CHILD_OK);
	S1(SYS_close, up[0]);
	EXPECT(S2(SYS_kill, pid, NS_SIGRT), 0);
	rt_fill(&info, 0, sizeof(info));
	info.si_signo = NS_SIGRT;
	info.si_code = SI_QUEUE;
	info.si_pid = 4242;
	EXPECT(S3(SYS_rt_sigqueueinfo, pid, NS_SIGRT, &info), 0);
	/* The init's exit, by the number this namespace gives it. */
	EXPECT(ns_sigwait(SIGCHLD, &info), 0);
	EXPECT((long)info.si_pid, pid);
	EXPECT(ns_exit_code(pid), CHILD_OK);
	EXPECT(S4(SYS_rt_sigprocmask, SIG_UNBLOCK, &set, 0, sizeof(set)), 0);
	return CONF_PASS;
}

/*
 * The init of new pid and mount namespaces: the /proc it starts with is
 * its parent's and shows that namespace's numbers; the one it mounts shows
 * its own, also to a task of the parent's namespace that joins its mounts.
 */
static int procns_init(int up, int down, long parent)
{
	long outer = ns_proc_self();

	if (outer <= 1 ||
	    ns_status_field("/proc/self/status", "Pid:") != outer)
		return 10;
	if (S5(SYS_mount, "none", "/", 0, CONF_MS_REC | CONF_MS_PRIVATE, 0) != 0)
		return 11;
	if (S5(SYS_mount, "proc", "/proc", "proc", 0, 0) != 0)
		return 12;
	if (ns_proc_self() != 1 || ns_proc_has(parent) || ns_proc_has(outer))
		return 13;
	ns_post(up);
	return ns_wait(down) ? CHILD_OK : 14;
}

/* In the mount namespace of @init: its /proc, where the caller has no number. */
static int procns_joiner(long init)
{
	char path[64];
	char buf[24];
	long fd;

	fd = S3(SYS_openat, AT_FDCWD, ns_link_path(path, sizeof(path), init, "mnt"),
		O_RDONLY);
	if (fd < 0 || S2(SYS_setns, fd, CONF_CLONE_NEWNS) != 0)
		return 20;
	S1(SYS_close, fd);
	if (S4(SYS_readlinkat, AT_FDCWD, "/proc/self", buf, sizeof(buf)) !=
	    -ENOENT)
		return 21;
	if (ns_status_field("/proc/1/status", "Pid:") != 1 ||
	    ns_status_field("/proc/1/status", "PPid:") != 0)
		return 22;
	return ns_proc_has(S0(SYS_getpid)) ? 23 : CHILD_OK;
}

/* /proc shows the pid namespace of the task that mounted it (Linux proc_pid_ns()). */
int ns_proc_mounter(void)
{
	long self = S0(SYS_getpid);
	int up[2];
	int down[2];
	long init;
	long pid;

	EXPECT(S2(SYS_pipe2, up, 0), 0);
	EXPECT(S2(SYS_pipe2, down, 0), 0);
	OK(init, ns_clone(CONF_CLONE_NEWPID | CONF_CLONE_NEWNS));
	if (init == 0)
		rt_exit(procns_init(up[1], down[0], self));
	ns_parent_ends(up, down);
	if (!ns_wait(up[0]))
		EXPECT(ns_exit_code(init), CHILD_OK);
	/* This namespace's /proc is still this namespace's. */
	CHECK(ns_proc_self() == self);
	CHECK(ns_proc_has(init));
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(procns_joiner(init));
	EXPECT(ns_exit_code(pid), CHILD_OK);
	ns_post(down[1]);
	EXPECT(ns_exit_code(init), CHILD_OK);
	ns_close_pipes(up, down);
	return CONF_PASS;
}

/*
 * The init of a new pid namespace whose parent is a subreaper: an orphan
 * of the namespace is the init's (1 in it), which reaps it.
 */
static int subreaper_init(void)
{
	int ready[2];
	long middle;
	long orphan = 0;

	if (S2(SYS_pipe2, ready, 0) != 0)
		return 10;
	middle = rt_fork();
	if (middle == 0)
	{
		long pid = rt_fork();

		if (pid == 0)
		{
			long t0 = rt_now_ms();

			/* Its parent goes: the init of the namespace adopts it. */
			while (S0(SYS_getppid) == 2 && rt_now_ms() - t0 < WAIT_MS)
				rt_sleep_ms(1);
			rt_exit(S0(SYS_getppid) == 1 ? CHILD_OK : 1);
		}
		(void)S3(SYS_write, ready[1], &pid, sizeof(pid));
		rt_exit(0);
	}
	S1(SYS_close, ready[1]);
	if (middle != 2 || S3(SYS_read, ready[0], &orphan, sizeof(orphan)) !=
				   sizeof(orphan))
		return 11;
	S1(SYS_close, ready[0]);
	if (ns_exit_code(middle) != 0)
		return 12;
	return ns_exit_code(orphan) == CHILD_OK ? CHILD_OK : 13;
}

/* A subreaper adopts no orphan of a pid namespace below its own (find_new_reaper()). */
int ns_subreaper(void)
{
	long pid;

	EXPECT(S5(SYS_prctl, CONF_PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0), 0);
	OK(pid, ns_clone(CONF_CLONE_NEWPID));
	if (pid == 0)
		rt_exit(subreaper_init());
	EXPECT(ns_exit_code(pid), CHILD_OK);
	EXPECT(S5(SYS_prctl, CONF_PR_SET_CHILD_SUBREAPER, 0, 0, 0, 0), 0);
	return CONF_PASS;
}

/* stat(2), statx(2) and lstat(2) of the ns link @path agree with fstat(2) of its file. */
static int ns_stat_agrees(const char *path)
{
	unsigned char sx[256];
	unsigned long long ino;
	unsigned int dev[2];
	struct stat via_fd;
	struct stat st;
	long fd = S3(SYS_openat, AT_FDCWD, path, O_RDONLY);
	int ok;

	if (fd < 0)
		return 0;
	ok = S2(SYS_fstat, fd, &via_fd) == 0;
	S1(SYS_close, fd);
	ok = ok && S4(SYS_newfstatat, AT_FDCWD, path, &st, 0) == 0 &&
	     st.st_ino == via_fd.st_ino && st.st_dev == via_fd.st_dev &&
	     S_ISREG(st.st_mode);
	ok = ok && S5(SYS_statx, AT_FDCWD, path, 0, 0x7ffU, sx) == 0;
	rt_copy(&ino, sx + STATX_INO_OFF, sizeof(ino));
	rt_copy(dev, sx + STATX_DEV_OFF, sizeof(dev));
	ok = ok && ino == via_fd.st_ino && dev[1] == (via_fd.st_dev & 0xff);
	/* The link itself stays a link. */
	return ok && S4(SYS_newfstatat, AT_FDCWD, path, &st,
			AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode);
}

/* stat -L of a /proc/<pid>/ns link is the nsfs inode fstat(2) shows. */
int ns_stat_link(void)
{
	long pid;

	CHECK(ns_stat_agrees("/proc/self/ns/uts"));
	CHECK(ns_stat_agrees("/proc/self/ns/ipc"));
	CHECK(ns_stat_agrees("/proc/self/ns/pid_for_children"));
	OK(pid, ns_clone(CONF_CLONE_NEWUTS | CONF_CLONE_NEWNS));
	if (pid == 0)
		rt_exit(ns_stat_agrees("/proc/self/ns/uts") &&
				ns_stat_agrees("/proc/self/ns/mnt") ?
			CHILD_OK : 1);
	EXPECT(ns_exit_code(pid), CHILD_OK);
	return CONF_PASS;
}

/* The next NS_SIGRT has @code and names @pid. */
static int ns_sigrt_from(int code, long pid)
{
	siginfo_t info;

	return ns_sigwait(NS_SIGRT, &info) == 0 && info.si_code == code &&
	       (long)info.si_pid == pid;
}

/*
 * The init of a new pid namespace in the process group of its parent, all
 * of them blocking NS_SIGRT: its and its child's kill(0) name them 1 and
 * 2, its parent's, from a namespace it does not see, 0.
 */
static int ancestor_init(int up, int down)
{
	long pid;

	if (S2(SYS_kill, 0, NS_SIGRT) != 0)
		return 10;
	pid = rt_fork();
	if (pid == 0)
		rt_exit(S2(SYS_kill, 0, NS_SIGRT) == 0 ? 0 : 1);
	if (ns_exit_code(pid) != 0)
		return 11;
	ns_post(up);
	if (!ns_wait(down))
		return 12;
	if (!ns_sigrt_from(SI_USER, 1) || !ns_sigrt_from(SI_USER, 2))
		return 13;
	return ns_sigrt_from(SI_USER, 0) ? CHILD_OK : 14;
}

/* A process group leader with the init of a new pid namespace in its group. */
static int ancestor_leader(void)
{
	unsigned long set = SIGBIT(NS_SIGRT);
	long self = S0(SYS_getpid);
	int up[2];
	int down[2];
	long init;

	if (S2(SYS_setpgid, 0, 0) != 0 ||
	    S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, sizeof(set)) != 0 ||
	    S2(SYS_pipe2, up, 0) != 0 || S2(SYS_pipe2, down, 0) != 0)
		return 20;
	init = ns_clone(CONF_CLONE_NEWPID);
	if (init == 0)
		rt_exit(ancestor_init(up[1], down[0]));
	ns_parent_ends(up, down);
	if (init < 0 || !ns_wait(up[0]))
		return 21;
	/* Not the number this namespace gives them: their own. */
	if (!ns_sigrt_from(SI_USER, 1) || !ns_sigrt_from(SI_USER, 2))
		return 22;
	if (S2(SYS_kill, 0, NS_SIGRT) != 0 || !ns_sigrt_from(SI_USER, self))
		return 23;
	ns_post(down[1]);
	return ns_exit_code(init) == CHILD_OK ? CHILD_OK : 24;
}

/*
 * A signal from a descendant pid namespace keeps the sender's number in
 * its own namespace (Linux prepare_kill_siginfo(), task_tgid_vnr()):
 * send_signal_locked() zeroes si_pid only for a sender the receiver does
 * not see, and translates nothing. kill(0) reaches every member of the
 * group, seen or not (Linux __kill_pgrp_info()).
 */
int ns_siginfo_ancestor(void)
{
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(ancestor_leader());
	EXPECT(ns_exit_code(pid), CHILD_OK);
	return CONF_PASS;
}

#define FUTEX_OWNER_DIED_	0x40000000U
#define ROBUST_HEAD_BYTES	24
#define ROBUST_FUTEX_OFF	8

/* One lock in shared memory and the robust list of who has it. */
struct robust_page
{
	void *next;		/* struct robust_list_head */
	long futex_offset;
	void *pending;
	void *node;		/* struct robust_list, and its lock */
	unsigned int lock;
};

/* This task has the lock of @page. */
static long robust_lock(struct robust_page *page)
{
	page->next = &page->node;
	page->node = &page->next;
	page->futex_offset = ROBUST_FUTEX_OFF;
	page->pending = 0;
	page->lock = (unsigned int)S0(SYS_gettid);
	return S2(SYS_set_robust_list, page, ROBUST_HEAD_BYTES);
}

static struct robust_page *robust_page(void)
{
	return (struct robust_page *)S6(SYS_mmap, 0, 4096, 3,
					MAP_SHARED | MAP_ANONYMOUS, -1, 0);
}

/* The robust locks are of the task that took them: a child starts with none. */
int futex_robust_fork(void)
{
	struct robust_page *page = robust_page();
	void *head = 0;
	unsigned long len;
	long pid;

	CHECK((long)page > 0);
	EXPECT(robust_lock(page), 0);
	OK(pid, ns_clone(0));
	if (pid == 0)
	{
		S3(SYS_get_robust_list, 0, &head, &len);
		rt_exit(head != 0);
	}
	EXPECT(ns_exit_code(pid), 0);
	EXPECT(S2(SYS_set_robust_list, 0, ROBUST_HEAD_BYTES), 0);
	EXPECT(S2(SYS_munmap, page, 4096), 0);
	return CONF_PASS;
}

/* A lock has the TID its owner sees, that of its PID namespace. */
int futex_robust_pid_namespace(void)
{
	struct robust_page *page = robust_page();
	long pid;

	CHECK((long)page > 0);
	OK(pid, ns_clone(CONF_CLONE_NEWPID));
	if (pid == 0)
		rt_exit(robust_lock(page) != 0);
	EXPECT(ns_exit_code(pid), 0);
	EXPECT(page->lock, FUTEX_OWNER_DIED_);
	EXPECT(S2(SYS_munmap, page, 4096), 0);
	return CONF_PASS;
}

/* execve(2) lets go of them like an exit: the list is in the old memory. */
int futex_robust_exec(void)
{
	char *argv[] = { (char *)conf_self, (char *)"--probe",
			 (char *)"none", 0 };
	struct robust_page *page = robust_page();
	long pid;

	CHECK((long)page > 0);
	OK(pid, ns_clone(0));
	if (pid == 0)
	{
		robust_lock(page);
		S3(SYS_execve, conf_self, argv, 0);
		rt_exit(0);
	}
	(void)ns_exit_code(pid);
	EXPECT(page->lock, FUTEX_OWNER_DIED_);
	EXPECT(S2(SYS_munmap, page, 4096), 0);
	return CONF_PASS;
}
