/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: cases_poll.c
 * Description: Conformance cases for ppoll, pselect6 and epoll readiness
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <signal.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <string.h>
#include <time.h>

#define WAIT_MS 5000L
#define SIGBIT(sig) (1UL << ((sig) - 1))
/* epoll_idle_set_cost: idle watches, timed waits per batch, batches. */
#define EP_IDLE_FDS	800
#define EP_IDLE_WAITS	200
#define EP_IDLE_BATCHES	5
/* epoll instances, one per process, with an exclusive watch of one file. */
#define EP_EXCL_WAITERS	6

/* ppoll(2) over @n entries, @ms milliseconds (-1 waits forever). */
static long poll_ms(struct pollfd *fds, unsigned long n, long ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	return S5(SYS_ppoll, fds, n, ms < 0 ? 0 : &ts, 0, 8);
}

/* A pipe without writers reads as hung up, and with data still readable. */
int poll_pipe_hup(void)
{
	struct pollfd p;
	int fd[2];
	long r;

	OK(r, S2(SYS_pipe2, fd, 0));
	EXPECT(S1(SYS_close, fd[1]), 0);
	p.fd = fd[0];
	p.events = POLLIN;
	EXPECT(poll_ms(&p, 1, 0), 1);
	rt_diag("revents", p.revents);
	CHECK(p.revents == POLLHUP);
	EXPECT(S1(SYS_close, fd[0]), 0);

	OK(r, S2(SYS_pipe2, fd, 0));
	EXPECT(S3(SYS_write, fd[1], "x", 1), 1);
	EXPECT(S1(SYS_close, fd[1]), 0);
	p.fd = fd[0];
	EXPECT(poll_ms(&p, 1, 0), 1);
	CHECK(p.revents == (POLLIN | POLLHUP));
	EXPECT(S1(SYS_close, fd[0]), 0);
	return CONF_PASS;
}

/* A pipe without readers is an error to its writer (Linux pipe_poll()). */
int poll_pipe_err(void)
{
	struct pollfd p;
	int fd[2];
	long r;

	OK(r, S2(SYS_pipe2, fd, 0));
	EXPECT(S1(SYS_close, fd[0]), 0);
	p.fd = fd[1];
	p.events = POLLOUT;
	EXPECT(poll_ms(&p, 1, 0), 1);
	rt_diag("revents", p.revents);
	CHECK(p.revents == (POLLOUT | POLLERR));
	EXPECT(S1(SYS_close, fd[1]), 0);
	return CONF_PASS;
}

/* A closed fd is POLLNVAL and counts; a negative fd is skipped. */
int poll_nval(void)
{
	struct pollfd p[2];

	p[0].fd = 999;
	p[0].events = POLLIN;
	p[1].fd = -1;
	p[1].events = POLLIN;
	p[1].revents = 77;
	EXPECT(poll_ms(p, 2, 0), 1);
	CHECK(p[0].revents == POLLNVAL);
	CHECK(p[1].revents == 0);
	return CONF_PASS;
}

/* A stream socket whose peer closed is readable (EOF) and hung up. */
int poll_socket_peer_closed(void)
{
	struct pollfd p;
	int sv[2];
	long r;

	OK(r, S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv));
	p.fd = sv[0];
	p.events = POLLIN;
	EXPECT(poll_ms(&p, 1, 0), 0);
	EXPECT(S1(SYS_close, sv[1]), 0);
	EXPECT(poll_ms(&p, 1, 0), 1);
	rt_diag("revents", p.revents);
	CHECK(p.revents == (POLLIN | POLLHUP));
	p.events = POLLIN | POLLRDHUP;
	EXPECT(poll_ms(&p, 1, 0), 1);
	CHECK(p.revents == (POLLIN | POLLRDHUP | POLLHUP));
	EXPECT(S1(SYS_close, sv[0]), 0);
	return CONF_PASS;
}

/* A timeout with nothing ready returns 0 no earlier than asked. */
int poll_timeout(void)
{
	struct pollfd p;
	int fd[2];
	long t0;
	long r;

	OK(r, S2(SYS_pipe2, fd, 0));
	p.fd = fd[0];
	p.events = POLLIN;
	t0 = rt_now_ms();
	EXPECT(poll_ms(&p, 1, 40), 0);
	r = rt_now_ms() - t0;
	rt_diag("waited_ms", r);
	CHECK(r >= 39 && r < 1000);
	CHECK(p.revents == 0);
	EXPECT(S1(SYS_close, fd[0]), 0);
	EXPECT(S1(SYS_close, fd[1]), 0);
	return CONF_PASS;
}

/*
 * A poller sleeping on a pipe, a socket and an eventfd wakes when another
 * task makes each ready, well before its timeout.
 */
static int poll_wakes_on(int rfd, int wfd)
{
	struct pollfd p;
	long pid;
	long t0;
	long r;
	int status;

	pid = rt_fork();
	if (pid == 0)
	{
		unsigned long one = 1;

		rt_sleep_ms(50);
		rt_exit(S3(SYS_write, wfd, &one, sizeof(one)) > 0 ? 0 : 1);
	}
	CHECK(pid > 0);
	p.fd = rfd;
	p.events = POLLIN;
	t0 = rt_now_ms();
	EXPECT(poll_ms(&p, 1, 3000), 1);
	r = rt_now_ms() - t0;
	rt_diag("woke_after_ms", r);
	CHECK(p.revents == POLLIN);
	CHECK(r < 1500);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	return CONF_PASS;
}

