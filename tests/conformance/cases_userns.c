/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_userns.c
 * Description: User namespaces (user_namespaces(7)): who may make one and
 *              write its id maps, and that root in one is nobody outside.
 */

#include "conf.h"
#include <netinet/in.h>
#include <signal.h>
#include <sys/ipc.h>
#include <sys/mount.h>
#include <sys/msg.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/utsname.h>

#define WAIT_MS 5000L
#define CHILD_OK 7
#define USER_ID 1000
#define OTHER_ID 1001
#define NOBODY 65534
#define USERNS_BUF 512
#define MSG_KEY 0x75736e73
/* include/uapi/linux/sched.h */
#define CONF_CLONE_VM 0x00000100UL
#define CONF_CLONE_FS 0x00000200UL
#define CONF_CLONE_FILES 0x00000400UL
#define CONF_CLONE_NEWNS 0x00020000UL
#define CONF_CLONE_NEWUTS 0x04000000UL
#define CONF_CLONE_NEWIPC 0x08000000UL
#define CONF_CLONE_NEWUSER 0x10000000UL
#define CONF_CLONE_NEWPID 0x20000000UL
#define CONF_CLONE_NEWNET 0x40000000UL
/* include/uapi/linux/reboot.h */
#define REBOOT_MAGIC1 0xfee1deadL
#define REBOOT_MAGIC2 672274793L
#define REBOOT_CAD_ON 0x89abcdefL
/* include/uapi/linux/sockios.h, if.h, netlink.h */
#define CONF_SIOCSIFFLAGS 0x8914
#define CONF_IFF_UP 1
#define CONF_IFNAMSIZ 16
#define PROC_USER_INIT_LINK "user:[4026531837]"

/* The step a child reached, as its exit code, when @cond does not hold. */
#define STEP(code, cond)                                                     \
	do                                                                   \
	{                                                                    \
		if (!(cond))                                                 \
			return code;                                         \
	} while (0)

static long child_code(long pid)
{
	int status = 0;
	long ret = conf_child_status(pid, &status, WAIT_MS);

	if (ret != pid)
		return -1000 + ret;
	return RT_EXITED(status) ? RT_EXITCODE(status) : -RT_TERMSIG(status);
}

/* @fn in a child of its own: its exit code. */
static long run_child(int (*fn)(void))
{
	long pid = rt_fork();

	if (pid == 0)
		rt_exit(fn());
	return pid < 0 ? pid : child_code(pid);
}

static int become(long id)
{
	return S2(SYS_setgroups, 0, 0) == 0 &&
	       S3(SYS_setresgid, id, id, id) == 0 &&
	       S3(SYS_setresuid, id, id, id) == 0;
}

/* write(2) of the whole @text to @path: 0 or -errno. */
static long put(const char *path, const char *text)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_WRONLY, 0);
	long ret;

	if (fd < 0)
		return fd;
	ret = S3(SYS_write, fd, text, rt_strlen(text));
	S1(SYS_close, fd);
	return ret < 0 ? ret : ret == (long)rt_strlen(text) ? 0 : -EIO;
}

static int text_is(const char *path, const char *want)
{
	char buf[USERNS_BUF];
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	long n;

	if (fd < 0)
		return 0;
	n = S3(SYS_read, fd, buf, sizeof(buf) - 1);
	S1(SYS_close, fd);
	if (n < 0)
		return 0;
	buf[n] = '\0';
	return rt_streq(buf, want);
}

/* /proc/<pid>/<name> */
static const char *proc_file(long pid, const char *name)
{
	static char path[64];

	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/");
	rt_catn(path, sizeof(path), pid);
	rt_cat(path, sizeof(path), "/");
	return rt_cat(path, sizeof(path), name);
}

/* USER_ID makes a namespace, and those of @flags, and is its root. */
static int root_inside(unsigned long flags)
{
	return become(USER_ID) &&
	       S1(SYS_unshare, CONF_CLONE_NEWUSER | flags) == 0 &&
	       put("/proc/self/setgroups", "deny") == 0 &&
	       put("/proc/self/gid_map", "0 1000 1") == 0 &&
	       put("/proc/self/uid_map", "0 1000 1\n") == 0;
}

