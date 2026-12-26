/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_pidfd.c
 * Description: Process file descriptors: pidfd_open(2),
 *              pidfd_send_signal(2), pidfd_getfd(2), CLONE_PIDFD,
 *              waitid(P_PIDFD), poll(2) and fdinfo of a pidfd, and
 *              setns(2) with a pidfd.
 */

#include "conf.h"
#include <poll.h>
#include <signal.h>
#include <sys/utsname.h>

#define WAIT_MS 5000L
#define CHILD_OK 7
#define CHILD_UID 1000
/* The same numbers on x86_64 and arm64 (include/uapi/asm-generic/unistd.h). */
#define NR_PIDFD_SEND_SIGNAL 424
#define NR_PIDFD_OPEN 434
#define NR_PIDFD_GETFD 438
/* include/uapi/linux/pidfd.h */
#define PFD_NONBLOCK 0x800L
#define PFD_THREAD 0x80L
#define PFD_SIGNAL_THREAD 1L
#define PFD_SIGNAL_THREAD_GROUP 2L
/* include/uapi/linux/wait.h, sched.h */
#define CONF_P_PIDFD 3
#define CONF_CLONE_PIDFD 0x00001000UL
#define CONF_CLONE_PARENT_SETTID 0x00100000UL
#define CONF_CLONE_NEWNS 0x00020000UL
#define CONF_CLONE_NEWUTS 0x04000000UL
#define CONF_CLONE_NEWIPC 0x08000000UL
#define CONF_CLONE_NEWUSER 0x10000000UL
#define CONF_CLONE_NEWPID 0x20000000UL
#define CLONE_ARGS_SIZE_VER0 64
/* The first real-time signal of the kernel, whatever a libc reserves. */
#define PFD_SIGRT 34
/* A number no task has. */
#define PFD_NO_PID 4000000L
#define PFD_BUF 512

struct pfd_clone_args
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

static long pfd_open(long pid, long flags)
{
	return S2(NR_PIDFD_OPEN, pid, flags);
}

static long pfd_signal(long pfd, int sig, siginfo_t *info, long flags)
{
	return S4(NR_PIDFD_SEND_SIGNAL, pfd, sig, info, flags);
}

static void pfd_post(int fd)
{
	(void)S3(SYS_write, fd, "x", 1);
}

static int pfd_wait(int fd)
{
	char c;

	return S3(SYS_read, fd, &c, 1) == 1;
}

/* A child that waits until @down is written or closed, then exits 0. */
static long pfd_child(int down[2])
{
	long pid;

	if (S2(SYS_pipe2, down, 0) != 0)
		return -1;
	pid = rt_fork();
	if (pid == 0)
	{
		S1(SYS_close, down[1]);
		(void)pfd_wait(down[0]);
		rt_exit(0);
	}
	S1(SYS_close, down[0]);
	return pid;
}

/* The poll(2) events of @fd now. */
static long pfd_events(long fd, long ms)
{
	struct pollfd pf = { .fd = (int)fd, .events = POLLIN, .revents = 0 };
	struct timespec ts = { .tv_sec = ms / 1000,
			       .tv_nsec = (ms % 1000) * 1000000L };
	long n = S5(SYS_ppoll, &pf, 1, &ts, 0, 8);

	return n < 0 ? n : n == 0 ? 0 : pf.revents;
}

/* /proc/self/fdinfo/@fd into @buf. */
static long pfd_fdinfo(long fd, char *buf, long cap)
{
	char path[64] = "/proc/self/fdinfo/";
	long n = 0;
	long r;
	long f;

	rt_catn(path, sizeof(path), fd);
	f = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	if (f < 0)
		return f;
	while (n < cap - 1 && (r = S3(SYS_read, f, buf + n, cap - 1 - n)) > 0)
		n += r;
	S1(SYS_close, f);
	buf[n] = '\0';
	return n;
}

static int pfd_contains(const char *hay, const char *needle)
{
	size_t n = rt_strlen(needle);

	for (; *hay; hay++)
		if (rt_memeq(hay, needle, n))
			return 1;
	return 0;
}

