/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_cgroup.c
 * Description: The cgroup v2 filesystem (Linux Documentation/admin-guide/
 *              cgroup-v2.rst): mounting it, making and removing groups,
 *              moving processes, what fork inherits, cgroup.events and
 *              /proc/<pid>/cgroup.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"
#include <poll.h>
#include <sys/inotify.h>

#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>

#define CG "/sys/fs/cgroup"
#define CGROUP2_SUPER_MAGIC_ 0x63677270L
#define CG_WAIT_MS 5000L

static char g_cg[4096];

/* The hierarchy on /sys/fs/cgroup; mounting it again there changes nothing. */
static long cg_mount(void)
{
	return S5(SYS_mount, "cgroup2", CG, "cgroup2", 0, 0);
}

/* The whole of a small file into g_cg; its length or -errno. */
static long cg_read(const char *path)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	long len = 0;

	if (fd < 0)
		return fd;
	for (;;)
	{
		long n = S3(SYS_read, fd, g_cg + len, (long)sizeof(g_cg) - 1 - len);

		if (n <= 0)
			break;
		len += n;
	}
	(void)S1(SYS_close, fd);
	g_cg[len] = '\0';
	return len;
}

/* As `echo text > path`: what write(2) returned, or the open's -errno. */
static long cg_write(const char *path, const char *text)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_WRONLY | O_TRUNC, 0);
	long ret;

	if (fd < 0)
		return fd;
	ret = S3(SYS_write, fd, text, (long)rt_strlen(text));
	(void)S1(SYS_close, fd);
	return ret;
}

/* A pid into a cgroup file: 0 when all of it was taken, else -errno. */
static long cg_write_pid(const char *path, long pid)
{
	char num[24] = "";
	long ret;

	rt_catn(num, sizeof(num), pid);
	ret = cg_write(path, num);
	return ret == (long)rt_strlen(num) ? 0 : ret;
}

static int cg_is(const char *path, const char *want)
{
	return cg_read(path) == (long)rt_strlen(want) && rt_streq(g_cg, want);
}

static long cg_stat(const char *path, struct stat *st)
{
	return S4(SYS_newfstatat, AT_FDCWD, path, st, 0);
}

/*
 * cgroup2 mounts on /sys/fs/cgroup, a directory sysfs has; statfs says
 * CGROUP2_SUPER_MAGIC and /proc/filesystems lists it as nodev. The root
 * has no cgroup.type, cgroup.events or limits (CFTYPE_NOT_ON_ROOT).
 */
int cgroup_mount_root(void)
{
	struct statfs sfs;
	struct stat st;

	EXPECT(cg_stat(CG, &st), 0);
	CHECK(S_ISDIR(st.st_mode));
	EXPECT(cg_mount(), 0);
	EXPECT(S2(SYS_statfs, CG, &sfs), 0);
	EXPECT((long)sfs.f_type, CGROUP2_SUPER_MAGIC_);
	CHECK(cg_read("/proc/filesystems") > 0);
	CHECK(rt_memeq(g_cg, "nodev", 5));
	{
		const char *p = g_cg;
		int seen = 0;

		for (; *p; p++)
		{
			if (rt_memeq(p, "nodev\tcgroup2\n", 14))
				seen = 1;
		}
		CHECK(seen);
	}
	EXPECT(cg_stat(CG "/cgroup.procs", &st), 0);
	CHECK(S_ISREG(st.st_mode));
	EXPECT(cg_stat(CG "/cgroup.threads", &st), 0);
	EXPECT(cg_stat(CG "/cgroup.subtree_control", &st), 0);
	EXPECT(cg_stat(CG "/cgroup.stat", &st), 0);
	CHECK(cg_is(CG "/cgroup.controllers", "\n"));
	EXPECT_ERR(cg_stat(CG "/cgroup.type", &st), ENOENT);
	EXPECT_ERR(cg_stat(CG "/cgroup.events", &st), ENOENT);
	EXPECT_ERR(cg_stat(CG "/cgroup.max.depth", &st), ENOENT);
	EXPECT_ERR(cg_stat(CG "/cgroup.max.descendants", &st), ENOENT);
	return CONF_PASS;
}