static int unshare_child(void)
{
	struct stat st;
	gid_t g = 0;

	STEP(10, text_is("/proc/self/uid_map",
			 "         0          0 4294967295\n"));
	STEP(11, text_is("/proc/self/setgroups", "allow\n"));
	STEP(12, put("/proc/self/uid_map", "0 0 1") == -EPERM);
	STEP(13, become(USER_ID));
	STEP(14, S1(SYS_unshare, CONF_CLONE_NEWUSER) == 0);

	/* No id has a name yet, and none can be taken. */
	STEP(15, S0(SYS_getuid) == NOBODY && S0(SYS_getegid) == NOBODY);
	STEP(16, S1(SYS_setuid, 0) == -EINVAL);
	STEP(17, text_is("/proc/self/uid_map", ""));
	STEP(18, S2(SYS_setgroups, 0, 0) == -EPERM);

	/* Its own id and nothing else; the group after setgroups is gone. */
	STEP(20, put("/proc/self/uid_map", "0 0 1") == -EPERM);
	STEP(21, put("/proc/self/uid_map", "0 1000 2") == -EPERM);
	STEP(22, put("/proc/self/uid_map", "0 1001 1") == -EPERM);
	STEP(23, put("/proc/self/uid_map", "0 1000") == -EINVAL);
	STEP(24, put("/proc/self/uid_map", "0 1000 0") == -EINVAL);
	STEP(25, put("/proc/self/gid_map", "0 1000 1") == -EPERM);
	STEP(26, put("/proc/self/setgroups", "no") == -EINVAL);
	STEP(27, put("/proc/self/setgroups", "deny") == 0);
	STEP(28, put("/proc/self/setgroups", "allow") == -EPERM);
	STEP(29, put("/proc/self/gid_map", "0 1000 1") == 0);
	STEP(30, put("/proc/self/uid_map", "0 1000 1") == 0);
	STEP(31, put("/proc/self/uid_map", "0 1000 1") == -EPERM);
	STEP(32, text_is("/proc/self/uid_map",
			 "         0       1000          1\n"));
	STEP(33, text_is("/proc/self/setgroups", "deny\n"));

	STEP(34, S0(SYS_getuid) == 0 && S0(SYS_geteuid) == 0 &&
		 S0(SYS_getgid) == 0);
	STEP(35, S1(SYS_setuid, 1000) == -EINVAL && S1(SYS_setuid, 0) == 0);
	STEP(36, S2(SYS_setgroups, 1, &g) == -EPERM);
	/* Files of its user are root's here, and root's are nobody's. */
	STEP(37, S4(SYS_newfstatat, AT_FDCWD, "mine", &st, 0) == 0 &&
		 st.st_uid == 0 && st.st_gid == 0);
	STEP(38, S4(SYS_newfstatat, AT_FDCWD, "/proc/1", &st, 0) == 0 &&
		 st.st_uid == NOBODY);
	return CHILD_OK;
}

/* unshare(CLONE_NEWUSER) by a user, and what its id maps take. */
int userns_unshare(void)
{
	long fd;

	OK(fd, conf_creat("mine", "x"));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S5(SYS_fchownat, AT_FDCWD, "mine", USER_ID, USER_ID, 0), 0);
	EXPECT(run_child(unshare_child), CHILD_OK);
	return CONF_PASS;
}

/*
 * Every capability in the namespace, and each of these acts on the system: all
 * are refused as to any user.
 */
static int confined_child(void)
{
	struct rlimit lim = { 1UL << 40, 1UL << 40 };
	struct timeval tv = { 1000000000, 0 };
	struct utsname u;
	char c;
	long fd;

	STEP(10, root_inside(0));
	STEP(11, S0(SYS_geteuid) == 0);
	STEP(12, S4(SYS_openat, AT_FDCWD, "secret", O_RDONLY, 0) == -EACCES);
	STEP(13, S4(SYS_openat, AT_FDCWD, "secret", O_WRONLY, 0) == -EACCES);
	STEP(14, S3(SYS_fchmodat, AT_FDCWD, "secret", 0777) == -EPERM);
	STEP(15, S5(SYS_fchownat, AT_FDCWD, "secret", 0, 0, 0) == -EPERM);
	STEP(16, S4(SYS_mknodat, AT_FDCWD, "dir/mem", S_IFCHR | 0666,
		    makedev(1, 1)) == -EPERM);
	STEP(17, S5(SYS_mount, "none", "dir", "tmpfs", 0, 0) == -EPERM);
	STEP(18, S2(SYS_umount2, "/proc", 0) == -EPERM);
	STEP(19, S4(SYS_reboot, REBOOT_MAGIC1, REBOOT_MAGIC2, REBOOT_CAD_ON, 0) ==
			 -EPERM);
	STEP(20, S2(SYS_settimeofday, &tv, 0) == -EPERM);
	STEP(21, S2(SYS_kill, S0(SYS_getppid), 0) == -EPERM);
	STEP(22, S4(SYS_prlimit64, 0, RLIMIT_NOFILE, &lim, 0) == -EPERM);
	STEP(23, S2(SYS_swapon, "secret", 0) == -EPERM);
	STEP(24, S1(SYS_uname, &u) == 0 &&
		 S2(SYS_sethostname, "owned", 5) == -EPERM);
	STEP(25, S3(SYS_setpriority, 0, 0, -5) == -EACCES);
	STEP(26, S4(SYS_openat, AT_FDCWD, "/proc/sys/kernel/pid_max", O_WRONLY,
		    0) == -EACCES);
	STEP(30, S2(SYS_msgget, MSG_KEY, 0600) == -EACCES);
	STEP(27, S1(SYS_unshare, CONF_CLONE_NEWUSER) == 0);
	STEP(28, S4(SYS_openat, AT_FDCWD, "secret", O_RDONLY, 0) == -EACCES);
	fd = S4(SYS_openat, AT_FDCWD, proc_file(S0(SYS_getppid), "environ"),
		O_RDONLY, 0);
	STEP(29, fd == -EACCES || S3(SYS_read, fd, &c, 1) == -EACCES);
	return CHILD_OK;
}