int poll_wakeup(void)
{
	int fd[2];
	long efd;
	long r;

	OK(r, S2(SYS_pipe2, fd, 0));
	if (poll_wakes_on(fd[0], fd[1]) != CONF_PASS)
		return CONF_FAIL;
	EXPECT(S1(SYS_close, fd[0]), 0);
	EXPECT(S1(SYS_close, fd[1]), 0);
	OK(r, S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, fd));
	if (poll_wakes_on(fd[0], fd[1]) != CONF_PASS)
		return CONF_FAIL;
	EXPECT(S1(SYS_close, fd[0]), 0);
	EXPECT(S1(SYS_close, fd[1]), 0);
	OK(efd, S2(SYS_eventfd2, 0, 0));
	if (poll_wakes_on((int)efd, (int)efd) != CONF_PASS)
		return CONF_FAIL;
	EXPECT(S1(SYS_close, efd), 0);
	return CONF_PASS;
}

/* select(2) reads a hung-up pipe as readable and a closed fd as EBADF. */
int select_pipe_hup_ebadf(void)
{
	struct timespec ts = { 0, 0 };
	fd_set rd;
	int fd[2];
	long r;

	OK(r, S2(SYS_pipe2, fd, 0));
	EXPECT(S1(SYS_close, fd[1]), 0);
	FD_ZERO(&rd);
	FD_SET(fd[0], &rd);
	EXPECT(S6(SYS_pselect6, fd[0] + 1, &rd, 0, 0, &ts, 0), 1);
	CHECK(FD_ISSET(fd[0], &rd));
	EXPECT(S1(SYS_close, fd[0]), 0);
	FD_ZERO(&rd);
	FD_SET(fd[0], &rd);
	EXPECT_ERR(S6(SYS_pselect6, fd[0] + 1, &rd, 0, 0, &ts, 0), EBADF);
	return CONF_PASS;
}

static void select_alarm(int sig)
{
	(void)sig;
}

/*
 * select waits for a signal without sets, and with a time whose
 * milliseconds are more than an int holds.
 */
int select_long_waits(void)
{
	struct itimerval soon = { { 0, 0 }, { 0, 30000 } };
	struct timespec ts = { 4294967, 296000000 };	/* 1 << 32 ms */

	EXPECT(rt_sigaction(SIGALRM, select_alarm, 0, 0), 0);
	EXPECT(S3(SYS_setitimer, ITIMER_REAL, &soon, 0), 0);
	EXPECT_ERR(S6(SYS_pselect6, 0, 0, 0, 0, 0, 0), EINTR);
	EXPECT(S3(SYS_setitimer, ITIMER_REAL, &soon, 0), 0);
	EXPECT_ERR(S6(SYS_pselect6, 0, 0, 0, 0, &ts, 0), EINTR);
	return CONF_PASS;
}

/* A set has the longs that nfds needs, and no byte after them is touched. */
int select_set_bytes(void)
{
	struct timespec ts = { 0, 0 };
	unsigned long *set;
	int fd[2];
	char *map;
	long r;

	OK(r, S6(SYS_mmap, 0, 8192, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	map = (char *)r;
	EXPECT(S2(SYS_munmap, map + 4096, 4096), 0);
	OK(r, S2(SYS_pipe2, fd, 0));
	CHECK(fd[1] < 64);
	set = (unsigned long *)(map + 4096) - 1;
	*set = 1UL << fd[1];
	EXPECT(S6(SYS_pselect6, fd[1] + 1, 0, set, 0, &ts, 0), 1);
	CHECK(*set == 1UL << fd[1]);
	set = (unsigned long *)map;
	set[0] = 1UL << fd[0];
	set[1] = 0x5a5a;
	EXPECT(S6(SYS_pselect6, fd[1] + 1, set, 0, 0, &ts, 0), 0);
	CHECK(set[0] == 0 && set[1] == 0x5a5a);
	S1(SYS_close, fd[0]);
	S1(SYS_close, fd[1]);
	EXPECT(S2(SYS_munmap, map, 4096), 0);
	return CONF_PASS;
}

/*
 * Sets are as large as the program says, not as FD_SETSIZE; bits past the
 * descriptors that the program has place for are not looked at.
 */
int select_high_fds(void)
{
	static unsigned long rd[8192 / 64], wr[8192 / 64];
	struct timespec ts = { 0, 0 };
	struct rlimit lim;
	int fd[2];

	EXPECT(S2(SYS_getrlimit, RLIMIT_NOFILE, &lim), 0);
	if (lim.rlim_cur < 4096)
	{
		lim.rlim_cur = 4096;
		if (lim.rlim_max < 4096 ||
		    S2(SYS_setrlimit, RLIMIT_NOFILE, &lim) != 0)
			return CONF_TCONF;
	}
	EXPECT(S2(SYS_pipe2, fd, 0), 0);
	EXPECT(S3(SYS_dup3, fd[0], 3000, 0), 3000);
	EXPECT(S3(SYS_dup3, fd[1], 3001, 0), 3001);
	rd[3000 / 64] = 1UL << 3000 % 64;
	wr[3001 / 64] = 1UL << 3001 % 64;
	EXPECT(S6(SYS_pselect6, 3002, rd, wr, 0, &ts, 0), 1);
	EXPECT(rd[3000 / 64], 0);
	EXPECT(wr[3001 / 64], 1UL << 3001 % 64);
	EXPECT(S3(SYS_write, 3001, "x", 1), 1);
	rd[3000 / 64] = 1UL << 3000 % 64;
	EXPECT(S6(SYS_pselect6, 3002, rd, wr, 0, &ts, 0), 2);
	EXPECT(rd[3000 / 64], 1UL << 3000 % 64);
	/* One below the end that is closed, and none at all. */
	rd[2000 / 64] = 1UL << 2000 % 64;
	EXPECT_ERR(S6(SYS_pselect6, 3002, rd, 0, 0, &ts, 0), EBADF);
	EXPECT(S6(SYS_pselect6, 0x7fffffff, 0, 0, 0, &ts, 0), 0);
	EXPECT_ERR(S6(SYS_pselect6, -1, 0, 0, 0, &ts, 0), EINVAL);
	S1(SYS_close, 3000);
	S1(SYS_close, 3001);
	S1(SYS_close, fd[0]);
	S1(SYS_close, fd[1]);
	return CONF_PASS;
}

/* The size of epoll_create(2) is no flags; only some ISAs have the call. */
int epoll_create_size(void)
{
#ifdef SYS_epoll_create
	long fd;

	OK(fd, S1(SYS_epoll_create, 1));
	EXPECT(S3(SYS_fcntl, fd, F_GETFD, 0), 0);
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, S1(SYS_epoll_create, EPOLL_CLOEXEC));
	EXPECT(S3(SYS_fcntl, fd, F_GETFD, 0), 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT_ERR(S1(SYS_epoll_create, 0), EINVAL);
	EXPECT_ERR(S1(SYS_epoll_create, -1), EINVAL);
#endif
	return CONF_PASS;
}

/* epoll reports EPOLLHUP unasked and wakes a waiter when a pipe fills. */
int epoll_pipe_hup_wakeup(void)
{
	struct epoll_event ev;
	int fd[2];
	long ep;
	long pid;
	long r;
	int status;

	OK(ep, S1(SYS_epoll_create1, 0));
	OK(r, S2(SYS_pipe2, fd, 0));
	ev.events = EPOLLIN;
	ev.data.u64 = 7;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, fd[0], &ev), 0);
	pid = rt_fork();
	if (pid == 0)
	{
		rt_sleep_ms(50);
		rt_exit(S3(SYS_write, fd[1], "x", 1) == 1 ? 0 : 1);
	}
	CHECK(pid > 0);
	EXPECT(S6(SYS_epoll_pwait, ep, &ev, 1, 3000, 0, 8), 1);
	CHECK(ev.events == EPOLLIN && ev.data.u64 == 7);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(S1(SYS_close, fd[1]), 0);
	EXPECT(S6(SYS_epoll_pwait, ep, &ev, 1, 0, 0, 8), 1);
	rt_diag("events", (long)ev.events);
	CHECK(ev.events == (EPOLLIN | EPOLLHUP));
	EXPECT(S1(SYS_close, fd[0]), 0);
	EXPECT(S1(SYS_close, ep), 0);
	return CONF_PASS;
}