/*
 * mkdir makes a group with its files; rmdir of one with children is
 * EBUSY. A group name can not be a file name; a read-only file is EACCES
 * to open for writing, even for root.
 */
int cgroup_mkdir_rmdir(void)
{
	struct stat st;

	EXPECT(cg_mount(), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, CG "/conf_a", 0755), 0);
	EXPECT(cg_stat(CG "/conf_a", &st), 0);
	CHECK(S_ISDIR(st.st_mode));
	EXPECT_ERR(S3(SYS_mkdirat, AT_FDCWD, CG "/conf_a", 0755), EEXIST);
	EXPECT_ERR(S3(SYS_mkdirat, AT_FDCWD, CG "/conf_a/cgroup.procs", 0755), EEXIST);
	CHECK(cg_is(CG "/conf_a/cgroup.type", "domain\n"));
	CHECK(cg_is(CG "/conf_a/cgroup.events", "populated 0\nfrozen 0\n"));
	CHECK(cg_is(CG "/conf_a/cgroup.max.depth", "max\n"));
	CHECK(cg_is(CG "/conf_a/cgroup.max.descendants", "max\n"));
	CHECK(cg_is(CG "/conf_a/cgroup.procs", ""));
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, CG "/conf_a/b", 0755), 0);
	CHECK(cg_is(CG "/conf_a/cgroup.stat",
		    "nr_descendants 1\nnr_dying_descendants 0\n"));
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, CG "/conf_a/cgroup.events", O_WRONLY, 0),
		   EACCES);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, CG "/conf_a", AT_REMOVEDIR), EBUSY);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, CG "/conf_a/b", AT_REMOVEDIR), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, CG "/conf_a", AT_REMOVEDIR), 0);
	EXPECT_ERR(cg_stat(CG "/conf_a", &st), ENOENT);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, CG "/conf_a", AT_REMOVEDIR), ENOENT);
	return CONF_PASS;
}

/*
 * A forked child written to cgroup.procs moves there: the group lists
 * it, is populated and can not be removed; its exit leaves it empty
 * (populated 0). A thread does not move between domain groups alone.
 */
int cgroup_move_forked_child(void)
{
	char path[64] = "/proc/";
	int status = 0;
	int p[2];
	long pid;
	long r;
	char c;

	EXPECT(cg_mount(), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, CG "/conf_m", 0755), 0);
	OK(r, S2(SYS_pipe2, p, 0));
	OK(pid, rt_fork());
	if (pid == 0)
	{
		(void)S1(SYS_close, p[1]);
		(void)S3(SYS_read, p[0], &c, 1);
		rt_exit(0);
	}
	EXPECT(S1(SYS_close, p[0]), 0);
	EXPECT(cg_write_pid(CG "/conf_m/cgroup.procs", pid), 0);
	CHECK(cg_read(CG "/conf_m/cgroup.procs") > 0 && rt_atol(g_cg) == pid);
	CHECK(cg_read(CG "/conf_m/cgroup.threads") > 0 && rt_atol(g_cg) == pid);
	CHECK(cg_is(CG "/conf_m/cgroup.events", "populated 1\nfrozen 0\n"));
	rt_catn(path, sizeof(path), pid);
	rt_cat(path, sizeof(path), "/cgroup");
	CHECK(cg_is(path, "0::/conf_m\n"));
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, CG "/conf_m", AT_REMOVEDIR), EBUSY);
	EXPECT_ERR(cg_write_pid(CG "/cgroup.threads", pid), EOPNOTSUPP);
	EXPECT_ERR(cg_write(CG "/conf_m/cgroup.procs", "-1"), ESRCH);
	EXPECT_ERR(cg_write(CG "/conf_m/cgroup.procs", "x"), EINVAL);
	EXPECT(S1(SYS_close, p[1]), 0);
	EXPECT(conf_child_status(pid, &status, CG_WAIT_MS), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);
	CHECK(cg_is(CG "/conf_m/cgroup.events", "populated 0\nfrozen 0\n"));
	CHECK(cg_is(CG "/conf_m/cgroup.procs", ""));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, CG "/conf_m", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/*
 * /proc/self/cgroup names the group; writing 0 moves the writer, and a
 * child forked there starts there too.
 */