/* Root of a namespace has no power over what is outside it. */
int userns_confined(void)
{
	struct utsname before;
	struct utsname after;
	long code;
	long fd;
	long q;

	OK(q, S2(SYS_msgget, MSG_KEY, IPC_CREAT | 0600));
	OK(fd, conf_creat("secret", "x"));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "secret", 0600), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "dir", 0777), 0);
	EXPECT(S1(SYS_uname, &before), 0);
	code = run_child(confined_child);
	EXPECT(S3(SYS_msgctl, q, IPC_RMID, 0), 0);
	EXPECT(code, CHILD_OK);
	EXPECT(S1(SYS_uname, &after), 0);
	CHECK(rt_streq(before.nodename, after.nodename));
	return CONF_PASS;
}

/* A child in a new namespace, and those of @flags, which waits for its maps and then runs @fn. */
static long held_child(unsigned long flags, int go[2], int (*fn)(void))
{
	long pid;
	char c;

	if (S2(SYS_pipe2, go, 0) != 0)
		return -1;
	pid = S5(SYS_clone, CONF_CLONE_NEWUSER | flags | SIGCHLD, 0, 0, 0, 0);
	if (pid == 0)
	{
		S1(SYS_close, go[1]);
		(void)S3(SYS_read, go[0], &c, 1);
		rt_exit(fn());
	}
	S1(SYS_close, go[0]);
	return pid;
}

static int mapped_child(void)
{
	struct stat st;
	gid_t groups[2] = { 5, 6 };

	STEP(10, S0(SYS_getuid) == NOBODY);
	STEP(11, S1(SYS_setuid, 70000) == -EINVAL);
	STEP(12, S2(SYS_setgroups, 2, groups) == 0);
	STEP(13, S3(SYS_setresgid, 7, 7, 7) == 0);
	STEP(14, S3(SYS_setresuid, 8, 8, 8) == 0);
	STEP(15, S0(SYS_getuid) == 8 && S0(SYS_getgid) == 7);
	STEP(16, S2(SYS_getgroups, 2, groups) == 2 && groups[0] == 5);
	STEP(17, conf_creat("shared/file", "x") >= 0);
	STEP(18, S4(SYS_newfstatat, AT_FDCWD, "shared/file", &st, 0) == 0 &&
		 st.st_uid == 8 && st.st_gid == 7);
	return CHILD_OK;
}

/* Root maps a range for its child, as newuidmap(1) does. */
int userns_map_range(void)
{
	struct stat st;
	int go[2];
	long pid;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "shared", 0777), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "shared", 0777), 0);
	OK(pid, held_child(0, go, mapped_child));
	EXPECT(put(proc_file(pid, "uid_map"), "0 100000 65536"), 0);
	EXPECT(put(proc_file(pid, "gid_map"), "0 200000 65536"), 0);
	EXPECT_ERR(put(proc_file(pid, "setgroups"), "deny"), EPERM);
	CHECK(text_is(proc_file(pid, "uid_map"),
		      "         0     100000      65536\n"));
	EXPECT(S1(SYS_close, go[1]), 0);
	EXPECT(child_code(pid), CHILD_OK);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "shared/file", &st, 0), 0);
	EXPECT(st.st_uid, 100008);
	EXPECT(st.st_gid, 200007);
	return CONF_PASS;
}

/*
 * USER_ID opens the map of a namespace of its own and leaves the descriptor
 * to root, as it would to a set-uid program: root's write gives it no more
 * than its own would.
 */