/*
 * Linux do_epoll_ctl() ORs EPOLLERR|EPOLLHUP into every ADD/MOD. A watch
 * with events=0 is how systemd-logind waits on /sys/class/tty/tty0/active;
 * closing the write end of a pipe must still wake it with EPOLLHUP.
 */
int epoll_events0_reports_hup(void)
{
	struct epoll_event ev;
	int fd[2];
	long ep;
	long r;

	OK(ep, S1(SYS_epoll_create1, 0));
	OK(r, S2(SYS_pipe2, fd, 0));
	ev.events = 0;
	ev.data.u64 = 9;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, fd[0], &ev), 0);
	EXPECT(S6(SYS_epoll_pwait, ep, &ev, 1, 0, 0, 8), 0);
	EXPECT(S1(SYS_close, fd[1]), 0);
	EXPECT(S6(SYS_epoll_pwait, ep, &ev, 1, 3000, 0, 8), 1);
	CHECK((ev.events & EPOLLHUP) && ev.data.u64 == 9);
	EXPECT(S1(SYS_close, fd[0]), 0);
	EXPECT(S1(SYS_close, ep), 0);
	return CONF_PASS;
}

/* poll(2) on @ep alone: its revents, waiting up to @ms. */
static long epfd_revents(long ep, long ms)
{
	struct pollfd p = { .fd = (int)ep, .events = POLLIN | POLLOUT };
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
	long n = S5(SYS_ppoll, &p, 1, &ts, 0, 8);

	return n == 1 ? p.revents : n;
}

/*
 * An epoll descriptor is readable exactly when epoll_wait(2) would return
 * an event (Linux ep_eventpoll_poll()): never when empty, not again for an
 * edge already told, never writable; and a poller of it wakes for an
 * event of a file it watches.
 */
int epoll_fd_poll_readiness(void)
{
	struct epoll_event ev;
	int fd[2];
	long ep, ep2, pid;
	int status;

	OK(ep, S1(SYS_epoll_create1, 0));
	EXPECT(epfd_revents(ep, 0), 0);
	EXPECT(S2(SYS_pipe2, fd, 0), 0);
	ev.events = EPOLLIN | EPOLLET;
	ev.data.u64 = 1;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, fd[0], &ev), 0);
	EXPECT(epfd_revents(ep, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		rt_sleep_ms(50);
		rt_exit(S3(SYS_write, fd[1], "x", 1) == 1 ? 0 : 1);
	}
	EXPECT(epfd_revents(ep, 3000), POLLIN);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(S6(SYS_epoll_pwait, ep, &ev, 1, 0, 0, 8), 1);
	EXPECT(epfd_revents(ep, 0), 0);
	EXPECT(S6(SYS_epoll_pwait, ep, &ev, 1, 0, 0, 8), 0);
	/* Epoll descriptors that watch each other in a cycle: ELOOP. */
	OK(ep2, S1(SYS_epoll_create1, 0));
	ev.events = EPOLLIN;
	EXPECT(S4(SYS_epoll_ctl, ep2, EPOLL_CTL_ADD, ep, &ev), 0);
	EXPECT_ERR(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, ep2, &ev), ELOOP);
	EXPECT(epfd_revents(ep2, 0), 0);
	S1(SYS_close, ep2);
	S1(SYS_close, fd[0]);
	S1(SYS_close, fd[1]);
	EXPECT(S1(SYS_close, ep), 0);
	return CONF_PASS;
}

/* With nothing to watch epoll_wait(2) still sleeps for its timeout. */
int epoll_empty_set_waits(void)
{
	struct epoll_event ev;
	long ep, t0, waited;

	OK(ep, S1(SYS_epoll_create1, 0));
	t0 = rt_now_ms();
	EXPECT(S6(SYS_epoll_pwait, ep, &ev, 1, 100, 0, 8), 0);
	waited = rt_now_ms() - t0;
	rt_diag("waited_ms", waited);
	CHECK(waited >= 99);
	EXPECT(S1(SYS_close, ep), 0);
	return CONF_PASS;
}