/* The fdinfo of @fd has the line "<key>\t<a>[\t<b>]". */
static int pfd_fdinfo_has(long fd, const char *key, long a, long b, int two)
{
	char buf[PFD_BUF];
	char line[64] = "\n";

	rt_cat(line, sizeof(line), key);
	rt_cat(line, sizeof(line), "\t");
	rt_catn(line, sizeof(line), a);
	if (two)
	{
		rt_cat(line, sizeof(line), "\t");
		rt_catn(line, sizeof(line), b);
	}
	rt_cat(line, sizeof(line), "\n");
	/* The leading newline: fdinfo starts with "pos:". */
	return pfd_fdinfo(fd, buf, sizeof(buf)) > 0 && pfd_contains(buf, line);
}

/* waitid(P_PIDFD, @pfd) into @info: its result. */
static long pfd_waitid(long pfd, siginfo_t *info, int options)
{
	rt_fill(info, 0, sizeof(*info));
	return S5(SYS_waitid, CONF_P_PIDFD, pfd, info, options, 0);
}

/*
 * pidfd_open(2), poll(2), fdinfo, pidfd_send_signal(2) and
 * waitid(P_PIDFD): a pidfd names its process until it is closed, readable
 * once the process exited, hung up once it was reaped.
 */
int pidfd_open_poll_wait(void)
{
	int down[2];
	int p[2];
	siginfo_t info;
	long pfd;
	long pid;

	EXPECT_ERR(pfd_open(0, 0), EINVAL);
	EXPECT_ERR(pfd_open(-1, 0), EINVAL);
	EXPECT_ERR(pfd_open(S0(SYS_getpid), 1), EINVAL);
	EXPECT_ERR(pfd_open(PFD_NO_PID, 0), ESRCH);
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	EXPECT_ERR(pfd_signal(p[0], 0, 0, 0), EBADF);
	EXPECT_ERR(S5(SYS_waitid, CONF_P_PIDFD, p[0], &info, WEXITED, 0),
		   EBADF);
	EXPECT_ERR(S5(SYS_waitid, CONF_P_PIDFD, -1, &info, WEXITED, 0),
		   EINVAL);
	S1(SYS_close, p[0]);
	S1(SYS_close, p[1]);

	OK(pid, pfd_child(down));
	OK(pfd, pfd_open(pid, 0));
	EXPECT(S3(SYS_fcntl, pfd, F_GETFD, 0), FD_CLOEXEC);
	CHECK(pfd_fdinfo_has(pfd, "Pid:", pid, 0, 0));
	CHECK(pfd_fdinfo_has(pfd, "NSpid:", pid, 0, 0));
	EXPECT(pfd_events(pfd, 0), 0);
	EXPECT_ERR(pfd_signal(pfd, 0, 0, 3), EINVAL);
	EXPECT_ERR(pfd_signal(pfd, 0, 0, 8), EINVAL);
	EXPECT(pfd_signal(pfd, 0, 0, 0), 0);
	EXPECT(pfd_waitid(pfd, &info, WEXITED | WNOHANG), 0);
	EXPECT((long)info.si_pid, 0);
	EXPECT(pfd_signal(pfd, SIGKILL, 0, PFD_SIGNAL_THREAD_GROUP), 0);
	/* Exited, not reaped: readable only. */
	EXPECT(pfd_events(pfd, WAIT_MS), POLLIN);
	EXPECT(pfd_signal(pfd, 0, 0, 0), 0);
	EXPECT(pfd_waitid(pfd, &info, WEXITED), 0);
	EXPECT((long)info.si_pid, pid);
	EXPECT((long)info.si_code, CLD_KILLED);
	EXPECT((long)info.si_status, SIGKILL);
	/* Reaped: hung up, no task to signal or wait for. */
	EXPECT(pfd_events(pfd, 0), POLLIN | POLLHUP);
	EXPECT_ERR(pfd_signal(pfd, 0, 0, 0), ESRCH);
	EXPECT_ERR(pfd_waitid(pfd, &info, WEXITED), ECHILD);
	CHECK(pfd_fdinfo_has(pfd, "Pid:", -1, 0, 0));
	S1(SYS_close, pfd);
	S1(SYS_close, down[1]);

	/* A nonblocking pidfd: EAGAIN without WNOHANG, 0 with it. */
	OK(pid, pfd_child(down));
	OK(pfd, pfd_open(pid, PFD_NONBLOCK));
	EXPECT_ERR(pfd_waitid(pfd, &info, WEXITED), EAGAIN);
	EXPECT(pfd_waitid(pfd, &info, WEXITED | WNOHANG), 0);
	S1(SYS_close, down[1]);
	EXPECT(pfd_events(pfd, WAIT_MS), POLLIN);
	EXPECT(pfd_waitid(pfd, &info, WEXITED), 0);
	EXPECT((long)info.si_pid, pid);
	EXPECT((long)info.si_status, 0);
	S1(SYS_close, pfd);
	return CONF_PASS;
}