int cgroup_fork_inherits(void)
{
	int status = 0;
	long pid;

	EXPECT(cg_mount(), 0);
	CHECK(cg_is("/proc/self/cgroup", "0::/\n"));
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, CG "/conf_f", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, CG "/conf_f/in", 0755), 0);
	EXPECT(cg_write(CG "/conf_f/in/cgroup.procs", "0"), 1);
	CHECK(cg_is("/proc/self/cgroup", "0::/conf_f/in\n"));
	CHECK(cg_is(CG "/conf_f/cgroup.events", "populated 1\nfrozen 0\n"));
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(cg_is("/proc/self/cgroup", "0::/conf_f/in\n") ? 0 : 1);
	EXPECT(conf_child_status(pid, &status, CG_WAIT_MS), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);
	EXPECT(cg_write(CG "/cgroup.procs", "0\n"), 2);
	CHECK(cg_is("/proc/self/cgroup", "0::/\n"));
	CHECK(cg_is(CG "/conf_f/cgroup.events", "populated 0\nfrozen 0\n"));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, CG "/conf_f/in", AT_REMOVEDIR), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, CG "/conf_f", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/*
 * What inotify @fd has now: 1 for each watch of @wd (@n of them) that got
 * IN_MODIFY, as bits; 256 for any other event.
 */
static long cg_modified(long fd, const long *wd, int n)
{
	long buf[64];
	long seen = 0;
	long len = S3(SYS_read, fd, buf, sizeof(buf));
	long off = 0;
	int i;

	while (off < len)
	{
		const struct inotify_event *ev = (const void *)((char *)buf + off);

		for (i = 0; i < n && ev->wd != wd[i]; i++)
			;
		seen |= i < n && ev->mask == IN_MODIFY ? 1L << i : 256;
		off += (long)sizeof(*ev) + ev->len;
	}
	return len < 0 && len != -EAGAIN ? len : seen;
}

/* poll(2) of a cgroup.events: did it change since it was read? */
static int cg_changed(long fd)
{
	struct pollfd pfd = { .fd = (int)fd, .events = POLLPRI };
	struct timespec now = { 0 };

	(void)S5(SYS_ppoll, &pfd, 1, &now, 0, 0);
	return (pfd.revents & POLLPRI) != 0;
}

/*
 * A group that gets its first task or loses its last one tells inotify and
 * poll(2) of its cgroup.events and of those above (Linux
 * cgroup_update_populated()); a second task tells nobody. systemd waits so
 * for the end of a session.
 */
int cgroup_events_wake(void)
{
	int status = 0;
	int p[2];
	long wd[3];
	long pid;
	long ev;
	long fd;
	long r;
	char c;

	EXPECT(cg_mount(), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, CG "/conf_n", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, CG "/conf_n/in", 0755), 0);
	OK(fd, S1(SYS_inotify_init1, IN_NONBLOCK | IN_CLOEXEC));
	OK(wd[0], S3(SYS_inotify_add_watch, fd, CG "/conf_n/in/cgroup.events", IN_MODIFY));
	OK(wd[1], S3(SYS_inotify_add_watch, fd, CG "/conf_n/cgroup.events", IN_MODIFY));
	OK(wd[2], S3(SYS_inotify_add_watch, fd, CG "/conf_n", IN_MODIFY));
	OK(ev, S4(SYS_openat, AT_FDCWD, CG "/conf_n/cgroup.events", O_RDONLY, 0));
	EXPECT(cg_changed(ev), 0);
	OK(r, S2(SYS_pipe2, p, 0));
	OK(pid, rt_fork());
	if (pid == 0)
	{
		(void)S1(SYS_close, p[1]);
		(void)S3(SYS_read, p[0], &c, 1);
		/* A second task, gone before the first. */
		r = rt_fork();
		if (r == 0)
			rt_exit(0);
		(void)rt_wait(r, NULL, 0);
		(void)S3(SYS_read, p[0], &c, 1);
		rt_exit(0);
	}
	EXPECT(S1(SYS_close, p[0]), 0);
	EXPECT(cg_modified(fd, wd, 3), 0);
	EXPECT(cg_write_pid(CG "/conf_n/in/cgroup.procs", pid), 0);
	EXPECT(cg_modified(fd, wd, 3), 7);
	CHECK(cg_changed(ev));
	EXPECT(S4(SYS_pread64, ev, g_cg, 11, 0), 11);
	CHECK(rt_memeq(g_cg, "populated 1", 11));
	EXPECT(cg_changed(ev), 0);
	EXPECT(S3(SYS_write, p[1], "x", 1), 1);
	rt_sleep_ms(200);
	EXPECT(cg_modified(fd, wd, 3), 0);
	EXPECT(S1(SYS_close, p[1]), 0);
	EXPECT(conf_child_status(pid, &status, CG_WAIT_MS), pid);
	EXPECT(cg_modified(fd, wd, 3), 7);
	CHECK(cg_changed(ev));
	EXPECT(S4(SYS_pread64, ev, g_cg, 11, 0), 11);
	CHECK(rt_memeq(g_cg, "populated 0", 11));
	EXPECT(S1(SYS_close, ev), 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, CG "/conf_n/in", AT_REMOVEDIR), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, CG "/conf_n", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/* include/uapi/linux/sched.h */