static int opener_child(void)
{
	int go[2];
	int up[2];
	long target;
	long pid;
	long fd = -1;

	STEP(10, S2(SYS_pipe2, up, 0) == 0);
	pid = S5(SYS_clone, CONF_CLONE_FILES | SIGCHLD, 0, 0, 0, 0);
	if (pid == 0)
	{
		if (!become(USER_ID))
			rt_exit(20);
		target = held_child(0, go, mapped_child);
		if (target < 0)
			rt_exit(21);
		fd = S4(SYS_openat, AT_FDCWD, proc_file(target, "uid_map"),
			O_WRONLY, 0);
		(void)S3(SYS_write, up[1], &fd, sizeof(fd));
		(void)S3(SYS_write, up[1], &target, sizeof(target));
		rt_exit(fd < 0 ? 22 : CHILD_OK);
	}
	STEP(11, pid > 0 && S3(SYS_read, up[0], &fd, sizeof(fd)) == sizeof(fd));
	STEP(12, S3(SYS_read, up[0], &target, sizeof(target)) == sizeof(target));
	STEP(13, child_code(pid) == CHILD_OK);
	STEP(14, S0(SYS_getuid) == 0);
	STEP(15, S3(SYS_write, fd, "0 0 1", 5) == -EPERM);
	STEP(16, S3(SYS_write, fd, "0 1000 1", 8) == 8);
	(void)S2(SYS_kill, target, SIGKILL);
	return CHILD_OK;
}

/* A map is judged by who opened it, not only by who writes it. */
int userns_map_opener(void)
{
	EXPECT(run_child(opener_child), CHILD_OK);
	return CONF_PASS;
}

static int setns_target(void)
{
	rt_sleep_ms(WAIT_MS);
	return CHILD_OK;
}

static long userns_target;

static int setns_join(void)
{
	long fd = S4(SYS_openat, AT_FDCWD, proc_file(userns_target, "ns/user"),
		     O_RDONLY, 0);

	STEP(10, fd >= 0);
	STEP(11, S2(SYS_setns, fd, CONF_CLONE_NEWUTS) == -EINVAL);
	STEP(12, S2(SYS_setns, fd, CONF_CLONE_NEWUSER) == 0);
	STEP(13, S0(SYS_getuid) == NOBODY);
	STEP(14, S2(SYS_setns, fd, 0) == -EINVAL);
	STEP(15, S3(SYS_setresuid, 3, 3, 3) == 0 && S0(SYS_getuid) == 3);
	/* No way back: what is above gives no capability. */
	fd = S4(SYS_openat, AT_FDCWD, "/proc/1/ns/user", O_RDONLY, 0);
	STEP(16, fd < 0 || S2(SYS_setns, fd, 0) == -EPERM);
	return CHILD_OK;
}

static int setns_other(void)
{
	long fd = S4(SYS_openat, AT_FDCWD, proc_file(userns_target, "ns/user"),
		     O_RDONLY, 0);

	STEP(20, fd >= 0 && become(OTHER_ID));
	STEP(21, S2(SYS_setns, fd, 0) == -EPERM);
	return CHILD_OK;
}

/* setns(2) into a user namespace, by who may and who may not. */
int userns_setns(void)
{
	char link[64];
	int go[2];
	long n;

	OK(n, S4(SYS_readlinkat, AT_FDCWD, "/proc/self/ns/user", link,
		 sizeof(link) - 1));
	link[n] = '\0';
	CHECK(rt_streq(link, PROC_USER_INIT_LINK));
	OK(userns_target, held_child(0, go, setns_target));
	EXPECT(put(proc_file(userns_target, "uid_map"), "0 100000 10"), 0);
	EXPECT(run_child(setns_join), CHILD_OK);
	EXPECT(run_child(setns_other), CHILD_OK);
	EXPECT(S2(SYS_kill, userns_target, SIGKILL), 0);
	EXPECT(child_code(userns_target), -SIGKILL);
	return CONF_PASS;
}

static int limits_child(void)
{
	STEP(10, S1(SYS_unshare, CONF_CLONE_NEWUSER | CONF_CLONE_VM) == 0);
	STEP(11, S5(SYS_clone, CONF_CLONE_NEWUSER | CONF_CLONE_FS | SIGCHLD, 0, 0,
		    0, 0) == -EINVAL);
	/* Its own ids have no name here, so nobody could own the next. */
	STEP(12, S1(SYS_unshare, CONF_CLONE_NEWUSER) == -EPERM);
	return CHILD_OK;
}