/*
 * Round trips between two tasks over @a (parent's end) and @b (child's).
 * The waiter sleeps in poll (@use_poll) or in a blocking read; Linux wakes
 * it when the byte lands, so 200 round trips take a few milliseconds. A
 * kernel that rescans on the tick or sleeps between checks pays a tick or
 * more per hop.
 */
#define PINGPONG_ROUNDS 200
#define PINGPONG_MAX_MS 400L

static int pingpong(int a_rd, int a_wr, int b_rd, int b_wr, int use_poll)
{
	struct pollfd p;
	char c = 'x';
	long pid;
	long t0;
	long r;
	int status;
	int i;

	pid = rt_fork();
	if (pid == 0)
	{
		for (i = 0; i < PINGPONG_ROUNDS; i++)
		{
			if (use_poll)
			{
				p.fd = b_rd;
				p.events = POLLIN;
				if (poll_ms(&p, 1, -1) != 1)
					rt_exit(2);
			}
			if (S3(SYS_read, b_rd, &c, 1) != 1 ||
			    S3(SYS_write, b_wr, &c, 1) != 1)
				rt_exit(1);
		}
		rt_exit(0);
	}
	CHECK(pid > 0);
	t0 = rt_now_ms();
	for (i = 0; i < PINGPONG_ROUNDS; i++)
	{
		EXPECT(S3(SYS_write, a_wr, &c, 1), 1);
		if (use_poll)
		{
			p.fd = a_rd;
			p.events = POLLIN;
			EXPECT(poll_ms(&p, 1, -1), 1);
		}
		EXPECT(S3(SYS_read, a_rd, &c, 1), 1);
	}
	r = rt_now_ms() - t0;
	rt_diag("round_trips_ms", r);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(status == 0);
	CHECK(r < PINGPONG_MAX_MS);
	return CONF_PASS;
}

/* poll wakes a pipe reader when the byte is written, not on a later tick. */
int poll_pipe_latency(void)
{
	int ab[2];
	int ba[2];
	long r;

	OK(r, S2(SYS_pipe2, ab, 0));
	OK(r, S2(SYS_pipe2, ba, 0));
	if (pingpong(ba[0], ab[1], ab[0], ba[1], 1) != CONF_PASS)
		return CONF_FAIL;
	S1(SYS_close, ab[0]);
	S1(SYS_close, ab[1]);
	S1(SYS_close, ba[0]);
	S1(SYS_close, ba[1]);
	return CONF_PASS;
}

/* A blocking read and poll on a unix socket wake when data arrives. */
int socket_read_latency(void)
{
	int sv[2];
	long r;

	OK(r, S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv));
	if (pingpong(sv[0], sv[0], sv[1], sv[1], 0) != CONF_PASS)
		return CONF_FAIL;
	if (pingpong(sv[0], sv[0], sv[1], sv[1], 1) != CONF_PASS)
		return CONF_FAIL;
	S1(SYS_close, sv[0]);
	S1(SYS_close, sv[1]);
	return CONF_PASS;
}

/* epoll_wait wakes when the byte is written, not on its next rescan. */
int epoll_latency(void)
{
	struct epoll_event ev;
	char c = 'x';
	int ab[2];
	int ba[2];
	long ep;
	long pid;
	long t0;
	long r;
	int status;
	int i;

	OK(r, S2(SYS_pipe2, ab, 0));
	OK(r, S2(SYS_pipe2, ba, 0));
	OK(ep, S1(SYS_epoll_create1, 0));
	ev.events = EPOLLIN;
	ev.data.u64 = 1;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, ba[0], &ev), 0);
	pid = rt_fork();
	if (pid == 0)
	{
		for (i = 0; i < PINGPONG_ROUNDS; i++)
			if (S3(SYS_read, ab[0], &c, 1) != 1 ||
			    S3(SYS_write, ba[1], &c, 1) != 1)
				rt_exit(1);
		rt_exit(0);
	}
	CHECK(pid > 0);
	t0 = rt_now_ms();
	for (i = 0; i < PINGPONG_ROUNDS; i++)
	{
		EXPECT(S3(SYS_write, ab[1], &c, 1), 1);
		EXPECT(S6(SYS_epoll_pwait, ep, &ev, 1, -1, 0, 8), 1);
		EXPECT(S3(SYS_read, ba[0], &c, 1), 1);
	}
	r = rt_now_ms() - t0;
	rt_diag("round_trips_ms", r);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(status == 0);
	CHECK(r < PINGPONG_MAX_MS);
	return CONF_PASS;
}

/* epoll_wait(2) on @ep with room for @n events, no wait: the count. */
static long ep_now(long ep, struct epoll_event *ev, long n)
{
	return S6(SYS_epoll_pwait, ep, ev, n, 0, 0, 8);
}

/*
 * Level, edge and one-shot watches (Linux ep_send_events()): a level one
 * is reported while its file is ready, an edge one once per wake of its
 * file, a one-shot one once until EPOLL_CTL_MOD arms it again; MOD reports
 * a ready file anew and DEL ends the watch.
 */