#define CLONE_ARGS_SIZE_VER2 88
#define CLONE_INTO_CGROUP_ 0x200000000ULL

struct cg_clone_args
{
	unsigned long long flags;
	unsigned long long pidfd;
	unsigned long long child_tid;
	unsigned long long parent_tid;
	unsigned long long exit_signal;
	unsigned long long stack;
	unsigned long long stack_size;
	unsigned long long tls;
	unsigned long long set_tid;
	unsigned long long set_tid_size;
	unsigned long long cgroup;
};

/*
 * clone3(CLONE_INTO_CGROUP) births the child in the cgroup the fd names
 * (Linux kernel/cgroup/cgroup.c cgroup_css_set_fork()). The parent stays
 * where it was. A closed fd, a file fd and a non-cgroup directory are
 * EBADF, as css_tryget_online_from_dir() returns. A negative fd is
 * EINVAL (Linux clone3_args_valid(): cgroup > INT_MAX). An unprivileged
 * caller that can open the directory still needs write on cgroup.procs
 * (cgroup_may_write / cgroup_attach_permissions): EACCES.
 */
int cgroup_clone_into(void)
{
	struct cg_clone_args args = { 0 };
	int status = 0;
	long dir;
	long file;
	long other;
	long pid;

	EXPECT(cg_mount(), 0);
	EXPECT(cg_write(CG "/cgroup.procs", "0\n"), 2);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, CG "/conf_c", 0755), 0);
	OK(dir, S4(SYS_openat, AT_FDCWD, CG "/conf_c", O_RDONLY | O_DIRECTORY, 0));
	args.flags = CLONE_INTO_CGROUP_;
	args.exit_signal = 17;
	args.cgroup = (unsigned long long)dir;
	OK(pid, S2(SYS_clone3, &args, CLONE_ARGS_SIZE_VER2));
	if (pid == 0)
		rt_exit(cg_is("/proc/self/cgroup", "0::/conf_c\n") ? 0 : 1);
	EXPECT(conf_child_status(pid, &status, CG_WAIT_MS), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);
	CHECK(cg_is("/proc/self/cgroup", "0::/\n"));
	CHECK(cg_is(CG "/conf_c/cgroup.events", "populated 0\nfrozen 0\n"));

	args.cgroup = (unsigned long long)-1;
	EXPECT_ERR(S2(SYS_clone3, &args, CLONE_ARGS_SIZE_VER2), EINVAL);
	args.cgroup = 99;
	EXPECT_ERR(S2(SYS_clone3, &args, CLONE_ARGS_SIZE_VER2), EBADF);
	OK(file, S4(SYS_openat, AT_FDCWD, CG "/conf_c/cgroup.procs", O_RDONLY, 0));
	args.cgroup = (unsigned long long)file;
	EXPECT_ERR(S2(SYS_clone3, &args, CLONE_ARGS_SIZE_VER2), EBADF);
	EXPECT(S1(SYS_close, file), 0);
	OK(other, S4(SYS_openat, AT_FDCWD, "/proc", O_RDONLY | O_DIRECTORY, 0));
	args.cgroup = (unsigned long long)other;
	EXPECT_ERR(S2(SYS_clone3, &args, CLONE_ARGS_SIZE_VER2), EBADF);
	EXPECT(S1(SYS_close, other), 0);
	/*
	 * Linux cgroup_css_set_fork(): the caller needs write on the
	 * destination cgroup.procs (cgroup_may_write) and on the common
	 * ancestor (cgroup_attach_permissions). An unprivileged task can
	 * open the directory and still get EACCES from clone3.
	 */
	OK(pid, rt_fork());
	if (pid == 0)
	{
		struct cg_clone_args ua = { 0 };
		long d;

		if (S3(SYS_setresuid, 65534, 65534, 65534) != 0)
			rt_exit(2);
		d = S4(SYS_openat, AT_FDCWD, CG "/conf_c", O_RDONLY | O_DIRECTORY, 0);
		if (d < 0)
			rt_exit(3);
		ua.flags = CLONE_INTO_CGROUP_;
		ua.exit_signal = 17;
		ua.cgroup = (unsigned long long)d;
		rt_exit(S2(SYS_clone3, &ua, CLONE_ARGS_SIZE_VER2) == -EACCES ? 0 : 1);
	}
	EXPECT(conf_child_status(pid, &status, CG_WAIT_MS), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);
	EXPECT(S1(SYS_close, dir), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, CG "/conf_c", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

#define CAP_DAC_OVERRIDE_ 1
#define CAP_VERSION_3_ 0x20080522

struct cg_cap_header
{
	unsigned int version;
	int pid;
};

struct cg_cap_data
{
	unsigned int effective;
	unsigned int permitted;
	unsigned int inheritable;
};

/* Become @uid with only @caps, as Linux capset after a keepcaps setresuid. */
static int cg_become(long uid, unsigned long caps)
{
	struct cg_cap_header hdr = { .version = CAP_VERSION_3_ };
	struct cg_cap_data data[2] = {
		{ .effective = (unsigned int)caps,
		  .permitted = (unsigned int)caps },
	};

	if (uid != 0 &&
	    (S2(SYS_setgroups, 0, 0) != 0 ||
	     S3(SYS_setresgid, uid, uid, uid) != 0 ||
	     S5(SYS_prctl, PR_SET_KEEPCAPS, 1, 0, 0, 0) != 0 ||
	     S3(SYS_setresuid, uid, uid, uid) != 0))
		return 0;
	return S2(SYS_capset, &hdr, data) == 0;
}

/*
 * Linux __cgroup_procs_write() and cgroup_css_set_fork(): a task may move
 * only with MAY_WRITE on cgroup.procs (inode_permission) and on the common
 * ancestor. uid 0 without capabilities still writes a root-owned 0644 file;
 * CAP_DAC_OVERRIDE writes one it does not own; an unprivileged user does
 * not. An inherited fd opened as root does not keep that permission after
 * the writer drops to an unprivileged user (IR0 has no f_cred, so the
 * write rechecks the inode). CLONE_INTO_CGROUP uses the same inode rule
 * (cgroup_may_write).
 */
int cgroup_procs_inode_write(void)
{
	int status = 0;
	long pid;

	if (!conf_guest)
		return CONF_TCONF;
	EXPECT(cg_mount(), 0);
	EXPECT(cg_write(CG "/cgroup.procs", "0\n"), 2);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, CG "/conf_w", 0755), 0);

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (!cg_become(65534, 0))
			rt_exit(2);
		rt_exit(cg_write(CG "/conf_w/cgroup.procs", "0") == -EACCES ? 0 : 1);
	}
	EXPECT(conf_child_status(pid, &status, CG_WAIT_MS), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (!cg_become(0, 0))
			rt_exit(2);
		rt_exit(cg_write(CG "/conf_w/cgroup.procs", "0") < 0 ? 1 : 0);
	}
	EXPECT(conf_child_status(pid, &status, CG_WAIT_MS), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);
	EXPECT(cg_write(CG "/cgroup.procs", "0\n"), 2);

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (!cg_become(65534, 1UL << CAP_DAC_OVERRIDE_))
			rt_exit(2);
		rt_exit(cg_write(CG "/conf_w/cgroup.procs", "0") < 0 ? 1 : 0);
	}
	EXPECT(conf_child_status(pid, &status, CG_WAIT_MS), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);
	EXPECT(cg_write(CG "/cgroup.procs", "0\n"), 2);

	OK(pid, rt_fork());
	if (pid == 0)
	{
		char num[24] = "";
		long fd;
		long self;
		long wr;

		fd = S4(SYS_openat, AT_FDCWD, CG "/conf_w/cgroup.procs", O_WRONLY, 0);
		if (fd < 0)
			rt_exit(2);
		if (!cg_become(65534, 0))
			rt_exit(3);
		self = S0(SYS_getpid);
		rt_catn(num, sizeof(num), self);
		wr = S3(SYS_write, fd, num, (long)rt_strlen(num));
		(void)S1(SYS_close, fd);
		rt_exit(wr == -EACCES ? 0 : 1);
	}
	EXPECT(conf_child_status(pid, &status, CG_WAIT_MS), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);
	EXPECT(cg_write(CG "/cgroup.procs", "0\n"), 2);

	EXPECT(S3(SYS_unlinkat, AT_FDCWD, CG "/conf_w", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/*
 * No controller is available: enabling one Linux knows is ENOENT, a name
 * it does not know EINVAL, and disabling one changes nothing.
 */
int cgroup_subtree_control(void)
{
	EXPECT(cg_mount(), 0);
	EXPECT_ERR(cg_write(CG "/cgroup.subtree_control", "+memory"), ENOENT);
	EXPECT_ERR(cg_write(CG "/cgroup.subtree_control", "+cpu +pids"), ENOENT);
	EXPECT_ERR(cg_write(CG "/cgroup.subtree_control", "+nosuch"), EINVAL);
	EXPECT(cg_write(CG "/cgroup.subtree_control", "-memory"), 7);
	CHECK(cg_is(CG "/cgroup.subtree_control", "\n"));
	return CONF_PASS;
}

/*
 * systemd --user (user@.service) chowns and chmods the delegated cgroup
 * (Linux kernfs_setattr()). chmod/chown of a missing setattr is ENOSYS;
 * that is a kernel gap, not an unimplemented syscall, so it fails.
 */
int cgroup_chmod_chown(void)
{
	struct stat st;
	long r;

	EXPECT(cg_mount(), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, CG "/conf_attr", 0755), 0);

	r = S3(SYS_fchmodat, AT_FDCWD, CG "/conf_attr", 0770);
	CHECK(r != -ENOSYS);
	EXPECT(r, 0);
	EXPECT(cg_stat(CG "/conf_attr", &st), 0);
	CHECK((st.st_mode & 07777) == 0770);

	r = S5(SYS_fchownat, AT_FDCWD, CG "/conf_attr", 1000, 1000, 0);
	CHECK(r != -ENOSYS);
	EXPECT(r, 0);
	EXPECT(cg_stat(CG "/conf_attr", &st), 0);
	CHECK(st.st_uid == 1000);
	CHECK(st.st_gid == 1000);

	r = S3(SYS_fchmodat, AT_FDCWD, CG "/conf_attr/cgroup.procs", 0664);
	CHECK(r != -ENOSYS);
	EXPECT(r, 0);
	r = S5(SYS_fchownat, AT_FDCWD, CG "/conf_attr/cgroup.procs", 1000, 1000, 0);
	CHECK(r != -ENOSYS);
	EXPECT(r, 0);
	EXPECT(cg_stat(CG "/conf_attr/cgroup.procs", &st), 0);
	CHECK((st.st_mode & 07777) == 0664);
	CHECK(st.st_uid == 1000);
	CHECK(st.st_gid == 1000);

	EXPECT(S5(SYS_fchownat, AT_FDCWD, CG "/conf_attr", 0, 0, 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, CG "/conf_attr", AT_REMOVEDIR), 0);
	return CONF_PASS;
}
