/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_mqueue.c
 * Description: POSIX message queues: mq_open(3), mq_unlink(3),
 *              mq_timedsend(3), mq_timedreceive(3), mq_notify(3),
 *              mq_getsetattr(2), the mqueue filesystem, IPC namespaces and
 *              the /proc/sys/fs/mqueue limits.
 */

#include "conf.h"
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>

#define WAIT_MS 5000L
#define CHILD_OK 7
#define CHILD_UID 1000
#define MQ_SIGRT 35
#define MQ_BUF 256
/* include/uapi/asm-generic/unistd.h and asm/unistd_64.h */
#if defined(__x86_64__)
#define NR_MQ_OPEN 240
#else
#define NR_MQ_OPEN 180
#endif
#define NR_MQ_UNLINK (NR_MQ_OPEN + 1)
#define NR_MQ_TIMEDSEND (NR_MQ_OPEN + 2)
#define NR_MQ_TIMEDRECEIVE (NR_MQ_OPEN + 3)
#define NR_MQ_NOTIFY (NR_MQ_OPEN + 4)
#define NR_MQ_GETSETATTR (NR_MQ_OPEN + 5)
#define CONF_CLONE_NEWIPC 0x08000000UL
#define CONF_SIGEV_SIGNAL 0
#define CONF_SI_MESGQ (-3)

struct conf_mq_attr
{
	long mq_flags;
	long mq_maxmsg;
	long mq_msgsize;
	long mq_curmsgs;
	long reserved[4];
};

struct conf_sigevent
{
	unsigned long value;
	int signo;
	int notify;
	char pad[64 - 16];
};

static long mq_open4(const char *name, long oflag, long maxmsg, long msgsize)
{
	struct conf_mq_attr a;

	rt_fill(&a, 0, sizeof(a));
	a.mq_maxmsg = maxmsg;
	a.mq_msgsize = msgsize;
	return S4(NR_MQ_OPEN, name, oflag, 0600, maxmsg ? &a : 0);
}

static long mq_send(long q, const char *msg, long len, long prio,
		    const struct timespec *abs)
{
	return S5(NR_MQ_TIMEDSEND, q, msg, len, prio, abs);
}

static long mq_recv(long q, char *buf, long len, unsigned int *prio,
		    const struct timespec *abs)
{
	return S5(NR_MQ_TIMEDRECEIVE, q, buf, len, prio, abs);
}

/* The realtime clock @ms from now. */
static void mq_abs(struct timespec *ts, long ms)
{
	(void)S2(SYS_clock_gettime, CLOCK_REALTIME, ts);
	ts->tv_nsec += (ms % 1000) * 1000000L;
	ts->tv_sec += ms / 1000 + ts->tv_nsec / 1000000000L;
	ts->tv_nsec %= 1000000000L;
}

static long mq_attr_of(long q, struct conf_mq_attr *a)
{
	return S3(NR_MQ_GETSETATTR, q, 0, a);
}

static long mq_events(long fd)
{
	struct pollfd pf = { .fd = (int)fd, .events = POLLIN | POLLOUT };
	struct timespec ts = { 0, 0 };
	long n = S5(SYS_ppoll, &pf, 1, &ts, 0, 8);

	return n < 0 ? n : pf.revents;
}

static int mq_starts(long fd, const char *want)
{
	char buf[MQ_BUF];
	long n = S3(SYS_read, fd, buf, sizeof(buf) - 1);

	if (n <= 0)
		return 0;
	buf[n] = '\0';
	return rt_memeq(buf, want, rt_strlen(want));
}

/* A late sender: one message, @ms after it starts. */
static int mq_late_sender(const char *name, long ms)
{
	long q = S4(NR_MQ_OPEN, name, O_WRONLY, 0, 0);

	rt_sleep_ms(ms);
	return q >= 0 && mq_send(q, "late", 4, 3, 0) == 0 ? CHILD_OK : 1;
}

/*
 * mq_open(3) names, limits and modes; messages by priority, FIFO within
 * one; full and empty queues: EAGAIN, ETIMEDOUT, or a wait for the peer.
 */
