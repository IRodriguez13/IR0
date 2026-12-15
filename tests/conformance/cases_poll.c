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
#include <poll.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <string.h>
#include <time.h>

#define WAIT_MS 5000L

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
	EXPECT(S4(SYS_timerfd_settime, tfd, 0, &its, 0), 0);
	t0 = rt_now_ms();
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