/* The next PFD_SIGRT, blocked, into @info: 0 or -1. */
static long pfd_sigwait(siginfo_t *info)
{
	unsigned long set = SIGBIT(PFD_SIGRT);
	struct timespec ts = { .tv_sec = WAIT_MS / 1000, .tv_nsec = 0 };

	return S4(SYS_rt_sigtimedwait, &set, info, &ts, sizeof(set)) ==
			       PFD_SIGRT ? 0 : -1;
}

/* Takes a kill(2)-like and a sigqueue(3)-like PFD_SIGRT from @parent. */
static int signal_child(int up, long parent)
{
	siginfo_t info;

	pfd_post(up);
	if (pfd_sigwait(&info) != 0 || info.si_code != SI_USER ||
	    info.si_pid != parent || info.si_uid != S0(SYS_getuid))
		return 10;
	if (pfd_sigwait(&info) != 0 || info.si_code != SI_QUEUE ||
	    info.si_pid != 4242 || info.si_value.sival_int != 99)
		return 11;
	return CHILD_OK;
}

/*
 * The init of a new pid namespace with a pidfd on its parent: a task the
 * init's namespace does not see takes no signal through it (EINVAL).
 */
static int signal_init(long pfd)
{
	return pfd_signal(pfd, 0, 0, 0) == -EINVAL ? CHILD_OK : 20;
}

/*
 * pidfd_send_signal(2): a kill(2) siginfo without one, the caller's one
 * otherwise (si_code SI_QUEUE; a kernel one only to itself), and EINVAL
 * for a task outside the caller's pid namespace.
 */
int pidfd_send_signal_info(void)
{
	unsigned long set = SIGBIT(PFD_SIGRT);
	long self = S0(SYS_getpid);
	siginfo_t info;
	int status;
	int up[2];
	long pfd;
	long pid;

	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, sizeof(set)), 0);
	EXPECT(S2(SYS_pipe2, up, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(signal_child(up[1], self));
	S1(SYS_close, up[1]);
	OK(pfd, pfd_open(pid, 0));
	CHECK(pfd_wait(up[0]));
	S1(SYS_close, up[0]);
	EXPECT(pfd_signal(pfd, PFD_SIGRT, 0, 0), 0);
	rt_fill(&info, 0, sizeof(info));
	info.si_signo = PFD_SIGRT;
	info.si_code = SI_USER;
	EXPECT_ERR(pfd_signal(pfd, PFD_SIGRT, &info, 0), EPERM);
	info.si_code = SI_QUEUE;
	EXPECT_ERR(pfd_signal(pfd, PFD_SIGRT + 1, &info, 0), EINVAL);
	info.si_pid = 4242;
	info.si_value.sival_int = 99;
	EXPECT(pfd_signal(pfd, PFD_SIGRT, &info, 0), 0);
	EXPECT(pfd_waitid(pfd, &info, WEXITED), 0);
	EXPECT((long)info.si_status, CHILD_OK);
	S1(SYS_close, pfd);

	/* Itself, with a kernel si_code. */
	OK(pfd, pfd_open(self, 0));
	rt_fill(&info, 0, sizeof(info));
	info.si_signo = PFD_SIGRT;
	info.si_code = SI_USER;
	info.si_pid = 77;
	EXPECT(pfd_signal(pfd, PFD_SIGRT, &info, PFD_SIGNAL_THREAD), 0);
	EXPECT(pfd_sigwait(&info), 0);
	EXPECT((long)info.si_pid, 77);

	OK(pid, S5(SYS_clone, CONF_CLONE_NEWPID | SIGCHLD, 0, 0, 0, 0));
	if (pid == 0)
		rt_exit(signal_init(pfd));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), CHILD_OK);
	S1(SYS_close, pfd);
	EXPECT(S4(SYS_rt_sigprocmask, SIG_UNBLOCK, &set, 0, sizeof(set)), 0);
	return CONF_PASS;
}