int mq_send_receive(void)
{
	char name[300];
	struct conf_mq_attr a;
	struct timespec ts;
	unsigned int prio = 0;
	char buf[32];
	long q;
	long r;
	long pid;
	int status;
	int i;

	(void)S1(NR_MQ_UNLINK, "conf-mq");
	EXPECT_ERR(S4(NR_MQ_OPEN, "conf-mq", O_RDWR, 0, 0), ENOENT);
	EXPECT_ERR(mq_open4("", O_RDWR | O_CREAT, 0, 0), EACCES);
	EXPECT_ERR(mq_open4("a/b", O_RDWR | O_CREAT, 0, 0), EACCES);
	rt_fill(name, 'n', sizeof(name) - 1);
	name[sizeof(name) - 1] = '\0';
	EXPECT_ERR(mq_open4(name, O_RDWR | O_CREAT, 0, 0), ENAMETOOLONG);
	EXPECT_ERR(mq_open4("conf-mq", O_RDWR | O_CREAT, -1, 16), EINVAL);
	EXPECT_ERR(mq_open4("conf-mq", 3 | O_CREAT, 4, 16), EINVAL);
	OK(q, mq_open4("conf-mq", O_RDWR | O_CREAT | O_EXCL, 4, 16));
	EXPECT_ERR(mq_open4("conf-mq", O_RDWR | O_CREAT | O_EXCL, 4, 16), EEXIST);
	EXPECT(mq_attr_of(q, &a), 0);
	EXPECT(a.mq_flags, 0);
	EXPECT(a.mq_maxmsg, 4);
	EXPECT(a.mq_msgsize, 16);
	EXPECT(a.mq_curmsgs, 0);
	EXPECT(mq_events(q), POLLOUT);
	CHECK(mq_starts(q, "QSIZE:0 "));

	EXPECT_ERR(mq_send(q, "x", 17, 0, 0), EMSGSIZE);
	EXPECT_ERR(mq_send(q, "x", 1, 32768, 0), EINVAL);
	EXPECT(mq_send(q, "a", 1, 1, 0), 0);
	EXPECT(mq_send(q, "bb", 2, 5, 0), 0);
	EXPECT(mq_send(q, "c", 1, 1, 0), 0);
	EXPECT(mq_events(q), POLLIN | POLLOUT);
	EXPECT_ERR(mq_recv(q, buf, 15, &prio, 0), EMSGSIZE);
	EXPECT(mq_recv(q, buf, sizeof(buf), &prio, 0), 2);
	CHECK(buf[0] == 'b' && prio == 5);
	EXPECT(mq_recv(q, buf, sizeof(buf), &prio, 0), 1);
	CHECK(buf[0] == 'a' && prio == 1);
	EXPECT(mq_recv(q, buf, sizeof(buf), &prio, 0), 1);
	CHECK(buf[0] == 'c' && prio == 1);

	/* Empty: a timeout, a nonblocking EAGAIN, a bad time. */
	mq_abs(&ts, 30);
	EXPECT_ERR(mq_recv(q, buf, sizeof(buf), 0, &ts), ETIMEDOUT);
	ts.tv_nsec = 1000000000L;
	EXPECT_ERR(mq_recv(q, buf, sizeof(buf), 0, &ts), EINVAL);
	rt_fill(&a, 0, sizeof(a));
	a.mq_flags = O_NONBLOCK;
	EXPECT(S3(NR_MQ_GETSETATTR, q, &a, 0), 0);
	EXPECT_ERR(mq_recv(q, buf, sizeof(buf), 0, 0), EAGAIN);
	a.mq_flags = 1;
	EXPECT_ERR(S3(NR_MQ_GETSETATTR, q, &a, 0), EINVAL);
	for (i = 0; i < 4; i++)
		EXPECT(mq_send(q, "f", 1, 0, 0), 0);
	EXPECT_ERR(mq_send(q, "f", 1, 0, 0), EAGAIN);
	EXPECT(mq_attr_of(q, &a), 0);
	EXPECT(a.mq_flags, O_NONBLOCK);
	EXPECT(a.mq_curmsgs, 4);
	EXPECT(S3(SYS_lseek, q, 0, SEEK_SET), 0);
	CHECK(mq_starts(q, "QSIZE:4 "));
	a.mq_flags = 0;
	EXPECT(S3(NR_MQ_GETSETATTR, q, &a, 0), 0);
	mq_abs(&ts, 30);
	EXPECT_ERR(mq_send(q, "f", 1, 0, &ts), ETIMEDOUT);
	for (i = 0; i < 4; i++)
		EXPECT(mq_recv(q, buf, sizeof(buf), 0, 0), 1);

	/* A blocked receiver takes what a later sender sends. */
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(mq_late_sender("conf-mq", 50));
	mq_abs(&ts, WAIT_MS);
	OK(r, mq_recv(q, buf, sizeof(buf), &prio, &ts));
	EXPECT(r, 4);
	CHECK(rt_memeq(buf, "late", 4) && prio == 3);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), CHILD_OK);

	/* The name goes, the open queue stays. */
	EXPECT(S1(NR_MQ_UNLINK, "conf-mq"), 0);
	EXPECT_ERR(S1(NR_MQ_UNLINK, "conf-mq"), ENOENT);
	EXPECT_ERR(S4(NR_MQ_OPEN, "conf-mq", O_RDWR, 0, 0), ENOENT);
	EXPECT(mq_send(q, "z", 1, 0, 0), 0);
	EXPECT(mq_recv(q, buf, sizeof(buf), 0, 0), 1);
	S1(SYS_close, q);

	/* Without O_CREAT a reader cannot send; O_CLOEXEC reaches the fd. */
	OK(q, mq_open4("conf-mq", O_RDONLY | O_CREAT | O_CLOEXEC, 0, 0));
	EXPECT(S3(SYS_fcntl, q, F_GETFD, 0), FD_CLOEXEC);
	EXPECT_ERR(mq_send(q, "z", 1, 0, 0), EBADF);
	EXPECT(mq_attr_of(q, &a), 0);
	EXPECT(a.mq_maxmsg, 10);
	EXPECT(a.mq_msgsize, 8192);
	S1(SYS_close, q);
	EXPECT(S1(NR_MQ_UNLINK, "conf-mq"), 0);
	EXPECT_ERR(mq_send(0, "z", 1, 0, 0), EBADF);
	return CONF_PASS;
}