static int chroot_child(void)
{
	STEP(10, S1(SYS_chroot, "jail") == 0);
	STEP(11, become(USER_ID));
	STEP(12, S1(SYS_unshare, CONF_CLONE_NEWUSER) == -EPERM);
	return CHILD_OK;
}

static int nested_child(void)
{
	int depth;

	for (depth = 0; depth < 40; depth++)
	{
		if (S1(SYS_unshare, CONF_CLONE_NEWUSER) != 0)
			break;
		STEP(10, put("/proc/self/uid_map", "0 0 1") == 0);
		STEP(11, put("/proc/self/setgroups", "deny") == 0);
		STEP(14, put("/proc/self/gid_map", "0 0 1") == 0);
	}
	STEP(12, depth == 33);
	STEP(13, S1(SYS_unshare, CONF_CLONE_NEWUSER) == -ENOSPC);
	return CHILD_OK;
}

static int none_child(void)
{
	STEP(10, become(USER_ID));
	STEP(11, S1(SYS_unshare, CONF_CLONE_NEWUSER) == -ENOSPC);
	return CHILD_OK;
}

/* When there is no new user namespace: chroot, depth, sysctl, no ids. */
int userns_refused(void)
{
	char max[32];
	long code;
	long fd;
	long n;

	EXPECT(run_child(limits_child), CHILD_OK);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "jail", 0755), 0);
	EXPECT(run_child(chroot_child), CHILD_OK);
	EXPECT(run_child(nested_child), CHILD_OK);

	OK(fd, S4(SYS_openat, AT_FDCWD, "/proc/sys/user/max_user_namespaces",
		  O_RDONLY, 0));
	OK(n, S3(SYS_read, fd, max, sizeof(max) - 1));
	max[n] = '\0';
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(put("/proc/sys/user/max_user_namespaces", "0"), 0);
	code = run_child(none_child);
	EXPECT(put("/proc/sys/user/max_user_namespaces", max), 0);
	EXPECT(code, CHILD_OK);
	return CONF_PASS;
}

static int setid_child(void)
{
	char *argv[] = { (char *)"suid", (char *)"--probe", (char *)"euid",
			 (char *)"0", 0 };

	STEP(10, root_inside(0));
	S3(SYS_execve, "suid", argv, 0);
	return 11;
}

/*
 * A set-uid file of an id the namespace does not have changes nobody's: with
 * root's, geteuid(2) would be NOBODY and not the 0 of the caller.
 */
int userns_setid_exec(void)
{
	struct stat st;
	long in;
	long out;

	OK(in, S4(SYS_openat, AT_FDCWD, conf_self, O_RDONLY, 0));
	EXPECT(S2(SYS_fstat, in, &st), 0);
	OK(out, S4(SYS_openat, AT_FDCWD, "suid", O_WRONLY | O_CREAT, 0755));
	EXPECT(S4(SYS_sendfile, out, in, 0, st.st_size), st.st_size);
	EXPECT(S2(SYS_fchmod, out, 04755), 0);
	EXPECT(S1(SYS_close, out), 0);
	EXPECT(S1(SYS_close, in), 0);
	EXPECT(run_child(setid_child), 0);
	return CONF_PASS;
}

/* A user of the namespace, with a queue and nothing for the others. */
static long own_user(void)
{
	long pid = rt_fork();

	if (pid != 0)
		return pid;
	if (S3(SYS_setresuid, 5, 5, 5) != 0 ||
	    S2(SYS_msgget, MSG_KEY, IPC_CREAT | 0600) < 0)
		rt_exit(1);
	rt_sleep_ms(WAIT_MS);
	rt_exit(CHILD_OK);
}

static int own_child(void)
{
	struct rlimit lim = { 16, 16 };
	struct utsname u;
	long parent = S0(SYS_getppid);
	long pid;
	long q = -ENOENT;
	int i;

	STEP(10, S3(SYS_setresgid, 0, 0, 0) == 0 &&
		 S3(SYS_setresuid, 0, 0, 0) == 0);
	STEP(11, S2(SYS_sethostname, "inside", 6) == 0);
	STEP(12, S1(SYS_uname, &u) == 0 && rt_streq(u.nodename, "inside"));

	/* What its other users have. */
	pid = own_user();
	STEP(13, pid > 0);
	for (i = 0; i < 1000 && q == -ENOENT; i++)
	{
		q = S2(SYS_msgget, MSG_KEY, 0600);
		if (q == -ENOENT)
			rt_sleep_ms(2);
	}
	STEP(14, q >= 0);
	STEP(15, S3(SYS_msgctl, q, IPC_RMID, 0) == 0);
	STEP(16, S4(SYS_prlimit64, pid, RLIMIT_NOFILE, &lim, 0) == 0);
	STEP(17, S3(SYS_setpriority, 0, pid, 5) == 0);
	STEP(18, S2(SYS_kill, pid, SIGKILL) == 0);
	STEP(19, child_code(pid) == -SIGKILL);

	/* And not what is above. */
	STEP(20, S2(SYS_kill, parent, 0) == -EPERM);
	STEP(21, S3(SYS_setpriority, 0, parent, 5) == -EPERM);
	STEP(22, S4(SYS_prlimit64, parent, RLIMIT_NOFILE, &lim, 0) == -EPERM);
	STEP(23, S1(SYS_chroot, "jail") == 0);
	return CHILD_OK;
}

