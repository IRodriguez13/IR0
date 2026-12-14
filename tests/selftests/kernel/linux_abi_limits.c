/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: linux_abi_limits.c
 * Description: Selftest: fixed-size kernel tables that Linux does not have.
 *              Linux bounds these objects only by RLIMIT_NOFILE, memory or
 *              the exec argument space; each case goes well past the old IR0
 *              table and still has to work. Run by
 *              make ir0-selftest-limits-abi-{x86,arm64}.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <poll.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/select.h>

#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1U
#endif

#define WAIT_MS 5000L

/* Objects of one kind a case creates; every old table was at most 32. */
#define MANY 100

/* State letter of /proc/<pid>/stat, 0 when the task is gone. */
static int proc_state(long pid)
{
	static char path[64];
	static char st[256];
	long fd;
	long n;
	long k;

	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/");
	rt_catn(path, sizeof(path), pid);
	rt_cat(path, sizeof(path), "/stat");
	fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	if (fd < 0)
		return 0;
	n = S3(SYS_read, fd, st, sizeof(st) - 1);
	S1(SYS_close, fd);
	if (n <= 0)
		return 0;
	st[n] = '\0';
	for (k = n - 1; k > 0 && st[k] != ')'; k--)
		;
	return st[k] == ')' && st[k + 1] == ' ' ? st[k + 2] : '?';
}

/* Fork a hundred children asleep in @mode on @rfd; count those that sleep. */
static int sleepers(long rfd, int use_select, long *pids, int *done)
{
	int asleep = 0;
	int i;
	int t;

	for (i = 0; i < MANY; i++)
	{
		pids[i] = rt_fork();
		if (pids[i] < 0)
			break;
		if (pids[i] == 0)
		{
			struct pollfd p = { (int)rfd, POLLIN, 0 };
			fd_set r;
			long ret;

			if (use_select)
			{
				FD_ZERO(&r);
				FD_SET((int)rfd, &r);
				ret = S6(SYS_pselect6, rfd + 1, &r, 0, 0, 0, 0);
			}
			else
			{
				ret = S5(SYS_ppoll, &p, 1, 0, 0, 0);
			}
			rt_exit(ret == 1 ? 0 : 1);
		}
		for (t = 0; t < 1000 && proc_state(pids[i]) != 'S'; t++)
			rt_sleep_ms(1);
		if (proc_state(pids[i]) != 'S')
		{
			i++;
			break;
		}
		asleep++;
	}
	*done = i;
	return asleep;
}

/* Wake the sleepers with one byte on @wfd; count the ones that saw POLLIN. */
static int reap_sleepers(long wfd, long *pids, int done)
{
	int woke = 0;
	int status;
	int i;

	S3(SYS_write, wfd, "x", 1);
	for (i = 0; i < done; i++)
	{
		status = -1;
		if (conf_child_status(pids[i], &status, WAIT_MS) != pids[i])
		{
			S2(SYS_kill, pids[i], SIGKILL);
			(void)conf_child_status(pids[i], &status, WAIT_MS);
			continue;
		}
		if (RT_EXITED(status) && RT_EXITCODE(status) == 0)
			woke++;
	}
	return woke;
}

/*
 * poll(2) and select(2) sleep on per-file wait queues (Linux poll_wqueues
 * on the caller's stack): any number of tasks can block at once.
 */
int limits_poll_many_sleepers(void)
{
	static long pids[MANY];
	int fds[2];
	int asleep;
	int woke;
	int done;

	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	asleep = sleepers(fds[0], 0, pids, &done);
	rt_diag("poll sleepers", asleep);
	woke = reap_sleepers(fds[1], pids, done);
	rt_diag("poll woke", woke);
	CHECK(asleep == MANY);
	CHECK(woke == MANY);
	S1(SYS_close, fds[0]);
	S1(SYS_close, fds[1]);
	return CONF_PASS;
}

int limits_select_many_sleepers(void)
{
	static long pids[MANY];
	int fds[2];
	int asleep;
	int woke;
	int done;

	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	asleep = sleepers(fds[0], 1, pids, &done);
	rt_diag("select sleepers", asleep);
	woke = reap_sleepers(fds[1], pids, done);
	rt_diag("select woke", woke);
	CHECK(asleep == MANY);
	CHECK(woke == MANY);
	S1(SYS_close, fds[0]);
	S1(SYS_close, fds[1]);
	return CONF_PASS;
}