static void mq_handler(int sig)
{
	(void)sig;
}

static long mq_sigwait(siginfo_t *info, long ms)
{
	unsigned long set = SIGBIT(MQ_SIGRT);
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	return S4(SYS_rt_sigtimedwait, &set, info, &ts, sizeof(set));
}

/* A second process cannot take a registration someone holds. */
static int notify_rival(long q)
{
	struct conf_sigevent ev;

	rt_fill(&ev, 0, sizeof(ev));
	ev.notify = CONF_SIGEV_SIGNAL;
	ev.signo = MQ_SIGRT;
	return S2(NR_MQ_NOTIFY, q, &ev) == -EBUSY ? CHILD_OK : 1;
}

/*
 * mq_notify(3): the first message into an empty queue signals the
 * registered process once (SI_MESGQ, sigev_value, the sender's pid); one
 * registration per queue; NULL or the owner's close drops it.
 */
int mq_notify_signal(void)
{
	unsigned long set = SIGBIT(MQ_SIGRT);
	struct conf_sigevent ev;
	siginfo_t info;
	char buf[MQ_BUF];
	char want[64] = "NOTIFY_PID:";
	long self = S0(SYS_getpid);
	long q;
	long pid;
	int status;

	EXPECT(rt_sigaction(MQ_SIGRT, mq_handler, 0, 0), 0);
	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, sizeof(set)), 0);
	(void)S1(NR_MQ_UNLINK, "conf-mq-notify");
	OK(q, mq_open4("conf-mq-notify", O_RDWR | O_CREAT, 4, 16));
	rt_fill(&ev, 0, sizeof(ev));
	ev.notify = 9;
	EXPECT_ERR(S2(NR_MQ_NOTIFY, q, &ev), EINVAL);
	ev.notify = CONF_SIGEV_SIGNAL;
	ev.signo = MQ_SIGRT;
	ev.value = 55;
	EXPECT(S2(NR_MQ_NOTIFY, q, &ev), 0);
	EXPECT_ERR(S2(NR_MQ_NOTIFY, q, &ev), EBUSY);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(notify_rival(q));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), CHILD_OK);
	OK(status, S3(SYS_read, q, buf, sizeof(buf) - 1));
	buf[status] = '\0';
	rt_catn(want, sizeof(want), self);
	{
		size_t n = rt_strlen(want);
		int found = 0;
		int i;

		for (i = 0; buf[i]; i++)
			found |= rt_memeq(buf + i, want, n);
		CHECK(found);
	}

	EXPECT(mq_send(q, "m", 1, 0, 0), 0);
	rt_fill(&info, 0, sizeof(info));
	EXPECT(mq_sigwait(&info, WAIT_MS), MQ_SIGRT);
	EXPECT((long)info.si_code, CONF_SI_MESGQ);
	EXPECT((long)info.si_pid, self);
	EXPECT((long)info.si_value.sival_int, 55);
	/* Once: the registration went with it. */
	EXPECT(mq_recv(q, buf, sizeof(buf), 0, 0), 1);
	EXPECT(mq_send(q, "m", 1, 0, 0), 0);
	EXPECT_ERR(mq_sigwait(&info, 50), EAGAIN);
	EXPECT(mq_recv(q, buf, sizeof(buf), 0, 0), 1);
	/* NULL drops one. */
	EXPECT(S2(NR_MQ_NOTIFY, q, &ev), 0);
	EXPECT(S2(NR_MQ_NOTIFY, q, 0), 0);
	EXPECT(mq_send(q, "m", 1, 0, 0), 0);
	EXPECT_ERR(mq_sigwait(&info, 50), EAGAIN);
	EXPECT(mq_recv(q, buf, sizeof(buf), 0, 0), 1);
	/* The owner's close drops it too: another may register. */
	EXPECT(S2(NR_MQ_NOTIFY, q, &ev), 0);
	S1(SYS_close, q);
	OK(q, S4(NR_MQ_OPEN, "conf-mq-notify", O_RDWR, 0, 0));
	EXPECT(S2(NR_MQ_NOTIFY, q, &ev), 0);
	S1(SYS_close, q);
	EXPECT(S1(NR_MQ_UNLINK, "conf-mq-notify"), 0);
	EXPECT(S4(SYS_rt_sigprocmask, SIG_UNBLOCK, &set, 0, sizeof(set)), 0);
	return CONF_PASS;
}