/* Root of a namespace over what is of it: names, queues, tasks, its root. */
int userns_own(void)
{
	struct utsname before;
	struct utsname after;
	int go[2];
	long pid;

	EXPECT(S1(SYS_uname, &before), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "jail", 0755), 0);
	OK(pid, held_child(CONF_CLONE_NEWUTS | CONF_CLONE_NEWIPC, go, own_child));
	EXPECT(put(proc_file(pid, "uid_map"), "0 100000 65536"), 0);
	EXPECT(put(proc_file(pid, "gid_map"), "0 100000 65536"), 0);
	EXPECT(S1(SYS_close, go[1]), 0);
	EXPECT(child_code(pid), CHILD_OK);
	EXPECT(S1(SYS_uname, &after), 0);
	CHECK(rt_streq(before.nodename, after.nodename));
	EXPECT_ERR(S2(SYS_msgget, MSG_KEY, 0600), ENOENT);
	return CONF_PASS;
}

static int files_child(void)
{
	struct stat st;
	long fd;

	STEP(10, S3(SYS_setresgid, 0, 0, 0) == 0 &&
		 S3(SYS_setresuid, 0, 0, 0) == 0);
	/* Another user's, all of whose ids are here. */
	STEP(11, S4(SYS_faccessat2, AT_FDCWD, "theirs", W_OK, 0) == 0);
	fd = S4(SYS_openat, AT_FDCWD, "theirs", O_RDWR, 0);
	STEP(12, fd >= 0);
	STEP(13, S3(SYS_fchmodat, AT_FDCWD, "theirs", 0640) == 0);
	STEP(14, S5(SYS_fchownat, AT_FDCWD, "theirs", 9, 9, 0) == 0);
	STEP(15, S4(SYS_newfstatat, AT_FDCWD, "theirs", &st, 0) == 0 &&
		 st.st_uid == 9 && st.st_gid == 9);
	STEP(16, S5(SYS_fchownat, AT_FDCWD, "theirs", 70000, -1, 0) == -EINVAL);
	STEP(17, S3(SYS_unlinkat, AT_FDCWD, "sticky/theirs", 0) == 0);

	/* The group is not: neither read nor given away. */
	STEP(20, S4(SYS_openat, AT_FDCWD, "half", O_RDONLY, 0) == -EACCES);
	STEP(21, S5(SYS_fchownat, AT_FDCWD, "half", 0, -1, 0) == -EPERM);
	STEP(22, S3(SYS_unlinkat, AT_FDCWD, "sticky/half", 0) == -EPERM);

	/* Neither is: as for any user. */
	STEP(30, S4(SYS_openat, AT_FDCWD, "secret", O_RDONLY, 0) == -EACCES);
	STEP(31, S4(SYS_faccessat2, AT_FDCWD, "secret", R_OK, 0) == -EACCES);
	STEP(32, S3(SYS_fchmodat, AT_FDCWD, "secret", 0666) == -EPERM);
	STEP(33, S5(SYS_fchownat, AT_FDCWD, "secret", 0, 0, 0) == -EPERM);
	STEP(34, S3(SYS_unlinkat, AT_FDCWD, "sticky/secret", 0) == -EPERM);
	return CHILD_OK;
}

static int userns_file(const char *name, long uid, long gid)
{
	long fd;

	OK(fd, conf_creat(name, "x"));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, name, 0600), 0);
	EXPECT(S5(SYS_fchownat, AT_FDCWD, name, uid, gid, 0), 0);
	return CONF_PASS;
}