/*
 * poll(2) takes up to RLIMIT_NOFILE entries (fs/select.c do_sys_poll) and
 * select(2) any set below FD_SETSIZE: a hundred pipes, two hundred fds.
 */
int limits_poll_select_many_fds(void)
{
	static struct pollfd p[2 * MANY];
	static int fds[MANY][2];
	struct timespec zero = { 0, 0 };
	fd_set r;
	fd_set w;
	int maxfd = 0;
	int i;

	FD_ZERO(&r);
	FD_ZERO(&w);
	for (i = 0; i < MANY; i++)
	{
		EXPECT(S2(SYS_pipe2, fds[i], 0), 0);
		p[2 * i].fd = fds[i][0];
		p[2 * i].events = POLLIN;
		p[2 * i + 1].fd = fds[i][1];
		p[2 * i + 1].events = POLLOUT;
		FD_SET(fds[i][0], &r);
		FD_SET(fds[i][1], &w);
		if (fds[i][1] > maxfd)
			maxfd = fds[i][1];
	}
	EXPECT(S3(SYS_write, fds[MANY - 1][1], "x", 1), 1);
	/* Every write end is writable, one read end is readable. */
	EXPECT(S5(SYS_ppoll, p, 2 * MANY, &zero, 0, 0), MANY + 1);
	CHECK(p[2 * (MANY - 1)].revents == POLLIN);
	CHECK(p[0].revents == 0);
	EXPECT(S6(SYS_pselect6, maxfd + 1, &r, &w, 0, &zero, 0), MANY + 1);
	CHECK(FD_ISSET(fds[MANY - 1][0], &r));
	CHECK(!FD_ISSET(fds[0][0], &r));
	CHECK(FD_ISSET(fds[0][1], &w));
	for (i = 0; i < MANY; i++)
	{
		S1(SYS_close, fds[i][0]);
		S1(SYS_close, fds[i][1]);
	}
	return CONF_PASS;
}

/* eventfd(2), timerfd_create(2), memfd_create(2): RLIMIT_NOFILE, no table. */
int limits_many_eventfds(void)
{
	static long fds[MANY];
	unsigned long v = 7;
	int i;

	for (i = 0; i < MANY; i++)
		OK(fds[i], S2(SYS_eventfd2, i, 0));
	EXPECT(S3(SYS_write, fds[MANY - 1], &v, sizeof(v)), (long)sizeof(v));
	EXPECT(S3(SYS_read, fds[MANY - 1], &v, sizeof(v)), (long)sizeof(v));
	EXPECT(v, MANY - 1 + 7);
	for (i = 0; i < MANY; i++)
		EXPECT(S1(SYS_close, fds[i]), 0);
	/* The objects are freed: as many again. */
	for (i = 0; i < MANY; i++)
		OK(fds[i], S2(SYS_eventfd2, 0, 0));
	for (i = 0; i < MANY; i++)
		EXPECT(S1(SYS_close, fds[i]), 0);
	return CONF_PASS;
}

int limits_many_timerfds(void)
{
	static long fds[MANY];
	struct { long sec; long nsec; } its[2] = { { 0, 0 }, { 0, 1000000 } };
	struct timespec limit = { 1, 0 };
	struct pollfd p = { -1, POLLIN, 0 };
	unsigned long v = 0;
	int i;

	for (i = 0; i < MANY; i++)
		OK(fds[i], S2(SYS_timerfd_create, CLOCK_MONOTONIC, 0));
	EXPECT(S4(SYS_timerfd_settime, fds[MANY - 1], 0, its, 0), 0);
	p.fd = (int)fds[MANY - 1];
	EXPECT(S5(SYS_ppoll, &p, 1, &limit, 0, 0), 1);
	EXPECT(S3(SYS_read, fds[MANY - 1], &v, sizeof(v)), (long)sizeof(v));
	CHECK(v >= 1);
	for (i = 0; i < MANY; i++)
		EXPECT(S1(SYS_close, fds[i]), 0);
	for (i = 0; i < MANY; i++)
		OK(fds[i], S2(SYS_timerfd_create, CLOCK_MONOTONIC, 0));
	for (i = 0; i < MANY; i++)
		EXPECT(S1(SYS_close, fds[i]), 0);
	return CONF_PASS;
}