int epoll_level_edge_oneshot(void)
{
	struct epoll_event ev;
	char buf[4];
	int fd[2];
	long ep;

	OK(ep, S1(SYS_epoll_create1, 0));
	EXPECT(S2(SYS_pipe2, fd, 0), 0);
	ev.events = EPOLLIN;
	ev.data.u64 = 5;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, fd[0], &ev), 0);
	EXPECT_ERR(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, fd[0], &ev), EEXIST);
	EXPECT(ep_now(ep, &ev, 1), 0);
	EXPECT(S3(SYS_write, fd[1], "a", 1), 1);
	EXPECT(ep_now(ep, &ev, 1), 1);
	CHECK(ev.events == EPOLLIN && ev.data.u64 == 5);
	EXPECT(ep_now(ep, &ev, 1), 1);
	EXPECT(S3(SYS_read, fd[0], buf, sizeof(buf)), 1);
	EXPECT(ep_now(ep, &ev, 1), 0);
	/* Edge: the byte already there is told once, the next one again. */
	EXPECT(S3(SYS_write, fd[1], "b", 1), 1);
	ev.events = EPOLLIN | EPOLLET;
	ev.data.u64 = 6;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_MOD, fd[0], &ev), 0);
	EXPECT(ep_now(ep, &ev, 1), 1);
	CHECK(ev.data.u64 == 6);
	EXPECT(ep_now(ep, &ev, 1), 0);
	EXPECT(S3(SYS_write, fd[1], "c", 1), 1);
	EXPECT(ep_now(ep, &ev, 1), 1);
	EXPECT(ep_now(ep, &ev, 1), 0);
	/* One-shot: told once, silent until MOD, then told again. */
	ev.events = EPOLLIN | EPOLLONESHOT;
	ev.data.u64 = 7;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_MOD, fd[0], &ev), 0);
	EXPECT(ep_now(ep, &ev, 1), 1);
	CHECK(ev.data.u64 == 7);
	EXPECT(ep_now(ep, &ev, 1), 0);
	EXPECT(S3(SYS_write, fd[1], "d", 1), 1);
	EXPECT(ep_now(ep, &ev, 1), 0);
	ev.events = EPOLLIN | EPOLLONESHOT;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_MOD, fd[0], &ev), 0);
	EXPECT(ep_now(ep, &ev, 1), 1);
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_DEL, fd[0], 0), 0);
	EXPECT_ERR(S4(SYS_epoll_ctl, ep, EPOLL_CTL_DEL, fd[0], 0), ENOENT);
	EXPECT_ERR(S4(SYS_epoll_ctl, ep, EPOLL_CTL_MOD, fd[0], &ev), ENOENT);
	EXPECT(ep_now(ep, &ev, 1), 0);
	S1(SYS_close, fd[0]);
	S1(SYS_close, fd[1]);
	EXPECT(S1(SYS_close, ep), 0);
	return CONF_PASS;
}

/*
 * A watch lives as long as its open file (Linux eventpoll_release()):
 * closing the last descriptor of a watched file ends the watch, so the
 * descriptor number, used again for another file, can be added again; a
 * duplicate keeps the file, and the watch, alive.
 */
int epoll_close_drops_watch(void)
{
	struct epoll_event ev;
	int fd[2];
	long ep, efd, again, dup;

	OK(ep, S1(SYS_epoll_create1, 0));
	OK(efd, S2(SYS_eventfd2, 1, 0));
	ev.events = EPOLLIN;
	ev.data.u64 = 1;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, efd, &ev), 0);
	EXPECT(ep_now(ep, &ev, 1), 1);
	EXPECT(S1(SYS_close, efd), 0);
	EXPECT(ep_now(ep, &ev, 1), 0);
	OK(again, S2(SYS_eventfd2, 0, 0));
	CHECK(again == efd);
	ev.data.u64 = 2;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, again, &ev), 0);
	EXPECT(ep_now(ep, &ev, 1), 0);
	EXPECT(S3(SYS_write, again, "\1\0\0\0\0\0\0\0", 8), 8);
	EXPECT(ep_now(ep, &ev, 1), 1);
	CHECK(ev.data.u64 == 2);
	EXPECT(S1(SYS_close, again), 0);
	/* The watch is of the file: a duplicate keeps it (epoll(7) Q6). */
	EXPECT(S2(SYS_pipe2, fd, 0), 0);
	ev.data.u64 = 3;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, fd[0], &ev), 0);
	OK(dup, S1(SYS_dup, fd[0]));
	EXPECT(S1(SYS_close, fd[0]), 0);
	EXPECT(S3(SYS_write, fd[1], "x", 1), 1);
	EXPECT(ep_now(ep, &ev, 1), 1);
	CHECK(ev.data.u64 == 3);
	EXPECT(S1(SYS_close, dup), 0);
	EXPECT(ep_now(ep, &ev, 1), 0);
	S1(SYS_close, fd[1]);
	EXPECT(S1(SYS_close, ep), 0);
	return CONF_PASS;
}

/* An instance of its own that waits on @efd exclusively; 'x' to @res. */
static int ep_exclusive_waiter(long efd, long res)
{
	struct epoll_event ev = { .events = EPOLLIN | EPOLLEXCLUSIVE };
	long ep = S1(SYS_epoll_create1, 0);

	if (ep < 0 || S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, efd, &ev) != 0)
		return 1;
	if (S6(SYS_epoll_pwait, ep, &ev, 1, WAIT_MS, 0, 8) == 1)
		(void)S3(SYS_write, res, "x", 1);
	return 0;
}

/*
 * EPOLLEXCLUSIVE (Linux 4.5): of the instances that wait on one file with
 * an exclusive watch, an event wakes one, not the herd. An exclusive watch
 * is added once, as it is: never modified, never of an epoll descriptor,
 * and only with EPOLLIN, EPOLLOUT, EPOLLERR, EPOLLHUP, EPOLLWAKEUP, EPOLLET.
 */