static int mq_exists(const char *path)
{
	return S4(SYS_faccessat, AT_FDCWD, path, F_OK, 0) == 0;
}

/* /proc/sys/fs/mqueue/@name holds @v. */
static int mq_sysctl_is(const char *name, long v)
{
	char path[80] = "/proc/sys/fs/mqueue/";
	char buf[32];
	long fd;
	long n;

	rt_cat(path, sizeof(path), name);
	fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	if (fd < 0)
		return 0;
	n = S3(SYS_read, fd, buf, sizeof(buf) - 1);
	S1(SYS_close, fd);
	if (n <= 0)
		return 0;
	buf[n] = '\0';
	return rt_atol(buf) == v;
}

static long mq_sysctl_set(const char *name, const char *v)
{
	char path[80] = "/proc/sys/fs/mqueue/";
	long fd;
	long n;

	rt_cat(path, sizeof(path), name);
	fd = S4(SYS_openat, AT_FDCWD, path, O_WRONLY, 0);
	if (fd < 0)
		return fd;
	n = S3(SYS_write, fd, v, rt_strlen(v));
	S1(SYS_close, fd);
	return n;
}

/*
 * A new IPC namespace: none of its parent's queues, its own limits, and
 * its own mqueue mount.
 */
static int mq_ns_child(void)
{
	long q;

	if (S4(NR_MQ_OPEN, "conf-mq-fs", O_RDWR, 0, 0) != -ENOENT)
		return 10;
	if (S5(SYS_mount, "none", "mqns", "mqueue", 0, 0) != 0 ||
	    mq_exists("mqns/conf-mq-fs"))
		return 11;
	if (!mq_sysctl_is("msg_max", 10) || mq_sysctl_set("msg_max", "5") != 1 ||
	    mq_sysctl_set("msg_max", "0") != -EINVAL ||
	    mq_sysctl_set("queues_max", "1") != 1)
		return 12;
	if (S3(SYS_setresuid, CHILD_UID, CHILD_UID, CHILD_UID) != 0)
		return 13;
	/* Over msg_max without CAP_SYS_RESOURCE; one queue at most. */
	if (mq_open4("ns-a", O_RDWR | O_CREAT, 6, 16) != -EINVAL)
		return 14;
	q = mq_open4("ns-a", O_RDWR | O_CREAT, 5, 16);
	if (q < 0 || mq_open4("ns-b", O_RDWR | O_CREAT, 5, 16) != -ENOSPC)
		return 15;
	if (!mq_exists("mqns/ns-a"))
		return 16;
	return CHILD_OK;
}