/*
 * clone(2) and clone3(2) with CLONE_PIDFD: the pidfd lands where
 * parent_tid (clone) or pidfd (clone3) point, close-on-exec, before the
 * child runs. clone(2) cannot also set the parent tid there.
 */
int pidfd_clone(void)
{
	struct pfd_clone_args args;
	siginfo_t info;
	int pfd = -1;
	long pid;

	EXPECT_ERR(S5(SYS_clone, CONF_CLONE_PIDFD | CONF_CLONE_PARENT_SETTID |
				   SIGCHLD, 0, &pfd, 0, 0),
		   EINVAL);
	EXPECT_ERR(S5(SYS_clone, CONF_CLONE_PIDFD | SIGCHLD, 0,
		      (int *)RT_KERNEL_ADDR_A, 0, 0),
		   EFAULT);
	OK(pid, S5(SYS_clone, CONF_CLONE_PIDFD | SIGCHLD, 0, &pfd, 0, 0));
	if (pid == 0)
		rt_exit(CHILD_OK);
	CHECK(pfd >= 0);
	EXPECT(S3(SYS_fcntl, pfd, F_GETFD, 0), FD_CLOEXEC);
	CHECK(pfd_fdinfo_has(pfd, "Pid:", pid, 0, 0));
	EXPECT(pfd_waitid(pfd, &info, WEXITED), 0);
	EXPECT((long)info.si_pid, pid);
	EXPECT((long)info.si_status, CHILD_OK);
	S1(SYS_close, pfd);

	pfd = -1;
	rt_fill(&args, 0, sizeof(args));
	args.flags = CONF_CLONE_PIDFD;
	args.pidfd = (unsigned long long)(uintptr_t)&pfd;
	args.exit_signal = SIGCHLD;
	OK(pid, S2(SYS_clone3, &args, CLONE_ARGS_SIZE_VER0));
	if (pid == 0)
		rt_exit(CHILD_OK + 1);
	CHECK(pfd >= 0);
	EXPECT(pfd_events(pfd, WAIT_MS), POLLIN);
	EXPECT(pfd_waitid(pfd, &info, WEXITED), 0);
	EXPECT((long)info.si_pid, pid);
	EXPECT((long)info.si_status, CHILD_OK + 1);
	S1(SYS_close, pfd);
	return CONF_PASS;
}

/* Opens an eventfd holding 5, says its number on @up, waits on @down. */
static int getfd_owner(int up, int down)
{
	long efd = S2(SYS_eventfd2, 5, 0);

	if (efd < 0)
		return 10;
	(void)S3(SYS_write, up, &efd, sizeof(efd));
	return pfd_wait(down) ? CHILD_OK : 11;
}

/* Without the right to trace @parent, no descriptor of it (EPERM). */
static int getfd_stranger(long parent)
{
	long pfd;

	if (S3(SYS_setresuid, CHILD_UID, CHILD_UID, CHILD_UID) != 0)
		return 20;
	pfd = pfd_open(parent, 0);
	if (pfd < 0)
		return 21;
	return S3(NR_PIDFD_GETFD, pfd, 0, 0) == -EPERM ? CHILD_OK : 22;
}

/* pidfd_getfd(2): a close-on-exec copy of another process's descriptor. */
int pidfd_getfd(void)
{
	unsigned long long v = 0;
	siginfo_t info;
	int up[2];
	int down[2];
	long efd = -1;
	long pfd;
	long fd;
	long pid;
	int status;

	EXPECT(S2(SYS_pipe2, up, 0), 0);
	EXPECT(S2(SYS_pipe2, down, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(getfd_owner(up[1], down[0]));
	S1(SYS_close, up[1]);
	S1(SYS_close, down[0]);
	OK(pfd, pfd_open(pid, 0));
	EXPECT(S3(SYS_read, up[0], &efd, sizeof(efd)), (long)sizeof(efd));
	EXPECT_ERR(S3(NR_PIDFD_GETFD, pfd, efd, 1), EINVAL);
	EXPECT_ERR(S3(NR_PIDFD_GETFD, up[0], efd, 0), EBADF);
	EXPECT_ERR(S3(NR_PIDFD_GETFD, pfd, 999, 0), EBADF);
	OK(fd, S3(NR_PIDFD_GETFD, pfd, efd, 0));
	EXPECT(S3(SYS_fcntl, fd, F_GETFD, 0), FD_CLOEXEC);
	EXPECT(S3(SYS_read, fd, &v, sizeof(v)), (long)sizeof(v));
	EXPECT((long)v, 5);
	S1(SYS_close, fd);
	pfd_post(down[1]);
	EXPECT(pfd_waitid(pfd, &info, WEXITED), 0);
	EXPECT((long)info.si_status, CHILD_OK);
	EXPECT_ERR(S3(NR_PIDFD_GETFD, pfd, efd, 0), ESRCH);
	S1(SYS_close, pfd);
	S1(SYS_close, up[0]);
	S1(SYS_close, down[1]);

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(getfd_stranger(S0(SYS_getppid)));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), CHILD_OK);
	return CONF_PASS;
}