int epoll_exclusive_wakes_one(void)
{
	struct epoll_event ev = { .events = EPOLLIN | EPOLLEXCLUSIVE };
	long pid[EP_EXCL_WAITERS];
	char buf[EP_EXCL_WAITERS + 1];
	int res[2];
	int status;
	long ep, efd, woken;
	int i;

	OK(efd, S2(SYS_eventfd2, 0, 0));
	EXPECT(S2(SYS_pipe2, res, O_NONBLOCK), 0);
	for (i = 0; i < EP_EXCL_WAITERS; i++)
	{
		OK(pid[i], rt_fork());
		if (pid[i] == 0)
			rt_exit(ep_exclusive_waiter(efd, res[1]));
	}
	rt_sleep_ms(300);
	EXPECT(S3(SYS_write, efd, "\1\0\0\0\0\0\0\0", 8), 8);
	rt_sleep_ms(300);
	woken = S3(SYS_read, res[0], buf, sizeof(buf));
	rt_diag("woken=", woken);
	for (i = 0; i < EP_EXCL_WAITERS; i++)
	{
		(void)S2(SYS_kill, pid[i], SIGKILL);
		(void)conf_child_status(pid[i], &status, WAIT_MS);
	}
	EXPECT(woken, 1);
	S1(SYS_close, res[0]);
	S1(SYS_close, res[1]);

	OK(ep, S1(SYS_epoll_create1, 0));
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_MOD, efd, &ev), -EINVAL);
	ev.events = EPOLLIN | EPOLLEXCLUSIVE | EPOLLONESHOT;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, efd, &ev), -EINVAL);
	ev.events = EPOLLIN | EPOLLEXCLUSIVE;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, efd, &ev), 0);
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_MOD, efd, &ev), -EINVAL);
	ev.events = EPOLLIN;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_MOD, efd, &ev), -EINVAL);
	EXPECT(S1(SYS_close, ep), 0);
	EXPECT(S1(SYS_close, efd), 0);
	return CONF_PASS;
}

/*
 * Level watches that stay ready take turns when the caller has room for
 * fewer events than are ready (Linux ep_send_events() requeues a told
 * level watch at the tail of the ready list).
 */
int epoll_level_takes_turns(void)
{
	struct epoll_event ev;
	unsigned long seen = 0;
	long ep, efd[3];
	int i;

	OK(ep, S1(SYS_epoll_create1, 0));
	for (i = 0; i < 3; i++)
	{
		OK(efd[i], S2(SYS_eventfd2, 1, 0));
		ev.events = EPOLLIN;
		ev.data.u64 = (unsigned long)i;
		EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, efd[i], &ev), 0);
	}
	for (i = 0; i < 3; i++)
	{
		EXPECT(ep_now(ep, &ev, 1), 1);
		rt_diag("told", (long)ev.data.u64);
		seen |= 1UL << ev.data.u64;
	}
	CHECK(seen == 7);
	for (i = 0; i < 3; i++)
		S1(SYS_close, efd[i]);
	EXPECT(S1(SYS_close, ep), 0);
	return CONF_PASS;
}