/*
 * The mqueue filesystem: a file per queue of the mounter's namespace,
 * with the status line; open(O_CREAT) makes a queue and unlink(2)
 * removes one.
 */
int mq_filesystem(void)
{
	struct conf_mq_attr a;
	struct stat st;
	char buf[MQ_BUF];
	long q;
	long fd;
	long n;
	long pid;
	int status;

	(void)S1(NR_MQ_UNLINK, "conf-mq-fs");
	(void)S1(NR_MQ_UNLINK, "conf-mq-made");
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "mq", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "mqns", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "mq", "mqueue", 0, 0), 0);
	OK(q, mq_open4("conf-mq-fs", O_RDWR | O_CREAT, 4, 16));
	EXPECT(mq_send(q, "hello", 5, 0, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "mq", &st, 0), 0);
	EXPECT((long)(st.st_mode & 07777), 01777);
	CHECK(S_ISDIR(st.st_mode));
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "mq/conf-mq-fs", &st, 0), 0);
	CHECK(S_ISREG(st.st_mode));
	EXPECT((long)(st.st_mode & 0777), 0600);
	OK(fd, S4(SYS_openat, AT_FDCWD, "mq/conf-mq-fs", O_RDONLY, 0));
	OK(n, S3(SYS_read, fd, buf, sizeof(buf) - 1));
	buf[n] = '\0';
	CHECK(rt_memeq(buf, "QSIZE:5 ", 8));
	S1(SYS_close, fd);

	OK(fd, S4(SYS_openat, AT_FDCWD, "mq/conf-mq-made", O_RDWR | O_CREAT,
		  0640));
	S1(SYS_close, fd);
	OK(fd, S4(NR_MQ_OPEN, "conf-mq-made", O_RDWR, 0, 0));
	EXPECT(mq_attr_of(fd, &a), 0);
	EXPECT(a.mq_maxmsg, 10);
	S1(SYS_close, fd);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "mq/conf-mq-made", 0), 0);
	EXPECT_ERR(S4(NR_MQ_OPEN, "conf-mq-made", O_RDWR, 0, 0), ENOENT);

	OK(pid, S5(SYS_clone, CONF_CLONE_NEWIPC | SIGCHLD, 0, 0, 0, 0));
	if (pid == 0)
		rt_exit(mq_ns_child());
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), CHILD_OK);
	/* The child's limits and mount were its namespace's. */
	CHECK(mq_sysctl_is("msg_max", 10));
	CHECK(mq_sysctl_is("queues_max", 256));
	EXPECT_ERR(S4(NR_MQ_OPEN, "ns-a", O_RDWR, 0, 0), ENOENT);

	S1(SYS_close, q);
	EXPECT(S1(NR_MQ_UNLINK, "conf-mq-fs"), 0);
	CHECK(!mq_exists("mq/conf-mq-fs"));
	EXPECT(S2(SYS_umount2, "mq", 0), 0);
	(void)S2(SYS_umount2, "mqns", 0);
	return CONF_PASS;
}