/* Capabilities over files: those whose user and group have an id inside. */
int userns_files(void)
{
	int go[2];
	long pid;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "sticky", 0777), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "sticky", 01777), 0);
	EXPECT(userns_file("theirs", 100005, 100005), CONF_PASS);
	EXPECT(userns_file("half", 100005, 0), CONF_PASS);
	EXPECT(userns_file("secret", 0, 0), CONF_PASS);
	EXPECT(userns_file("sticky/theirs", 100005, 100005), CONF_PASS);
	EXPECT(userns_file("sticky/half", 100005, 0), CONF_PASS);
	EXPECT(userns_file("sticky/secret", 0, 0), CONF_PASS);
	OK(pid, held_child(0, go, files_child));
	EXPECT(put(proc_file(pid, "uid_map"), "0 100000 65536"), 0);
	EXPECT(put(proc_file(pid, "gid_map"), "0 100000 65536"), 0);
	EXPECT(S1(SYS_close, go[1]), 0);
	EXPECT(child_code(pid), CHILD_OK);
	return CONF_PASS;
}

#define MOUNT(dev, dir, type, flags) S5(SYS_mount, dev, dir, type, flags, 0)

/* A new file, closed: 0 or -errno. */
static long touch(const char *path)
{
	long fd = conf_creat(path, "x");

	return fd < 0 ? fd : S1(SYS_close, fd);
}

static int mounts_child(void)
{
	struct stat st;

	STEP(10, root_inside(CONF_CLONE_NEWNS));
	/* A tmpfs of its own, and no type that reads a disk or shows devices. */
	STEP(11, MOUNT("none", "mine", "tmpfs", 0) == 0);
	STEP(12, touch("mine/file") == 0);
	STEP(13, S4(SYS_newfstatat, AT_FDCWD, "mine/file", &st, 0) == 0 &&
		 st.st_uid == 0);
	STEP(14, MOUNT("none", "mine", 0, MS_REMOUNT | MS_RDONLY) == 0);
	STEP(15, touch("mine/more") == -EROFS);
	STEP(16, S2(SYS_umount2, "mine", 0) == 0);
	STEP(17, MOUNT("/dev/vda", "mine", "ext2", 0) == -EPERM);
	STEP(18, MOUNT("none", "mine", "devtmpfs", 0) == -EPERM);
	STEP(19, MOUNT("none", "mine", "devpts", 0) == -EPERM);
	/* The pid and net namespaces are not its own. */
	STEP(20, MOUNT("none", "mine", "proc", 0) == -EPERM);
	STEP(21, MOUNT("none", "mine", "sysfs", 0) == -EPERM);

	/* What a mount hides stays hidden. */
	STEP(30, S4(SYS_faccessat2, AT_FDCWD, "hidden/file", F_OK, 0) == -ENOENT);
	STEP(31, S2(SYS_umount2, "hidden", 0) == -EINVAL);
	STEP(32, S2(SYS_umount2, "hidden", MNT_DETACH) == -EINVAL);
	STEP(33, MOUNT("hidden", "mine", 0, MS_MOVE) == -EINVAL);
	STEP(34, MOUNT(".", "mine", 0, MS_BIND) == -EINVAL);
	STEP(35, MOUNT(".", "mine", 0, MS_BIND | MS_REC) == 0);
	STEP(36, S4(SYS_faccessat2, AT_FDCWD, "mine/hidden/file", F_OK, 0) ==
			 -ENOENT);
	STEP(37, S2(SYS_umount2, "mine/hidden", MNT_DETACH) == -EINVAL);
	STEP(38, S2(SYS_umount2, "mine", MNT_DETACH) == 0);

	/* Read-only stays so, here and in a bind of it. */
	STEP(40, MOUNT("none", "ro", 0, MS_REMOUNT | MS_BIND) == -EPERM);
	STEP(41, MOUNT("none", "ro", 0, MS_REMOUNT) == -EPERM);
	STEP(42, MOUNT("ro", "mine", 0, MS_BIND) == 0);
	STEP(43, MOUNT("none", "mine", 0, MS_REMOUNT | MS_BIND) == -EPERM);
	STEP(44, touch("mine/file") == -EROFS);
	STEP(45, S2(SYS_umount2, "mine", 0) == 0);

	/* Nothing goes back to where the mounts came from. */
	STEP(50, MOUNT("none", "shared/in", "tmpfs", 0) == 0);
	STEP(51, touch("shared/in/file") == 0);
	return CHILD_OK;
}