static long ep_mono_ns(void)
{
	struct timespec ts;

	if (S2(SYS_clock_gettime, CLOCK_MONOTONIC, &ts) != 0)
		return -1;
	return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

/* The fastest of EP_IDLE_BATCHES runs of EP_IDLE_WAITS waits on @ep, in ns. */
static long ep_wait_cost(long ep)
{
	struct epoll_event ev[8];
	long best = -1;
	int b, i;

	for (b = 0; b < EP_IDLE_BATCHES; b++)
	{
		long t0 = ep_mono_ns();

		for (i = 0; i < EP_IDLE_WAITS; i++)
			if (ep_now(ep, ev, 8) != 1)
				return -1;
		t0 = ep_mono_ns() - t0;
		if (best < 0 || t0 < best)
			best = t0;
	}
	return best;
}

/*
 * epoll_wait(2) costs what is ready, not what is watched (Linux keeps a
 * ready list fed by each file's wake): one ready descriptor among
 * EP_IDLE_FDS idle ones is found about as fast as alone.
 */
int epoll_idle_set_cost(void)
{
	struct epoll_event ev;
	struct rlimit rl;
	long idle[EP_IDLE_FDS];
	long small, big, busy;
	long t_small, t_big;
	int n = 0;
	int i;

	EXPECT(S4(SYS_prlimit64, 0, RLIMIT_NOFILE, 0, &rl), 0);
	if (rl.rlim_cur < EP_IDLE_FDS + 64)
	{
		rl.rlim_cur = rl.rlim_max < EP_IDLE_FDS + 64 ? rl.rlim_max : EP_IDLE_FDS + 64;
		EXPECT(S4(SYS_prlimit64, 0, RLIMIT_NOFILE, &rl, 0), 0);
	}
	OK(small, S1(SYS_epoll_create1, 0));
	OK(big, S1(SYS_epoll_create1, 0));
	OK(busy, S2(SYS_eventfd2, 1, 0));
	ev.events = EPOLLIN;
	ev.data.u64 = 0;
	EXPECT(S4(SYS_epoll_ctl, small, EPOLL_CTL_ADD, busy, &ev), 0);
	for (i = 0; i < EP_IDLE_FDS; i++)
	{
		idle[i] = S2(SYS_eventfd2, 0, 0);
		if (idle[i] < 0)
			break;
		n++;
		ev.data.u64 = (unsigned long)i + 1;
		EXPECT(S4(SYS_epoll_ctl, big, EPOLL_CTL_ADD, idle[i], &ev), 0);
	}
	rt_diag("idle_fds", n);
	CHECK(n == EP_IDLE_FDS);
	ev.data.u64 = 0;
	EXPECT(S4(SYS_epoll_ctl, big, EPOLL_CTL_ADD, busy, &ev), 0);
	t_small = ep_wait_cost(small);
	t_big = ep_wait_cost(big);
	rt_diag("one_fd_ns", t_small);
	rt_diag("idle_set_ns", t_big);
	CHECK(t_small > 0 && t_big > 0);
	/* O(watched) is hundreds of times one; O(ready) is about one. */
	CHECK(t_big < 4 * t_small + 2000000L);
	for (i = 0; i < n; i++)
		S1(SYS_close, idle[i]);
	S1(SYS_close, busy);
	S1(SYS_close, small);
	EXPECT(S1(SYS_close, big), 0);
	return CONF_PASS;
}

/*
 * A poller of an idle socket sleeps until the socket wakes it: with every
 * NIC driven by its interrupt (each PCI card of the runner) no
 * device is polled, so 300 ms in ppoll(2) cost a few voluntary context
 * switches, not one per tick (POLL_BUSY_LOOP).
 */
int poll_idle_socket_sleeps(void)
{
	struct rusage before, after;
	struct pollfd p;
	long fd, switches;

	OK(fd, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	p.fd = (int)fd;
	p.events = POLLIN;
	EXPECT(S2(SYS_getrusage, RUSAGE_SELF, &before), 0);
	EXPECT(poll_ms(&p, 1, 300), 0);
	EXPECT(S2(SYS_getrusage, RUSAGE_SELF, &after), 0);
	switches = after.ru_nvcsw - before.ru_nvcsw;
	rt_diag("voluntary_switches", switches);
	CHECK(switches < 20);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* A blocking read of a timerfd sleeps until the expiry (Linux timerfd_read). */
int timerfd_blocking_read(void)
{
	struct itimerspec its;
	unsigned long long n = 0;
	long tfd;
	long t0;
	long r;

	OK(tfd, S2(SYS_timerfd_create, CLOCK_MONOTONIC, 0));
	memset(&its, 0, sizeof(its));
	its.it_value.tv_nsec = 30 * 1000000L;
	/* The interval starts at settime. Sampling after it lets a delay
	 * between the two syscalls make a full wait look shorter than 30 ms. */
	t0 = rt_now_ms();
	EXPECT(S4(SYS_timerfd_settime, tfd, 0, &its, 0), 0);
	EXPECT(S3(SYS_read, tfd, &n, sizeof(n)), (long)sizeof(n));
	r = rt_now_ms() - t0;
	rt_diag("waited_ms", r);
	CHECK(n == 1);
	CHECK(r >= 29 && r < 1000);
	EXPECT(S1(SYS_close, tfd), 0);
	return CONF_PASS;
}

/* Write @v to @fd from a child after 50 ms; its pid. */
static long delayed_write(long fd, unsigned long v)
{
	struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000L };
	long pid = rt_fork();

	if (pid != 0)
		return pid;
	(void)S2(SYS_nanosleep, &ts, 0);
	rt_exit(S3(SYS_write, fd, &v, sizeof(v)) == sizeof(v) ? 0 : 1);
}

/* Without EFD_NONBLOCK a read of an empty eventfd(2) waits for a write. */
int poll_eventfd_read_blocks(void)
{
	unsigned long got = 0;
	int status = 0;
	long fd, pid;

	OK(fd, S2(SYS_eventfd2, 0, 0));
	OK(pid, delayed_write(fd, 9));
	EXPECT(S3(SYS_read, fd, &got, sizeof(got)), sizeof(got));
	CHECK(got == 9);
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	CHECK(status == 0);
	OK(fd, S2(SYS_eventfd2, 0, EFD_NONBLOCK));
	EXPECT_ERR(S3(SYS_read, fd, &got, sizeof(got)), EAGAIN);
	return CONF_PASS;
}

/*
 * A write that does not fit waits for a read, also when POLLOUT is already
 * set because 1 would fit.
 */
int poll_eventfd_write_blocks(void)
{
	unsigned long max = 0xfffffffffffffffdUL, got = 0;
	int status = 0;
	long fd, pid;

	OK(fd, S2(SYS_eventfd2, 0, 0));
	EXPECT(S3(SYS_write, fd, &max, sizeof(max)), sizeof(max));
	OK(pid, delayed_write(fd, 5));
	{
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 150000000L };

		(void)S2(SYS_nanosleep, &ts, 0);
	}
	EXPECT(S3(SYS_read, fd, &got, sizeof(got)), sizeof(got));
	CHECK(got == max);
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	CHECK(status == 0);
	EXPECT(S3(SYS_read, fd, &got, sizeof(got)), sizeof(got));
	CHECK(got == 5);
	return CONF_PASS;
}

/* EFD_SEMAPHORE: each read takes 1 from the counter. */
int poll_eventfd_semaphore(void)
{
	unsigned long got = 0;
	long fd;

	OK(fd, S2(SYS_eventfd2, 2, EFD_SEMAPHORE | EFD_NONBLOCK));
	EXPECT(S3(SYS_read, fd, &got, sizeof(got)), sizeof(got));
	CHECK(got == 1);
	EXPECT(S3(SYS_read, fd, &got, sizeof(got)), sizeof(got));
	CHECK(got == 1);
	EXPECT_ERR(S3(SYS_read, fd, &got, sizeof(got)), EAGAIN);
	return CONF_PASS;
}

/* Send @sig to @pid from a child after 50 ms; the child's pid. */
static long delayed_kill(long pid, int sig)
{
	struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000L };
	long child = rt_fork();

	if (child != 0)
		return child;
	(void)S2(SYS_nanosleep, &ts, 0);
	rt_exit(S2(SYS_kill, pid, sig) == 0 ? 0 : 1);
}

/*
 * signalfd(2): a blocked signal in the mask reads as a signalfd_siginfo and
 * leaves the pending set; one outside stays pending. Linux fs/signalfd.c.
 */