static int pfd_uts_is(const char *name)
{
	struct utsname u;

	return S1(SYS_uname, &u) == 0 && rt_streq(u.nodename, name);
}

/* The init of new UTS, IPC and pid namespaces, named "pidfd-ns". */
static int setns_target(int up, int down)
{
	if (S2(SYS_sethostname, "pidfd-ns", 8) != 0)
		return 10;
	pfd_post(up);
	return pfd_wait(down) ? CHILD_OK : 11;
}

/*
 * Joins the namespaces of the task @pfd names: none for no kind or one IR0
 * has not; UTS, IPC and pid together, the pid one for its children.
 */
static int setns_joiner(long pfd)
{
	int status;
	long pid;

	if (S2(SYS_setns, pfd, 0) != -EINVAL ||
	    S2(SYS_setns, pfd, CONF_CLONE_NEWUSER | CONF_CLONE_NEWUTS) != -EINVAL)
		return 20;
	if (pfd_uts_is("pidfd-ns"))
		return 24;
	if (S2(SYS_setns, pfd, CONF_CLONE_NEWUTS | CONF_CLONE_NEWIPC |
				       CONF_CLONE_NEWPID) != 0)
		return 21;
	if (!pfd_uts_is("pidfd-ns"))
		return 22;
	pid = rt_fork();
	if (pid == 0)
		rt_exit(S0(SYS_getpid) == 2 ? 0 : 1);
	if (pid <= 0 || conf_child_status(pid, &status, WAIT_MS) != pid ||
	    RT_EXITCODE(status) != 0)
		return 23;
	return CHILD_OK;
}

/*
 * setns(2) with a pidfd and a set of CLONE_NEW* kinds: the caller joins
 * them all at once; ESRCH once the task exited.
 */
int pidfd_setns(void)
{
	struct utsname u;
	int up[2];
	int down[2];
	siginfo_t info;
	long pfd;
	long pid;
	long joiner;
	int status;

	EXPECT(S1(SYS_uname, &u), 0);
	EXPECT(S2(SYS_pipe2, up, 0), 0);
	EXPECT(S2(SYS_pipe2, down, 0), 0);
	OK(pid, S5(SYS_clone, CONF_CLONE_NEWUTS | CONF_CLONE_NEWIPC |
				      CONF_CLONE_NEWPID | SIGCHLD,
		   0, 0, 0, 0));
	if (pid == 0)
		rt_exit(setns_target(up[1], down[0]));
	S1(SYS_close, up[1]);
	S1(SYS_close, down[0]);
	OK(pfd, pfd_open(pid, 0));
	CHECK(pfd_wait(up[0]));
	/* Its numbers here and in its own namespace. */
	CHECK(pfd_fdinfo_has(pfd, "NSpid:", pid, 1, 1));
	OK(joiner, rt_fork());
	if (joiner == 0)
		rt_exit(setns_joiner(pfd));
	EXPECT(conf_child_status(joiner, &status, WAIT_MS), joiner);
	EXPECT(RT_EXITCODE(status), CHILD_OK);
	CHECK(!pfd_uts_is("pidfd-ns"));
	pfd_post(down[1]);
	EXPECT(pfd_waitid(pfd, &info, WEXITED), 0);
	EXPECT((long)info.si_status, CHILD_OK);
	EXPECT_ERR(S2(SYS_setns, pfd, CONF_CLONE_NEWUTS), ESRCH);
	S1(SYS_close, pfd);
	S1(SYS_close, up[0]);
	S1(SYS_close, down[1]);
	return CONF_PASS;
}