/* Mounts of a user in a namespace of its own. */
int userns_mounts(void)
{
	static const char *const dirs[] = { "mine", "hidden", "ro", "shared" };
	long code;
	size_t i;

	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		EXPECT(S3(SYS_mkdirat, AT_FDCWD, dirs[i], 0755), 0);
	EXPECT(S5(SYS_fchownat, AT_FDCWD, "mine", USER_ID, USER_ID, 0), 0);
	EXPECT(touch("hidden/file"), 0);
	EXPECT(MOUNT("none", "hidden", "tmpfs", 0), 0);
	EXPECT(MOUNT("none", "ro", "tmpfs", 0), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "ro", 0777), 0);
	EXPECT(MOUNT("none", "ro", 0, MS_REMOUNT | MS_BIND | MS_RDONLY), 0);
	EXPECT(MOUNT("none", "shared", "tmpfs", 0), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "shared/in", 0777), 0);
	EXPECT(MOUNT("none", "shared", 0, MS_SHARED), 0);

	code = run_child(mounts_child);

	EXPECT_ERR(S4(SYS_faccessat2, AT_FDCWD, "shared/in/file", F_OK, 0),
		   ENOENT);
	EXPECT(S2(SYS_umount2, "shared", 0), 0);
	EXPECT(S2(SYS_umount2, "ro", 0), 0);
	EXPECT(S2(SYS_umount2, "hidden", 0), 0);
	EXPECT(code, CHILD_OK);
	return CONF_PASS;
}

/* The first task of a pid namespace mounts its /proc: 0 or the errno. */
static int proc_mounter(void)
{
	long pid;

	if (!root_inside(CONF_CLONE_NEWNS | CONF_CLONE_NEWPID))
		return 200;
	pid = rt_fork();
	if (pid == 0)
		rt_exit((int)-MOUNT("none", "/proc", "proc", 0));
	return pid < 0 ? 201 : (int)child_code(pid);
}

static int proc_covered(void)
{
	STEP(210, S1(SYS_unshare, CONF_CLONE_NEWNS) == 0);
	STEP(211, MOUNT("none", "/", 0, MS_REC | MS_PRIVATE) == 0);
	STEP(212, MOUNT("none", "/proc/sys", "tmpfs", 0) == 0);
	return proc_mounter();
}

/* A new /proc shows what the one there does: not what root covered. */
int userns_proc_visible(void)
{
	EXPECT(run_child(proc_mounter), 0);
	EXPECT(run_child(proc_covered), EPERM);
	return CONF_PASS;
}

struct userns_ifreq
{
	char name[CONF_IFNAMSIZ];
	short flags;
	char pad[22];
};

/* What each of the network's capabilities allows: 0 or -errno. */
static long lo_up(void)
{
	struct userns_ifreq r = { "lo", CONF_IFF_UP, { 0 } };
	long s = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	long ret = s < 0 ? s : S3(SYS_ioctl, s, CONF_SIOCSIFFLAGS, &r);

	S1(SYS_close, s);
	return ret;
}

static long bind_low_port(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET,
				 .sin_port = __builtin_bswap16(81) };
	long s = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);
	long ret = s < 0 ? s : S3(SYS_bind, s, &a, sizeof(a));

	S1(SYS_close, s);
	return ret;
}

static long raw_socket(int family)
{
	long s = S3(SYS_socket, family, SOCK_RAW,
		    family == AF_INET ? IPPROTO_ICMP : 0);

	return s < 0 ? s : S1(SYS_close, s);
}

static int net_child(void)
{
	long old;

	STEP(10, root_inside(0));
	old = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	STEP(11, old >= 0);
	/* That of the system, whoever root is here. */
	STEP(12, lo_up() == -EPERM);
	STEP(13, bind_low_port() == -EACCES);
	STEP(14, raw_socket(AF_INET) == -EPERM);
	STEP(15, raw_socket(AF_PACKET) == -EPERM);

	/* Its own. */
	STEP(20, S1(SYS_unshare, CONF_CLONE_NEWNET | CONF_CLONE_NEWNS) == 0);
	STEP(21, lo_up() == 0);
	STEP(22, bind_low_port() == 0);
	STEP(23, raw_socket(AF_INET) == 0);
	STEP(24, raw_socket(AF_PACKET) == 0);
	STEP(25, MOUNT("none", "sysfs", "sysfs", 0) == 0);
	STEP(26, S2(SYS_umount2, "sysfs", 0) == 0);

	/* A socket from before is still of the system's network. */
	{
		struct userns_ifreq r = { "lo", 0, { 0 } };

		STEP(30, S3(SYS_ioctl, old, CONF_SIOCSIFFLAGS, &r) == -EPERM);
	}
	return CHILD_OK;
}

/* The capabilities of the network are over the namespace of the socket. */
int userns_net(void)
{
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "sysfs", 0755), 0);
	EXPECT(run_child(net_child), CHILD_OK);
	return CONF_PASS;
}