int poll_signalfd_read(void)
{
	struct signalfd_siginfo si[2];
	unsigned long mask = SIGBIT(SIGUSR1);
	unsigned long both = SIGBIT(SIGUSR1) | SIGBIT(SIGUSR2);
	unsigned long old = 0;
	unsigned long pend = 0;
	struct pollfd p;
	long self = S0(SYS_getpid);
	long fd;
	long r;

	OK(r, S4(SYS_rt_sigprocmask, SIG_BLOCK, &both, &old, 8));
	OK(fd, S4(SYS_signalfd4, -1, &mask, 8, SFD_NONBLOCK | SFD_CLOEXEC));
	EXPECT(S3(SYS_fcntl, fd, F_GETFD, 0), FD_CLOEXEC);
	EXPECT_ERR(S3(SYS_read, fd, si, sizeof(si[0])), EAGAIN);
	p.fd = (int)fd;
	p.events = POLLIN;
	p.revents = 0;
	EXPECT(poll_ms(&p, 1, 0), 0);
	OK(r, S2(SYS_kill, self, SIGUSR1));
	EXPECT(poll_ms(&p, 1, 0), 1);
	CHECK(p.revents == POLLIN);
	EXPECT_ERR(S3(SYS_read, fd, si, sizeof(si[0]) - 1), EINVAL);
	EXPECT(S3(SYS_read, fd, si, sizeof(si)), sizeof(si[0]));
	CHECK(si[0].ssi_signo == SIGUSR1 && si[0].ssi_code == SI_USER);
	CHECK(si[0].ssi_pid == (unsigned)self);
	CHECK(si[0].ssi_uid == (unsigned)S0(SYS_getuid));
	EXPECT_ERR(S3(SYS_read, fd, si, sizeof(si[0])), EAGAIN);
	/* A new mask for the same descriptor; SIGUSR1 then stays pending. */
	mask = SIGBIT(SIGUSR2);
	EXPECT(S4(SYS_signalfd4, fd, &mask, 8, 0), fd);
	OK(r, S2(SYS_kill, self, SIGUSR1));
	OK(r, S2(SYS_kill, self, SIGUSR2));
	EXPECT(S3(SYS_read, fd, si, sizeof(si)), sizeof(si[0]));
	CHECK(si[0].ssi_signo == SIGUSR2);
	OK(r, S2(SYS_rt_sigpending, &pend, 8));
	CHECK(pend & SIGBIT(SIGUSR1));
	mask = SIGBIT(SIGUSR1);
	EXPECT(S4(SYS_signalfd4, fd, &mask, 8, 0), fd);
	EXPECT(S3(SYS_read, fd, si, sizeof(si)), sizeof(si[0]));
	CHECK(si[0].ssi_signo == SIGUSR1);
	EXPECT(S1(SYS_close, fd), 0);
	OK(r, S4(SYS_rt_sigprocmask, SIG_SETMASK, &old, 0, 8));
	return CONF_PASS;
}

/* Queued real-time signals carry their value; a read takes several. */
int poll_signalfd_queue(void)
{
	struct signalfd_siginfo si[3];
	unsigned long mask = SIGBIT(SIGRTMIN + 1);
	unsigned long old = 0;
	siginfo_t info;
	long self = S0(SYS_getpid);
	long fd;
	long r;

	OK(r, S4(SYS_rt_sigprocmask, SIG_BLOCK, &mask, &old, 8));
	OK(fd, S4(SYS_signalfd4, -1, &mask, 8, SFD_NONBLOCK));
	memset(&info, 0, sizeof(info));
	info.si_signo = SIGRTMIN + 1;
	info.si_code = SI_QUEUE;
	info.si_pid = (int)self;
	info.si_uid = (unsigned)S0(SYS_getuid);
	info.si_value.sival_int = 41;
	OK(r, S3(SYS_rt_sigqueueinfo, self, SIGRTMIN + 1, &info));
	info.si_value.sival_int = 42;
	OK(r, S3(SYS_rt_sigqueueinfo, self, SIGRTMIN + 1, &info));
	EXPECT(S3(SYS_read, fd, si, sizeof(si)), 2 * sizeof(si[0]));
	CHECK(si[0].ssi_code == SI_QUEUE && si[0].ssi_int == 41);
	CHECK(si[1].ssi_int == 42 && si[1].ssi_pid == (unsigned)self);
	EXPECT(S1(SYS_close, fd), 0);
	OK(r, S4(SYS_rt_sigprocmask, SIG_SETMASK, &old, 0, 8));
	return CONF_PASS;
}

/* A blocking read and a poll wait for a signal sent later. */
int poll_signalfd_wait(void)
{
	struct signalfd_siginfo si;
	unsigned long mask = SIGBIT(SIGUSR1);
	unsigned long old = 0;
	struct pollfd p;
	long self = S0(SYS_getpid);
	int status = 0;
	long fd;
	long pid;
	long r;

	OK(r, S4(SYS_rt_sigprocmask, SIG_BLOCK, &mask, &old, 8));
	OK(fd, S4(SYS_signalfd4, -1, &mask, 8, 0));
	OK(pid, delayed_kill(self, SIGUSR1));
	EXPECT(S3(SYS_read, fd, &si, sizeof(si)), sizeof(si));
	CHECK(si.ssi_signo == SIGUSR1 && si.ssi_pid == (unsigned)pid);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	OK(pid, delayed_kill(self, SIGUSR1));
	p.fd = (int)fd;
	p.events = POLLIN;
	p.revents = 0;
	EXPECT(poll_ms(&p, 1, WAIT_MS), 1);
	EXPECT(S3(SYS_read, fd, &si, sizeof(si)), sizeof(si));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(S1(SYS_close, fd), 0);
	OK(r, S4(SYS_rt_sigprocmask, SIG_SETMASK, &old, 0, 8));
	return CONF_PASS;
}

/* signalfd4(2) errors: Linux do_signalfd4(). */
int poll_signalfd_errors(void)
{
	unsigned long mask = SIGBIT(SIGUSR1);
	int fds[2];
	long r;

	EXPECT_ERR(S4(SYS_signalfd4, -1, &mask, 4, 0), EINVAL);
	EXPECT_ERR(S4(SYS_signalfd4, -1, &mask, 8, 0x40), EINVAL);
	EXPECT_ERR(S4(SYS_signalfd4, 999, &mask, 8, 0), EBADF);
	OK(r, S2(SYS_pipe2, fds, 0));
	EXPECT_ERR(S4(SYS_signalfd4, fds[0], &mask, 8, 0), EINVAL);
	EXPECT_ERR(S4(SYS_signalfd4, -1, 1, 8, 0), EFAULT);
	(void)S1(SYS_close, fds[0]);
	(void)S1(SYS_close, fds[1]);
	return CONF_PASS;
}