int limits_many_memfds(void)
{
	static long fds[MANY];
	long map;
	int i;

	for (i = 0; i < MANY; i++)
	{
		OK(fds[i], S2(SYS_memfd_create, "m", MFD_CLOEXEC));
		EXPECT(S2(SYS_ftruncate, fds[i], 4096), 0);
	}
	OK(map, S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
		   fds[MANY - 1], 0));
	((char *)map)[100] = 'z';
	EXPECT(S2(SYS_munmap, map, 4096), 0);
	OK(map, S6(SYS_mmap, 0, 4096, PROT_READ, MAP_SHARED, fds[MANY - 1], 0));
	EXPECT(((char *)map)[100], 'z');
	EXPECT(S2(SYS_munmap, map, 4096), 0);
	for (i = 0; i < MANY; i++)
		EXPECT(S1(SYS_close, fds[i]), 0);
	for (i = 0; i < MANY; i++)
		OK(fds[i], S2(SYS_memfd_create, "m", MFD_CLOEXEC));
	for (i = 0; i < MANY; i++)
		EXPECT(S1(SYS_close, fds[i]), 0);
	return CONF_PASS;
}

/*
 * epoll(7): instances are bounded by RLIMIT_NOFILE, watches by
 * max_user_watches (a share of memory). A hundred instances; one of them
 * watches a hundred pipes and reports the one that is readable.
 */
int limits_epoll_many(void)
{
	static long eps[MANY];
	static int fds[MANY][2];
	struct epoll_event ev;
	struct epoll_event out[4];
	int i;

	for (i = 0; i < MANY; i++)
		OK(eps[i], S1(SYS_epoll_create1, EPOLL_CLOEXEC));
	for (i = 0; i < MANY; i++)
	{
		EXPECT(S2(SYS_pipe2, fds[i], 0), 0);
		ev.events = EPOLLIN;
		ev.data.u64 = 1000 + (unsigned long)i;
		EXPECT(S4(SYS_epoll_ctl, eps[MANY - 1], EPOLL_CTL_ADD, fds[i][0],
			  &ev), 0);
	}
	EXPECT(S3(SYS_write, fds[MANY - 2][1], "x", 1), 1);
	EXPECT(S6(SYS_epoll_pwait, eps[MANY - 1], out, 4, 1000, 0, 8), 1);
	CHECK(out[0].events == EPOLLIN);
	EXPECT(out[0].data.u64, 1000 + MANY - 2);
	EXPECT(S4(SYS_epoll_ctl, eps[MANY - 1], EPOLL_CTL_DEL, fds[MANY - 2][0],
		  0), 0);
	EXPECT(S6(SYS_epoll_pwait, eps[MANY - 1], out, 4, 0, 0, 8), 0);
	for (i = 0; i < MANY; i++)
	{
		S1(SYS_close, fds[i][0]);
		S1(SYS_close, fds[i][1]);
		EXPECT(S1(SYS_close, eps[i]), 0);
	}
	for (i = 0; i < MANY; i++)
		OK(eps[i], S1(SYS_epoll_create1, 0));
	for (i = 0; i < MANY; i++)
		EXPECT(S1(SYS_close, eps[i]), 0);
	return CONF_PASS;
}

/*
 * execve(2): argv and envp are bounded by the argument space, not by a
 * count (fs/exec.c, MAX_ARG_STRINGS is 0x7fffffff). A thousand of each.
 */
#define EXEC_STRINGS 1000

int limits_execve_many_strings(void)
{
	static char *argv[EXEC_STRINGS + 1];
	static char *envp[EXEC_STRINGS + 1];
	static char num[24];
	int status = 0;
	long pid;
	long ret;
	int i;

	num[0] = '\0';
	rt_catn(num, sizeof(num), EXEC_STRINGS);
	argv[0] = (char *)conf_self;
	argv[1] = (char *)"--probe";
	argv[2] = (char *)"argc";
	argv[3] = num;
	for (i = 4; i < EXEC_STRINGS - 1; i++)
		argv[i] = (char *)"a";
	argv[EXEC_STRINGS - 1] = (char *)"last";
	argv[EXEC_STRINGS] = 0;
	for (i = 0; i < EXEC_STRINGS; i++)
		envp[i] = (char *)"E=1";
	envp[EXEC_STRINGS] = 0;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		ret = S3(SYS_execve, conf_self, argv, envp);
		rt_exit(ret == -E2BIG ? 120 : 121);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	rt_diag("exec status", RT_EXITCODE(status));
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}
