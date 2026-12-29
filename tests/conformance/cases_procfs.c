/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: cases_procfs.c
 * Description: Invariants behind what top, ps, free, uptime and vmstat show:
 *              /proc and /sys figures must agree with the clock, with each
 *              other and with the syscalls that report the same quantity.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <poll.h>
#include <dirent.h>
#include <sys/prctl.h>
#include <sys/mman.h>
#include "conf.h"

#include <sched.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <time.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/sysinfo.h>
#include <sys/times.h>
#include <sys/utsname.h>

/* USER_HZ: the unit of every clock_t in /proc and times(2) on Linux. */
/* getauxval(3) types (Linux uapi/linux/auxvec.h). */
#define AT_HWCAP_TYPE 16
#define AT_HWCAP2_TYPE 26
#define AT_PLATFORM_TYPE 15
#define USER_HZ 100L
/* Threads whose order in /proc/<pid>/task is looked at. */
#define LISTED_TASKS 4
/* Mappings that make /proc/self/maps much longer than a page. */
#define MANY_MAPS 400
/* Tasks that wait on one epoll instance. */
#define SHARED_EP_WAITERS 6
/* Writes to an unwatched eventfd while a task polls something else. */
#define POLL_OTHER_EVENTS	1000
#define POLL_TIMER_MS		300
#define POLL_NOTIFY_FILES	200
/* Round trips on other TCP and UDP sockets while a task polls its own. */
#define POLL_SOCK_ROUNDS	300
#define POLL_SOCK_WAIT_MS	5000L

static char g_buf[8192];

/* struct sockaddr_in, without <netinet/in.h>. */
struct conf_sin
{
	unsigned short family;
	unsigned short port;
	unsigned int addr;
	char zero[8];
};

/* Mount proc and sysfs when the guest init did not (Linux rdinit=/init). */
static void ensure_mount(const char *dir, const char *probe, const char *type)
{
	long fd = S4(SYS_openat, AT_FDCWD, probe, O_RDONLY, 0);

	if (fd >= 0)
	{
		(void)S1(SYS_close, fd);
		return;
	}
	(void)S3(SYS_mkdirat, AT_FDCWD, dir, 0555);
	(void)S5(SYS_mount, type, dir, type, 0, 0);
}

static void ensure_proc(void)
{
	ensure_mount("/proc", "/proc/stat", "proc");
}

/* Read a whole small file into g_buf; length or -errno. */
static long slurp(const char *path)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	long len = 0;

	if (fd < 0)
		return fd;
	for (;;)
	{
		long n = S3(SYS_read, fd, g_buf + len,
			    (long)sizeof(g_buf) - 1 - len);

		if (n <= 0)
			break;
		len += n;
		if (len >= (long)sizeof(g_buf) - 1)
			break;
	}
	(void)S1(SYS_close, fd);
	g_buf[len] = '\0';
	return len;
}

static int is_digit(char c)
{
	return c >= '0' && c <= '9';
}

static int is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\n';
}

/* Decimal number at p, optionally signed; *end gets the first other byte. */
static long parse_num(const char *p, const char **end)
{
	long sign = 1;
	long v = 0;

	while (*p == ' ' || *p == '\t')
		p++;
	if (*p == '-')
	{
		sign = -1;
		p++;
	}
	while (is_digit(*p))
		v = v * 10 + (*p++ - '0');
	if (end)
		*end = p;
	return sign * v;
}

/* "12.34" -> 1234 (hundredths), as /proc/uptime and /proc/loadavg print. */
static long parse_centi(const char *p, const char **end)
{
	const char *q;
	long whole = parse_num(p, &q);
	long frac = 0;

	if (*q == '.')
	{
		q++;
		if (is_digit(*q))
			frac = (*q++ - '0') * 10;
		if (is_digit(*q))
			frac += *q++ - '0';
		while (is_digit(*q))
			q++;
	}
	if (end)
		*end = q;
	return whole * 100 + frac;
}

/* Start of the line that begins with key, or NULL. */
static const char *find_line(const char *buf, const char *key)
{
	size_t klen = rt_strlen(key);
	const char *p = buf;

	while (*p)
	{
		if (rt_memeq(p, key, klen))
			return p + klen;
		while (*p && *p != '\n')
			p++;
		if (*p)
			p++;
	}
	return 0;
}

/* Number after key ("MemTotal:", "processes "), or -1 when absent. */
static long key_num(const char *buf, const char *key)
{
	const char *p = find_line(buf, key);

	return p ? parse_num(p, 0) : -1;
}

/* Uptime in hundredths of a second (USER_HZ ticks). */
static long uptime_centi(void)
{
	if (slurp("/proc/uptime") <= 0)
		return -1;
	return parse_centi(g_buf, 0);
}

/* /proc/stat: the aggregate cpu line summed, and the cpuN line count. */
static long stat_cpu_sum(long *ncpu)
{
	const char *p;
	long sum = 0;
	int i;

	*ncpu = 0;
	if (slurp("/proc/stat") <= 0)
		return -1;
	p = find_line(g_buf, "cpu ");
	if (!p)
		return -1;
	for (i = 0; i < 8; i++)
		sum += parse_num(p, &p);
	for (p = g_buf; *p; p++)
	{
		if ((p == g_buf || p[-1] == '\n') && rt_memeq(p, "cpu", 3) &&
		    is_digit(p[3]))
			(*ncpu)++;
	}
	return sum;
}

/*
 * Field n (1-based) of /proc/<pid>/stat. The comm in field 2 may hold
 * spaces, so counting restarts after its closing parenthesis.
 */
static long stat_field(const char *line, int n)
{
	const char *p = line;
	const char *close = 0;
	int f;

	for (; *p; p++)
		if (*p == ')')
			close = p;
	if (!close || n < 3)
		return -1;
	p = close + 1;
	for (f = 3; f < n; f++)
	{
		while (is_space(*p))
			p++;
		while (*p && !is_space(*p))
			p++;
	}
	return parse_num(p, 0);
}

static int stat_field_count(const char *line)
{
	const char *p = line;
	const char *close = 0;
	int n = 2;

	for (; *p; p++)
		if (*p == ')')
			close = p;
	if (!close)
		return -1;
	for (p = close + 1; *p;)
	{
		while (is_space(*p))
			p++;
		if (!*p)
			break;
		n++;
		while (*p && !is_space(*p))
			p++;
	}
	return n;
}

static void pid_path(char *out, size_t cap, long pid, const char *leaf)
{
	out[0] = '\0';
	rt_cat(out, cap, "/proc/");
	rt_catn(out, cap, pid);
	rt_cat(out, cap, leaf);
}

static void spin_ms(long ms)
{
	long start = rt_now_ms();

	while (rt_now_ms() - start < ms)
		;
}

/*
 * The voluntary context switches of a child asleep in poll(2) on an idle
 * pipe while @storm(@arg) makes events on files it does not watch.
 */
static long poller_wakes(void (*storm)(long), long arg)
{
	struct
	{
		int fd;
		short events;
		short revents;
	} pfd;
	char path[64];
	int p[2];
	long pid, before, after;
	int status;

	if (S2(SYS_pipe2, p, 0) != 0)
		return -1;
	pid = rt_fork();
	if (pid == 0)
	{
		pfd.fd = p[0];
		pfd.events = POLLIN;
		rt_exit(S5(SYS_ppoll, &pfd, 1, 0, 0, 8) == 1 ? 0 : 1);
	}
	rt_sleep_ms(100);
	pid_path(path, sizeof(path), pid, "/status");
	(void)slurp(path);
	before = key_num(g_buf, "voluntary_ctxt_switches:");
	storm(arg);
	rt_sleep_ms(50);
	(void)slurp(path);
	after = key_num(g_buf, "voluntary_ctxt_switches:");
	(void)S3(SYS_write, p[1], "x", 1);
	(void)rt_wait(pid, &status, 0);
	S1(SYS_close, p[0]);
	S1(SYS_close, p[1]);
	return RT_EXITCODE(status) == 0 ? after - before : -1;
}

static void eventfd_storm(long efd)
{
	uint64_t one = 1;
	int i;

	for (i = 0; i < POLL_OTHER_EVENTS; i++)
		(void)S3(SYS_write, efd, &one, sizeof(one));
}

/*
 * A task asleep in poll(2) on one file is not woken by events of files it
 * does not watch (Linux: each file wakes only its own queue): its
 * voluntary context switches do not grow with someone else's eventfd.
 */
int poll_sleeps_through_other_files(void)
{
	long efd, wakes;

	ensure_proc();
	OK(efd, S2(SYS_eventfd2, 0, 0));
	wakes = poller_wakes(eventfd_storm, efd);
	rt_diag("poll_other_wakeups=", wakes);
	CHECK(wakes >= 0 && wakes < POLL_OTHER_EVENTS / 10);
	S1(SYS_close, efd);
	return CONF_PASS;
}

/* A 1 ms periodic timerfd runs for POLL_TIMER_MS. */
static void timerfd_storm(long tfd)
{
	struct { long sec, nsec; } spec[2] = { { 0, 1000000 }, { 0, 1000000 } };

	(void)S4(SYS_timerfd_settime, tfd, 0, spec, 0);
	rt_sleep_ms(POLL_TIMER_MS);
	spec[0].nsec = spec[1].nsec = 0;
	(void)S4(SYS_timerfd_settime, tfd, 0, spec, 0);
}

/* Files made and removed in a directory an inotify instance watches. */
static void inotify_storm(long ifd)
{
	int i;

	(void)ifd;
	for (i = 0; i < POLL_NOTIFY_FILES; i++)
	{
		long fd = S4(SYS_openat, AT_FDCWD, "inotify_storm", O_CREAT | O_WRONLY, 0600);

		if (fd >= 0)
			S1(SYS_close, fd);
		(void)S3(SYS_unlinkat, AT_FDCWD, "inotify_storm", 0);
	}
}

/* Bytes written to a pty slave and read from its master. */
static void pty_storm(long master)
{
	char path[32] = "/dev/pts/";
	unsigned int n = 0;
	long slave;
	char c = 'x';
	int i, unlock = 0;

	if (S3(SYS_ioctl, master, TIOCSPTLCK, &unlock) != 0 ||
	    S3(SYS_ioctl, master, TIOCGPTN, &n) != 0)
		return;
	rt_catn(path, sizeof(path), (long)n);
	slave = S4(SYS_openat, AT_FDCWD, path, O_RDWR | O_NOCTTY, 0);
	if (slave < 0)
		return;
	for (i = 0; i < POLL_NOTIFY_FILES; i++)
	{
		(void)S3(SYS_write, slave, &c, 1);
		(void)S3(SYS_read, master, &c, 1);
	}
	S1(SYS_close, slave);
}

/*
 * Neither a firing timerfd, inotify events nor pty traffic wake a poller
 * of other files (Linux: timerfd's ctx->wqh, the group's
 * notification_waitq, the tty's read_wait and write_wait).
 */
int poll_sleeps_through_other_sources(void)
{
	long tfd, ifd, ptm, wakes;

	ensure_proc();
	OK(tfd, S2(SYS_timerfd_create, CLOCK_MONOTONIC, 0));
	wakes = poller_wakes(timerfd_storm, tfd);
	rt_diag("timerfd_wakeups=", wakes);
	CHECK(wakes >= 0 && wakes < POLL_TIMER_MS / 10);
	OK(ifd, S1(SYS_inotify_init1, 0));
	CHECK(S3(SYS_inotify_add_watch, ifd, ".", IN_CREATE | IN_DELETE) > 0);
	wakes = poller_wakes(inotify_storm, ifd);
	rt_diag("inotify_wakeups=", wakes);
	CHECK(wakes >= 0 && wakes < POLL_NOTIFY_FILES / 10);
	OK(ptm, S4(SYS_openat, AT_FDCWD, "/dev/ptmx", O_RDWR | O_NOCTTY, 0));
	wakes = poller_wakes(pty_storm, ptm);
	rt_diag("pty_wakeups=", wakes);
	CHECK(wakes >= 0 && wakes < POLL_NOTIFY_FILES / 10);
	S1(SYS_close, ptm);
	S1(SYS_close, ifd);
	S1(SYS_close, tfd);
	return CONF_PASS;
}

static struct conf_sin sin_lo(void)
{
	struct conf_sin a = { AF_INET, 0, __builtin_bswap32(0x7F000001U), { 0 } };

	return a;
}

/* A TCP connection over lo: its two ends in @fds. 0, or -1. */
static int tcp_lo_pair(long fds[2])
{
	struct conf_sin a = sin_lo();
	unsigned int len = sizeof(a);
	long lst = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);

	fds[0] = fds[1] = -1;
	if (lst < 0 || S3(SYS_bind, lst, &a, len) != 0 ||
	    S3(SYS_getsockname, lst, &a, &len) != 0 || S2(SYS_listen, lst, 1) != 0)
		return -1;
	fds[0] = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);
	if (fds[0] >= 0 && S3(SYS_connect, fds[0], &a, sizeof(a)) == 0)
		fds[1] = S4(SYS_accept4, lst, 0, 0, 0);
	S1(SYS_close, lst);
	return fds[1] >= 0 ? 0 : -1;
}

/* A UDP socket bound to an ephemeral port of lo, named in *@a. */
static long udp_lo_bound(struct conf_sin *a)
{
	unsigned int len = sizeof(*a);
	long fd = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);

	*a = sin_lo();
	if (fd < 0 || S3(SYS_bind, fd, a, len) != 0 ||
	    S3(SYS_getsockname, fd, a, &len) != 0)
		return -1;
	return fd;
}

/*
 * A task asleep in poll(2) on its own TCP and UDP sockets is not woken by
 * TCP, UDP and AF_UNIX datagram traffic on other sockets (Linux
 * sk_data_ready wakes the socket's own queue): its voluntary context
 * switches do not grow with someone else's round trips, and a datagram to
 * its socket still wakes it.
 */
int poll_sock_sleeps_through_other_sockets(void)
{
	struct
	{
		int fd;
		short events;
		short revents;
	} pfd[2];
	struct conf_sin ua, ub;
	char path[64], b = 'x';
	long idle[2], busy[2], u_idle, u_busy, pid, before, after;
	int unx[2];
	int i, status;

	ensure_proc();
	EXPECT(tcp_lo_pair(idle), 0);
	EXPECT(tcp_lo_pair(busy), 0);
	OK(u_idle, udp_lo_bound(&ua));
	OK(u_busy, udp_lo_bound(&ub));
	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_DGRAM, 0, unx), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		pfd[0].fd = (int)idle[1];
		pfd[0].events = POLLIN;
		pfd[1].fd = (int)u_idle;
		pfd[1].events = POLLIN;
		rt_exit(S5(SYS_ppoll, pfd, 2, 0, 0, 8) >= 1 &&
				(pfd[1].revents & POLLIN) ? 0 : 1);
	}
	rt_sleep_ms(100);
	pid_path(path, sizeof(path), pid, "/status");
	OK(before, slurp(path));
	before = key_num(g_buf, "voluntary_ctxt_switches:");
	for (i = 0; i < POLL_SOCK_ROUNDS; i++)
	{
		EXPECT(S3(SYS_write, busy[0], &b, 1), 1);
		EXPECT(S3(SYS_read, busy[1], &b, 1), 1);
		EXPECT(S6(SYS_sendto, u_busy, &b, 1, 0, &ub, sizeof(ub)), 1);
		EXPECT(S6(SYS_recvfrom, u_busy, &b, 1, 0, 0, 0), 1);
		EXPECT(S3(SYS_write, unx[0], &b, 1), 1);
		EXPECT(S3(SYS_read, unx[1], &b, 1), 1);
	}
	rt_sleep_ms(50);
	OK(after, slurp(path));
	after = key_num(g_buf, "voluntary_ctxt_switches:");
	rt_diag("poll_sock_other_wakeups=", after - before);
	CHECK(after - before < POLL_SOCK_ROUNDS / 10);
	EXPECT(S6(SYS_sendto, u_busy, &b, 1, 0, &ua, sizeof(ua)), 1);
	EXPECT(conf_child_status(pid, &status, POLL_SOCK_WAIT_MS), pid);
	EXPECT(status, 0);
	S1(SYS_close, u_busy);
	S1(SYS_close, u_idle);
	for (i = 0; i < 2; i++)
	{
		S1(SYS_close, unx[i]);
		S1(SYS_close, idle[i]);
		S1(SYS_close, busy[i]);
	}
	return CONF_PASS;
}

/*
 * Linux starts init with HOME=/ and TERM=linux (init/main.c envp_init):
 * Debian's rcS scripts ran setterm without a TERM.
 */
int procfs_init_environment(void)
{
	static const char want[] = "HOME=/\0TERM=linux\0";
	char buf[128];
	long fd, n;

	ensure_proc();
	fd = S3(SYS_openat, AT_FDCWD, "/proc/1/environ", O_RDONLY);
	CHECK(fd >= 0);
	rt_fill(buf, 0, sizeof(buf));
	n = S3(SYS_read, fd, buf, sizeof(buf));
	S1(SYS_close, fd);
	EXPECT(n, (long)sizeof(want) - 1);
	CHECK(rt_memeq(buf, want, sizeof(want) - 1));
	return CONF_PASS;
}

/* With every CPU online, /proc/stat grows by USER_HZ a second for each. */
int procfs_cpu_jiffies_vs_uptime(void)
{
	long up0, up1, sum0, sum1, ncpu, want;

	ensure_proc();
	OK(up0, uptime_centi());
	OK(sum0, stat_cpu_sum(&ncpu));
	CHECK(ncpu >= 1);
	/* Linux counts nothing for a CPU before it is online: never more. */
	CHECK(sum0 * 10 <= up0 * ncpu * 11 + 100 * ncpu);
	rt_sleep_ms(1000);
	OK(up1, uptime_centi());
	OK(sum1, stat_cpu_sum(&ncpu));
	want = (up1 - up0) * ncpu;
	rt_diag("cpu_sum=", sum1 - sum0);
	rt_diag("uptime_x_ncpu=", want);
	CHECK((sum1 - sum0) * 10 >= want * 9 - 50 * ncpu);
	CHECK((sum1 - sum0) * 10 <= want * 11 + 50 * ncpu);
	return CONF_PASS;
}

/*
 * A task that spins for a known wall time is charged that much CPU, no
 * more, in /proc/<pid>/stat, in times(2) and in getrusage(2) once reaped;
 * its starttime is the uptime at fork in USER_HZ.
 */
int procfs_task_cpu_times(void)
{
	char path[64];
	int done[2];
	long up_fork, t0, wall, pid, n, ticks, start, rus_ms;
	struct tms tms;
	struct rusage ru;
	char c;
	int status;

	ensure_proc();
	OK(n, S2(SYS_pipe2, done, 0));
	OK(up_fork, uptime_centi());
	t0 = rt_now_ms();
	pid = rt_fork();
	if (pid == 0)
	{
		spin_ms(400);
		(void)S3(SYS_write, done[1], "x", 1);
		for (;;)
			rt_sleep_ms(1000);
	}
	CHECK(pid > 0);
	EXPECT(S3(SYS_read, done[0], &c, 1), 1);
	wall = rt_now_ms() - t0;
	rt_sleep_ms(30);
	pid_path(path, sizeof(path), pid, "/stat");
	OK(n, slurp(path));
	ticks = stat_field(g_buf, 14) + stat_field(g_buf, 15);
	start = stat_field(g_buf, 22);
	rt_diag("wall_ms=", wall);
	rt_diag("utime_stime=", ticks);
	rt_diag("starttime=", start);
	rt_diag("uptime_at_fork=", up_fork);
	CHECK(ticks * 1000 <= (wall + 40) * USER_HZ);
	CHECK(ticks * 1000 >= wall * USER_HZ / 3);
	CHECK(start >= up_fork - 5 && start <= up_fork + 30);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(rt_wait(pid, &status, 0), pid);
	OK(n, S1(SYS_times, &tms));
	rt_diag("cutime_cstime=", (long)(tms.tms_cutime + tms.tms_cstime));
	CHECK((long)(tms.tms_cutime + tms.tms_cstime) >= ticks);
	CHECK((long)(tms.tms_cutime + tms.tms_cstime) <= ticks + 10);
	EXPECT(S2(SYS_getrusage, RUSAGE_CHILDREN, &ru), 0);
	rus_ms = (long)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000 +
		 (long)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000;
	rt_diag("rusage_children_ms=", rus_ms);
	CHECK(rus_ms >= ticks * 10 - 10 && rus_ms <= ticks * 10 + 110);
	return CONF_PASS;
}

/* "processes" in /proc/stat counts forks since boot, not live tasks. */
int procfs_stat_processes_forks(void)
{
	long p0, p1, pid;
	int status, i;

	ensure_proc();
	OK(p0, slurp("/proc/stat"));
	p0 = key_num(g_buf, "processes ");
	CHECK(p0 > 0);
	for (i = 0; i < 3; i++)
	{
		pid = rt_fork();
		if (pid == 0)
			rt_exit(0);
		EXPECT(rt_wait(pid, &status, 0), pid);
	}
	OK(p1, slurp("/proc/stat"));
	p1 = key_num(g_buf, "processes ");
	rt_diag("processes_before=", p0);
	rt_diag("processes_after=", p1);
	CHECK(p1 >= p0 + 3);
	return CONF_PASS;
}

/* free(1) and sysinfo(2) see the same memory: MemTotal, MemFree. */
int procfs_meminfo_vs_sysinfo(void)
{
	struct sysinfo si;
	long total, mfree, si_total, si_free, n;

	ensure_proc();
	EXPECT(S1(SYS_sysinfo, &si), 0);
	OK(n, slurp("/proc/meminfo"));
	total = key_num(g_buf, "MemTotal:");
	mfree = key_num(g_buf, "MemFree:");
	si_total = (long)((unsigned long)si.totalram * si.mem_unit / 1024);
	si_free = (long)((unsigned long)si.freeram * si.mem_unit / 1024);
	rt_diag("MemTotal=", total);
	rt_diag("sysinfo_total=", si_total);
	rt_diag("used_meminfo=", total - mfree);
	rt_diag("used_sysinfo=", si_total - si_free);
	CHECK(total > 0 && total == si_total);
	CHECK(mfree > 0 && mfree <= total);
	/* Used memory agrees within 2% of RAM between the two reads. */
	CHECK((total - mfree) - (si_total - si_free) <= total / 50);
	CHECK((si_total - si_free) - (total - mfree) <= total / 50);
	CHECK(key_num(g_buf, "MemAvailable:") >= 0);
	return CONF_PASS;
}

static long meminfo(const char *key)
{
	long n = slurp("/proc/meminfo");

	return n < 0 ? n : key_num(g_buf, key);
}

/* What write(2) leaves in memory reaches the disk without a sync(2). */
int procfs_meminfo_dirty_goes(void)
{
	long buffers;
	long fd;
	int i;

	if (!conf_guest)
		return CONF_TCONF;
	OK(fd, conf_creat("dirty", "to be written back"));
	EXPECT(S1(SYS_close, fd), 0);
	CHECK(meminfo("Dirty:") > 0);
	for (i = 0; i < 60 && meminfo("Dirty:") != 0; i++)
		rt_sleep_ms(200);
	EXPECT(meminfo("Dirty:"), 0);
	OK(buffers, meminfo("Buffers:"));
	CHECK(buffers > 0);
	CHECK(meminfo("MemAvailable:") >= meminfo("MemFree:"));
	return CONF_PASS;
}

/* A write to /proc/sys/vm/drop_caches. */
static long drop_caches(const char *val)
{
	long fd = S4(SYS_openat, AT_FDCWD, "/proc/sys/vm/drop_caches", O_WRONLY, 0);
	long n;

	if (fd < 0)
		return fd;
	n = S3(SYS_write, fd, val, rt_strlen(val));
	S1(SYS_close, fd);
	return n;
}

/*
 * Linux drop_caches: 1 gives back the clean cache of files and disks, 2 what
 * the kernel keeps for reuse, 3 both; only 1 to 4, and only root.
 */
int procfs_vm_drop_caches(void)
{
	static char chunk[64 * 1024];
	long before, fd, pid;
	int i, status;

	if (!conf_guest)
		return CONF_TCONF;
	OK(fd, conf_creat("dropme", ""));
	for (i = 0; i < 16; i++)
		EXPECT(S3(SYS_write, fd, chunk, sizeof(chunk)), (long)sizeof(chunk));
	EXPECT(S1(SYS_fsync, fd), 0);
	EXPECT(S1(SYS_close, fd), 0);
	OK(before, meminfo("Buffers:") + meminfo("Cached:"));
	CHECK(before >= 1024);
	EXPECT(drop_caches("3\n"), 2);
	rt_diag("cached_kb_before=", before);
	rt_diag("cached_kb_after=", meminfo("Buffers:") + meminfo("Cached:"));
	CHECK(meminfo("Buffers:") + meminfo("Cached:") <= before - 1024);
	EXPECT(drop_caches("1"), 1);
	EXPECT_ERR(drop_caches("0"), EINVAL);
	EXPECT_ERR(drop_caches("5"), EINVAL);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresuid, 65534, 65534, 65534) != 0)
			S1(SYS_exit, 2);
		S1(SYS_exit, drop_caches("3") == -EACCES ? 0 : 1);
	}
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}

/*
 * The pages of a file stay Cached when its last mapping goes, for the next
 * one, and count as available; drop_caches gives them back, and so does the
 * end of the file.
 */
int procfs_meminfo_unmapped_stays(void)
{
	static char chunk[64 * 1024];
	const long size = 32 * (long)sizeof(chunk);
	long before, after, fd, a, i;

	if (!conf_guest)
		return CONF_TCONF;
	OK(fd, conf_creat("mapme", ""));
	for (i = 0; i < 32; i++)
		EXPECT(S3(SYS_write, fd, chunk, sizeof(chunk)), (long)sizeof(chunk));
	EXPECT(S1(SYS_fsync, fd), 0);
	EXPECT(drop_caches("1"), 1);
	OK(before, meminfo("Cached:"));
	OK(a, S6(SYS_mmap, 0, size, PROT_READ, MAP_SHARED, fd, 0));
	for (i = 0; i < size; i += 4096)
		(void)*(volatile char *)(a + i);
	EXPECT(S2(SYS_munmap, a, size), 0);
	OK(after, meminfo("Cached:"));
	rt_diag("cached_kb_more=", after - before);
	CHECK(after - before >= size / 1024 - 256);
	CHECK(meminfo("MemAvailable:") >= meminfo("MemFree:") + size / 1024 - 256);
	EXPECT(drop_caches("1"), 1);
	CHECK(meminfo("Cached:") <= after - size / 1024 + 256);

	/* And when the file goes. */
	OK(a, S6(SYS_mmap, 0, size, PROT_READ, MAP_SHARED, fd, 0));
	for (i = 0; i < size; i += 4096)
		(void)*(volatile char *)(a + i);
	EXPECT(S2(SYS_munmap, a, size), 0);
	OK(after, meminfo("Cached:"));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "mapme", 0), 0);
	CHECK(meminfo("Cached:") <= after - size / 1024 + 256);
	return CONF_PASS;
}

/*
 * read(2) leaves the pages of a file Cached and gives what the file has: after
 * a write, a store of a mapping, a truncation, and to a buffer that is a
 * mapping of the file itself.
 */
int procfs_meminfo_read_stays(void)
{
	static char chunk[64 * 1024];
	const long size = 32 * (long)sizeof(chunk);
	long before, after, fd, i, a;
	volatile char *p;

	if (!conf_guest)
		return CONF_TCONF;
	OK(fd, conf_creat("readme", ""));
	rt_fill(chunk, 'a', sizeof(chunk));
	for (i = 0; i < 32; i++)
		EXPECT(S3(SYS_write, fd, chunk, sizeof(chunk)), (long)sizeof(chunk));
	EXPECT(S1(SYS_fsync, fd), 0);
	EXPECT(drop_caches("1"), 1);
	OK(before, meminfo("Cached:"));
	for (i = 0; i < 32; i++)
		EXPECT(S4(SYS_pread64, fd, chunk, sizeof(chunk), i * (long)sizeof(chunk)),
		       (long)sizeof(chunk));
	CHECK(chunk[0] == 'a' && chunk[sizeof(chunk) - 1] == 'a');
	OK(after, meminfo("Cached:"));
	CHECK(after - before >= size / 1024 - 256);

	EXPECT(S4(SYS_pwrite64, fd, "bc", 2, 4095), 2);
	EXPECT(S4(SYS_pread64, fd, chunk, 4, 4094), 4);
	CHECK(chunk[0] == 'a' && chunk[1] == 'b' && chunk[2] == 'c' && chunk[3] == 'a');
	OK(a, S6(SYS_mmap, 0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
	p = (volatile char *)a;
	p[1] = 'd';
	EXPECT(S4(SYS_pread64, fd, chunk, 2, 0), 2);
	CHECK(chunk[0] == 'a' && chunk[1] == 'd');
	/* Its own first page, over the second that nobody touched yet. */
	EXPECT(S4(SYS_pread64, fd, a + 4096, 4096, 0), 4096);
	CHECK(p[4097] == 'd' && p[8191] == 'b');
	EXPECT(S2(SYS_munmap, a, 8192), 0);

	EXPECT(S2(SYS_ftruncate, fd, 5000), 0);
	EXPECT(S4(SYS_pread64, fd, chunk, sizeof(chunk), 0), 5000);
	EXPECT(S4(SYS_pread64, fd, chunk, sizeof(chunk), 5000), 0);
	EXPECT(S2(SYS_ftruncate, fd, 9000), 0);
	EXPECT(S4(SYS_pread64, fd, chunk, sizeof(chunk), 4999), 4001);
	CHECK(chunk[1] == 0 && chunk[4000] == 0);
	EXPECT_ERR(S4(SYS_pread64, fd, 8, 16, 0), EFAULT);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * What a mapping stored to is Dirty until msync(2), which leaves it clean and
 * mapped; what is stored after that is not lost, be it while the next one runs.
 */
int procfs_meminfo_msync_cleans(void)
{
	const long size = 2 * 1024 * 1024;
	volatile long *p;
	long fd, a, i, pid, last = 0, dirty;
	int status;

	if (!conf_guest)
		return CONF_TCONF;
	OK(fd, conf_creat("dirtyme", ""));
	EXPECT(S2(SYS_ftruncate, fd, size), 0);
	S0(SYS_sync);
	OK(a, S6(SYS_mmap, 0, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
	p = (volatile long *)a;
	for (i = 0; i < size; i += 4096)
		*(volatile char *)(a + i) = 1;
	OK(dirty, meminfo("Dirty:"));
	CHECK(dirty >= size / 1024);
	EXPECT(S3(SYS_msync, a, size, MS_SYNC), 0);
	OK(dirty, meminfo("Dirty:"));
	rt_diag("dirty_kb_after_msync=", dirty);
	CHECK(dirty < size / 1024 / 2);

	/* One counts in the first page; the other writes it back all the time. */
	OK(pid, rt_fork());
	if (pid == 0)
	{
		for (i = 1; i <= 2000000; i++)
			p[1] = i;
		S1(SYS_exit, 0);
	}
	for (i = 0; i < 200; i++)
		EXPECT(S3(SYS_msync, a, 4096, MS_SYNC), 0);
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(status, 0);
	EXPECT(S3(SYS_msync, a, 4096, MS_SYNC), 0);
	EXPECT(S2(SYS_munmap, a, size), 0);
	EXPECT(drop_caches("1"), 1);
	EXPECT(S4(SYS_pread64, fd, &last, sizeof(last), sizeof(long)), (long)sizeof(last));
	EXPECT(last, 2000000);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * Pages of files that nobody maps are memory to be had: a program gets more
 * than is free, with nobody killed.
 */
int procfs_meminfo_unmapped_goes(void)
{
	long free_kb, cached, a, fd, i, size, pid;
	int status;

	if (!conf_guest)
		return CONF_TCONF;
	EXPECT(drop_caches("1"), 1);
	OK(free_kb, meminfo("MemFree:"));
	if (free_kb > 1024 * 1024)
		return CONF_TCONF;
	size = (free_kb / 2 * 1024) & ~4095L;
	OK(fd, conf_creat("holes", ""));
	EXPECT(S2(SYS_ftruncate, fd, size), 0);
	OK(a, S6(SYS_mmap, 0, size, PROT_READ, MAP_SHARED, fd, 0));
	for (i = 0; i < size; i += 4096)
		(void)*(volatile char *)(a + i);
	EXPECT(S2(SYS_munmap, a, size), 0);
	OK(cached, meminfo("Cached:"));
	CHECK(cached >= size / 1024);

	OK(pid, rt_fork());
	if (pid == 0)
	{
		/* Three quarters of what was free: half of it is in the cache. */
		size = size / 2 * 3;
		a = S6(SYS_mmap, 0, size, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (a < 0)
			S1(SYS_exit, 2);
		for (i = 0; i < size; i += 4096)
			*(volatile char *)(a + i) = 1;
		S1(SYS_exit, meminfo("Cached:") < cached ? 0 : 1);
	}
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(status, 0);
	/* What it took from is whole for the next mapping. */
	OK(a, S6(SYS_mmap, 0, 4096, PROT_READ, MAP_SHARED, fd, 0));
	CHECK(*(volatile char *)a == 0);
	EXPECT(S2(SYS_munmap, a, 4096), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * The pages of a memfd are Shmem, and Cached, while it holds them, and
 * leave both when it is closed (Linux NR_SHMEM, NR_FILE_PAGES).
 */
int procfs_meminfo_shmem(void)
{
	static char page[4096];
	long shmem, cached;
	long fd;
	int i;

	OK(shmem, meminfo("Shmem:"));
	OK(cached, meminfo("Cached:"));
	OK(fd, S2(SYS_memfd_create, "meminfo", 0));
	for (i = 0; i < 256; i++)
	{
		page[0] = (char)i;
		EXPECT(S3(SYS_write, fd, page, sizeof(page)), (long)sizeof(page));
	}
	rt_diag("shmem_kb=", meminfo("Shmem:") - shmem);
	CHECK(meminfo("Shmem:") >= shmem + 1024);
	CHECK(meminfo("Cached:") >= cached + 1024);
	CHECK(meminfo("Cached:") >= meminfo("Shmem:"));
	EXPECT(S1(SYS_close, fd), 0);
	CHECK(meminfo("Shmem:") < shmem + 1024);
	return CONF_PASS;
}

/* SwapTotal/SwapFree agree with sysinfo(2) and with /proc/swaps. */
int procfs_swap_consistent(void)
{
	struct sysinfo si;
	long swap_total, swap_free, n, sum_size = 0, sum_used = 0;
	const char *p;

	ensure_proc();
	EXPECT(S1(SYS_sysinfo, &si), 0);
	OK(n, slurp("/proc/meminfo"));
	swap_total = key_num(g_buf, "SwapTotal:");
	swap_free = key_num(g_buf, "SwapFree:");
	rt_diag("SwapTotal=", swap_total);
	rt_diag("SwapFree=", swap_free);
	CHECK(swap_total >= 0 && swap_free >= 0 && swap_free <= swap_total);
	EXPECT(swap_total,
	       (long)((unsigned long)si.totalswap * si.mem_unit / 1024));
	EXPECT(swap_free,
	       (long)((unsigned long)si.freeswap * si.mem_unit / 1024));
	OK(n, slurp("/proc/swaps"));
	/* Header line, then: Filename Type Size Used Priority (kB). */
	for (p = g_buf; *p && *p != '\n'; p++)
		;
	while (*p)
	{
		int f;

		p++;
		if (!*p)
			break;
		for (f = 0; f < 2; f++)
		{
			while (*p && !is_space(*p))
				p++;
			while (*p == ' ' || *p == '\t')
				p++;
		}
		sum_size += parse_num(p, &p);
		sum_used += parse_num(p, &p);
		while (*p && *p != '\n')
			p++;
	}
	EXPECT(sum_size, swap_total);
	EXPECT(sum_used, swap_total - swap_free);
	return CONF_PASS;
}

/*
 * N spinning tasks show up in procs_running and in the run count of
 * /proc/loadavg at once, raise load1 at the next LOAD_FREQ sample (every
 * 5 s), and load1 decays once they are gone.
 *
 * load1 is an EWMA of the run count sampled once per LOAD_FREQ, and any
 * task runnable at a sample counts (Linux calc_global_load()): the
 * harness parent polls its case every 2 ms, so one more task is sometimes
 * caught. Each update moves load1 toward the sampled count by 8 %
 * (1 - exp(-5/60)), so it falls only while that count is below load1.
 * One sample of 16 spinners adds about 1.28, the same as two of 8 did,
 * well above the one stray task the background may add; a window of one
 * period plus a margin holds at least one such sample.
 */
#define LOAD_SPINNERS 16
#define LOAD_WINDOW_MS 5300
#define LOAD_START_MS 3000

int procfs_loadavg_runqueue(void)
{
	long pids[LOAD_SPINNERS];
	long l0, l1, l2, peak, running = 0, r_load = 0, n, t0;
	const char *p;
	int i, status;

	ensure_proc();
	OK(n, slurp("/proc/loadavg"));
	l0 = parse_centi(g_buf, 0);
	for (i = 0; i < LOAD_SPINNERS; i++)
	{
		/* Bounded, so a failed case never leaves a spinner behind. */
		pids[i] = rt_fork();
		if (pids[i] == 0)
		{
			spin_ms(LOAD_START_MS + 2 * LOAD_WINDOW_MS);
			rt_exit(0);
		}
	}
	/* Every spinner runnable: a slow (emulated) CPU forks them later. */
	t0 = rt_now_ms();
	do
	{
		rt_sleep_ms(100);
		OK(n, slurp("/proc/stat"));
		running = key_num(g_buf, "procs_running ");
		OK(n, slurp("/proc/loadavg"));
		p = g_buf;
		for (i = 0; i < 3; i++)
			(void)parse_centi(p, &p);
		r_load = parse_num(p, 0);
	} while ((running < LOAD_SPINNERS || r_load < LOAD_SPINNERS) &&
		 rt_now_ms() - t0 < LOAD_START_MS);
	rt_diag("procs_running=", running);
	rt_diag("loadavg_running=", r_load);
	rt_sleep_ms(LOAD_WINDOW_MS);
	OK(n, slurp("/proc/loadavg"));
	l1 = parse_centi(g_buf, 0);
	rt_diag("load1_spinning_centi=", l1);
	for (i = 0; i < LOAD_SPINNERS; i++)
		(void)S2(SYS_kill, pids[i], SIGKILL);
	for (i = 0; i < LOAD_SPINNERS; i++)
		(void)rt_wait(pids[i], &status, 0);
	/*
	 * A sample may land between the read above and the last spinner's
	 * exit (on a loaded host the kills take a while) and raise load1
	 * further: the peak is what load1 must fall below once they are gone.
	 */
	OK(n, slurp("/proc/loadavg"));
	peak = parse_centi(g_buf, 0);
	if (peak < l1)
		peak = l1;
	rt_diag("load1_peak_centi=", peak);
	/*
	 * A stray runnable task at a sample can hold load1 up for that sample:
	 * read it once per window, up to four windows; it must fall below the
	 * peak.
	 */
	l2 = peak;
	for (i = 0; i < 4 && l2 >= peak; i++)
	{
		rt_sleep_ms(LOAD_WINDOW_MS);
		OK(n, slurp("/proc/loadavg"));
		l2 = parse_centi(g_buf, 0);
		/* One line per window: the runner stops a guest silent for 40 s. */
		rt_diag("load1_centi=", l2);
	}
	rt_diag("load1_windows=", i);
	rt_diag("load1_before_x100=", l0);
	rt_diag("load1_spinning_x100=", l1);
	rt_diag("load1_after_x100=", l2);
	for (i = 0; i < LOAD_SPINNERS; i++)
		CHECK(pids[i] > 0);
	CHECK(running >= LOAD_SPINNERS);
	CHECK(r_load >= LOAD_SPINNERS);
	CHECK(l1 >= l0 + 40);
	CHECK(l2 < peak);
	return CONF_PASS;
}

/* Parse "0" or "0-N" (a sysfs cpu list); the count of CPUs or -1. */
static long cpu_list_count(const char *path)
{
	const char *p;
	long lo, hi;

	if (slurp(path) <= 0)
		return -1;
	lo = parse_num(g_buf, &p);
	hi = lo;
	if (*p == '-')
		hi = parse_num(p + 1, &p);
	if (*p != '\n' || lo != 0 || hi < lo)
		return -1;
	return hi - lo + 1;
}

/* Entries of @path named "cpu<digits>": the cpuN device directories. */
static long cpu_dir_count(const char *path)
{
	char buf[1024];
	long count = 0;
	long fd;
	long n;

	fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY | O_DIRECTORY, 0);
	if (fd < 0)
		return -1;
	while ((n = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
	{
		long off;

		/* d_ino 8, d_off 8, d_reclen 2, d_type 1, d_name */
		for (off = 0; off < n; off += *(unsigned short *)(buf + off + 16))
		{
			const char *name = buf + off + 19;

			if (name[0] == 'c' && name[1] == 'p' && name[2] == 'u' &&
			    name[3] >= '0' && name[3] <= '9')
				count++;
		}
	}
	(void)S1(SYS_close, fd);
	return count;
}

/*
 * online/possible/present name the CPUs /proc/stat lists, every present
 * CPU came online at boot (SMP stage S2: run with -smp N), and each
 * possible CPU has its cpuN device, in /sys/devices and on the cpu bus.
 */
int sysfs_cpu_lists(void)
{
	long ncpu, online, possible, present, n;

	ensure_proc();
	ensure_mount("/sys", "/sys/devices/system/cpu/online", "sysfs");
	OK(n, stat_cpu_sum(&ncpu));
	online = cpu_list_count("/sys/devices/system/cpu/online");
	possible = cpu_list_count("/sys/devices/system/cpu/possible");
	present = cpu_list_count("/sys/devices/system/cpu/present");
	rt_diag("stat_ncpu=", ncpu);
	rt_diag("online=", online);
	rt_diag("present=", present);
	EXPECT(online, ncpu);
	EXPECT(online, present);
	CHECK(possible >= present);
	EXPECT(cpu_dir_count("/sys/devices/system/cpu"), possible);
	EXPECT(cpu_dir_count("/sys/bus/cpu/devices"), possible);
	return CONF_PASS;
}

/* "0x1af4\n" -> 0x1af4; -1 when it is not hex. */
static long parse_hex(const char *p)
{
	long v = 0;

	if (p[0] != '0' || p[1] != 'x')
		return -1;
	for (p += 2; *p && *p != '\n'; p++)
	{
		int d = is_digit(*p) ? *p - '0' : (*p >= 'a' && *p <= 'f') ? *p - 'a' + 10 : -1;

		if (d < 0)
			return -1;
		v = v * 16 + d;
	}
	return v;
}

/*
 * Firmware that publishes ACPI (a PC, a UEFI server) also describes a PCI
 * root and SMBIOS tables; a device-tree board or a hosted kernel need not.
 */
static int platform_has_acpi(void)
{
	return slurp("/sys/firmware/ir0/acpi_rsdp") > 0 && !rt_memeq(g_buf, "unavailable", 11);
}

/* @dev/@attr parsed as hex, or -1. */
static long pci_attr_hex(const char *dev, const char *attr)
{
	char path[128];

	path[0] = '\0';
	rt_cat(path, sizeof(path), "/sys/bus/pci/devices/");
	rt_cat(path, sizeof(path), dev);
	rt_cat(path, sizeof(path), "/");
	rt_cat(path, sizeof(path), attr);
	return slurp(path) > 0 ? parse_hex(g_buf) : -1;
}

/*
 * Every PCI function has its device in /sys/bus/pci/devices, whose
 * vendor, device and class agree with the first bytes of its config file,
 * as lspci and libpci read them.
 */
int sysfs_pci_devices(void)
{
	char names[16][16];
	char buf[1024];
	char path[128];
	long count = 0;
	long fd, n, i;

	ensure_mount("/sys", "/sys/kernel", "sysfs");
	fd = S4(SYS_openat, AT_FDCWD, "/sys/bus/pci/devices", O_RDONLY | O_DIRECTORY, 0);
	if (fd < 0 && !platform_has_acpi())
		return CONF_TCONF;
	CHECK(fd >= 0);
	while ((n = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
	{
		long off;

		for (off = 0; off < n; off += *(unsigned short *)(buf + off + 16))
		{
			const char *name = buf + off + 19;

			if (name[0] != '.' && count < 16)
			{
				names[count][0] = '\0';
				rt_cat(names[count], sizeof(names[count]), name);
				count++;
			}
		}
	}
	(void)S1(SYS_close, fd);
	rt_diag("pci_functions=", count);
	CHECK(count > 0);
	for (i = 0; i < count; i++)
	{
		const unsigned char *c = (const unsigned char *)g_buf;
		long vendor = pci_attr_hex(names[i], "vendor");
		long device = pci_attr_hex(names[i], "device");
		long class = pci_attr_hex(names[i], "class");

		path[0] = '\0';
		rt_cat(path, sizeof(path), "/sys/bus/pci/devices/");
		rt_cat(path, sizeof(path), names[i]);
		rt_cat(path, sizeof(path), "/config");
		EXPECT(slurp(path), 256);
		EXPECT(c[0] | c[1] << 8, vendor);
		EXPECT(c[2] | c[3] << 8, device);
		EXPECT(c[9] | c[10] << 8 | c[11] << 16, class);
		CHECK(vendor != 0xffff);
	}
	return CONF_PASS;
}

/*
 * SMBIOS reaches userspace as Linux hands it to dmidecode: the entry
 * point and the table in /sys/firmware/dmi/tables, the table as long as
 * the entry point says, and the identity strings in /sys/class/dmi/id.
 */
int sysfs_dmi_tables(void)
{
	const unsigned char *e = (const unsigned char *)g_buf;
	long len, n;

	ensure_mount("/sys", "/sys/kernel", "sysfs");
	n = slurp("/sys/firmware/dmi/tables/smbios_entry_point");
	if (n < 0 && !platform_has_acpi())
		return CONF_TCONF;
	CHECK(n >= 24);
	if (rt_memeq(g_buf, "_SM3_", 5))
		len = e[12] | e[13] << 8 | e[14] << 16 | (long)e[15] << 24;
	else
	{
		CHECK(rt_memeq(g_buf, "_SM_", 4) && n >= 31);
		len = e[22] | e[23] << 8;
	}
	n = slurp("/sys/firmware/dmi/tables/DMI");
	rt_diag("dmi_len=", n);
	/* SMBIOS 3 gives the maximum size; the table may end before it. */
	CHECK(n > 0 && n <= len);
	CHECK(slurp("/sys/class/dmi/id/sys_vendor") > 1);
	return CONF_PASS;
}

/* /proc/diskstats has a line "<ma> <mi> <name> ...". */
static int diskstats_has(const char *buf, long ma, long mi, const char *name)
{
	const char *line = buf;

	while (*line)
	{
		const char *p = line;
		size_t len = rt_strlen(name);

		if (parse_num(p, &p) == ma && parse_num(p, &p) == mi)
		{
			while (*p == ' ')
				p++;
			if (rt_memeq(p, name, len) && p[len] == ' ')
				return 1;
		}
		while (*line && *line != '\n')
			line++;
		if (*line)
			line++;
	}
	return 0;
}

/*
 * What the disk that holds @dev has done, from /proc/diskstats: the writes
 * and the cache flushes it completed (fields 5 and 16 of iostats.rst). A
 * partition counts no flushes: they are on the line of its disk, before it.
 */
static int disk_done(dev_t dev, long *writes, long *flushes)
{
	const char *disk = "";
	size_t disk_len = 0;
	const char *line;
	long ma, mi, n;
	size_t len;
	int field;

	if (slurp("/proc/diskstats") <= 0)
		return 0;
	for (line = g_buf; *line; line += *line == '\n')
	{
		const char *p = line;

		ma = parse_num(p, &p);
		mi = parse_num(p, &p);
		while (*p == ' ')
			p++;
		for (len = 0; p[len] && p[len] != ' ' && p[len] != '\n'; len++)
			;
		if (!disk_len || len <= disk_len || !rt_memeq(p, disk, disk_len))
		{
			disk = p;
			disk_len = len;
		}
		if (ma == (long)major(dev) && mi == (long)minor(dev))
		{
			p = disk + disk_len;
			for (field = 1; field <= 16; field++)
			{
				n = parse_num(p, &p);
				if (field == 5)
					*writes = n;
			}
			*flushes = n;
			return 1;
		}
		while (*line && *line != '\n')
			line++;
	}
	return 0;
}

/*
 * fsync(2) and fdatasync(2) write the file's data to the disk and then have
 * the disk empty its own volatile cache (Linux blkdev_issue_flush()): without
 * that a power cut loses what they reported as stored. The root disk of every
 * guest of this suite has such a cache; one without it is sent no flush.
 */
int fs_fsync_flushes_disk(void)
{
	static const int calls[] = { SYS_fsync, SYS_fdatasync };
	long writes, flushes, writes_after, flushes_after;
	struct stat st;
	unsigned int i;
	long fd;

	ensure_proc();
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, ".", &st, 0), 0);
	if (major(st.st_dev) == 0)
		return CONF_TCONF; /* no disk of its own: tmpfs, btrfs */
	OK(fd, conf_creat("f", 0));
	for (i = 0; i < sizeof(calls) / sizeof(calls[0]); i++)
	{
		CHECK(disk_done(st.st_dev, &writes, &flushes));
		EXPECT(S3(SYS_write, fd, "data", 4), 4);
		EXPECT(S1(calls[i], fd), 0);
		CHECK(disk_done(st.st_dev, &writes_after, &flushes_after));
		CHECK(writes_after > writes);
		CHECK(flushes_after > flushes);
	}
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * Every disk and partition /proc/partitions names is in /sys/class/block
 * (disks also in /sys/block), with the dev number stat(2) gives its node
 * in /dev, and in /proc/diskstats on a line of the same numbers.
 */
int sysfs_block_devices(void)
{
	char parts[1024];
	char path[96];
	char want[24];
	const char *line;
	long checked = 0;
	long n;

	ensure_proc();
	ensure_mount("/sys", "/sys/kernel", "sysfs");
	OK(n, slurp("/proc/partitions"));
	if ((size_t)n >= sizeof(parts))
		n = sizeof(parts) - 1;
	for (long i = 0; i < n; i++)
		parts[i] = g_buf[i];
	parts[n] = '\0';
	for (line = parts; *line; )
	{
		const char *p = line;
		long ma = parse_num(p, &p);
		long mi, blocks;
		char name[32];
		struct stat st;
		size_t len = 0;

		mi = parse_num(p, &p);
		blocks = parse_num(p, &p);
		while (*p == ' ')
			p++;
		while (p[len] && p[len] != '\n' && len < sizeof(name) - 1)
		{
			name[len] = p[len];
			len++;
		}
		name[len] = '\0';
		line = p + len + (p[len] == '\n');
		/* The header and the blank line parse as major 0. */
		if (!len || blocks <= 0 || ma <= 0)
			continue;
		want[0] = '\0';
		rt_catn(want, sizeof(want), ma);
		rt_cat(want, sizeof(want), ":");
		rt_catn(want, sizeof(want), mi);
		rt_cat(want, sizeof(want), "\n");
		path[0] = '\0';
		rt_cat(path, sizeof(path), "/sys/class/block/");
		rt_cat(path, sizeof(path), name);
		rt_cat(path, sizeof(path), "/dev");
		rt_diag(name, ma * 1000 + mi);
		CHECK(slurp(path) > 0 && rt_streq(g_buf, want));
		path[0] = '\0';
		rt_cat(path, sizeof(path), "/dev/");
		rt_cat(path, sizeof(path), name);
		if (S4(SYS_newfstatat, AT_FDCWD, path, &st, 0) == 0)
		{
			EXPECT((long)major(st.st_rdev), ma);
			EXPECT((long)minor(st.st_rdev), mi);
		}
		OK(n, slurp("/proc/diskstats"));
		CHECK(diskstats_has(g_buf, ma, mi, name));
		checked++;
	}
	if (!checked)
		return CONF_TCONF;
	return CONF_PASS;
}

/*
 * A platform booted from a device tree shows it as Linux does: the blob in
 * /sys/firmware/fdt, each property a file of devicetree/base holding its
 * bytes, and /proc/device-tree a link there.
 */
int sysfs_devicetree(void)
{
	const unsigned char *b = (const unsigned char *)g_buf;
	char link[64];
	long n;

	ensure_proc();
	ensure_mount("/sys", "/sys/kernel", "sysfs");
	if (slurp("/sys/firmware/ir0/dtb") <= 0 || rt_memeq(g_buf, "unavailable", 11))
		return CONF_TCONF;
	n = slurp("/sys/firmware/fdt");
	CHECK(n >= 40);
	CHECK(b[0] == 0xd0 && b[1] == 0x0d && b[2] == 0xfe && b[3] == 0xed);
	EXPECT(slurp("/sys/firmware/devicetree/base/#address-cells"), 4);
	/* A string list: NUL-terminated strings. */
	n = slurp("/proc/device-tree/compatible");
	CHECK(n > 1 && g_buf[n - 1] == '\0');
	n = S4(SYS_readlinkat, AT_FDCWD, "/proc/device-tree", link, sizeof(link));
	EXPECT(n, 29);
	CHECK(rt_memeq(link, "/sys/firmware/devicetree/base", 29));
	return CONF_PASS;
}

/*
 * /proc/<pid>/stat has the 52 fields of Linux; nice (19) follows
 * setpriority(2), priority (18) is 20 + nice and num_threads (20) counts
 * the thread group.
 */
int procfs_pid_stat_fields(void)
{
	long n;

	ensure_proc();
	OK(n, slurp("/proc/self/stat"));
	rt_diag("fields=", stat_field_count(g_buf));
	EXPECT(stat_field_count(g_buf), 52);
	EXPECT(stat_field(g_buf, 20), 1);
	EXPECT(S3(SYS_setpriority, PRIO_PROCESS, 0, 5), 0);
	OK(n, slurp("/proc/self/stat"));
	EXPECT(stat_field(g_buf, 19), 5);
	EXPECT(stat_field(g_buf, 18), 25);
	return CONF_PASS;
}

/*
 * Where the program is: killall5(8) takes a process whose code starts and
 * ends at 0 for a kernel thread. Who may not look into a process reads 1.
 */
int procfs_pid_stat_addresses(void)
{
	static int in_data = 1;
	long here = (long)&procfs_pid_stat_addresses;
	long data = (long)&in_data;
	long n, pid;
	int status;

	ensure_proc();
	OK(n, slurp("/proc/self/stat"));
	CHECK(stat_field(g_buf, 26) <= here && here < stat_field(g_buf, 27));
	CHECK(stat_field(g_buf, 45) <= data && data < stat_field(g_buf, 46));
	CHECK(stat_field(g_buf, 28) > (long)&n);
	CHECK(stat_field(g_buf, 48) > stat_field(g_buf, 28));
	CHECK(stat_field(g_buf, 49) > stat_field(g_buf, 48));
	CHECK(stat_field(g_buf, 50) >= stat_field(g_buf, 49));
	CHECK(stat_field(g_buf, 51) >= stat_field(g_buf, 50));
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresuid, 65534, 65534, 65534) != 0)
			rt_exit(2);
		if (slurp("/proc/1/stat") <= 0)
			rt_exit(3);
		rt_exit(stat_field(g_buf, 26) == 1 &&
			stat_field(g_buf, 27) == 1 &&
			stat_field(g_buf, 28) == 0 &&
			stat_field(g_buf, 45) == 0 &&
			stat_field(g_buf, 47) == 0 ? 0 : 4);
	}
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/* status carries Tgid, VmRSS and the context switch counters. */
int procfs_pid_status_keys(void)
{
	long n, pid = S0(SYS_getpid);

	ensure_proc();
	OK(n, slurp("/proc/self/status"));
	EXPECT(key_num(g_buf, "Tgid:"), pid);
	CHECK(key_num(g_buf, "VmSize:") > 0);
	CHECK(key_num(g_buf, "VmRSS:") > 0);
	CHECK(key_num(g_buf, "RssAnon:") >= 0);
	CHECK(key_num(g_buf, "voluntary_ctxt_switches:") >= 0);
	CHECK(key_num(g_buf, "nonvoluntary_ctxt_switches:") >= 0);
	return CONF_PASS;
}

/* /proc/<pid>/task/<tid>/stat names the thread itself. */
int procfs_task_dir(void)
{
	char path[64];
	long n, pid = S0(SYS_getpid);

	ensure_proc();
	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/self/task/");
	rt_catn(path, sizeof(path), pid);
	rt_cat(path, sizeof(path), "/stat");
	OK(n, slurp(path));
	EXPECT(parse_num(g_buf, 0), pid);
	EXPECT(stat_field_count(g_buf), 52);
	return CONF_PASS;
}

/* The numeric names of @path: how many, or -1 when one goes down. */
static long pid_names_ascending(const char *path)
{
	long fd = S3(SYS_openat, AT_FDCWD, path, O_RDONLY | O_DIRECTORY);
	long last = 0;
	long count = 0;
	long n;

	if (fd < 0)
		return fd;
	while ((n = S3(SYS_getdents64, fd, g_buf, sizeof(g_buf))) > 0)
	{
		long off = 0;

		while (off < n)
		{
			struct dirent *d = (struct dirent *)(g_buf + off);
			long nr = rt_atol(d->d_name);

			off += d->d_reclen;
			if (d->d_name[0] < '0' || d->d_name[0] > '9')
				continue;
			if (nr <= last && count >= 0)
			{
				rt_diag("after=", last);
				rt_diag("pid=", nr);
				count = -1;
			}
			last = nr;
			count += count >= 0;
		}
	}
	(void)S1(SYS_close, fd);
	return count;
}

static int listed_thread(void *arg)
{
	(void)arg;
	rt_sleep_ms(10000);
	return 0;
}

/* /proc and /proc/<pid>/task list their numbers from low to high. */
int procfs_pids_ascending(void)
{
	static char stacks[LISTED_TASKS][4096] __attribute__((aligned(16)));
	int status = 0;
	int ready[2];
	char path[64];
	char c;
	long pid;
	int i;

	ensure_proc();
	EXPECT(S2(SYS_pipe2, ready, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		for (i = 0; i < LISTED_TASKS; i++)
		{
			if (rt_clone_fn(CLONE_VM | CLONE_FS | CLONE_FILES |
					CLONE_SIGHAND | CLONE_THREAD |
					CLONE_SYSVSEM,
					stacks[i] + sizeof(stacks[i]),
					listed_thread, 0) < 0)
				rt_exit(8);
		}
		(void)S3(SYS_write, ready[1], "x", 1);
		rt_sleep_ms(10000);
		rt_exit(0);
	}
	EXPECT(S3(SYS_read, ready[0], &c, 1), 1);
	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/");
	rt_catn(path, sizeof(path), pid);
	rt_cat(path, sizeof(path), "/task");
	EXPECT(pid_names_ascending(path), LISTED_TASKS + 1);
	/* init, this case and the child at least. */
	CHECK(pid_names_ascending("/proc") >= 3);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(rt_wait(pid, &status, 0), pid);
	return CONF_PASS;
}

/* readlink(2) of /proc/self/fd/@fd, terminated, into @out. */
static long fd_link(long fd, char *out, size_t cap)
{
	char path[48];
	long n;

	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/self/fd/");
	rt_catn(path, sizeof(path), fd);
	n = S4(SYS_readlinkat, AT_FDCWD, path, out, cap - 1);
	out[n > 0 ? n : 0] = '\0';
	return n;
}

#define NR_OPEN_FILE "/proc/sys/fs/nr_open"

static long nofile(unsigned long most)
{
	struct rlimit rl = { most, most };

	return S4(SYS_prlimit64, 0, RLIMIT_NOFILE, &rl, 0);
}

static long write_file(const char *path, const char *text)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_WRONLY, 0);
	long n;

	if (fd < 0)
		return fd;
	n = S3(SYS_write, fd, text, (long)rt_strlen(text));
	(void)S1(SYS_close, fd);
	return n;
}

/* In a child, for its limits and its table: 0 when all holds. */
static int many_descriptors(void)
{
	static struct pollfd set[5000];
	struct timespec now = { 0 };
	uint64_t v = 7;
	char name[32];
	int status = 0;
	long pid;
	long fd;
	long i;

	/* CAP_SYS_RESOURCE raises the limit up to nr_open and not past it. */
	if (nofile(1048577) != -EPERM || nofile(1048576) != 0)
		return 2;
	fd = S2(SYS_eventfd2, 7, EFD_CLOEXEC);
	if (fd < 0 || S3(SYS_dup3, fd, 60000, 0) != 60000)
		return 3;
	if (S3(SYS_dup3, fd, 1048575, O_CLOEXEC) != 1048575 ||
	    S3(SYS_dup3, fd, 1048576, 0) != -EBADF)
		return 4;
	/* The lowest free one, with holes of any size. */
	if (S3(SYS_fcntl, fd, F_DUPFD, 60000) != 60001 ||
	    S3(SYS_fcntl, fd, F_DUPFD, 1048575) != -EMFILE ||
	    S1(SYS_dup, fd) != fd + 1 || S1(SYS_close, 60000) != 0 ||
	    S3(SYS_fcntl, fd, F_DUPFD, 59999) != 59999 ||
	    S3(SYS_fcntl, fd, F_DUPFD, 59999) != 60000)
		return 5;
	/* All the words of a stretch full: the next is after them. */
	for (i = fd + 2; i < 700; i++)
	{
		if (S1(SYS_dup, fd) != i)
			return 6;
	}
	if (S1(SYS_close, 300) != 0 || S1(SYS_dup, fd) != 300 || S1(SYS_dup, fd) != 700)
		return 7;
	if (S3(SYS_fcntl, 1048575, F_GETFD, 0) != FD_CLOEXEC ||
	    S3(SYS_fcntl, 60000, F_GETFD, 0) != 0)
		return 8;
	if (fd_link(1048575, name, sizeof(name)) <= 0)
		return 9;
	pid = rt_fork();
	if (pid == 0)
		rt_exit(S3(SYS_read, 1048575, &v, 8) == 8 && v == 7 &&
			S3(SYS_fcntl, 1048575, F_GETFD, 0) == FD_CLOEXEC ? 0 : 1);
	if (rt_wait(pid, &status, 0) != pid || status != 0)
		return 10;
	for (i = 0; i < 5000; i++)
	{
		set[i].fd = -1;
		set[i].events = POLLOUT;
	}
	set[4999].fd = 60001;
	if (S5(SYS_ppoll, set, 5000, &now, 0, 0) != 1 || set[4999].revents != POLLOUT)
		return 11;
	/* A lower nr_open bounds what grows from there on. */
	if (write_file(NR_OPEN_FILE, "2048") != 4 || nofile(4096) != -EPERM)
		return 12;
	pid = rt_fork();
	if (pid == 0)
		rt_exit(S1(SYS_close, 1048575) == 0 ? 0 : 1);
	if (rt_wait(pid, &status, 0) != pid || status != 0)
		return 13;
	return S3(SYS_close_range, 3, ~0U, 0) == 0 && fd_link(60001, name, sizeof(name)) < 0 ? 0 : 14;
}

/*
 * proc(5) nr_open: a table of descriptors grows up to it, for who has the
 * RLIMIT_NOFILE, and a larger limit is EPERM also for root.
 */
int procfs_nr_open(void)
{
	int status = 0;
	long pid;

	ensure_proc();
	CHECK(slurp(NR_OPEN_FILE) > 0);
	EXPECT(parse_num(g_buf, 0), 1048576);
	EXPECT_ERR(write_file(NR_OPEN_FILE, "63"), EINVAL);
	EXPECT_ERR(write_file(NR_OPEN_FILE, "268435456"), EINVAL);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(many_descriptors());
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(write_file(NR_OPEN_FILE, "1048576"), 7);
	EXPECT(status, 0);
	return CONF_PASS;
}

#define FILE_MAX_FILE "/proc/sys/fs/file-max"
#define FILE_NR_FILE "/proc/sys/fs/file-nr"

/* As nobody, with the system at its limit: every kind of file is ENFILE. */
static int no_more_files(const char *path)
{
	int fd[2];
	long p;

	if (S1(SYS_setuid, 65534) != 0)
		return 2;
	if (S4(SYS_openat, AT_FDCWD, "/", O_RDONLY | O_DIRECTORY, 0) != -ENFILE ||
	    S4(SYS_openat, AT_FDCWD, path, O_RDWR | O_CREAT, 0600) != -ENFILE)
		return 3;
	if (S2(SYS_pipe2, fd, 0) != -ENFILE || S2(SYS_eventfd2, 0, 0) != -ENFILE ||
	    S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0) != -ENFILE ||
	    S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, fd) != -ENFILE ||
	    S2(SYS_memfd_create, "x", 0) != -ENFILE)
		return 4;
	p = S6(SYS_mmap, 0, 4096, PROT_READ, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (p != -ENFILE)
		return 5;
	/* None of them left a descriptor behind, and dup(2) makes no file. */
	p = S1(SYS_dup, 0);
	return p >= 0 && S1(SYS_dup, 0) == p + 1 ? 0 : 6;
}

/*
 * proc(5) file-max and file-nr: past the limit an open is ENFILE for who has
 * no CAP_SYS_ADMIN, before it makes the file; root goes on.
 */
int procfs_file_max(void)
{
	const char *path = "/tmp/conf_file_max";
	char text[32];
	int status = 0;
	uint64_t was;
	uint64_t nr;
	long fd[200];
	long pid;
	int i;

	ensure_proc();
	(void)S3(SYS_unlinkat, AT_FDCWD, path, 0);
	CHECK(slurp(FILE_MAX_FILE) > 0);
	was = parse_num(g_buf, 0);
	CHECK(was >= 8192);
	CHECK(slurp(FILE_NR_FILE) > 0);
	nr = parse_num(g_buf, 0);
	CHECK(nr > 0 && nr < was);
	for (i = 0; i < 200; i++)
		OK(fd[i], S2(SYS_eventfd2, 0, 0));
	CHECK(slurp(FILE_NR_FILE) > 0);
	EXPECT(parse_num(g_buf, 0), nr + 200);
	for (i = 0; i < 200; i++)
		(void)S1(SYS_close, fd[i]);
	CHECK(slurp(FILE_NR_FILE) > 0);
	EXPECT(parse_num(g_buf, 0), nr);

	EXPECT(write_file(FILE_MAX_FILE, "0"), 1);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(no_more_files(path));
	EXPECT(rt_wait(pid, &status, 0), pid);
	fd[0] = S2(SYS_eventfd2, 0, 0);
	i = 0;
	do
		text[sizeof(text) - 1 - ++i] = (char)('0' + was % 10);
	while ((was /= 10) != 0);
	text[sizeof(text) - 1] = '\0';
	EXPECT(write_file(FILE_MAX_FILE, text + sizeof(text) - 1 - i), i);
	EXPECT(status, 0);
	CHECK(fd[0] >= 0);
	(void)S1(SYS_close, fd[0]);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, path, 0), ENOENT);
	return CONF_PASS;
}

/* Write @name to /proc/<pid>/task/<tid>/comm: what write(2) or open(2) say. */
static long comm_write(long pid, long tid, const char *name)
{
	char path[64];
	long fd;
	long n;

	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/");
	rt_catn(path, sizeof(path), pid);
	rt_cat(path, sizeof(path), "/task/");
	rt_catn(path, sizeof(path), tid);
	rt_cat(path, sizeof(path), "/comm");
	fd = S4(SYS_openat, AT_FDCWD, path, O_RDWR, 0);
	if (fd < 0)
		return fd;
	n = S3(SYS_write, fd, name, (long)rt_strlen(name));
	(void)S1(SYS_close, fd);
	return n;
}

/* As a user, with a second thread: 0 when all holds. */
static int names_its_threads(void)
{
	static char stack[4096] __attribute__((aligned(16)));
	char name[16];
	char path[64];
	long self;
	long tid;

	if (S3(SYS_setresgid, 65534, 65534, 65534) != 0 ||
	    S3(SYS_setresuid, 65534, 65534, 65534) != 0)
		return 2;
	self = S0(SYS_getpid);
	tid = rt_clone_fn(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
			  CLONE_THREAD | CLONE_SYSVSEM,
			  stack + sizeof(stack), listed_thread, 0);
	if (tid < 0)
		return 3;
	if (comm_write(self, tid, "worker") != 6)
		return 4;
	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/self/task/");
	rt_catn(path, sizeof(path), tid);
	rt_cat(path, sizeof(path), "/comm");
	if (slurp(path) < 0 || !rt_streq(g_buf, "worker\n"))
		return 5;
	/* The writer keeps its own name, and all of a long one is taken. */
	if (S2(SYS_prctl, PR_GET_NAME, name) != 0 || rt_streq(name, "worker"))
		return 6;
	if (comm_write(self, self, "a-name-of-twenty-one!") != 21)
		return 7;
	if (S2(SYS_prctl, PR_GET_NAME, name) != 0 || !rt_streq(name, "a-name-of-twent"))
		return 8;
	return comm_write(1, 1, "init") == -EACCES ? 0 : 9;
}

/*
 * proc(5) comm: a thread names those of its own process, which is how
 * pthread_setname_np() names another; of any other process it is EINVAL.
 */
int procfs_comm_write(void)
{
	int status = 0;
	long pid;

	ensure_proc();
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(names_its_threads());
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(status, 0);
	/* Not even root names a thread of another process. */
	OK(pid, rt_fork());
	if (pid == 0)
	{
		rt_sleep_ms(10000);
		rt_exit(0);
	}
	EXPECT_ERR(comm_write(pid, pid, "other"), EINVAL);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(rt_wait(pid, &status, 0), pid);
	return CONF_PASS;
}

/* /proc/sys/kernel and /proc/vmstat, in the formats of Linux. */
int procfs_sys_kernel_vmstat(void)
{
	struct utsname u;
	long n;
	size_t len;

	ensure_proc();
	OK(n, slurp("/proc/sys/kernel/pid_max"));
	CHECK(parse_num(g_buf, 0) > 1);
	EXPECT(S1(SYS_uname, &u), 0);
	OK(n, slurp("/proc/sys/kernel/osrelease"));
	len = rt_strlen(u.release);
	CHECK(rt_memeq(g_buf, u.release, len) && g_buf[len] == '\n');
	OK(n, slurp("/proc/vmstat"));
	CHECK(key_num(g_buf, "nr_free_pages ") > 0);
	CHECK(key_num(g_buf, "pswpin ") >= 0);
	CHECK(key_num(g_buf, "pswpout ") >= 0);
	return CONF_PASS;
}

/*
 * sethostname(2) and setdomainname(2) set what uname(2) and
 * /proc/sys/kernel/{hostname,domainname} report, and a write there sets
 * them too; only CAP_SYS_ADMIN may, and only up to 64 bytes.
 */
int procfs_sys_kernel_hostname(void)
{
	static const char longname[] =
		"0123456789012345678901234567890123456789012345678901234567890123x";
	struct utsname before, u;
	long fd, n, pid;
	int status;

	ensure_proc();
	EXPECT(S1(SYS_uname, &before), 0);
	EXPECT(S2(SYS_sethostname, "conf-host", 9), 0);
	EXPECT(S2(SYS_setdomainname, "conf.dom", 8), 0);
	EXPECT(S1(SYS_uname, &u), 0);
	CHECK(rt_streq(u.nodename, "conf-host"));
	CHECK(rt_streq(u.domainname, "conf.dom"));
	OK(n, slurp("/proc/sys/kernel/hostname"));
	CHECK(rt_streq(g_buf, "conf-host\n"));
	OK(n, slurp("/proc/sys/kernel/domainname"));
	CHECK(rt_streq(g_buf, "conf.dom\n"));
	OK(fd, S4(SYS_openat, AT_FDCWD, "/proc/sys/kernel/hostname", O_WRONLY, 0));
	EXPECT(S3(SYS_write, fd, "via-proc\n", 9), 9);
	S1(SYS_close, fd);
	EXPECT(S1(SYS_uname, &u), 0);
	CHECK(rt_streq(u.nodename, "via-proc"));
	EXPECT(S2(SYS_sethostname, longname, 64), 0);
	EXPECT_ERR(S2(SYS_sethostname, longname, 65), EINVAL);
	EXPECT_ERR(S2(SYS_sethostname, "x", -1), EINVAL);
	EXPECT_ERR(S2(SYS_sethostname, (void *)1, 4), EFAULT);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresuid, 65534, 65534, 65534) != 0)
			S1(SYS_exit, 2);
		S1(SYS_exit, S2(SYS_sethostname, "nobody", 6) == -EPERM &&
			     S2(SYS_setdomainname, "nobody", 6) == -EPERM ? 0 : 1);
	}
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(RT_EXITCODE(status), 0);
	EXPECT(S2(SYS_sethostname, before.nodename, rt_strlen(before.nodename)), 0);
	EXPECT(S2(SYS_setdomainname, before.domainname,
		  rt_strlen(before.domainname)), 0);
	return CONF_PASS;
}

/* cpuinfo: one "processor\t: N" block per CPU in "key\t: value" form. */
int procfs_cpuinfo_format(void)
{
	long n, ncpu, blocks = 0;
	const char *p;

	ensure_proc();
	OK(n, stat_cpu_sum(&ncpu));
	OK(n, slurp("/proc/cpuinfo"));
	for (p = g_buf; *p; p++)
	{
		if ((p == g_buf || p[-1] == '\n') &&
		    rt_memeq(p, "processor\t: ", 12))
			blocks++;
	}
	rt_diag("processor_blocks=", blocks);
	EXPECT(blocks, ncpu);
	return CONF_PASS;
}

/* Is @word one of the space-separated words of the line at @line? */
static int line_has_word(const char *line, const char *word)
{
	size_t n = rt_strlen(word);
	const char *p = line;

	while (*p && *p != '\n')
	{
		if ((p == line || p[-1] == ' ' || p[-1] == ':') &&
		    rt_memeq(p, word, n) && (p[n] == ' ' || p[n] == '\n' || !p[n]))
			return 1;
		p++;
	}
	return 0;
}
#if defined(__x86_64__)
/* Flags whose instructions need the AVX state in XCR0 (Linux xstate). */
static const char *const avx_state_flags[] = {
	"avx", "avx2", "fma", "fma4", "f16c", "xop", "avx512f", "avx512dq",
	"avx512cd", "avx512bw", "avx512vl", "avx512ifma", "avx512vbmi",
	"vaes", "vpclmulqdq", "amx_tile",
};

#endif

/*
 * cpuinfo shows a feature only when programs can use it: on x86 an AVX
 * flag means the kernel enabled that state (CPUID.1:ECX.OSXSAVE and XCR0
 * bits 1-2), as Linux clears the flags of state it does not manage.
 * Elsewhere: the CPU block has its feature line.
 */
int procfs_cpuinfo_flags_usable(void)
{
	long n;
	const char *line;

	ensure_proc();
	OK(n, slurp("/proc/cpuinfo"));
#if defined(__x86_64__)
	{
		unsigned int a, b, c, d, lo, hi;
		int ymm = 0;
		size_t i;

		line = find_line(g_buf, "flags\t");
		CHECK(line != 0);
		while (*line == '\t')
			line++;
		CHECK(*line == ':');
		__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
				 : "a"(1), "c"(0));
		if (c & (1U << 27))
		{
			__asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
			ymm = (lo & 6U) == 6U;
		}
		rt_diag("ymm_state=", ymm);
		for (i = 0; i < sizeof(avx_state_flags) / sizeof(avx_state_flags[0]); i++)
		{
			if (!ymm && line_has_word(line, avx_state_flags[i]))
			{
				rt_diag("unusable_flag_index=", (long)i);
				return CONF_FAIL;
			}
		}
		CHECK(line_has_word(line, "lm"));
		CHECK(line_has_word(line, "syscall"));
		(void)a;
		(void)b;
		(void)d;
		(void)hi;
	}
#else
	line = find_line(g_buf, "Features\t:");
	CHECK(line != 0);
#endif
	return CONF_PASS;
}

#if !defined(__x86_64__)
/* Linux arm64 hwcap_str: Features name, AT_HWCAP word and bit. */
static const struct
{
	const char *name;
	int word;
	int bit;
} arm64_hwcap_names[] = {
	{ "fp", 0, 0 }, { "asimd", 0, 1 }, { "aes", 0, 3 }, { "pmull", 0, 4 },
	{ "sha1", 0, 5 }, { "sha2", 0, 6 }, { "crc32", 0, 7 },
	{ "atomics", 0, 8 }, { "fphp", 0, 9 }, { "asimdhp", 0, 10 },
	{ "asimdrdm", 0, 12 }, { "jscvt", 0, 13 }, { "fcma", 0, 14 },
	{ "lrcpc", 0, 15 }, { "sha3", 0, 17 }, { "sm3", 0, 18 },
	{ "sm4", 0, 19 }, { "asimddp", 0, 20 }, { "sha512", 0, 21 },
	{ "asimdfhm", 0, 23 }, { "ilrcpc", 0, 26 }, { "flagm", 0, 27 },
	{ "sb", 0, 29 }, { "flagm2", 1, 7 }, { "frint", 1, 8 },
	{ "i8mm", 1, 13 }, { "bf16", 1, 14 }, { "rng", 1, 16 },
};
#endif

/* A waiter on the shared instance @ep; it exits once told an event. */
static int ep_shared_waiter(long ep)
{
	struct epoll_event ev;

	return S6(SYS_epoll_pwait, ep, &ev, 1, 5000, 0, 8) == 1 ? 0 : 1;
}

/* Voluntary context switches of @pid, or -1 once it is gone. */
static long pid_sleeps(long pid)
{
	char path[48];

	pid_path(path, sizeof(path), pid, "/status");
	if (slurp(path) <= 0)
		return -1;
	return key_num(g_buf, "voluntary_ctxt_switches:");
}

/*
 * Tasks that wait on one epoll instance are woken one per event (Linux
 * ep_poll() queues them exclusively): an edge-triggered event that one of
 * them takes leaves the others asleep, not woken to find nothing.
 */
int epoll_wait_wakes_one_waiter(void)
{
	struct epoll_event ev = { .events = EPOLLIN | EPOLLET };
	long pid[SHARED_EP_WAITERS];
	long before[SHARED_EP_WAITERS];
	long ep, efd, extra = 0;
	int status;
	int i;

	ensure_proc();
	OK(ep, S1(SYS_epoll_create1, 0));
	OK(efd, S2(SYS_eventfd2, 0, 0));
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, efd, &ev), 0);
	for (i = 0; i < SHARED_EP_WAITERS; i++)
	{
		OK(pid[i], rt_fork());
		if (pid[i] == 0)
			rt_exit(ep_shared_waiter(ep));
	}
	rt_sleep_ms(300);
	for (i = 0; i < SHARED_EP_WAITERS; i++)
		before[i] = pid_sleeps(pid[i]);
	EXPECT(S3(SYS_write, efd, "\1\0\0\0\0\0\0\0", 8), 8);
	rt_sleep_ms(300);
	for (i = 0; i < SHARED_EP_WAITERS; i++)
	{
		long now = pid_sleeps(pid[i]);

		if (now >= 0 && before[i] >= 0)
			extra += now - before[i];
	}
	/* The one told the event may count its own wake. */
	rt_diag("sleeps_after_event=", extra);
	for (i = 0; i < SHARED_EP_WAITERS; i++)
	{
		(void)S2(SYS_kill, pid[i], SIGKILL);
		(void)rt_wait(pid[i], &status, 0);
	}
	CHECK(extra <= 1);
	EXPECT(S1(SYS_close, efd), 0);
	EXPECT(S1(SYS_close, ep), 0);
	return CONF_PASS;
}

/*
 * AT_PLATFORM names the machine as uname(2) does ("x86_64", "aarch64"):
 * ld.so expands $PLATFORM with it, and loaders that rebuild an auxv for
 * the next program (sharun, AppImage runtimes) copy it.
 */
int procfs_auxv_platform(void)
{
	const char *platform = (const char *)rt_getauxval(AT_PLATFORM_TYPE);
	struct utsname u;

	CHECK(platform != 0);
	EXPECT(S1(SYS_uname, &u), 0);
	CHECK(rt_streq(platform, u.machine));
	return CONF_PASS;
}

/*
 * AT_HWCAP and AT_HWCAP2 name the CPU features programs may use (glibc
 * picks string routines by them; HotSpot on arm64 reads them): CPUID.1
 * EDX on x86, and on arm64 the same features /proc/cpuinfo lists.
 */
int procfs_auxv_hwcap(void)
{
	unsigned long hw = rt_getauxval(AT_HWCAP_TYPE);
	unsigned long hw2 = rt_getauxval(AT_HWCAP2_TYPE);
	long n;

	rt_diag("hwcap=", (long)hw);
	rt_diag("hwcap2=", (long)hw2);
#if defined(__x86_64__)
	{
		unsigned int a, b, c, d;

		__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
				 : "a"(1), "c"(0));
		(void)a;
		(void)b;
		(void)c;
		EXPECT((long)hw, (long)d);
		(void)n;
	}
#else
	{
		const char *line;
		size_t i;

		ensure_proc();
		OK(n, slurp("/proc/cpuinfo"));
		line = find_line(g_buf, "Features\t");
		CHECK(line != 0);
		while (*line == '\t')
			line++;
		CHECK(*line == ':');
		CHECK(hw & 3UL);	/* fp, asimd */
		for (i = 0; i < sizeof(arm64_hwcap_names) / sizeof(arm64_hwcap_names[0]); i++)
		{
			unsigned long w = arm64_hwcap_names[i].word ? hw2 : hw;
			int bit = (w >> arm64_hwcap_names[i].bit) & 1;

			if (bit != line_has_word(line, arm64_hwcap_names[i].name))
			{
				rt_diag("hwcap_mismatch_index=", (long)i);
				return CONF_FAIL;
			}
		}
	}
#endif
	return CONF_PASS;
}

/*
 * /proc/interrupts sums: on each row after the "CPUn" header, the counts
 * of every CPU column (Linux show_interrupts()). *@rows gets how many rows
 * parsed; returns the sum of every count, or -1 on a malformed table.
 */
static long interrupts_sum(long *rows)
{
	const char *p = g_buf;
	long ncpu = 0;
	long sum = 0;

	*rows = 0;
	if (slurp("/proc/interrupts") <= 0)
		return -1;
	/* Header: blanks, then "CPU0 CPU1 ..." */
	while (*p && *p != '\n')
	{
		if (rt_memeq(p, "CPU", 3) && is_digit(p[3]))
			ncpu++;
		p++;
	}
	if (ncpu == 0 || *p != '\n')
		return -1;
	p++;
	while (*p)
	{
		const char *colon = p;
		long c;

		while (*colon && *colon != ':' && *colon != '\n')
			colon++;
		if (*colon != ':')
			return -1;
		p = colon + 1;
		for (c = 0; c < ncpu; c++)
		{
			while (*p == ' ')
				p++;
			if (!is_digit(*p))
				return -1;
			sum += parse_num(p, &p);
		}
		while (*p && *p != '\n')
			p++;
		if (*p == '\n')
			p++;
		(*rows)++;
	}
	return sum;
}

/*
 * /proc/interrupts is the Linux table: a CPUn header, one row per line
 * with a count per CPU; the counts grow with the tick, and every one of
 * them is also in /proc/stat's intr total.
 */
int procfs_interrupts_counts(void)
{
	long rows, s0, s1, total;

	ensure_proc();
	OK(s0, interrupts_sum(&rows));
	rt_diag("rows=", rows);
	CHECK(rows >= 1);
	rt_sleep_ms(100);
	OK(s1, interrupts_sum(&rows));
	rt_diag("grew=", s1 - s0);
	CHECK(s1 - s0 >= 50);
	OK(total, slurp("/proc/stat"));
	total = key_num(g_buf, "intr ");
	rt_diag("intr=", total);
	CHECK(total >= s1);
	return CONF_PASS;
}

/*
 * /proc/stat intr: the total, then a count per IRQ number (Linux
 * show_stat()) that never adds up to more than the total.
 */
int procfs_stat_intr_lines(void)
{
	const char *p;
	long total, sum = 0, fields = 0;

	ensure_proc();
	OK(total, slurp("/proc/stat"));
	p = find_line(g_buf, "intr ");
	CHECK(p != 0);
	total = parse_num(p, &p);
	while (*p == ' ')
	{
		sum += parse_num(p, &p);
		fields++;
	}
	rt_diag("fields=", fields);
	rt_diag("sum=", sum);
	CHECK(fields >= 1);
	/* Lines can all be idle (the x86 tick is LOC, not a line). */
	CHECK(sum <= total);
	return CONF_PASS;
}

/*
 * /proc/stat intr counts interrupts; a page fault is an exception and is
 * not one of them (Linux counts it in /proc/vmstat pgfault). With
 * MAP_NORESERVE every first touch faults.
 */
int procfs_stat_intr_excludes_faults(void)
{
	const long pages = 4000;
	volatile char *m;
	long before, after, map, i;

	ensure_proc();
	OK(map, S6(SYS_mmap, 0, pages * RT_PAGE, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
	m = (volatile char *)map;
	OK(before, slurp("/proc/stat"));
	before = key_num(g_buf, "intr ");
	for (i = 0; i < pages; i++)
		m[i * RT_PAGE] = 1;
	OK(after, slurp("/proc/stat"));
	after = key_num(g_buf, "intr ");
	rt_diag("pages=", pages);
	rt_diag("intr_delta=", after - before);
	CHECK(after >= before);
	CHECK(after - before < pages / 2);
	(void)S2(SYS_munmap, map, pages * RT_PAGE);
	return CONF_PASS;
}

/*
 * pid 1 is init, a process of user space, however many idle tasks the
 * kernel made before it (Linux gives them all pid 0).
 */
int procfs_pid1_is_init(void)
{
	long len;

	ensure_proc();
	OK(len, slurp("/proc/1/cmdline"));
	CHECK(len > 0);
	return CONF_PASS;
}

static int pnp_line_ok(const char *l, long n)
{
	static const char *const keys[] = { "domain ", "nameserver ", "bootserver " };
	unsigned int k;

	for (k = 0; k < sizeof(keys) / sizeof(keys[0]); k++)
	{
		long len = (long)rt_strlen(keys[k]);

		if (n > len && rt_memeq(l, keys[k], (unsigned long)len))
			return 1;
	}
	return 0;
}

/*
 * /proc/net/pnp (Linux ipconfig, CONFIG_IP_PNP): "#MANUAL" or "#PROTO: <p>",
 * then resolv.conf lines, so /etc/resolv.conf can link to it.
 */
int procfs_net_pnp(void)
{
	long len;
	long at;

	ensure_proc();
	len = slurp("/proc/net/pnp");
	if (len == -ENOENT)
		return CONF_TCONF;	/* a kernel without IP autoconfiguration */
	CHECK(len > 0 && g_buf[len - 1] == '\n');
	CHECK(rt_memeq(g_buf, "#MANUAL\n", 8) || rt_memeq(g_buf, "#PROTO: ", 8));
	for (at = 0; g_buf[at] != '\n'; at++)
		;
	for (at++; at < len;)
	{
		long end = at;

		while (g_buf[end] != '\n')
			end++;
		CHECK(pnp_line_ok(g_buf + at, end - at));
		at = end + 1;
	}
	return CONF_PASS;
}

/* /proc/<pid>/maps shows every mapping, however long that makes it. */
int procfs_maps_whole(void)
{
	static char maps[MANY_MAPS * 128];
	unsigned long base;
	unsigned long at;
	long len = 0;
	long seen = 0;
	long i;
	long n;
	long fd;
	long p;

	ensure_proc();
	OK(p, S6(SYS_mmap, 0, MANY_MAPS * 4096L, PROT_READ,
		 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	base = (unsigned long)p;
	for (i = 1; i < MANY_MAPS; i += 2)
		EXPECT(S3(SYS_mprotect, base + i * 4096, 4096,
			  PROT_READ | PROT_WRITE), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "/proc/self/maps", O_RDONLY, 0));
	while ((n = S3(SYS_read, fd, maps + len,
		       (long)sizeof(maps) - 1 - len)) > 0)
		len += n;
	S1(SYS_close, fd);
	EXPECT(n, 0);
	for (i = 0; i < len; i++)
	{
		if (i != 0 && maps[i - 1] != '\n')
			continue;
		at = 0;
		for (n = i; maps[n] != '-' && maps[n]; n++)
			at = at * 16 + (unsigned long)(is_digit(maps[n]) ?
				       maps[n] - '0' : maps[n] - 'a' + 10);
		if (at >= base && at < base + MANY_MAPS * 4096UL)
			seen++;
	}
	EXPECT(S2(SYS_munmap, base, MANY_MAPS * 4096L), 0);
	EXPECT(seen, MANY_MAPS);
	return CONF_PASS;
}

static long dev_of(const char *path)
{
	struct stat st;
	long ret = S4(SYS_newfstatat, AT_FDCWD, path, &st, 0);

	return ret != 0 ? ret : (long)st.st_dev;
}

/* Every mount has a number, which all of its files and no others have. */
int fs_st_dev_of_mounts(void)
{
	struct stat st;
	long here;
	long there;
	long fd;

	ensure_proc();
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "m", 0755), 0);
	OK(here, dev_of("."));
	EXPECT(dev_of("m"), here);
	EXPECT(S5(SYS_mount, "none", "m", "tmpfs", 0, 0), 0);
	OK(there, dev_of("m"));
	CHECK(here != 0 && there != 0 && there != here);
	OK(fd, conf_creat("m/f", "x"));
	EXPECT(dev_of("m/f"), there);
	EXPECT(S4(SYS_newfstatat, fd, "", &st, AT_EMPTY_PATH), 0);
	EXPECT((long)st.st_dev, there);
	EXPECT(S1(SYS_close, fd), 0);
	CHECK(dev_of("/proc/stat") != here && dev_of("/proc/stat") != there);
	EXPECT(dev_of("/proc/self/stat"), dev_of("/proc"));
	EXPECT(S2(SYS_umount2, "m", 0), 0);
	return CONF_PASS;
}

/*
 * /proc/self/mounts lists the mounts in the order they were made: where two
 * are on one directory, its readers take the last.
 */
int procfs_mounts_order(void)
{
	static char text[8192];
	char *second = 0;
	char *p;
	long fd;
	long n;

	OK(fd, S4(SYS_openat, AT_FDCWD, "/proc/self/mounts", O_RDONLY, 0));
	OK(n, S3(SYS_read, fd, text, sizeof(text) - 1));
	text[n] = 0;
	(void)S1(SYS_close, fd);
	for (p = text; *p && !second; p++)
	{
		if (*p == ' ')
			second = p + 1;
	}
	/* The root was mounted before anything on it. */
	CHECK(second && second[0] == '/' && second[1] == ' ');
	return CONF_PASS;
}

/* The line of /proc/self/mountinfo for mount point @dir, or NULL. */
static const char *mountinfo_line(const char *dir)
{
	const char *line = g_buf;
	size_t len = rt_strlen(dir);

	while (*line)
	{
		const char *p = line;
		int field;

		for (field = 0; field < 4; field++)
			while (*p && *p++ != ' ')
				;
		if (rt_memeq(p, dir, len) && p[len] == ' ')
			return line;
		while (*line && *line++ != '\n')
			;
	}
	return NULL;
}

/* "ID PARENT MAJ:MIN ROOT POINT OPTIONS - TYPE SOURCE SUPER" per mount. */
int procfs_mountinfo(void)
{
	char dir[256];
	const char *p;
	const char *q;
	long id;
	long dev;
	long root_id;

	ensure_proc();
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "a b", 0755), 0);
	EXPECT(S5(SYS_mount, "src", "a b", "tmpfs", MS_NOSUID, 0), 0);
	OK(dev, dev_of("a b"));
	CHECK(S2(SYS_getcwd, dir, sizeof(dir)) > 0);
	/* A space in a name is \\040. */
	rt_cat(dir, sizeof(dir), "/a\\040b");
	CHECK(slurp("/proc/self/mountinfo") > 0);
	CHECK((p = mountinfo_line("/")) != NULL);
	root_id = parse_num(p, &q);
	CHECK(root_id > 0 && parse_num(q, &q) > 0);
	CHECK((p = mountinfo_line(dir)) != NULL);
	id = parse_num(p, &q);
	CHECK(id > 0 && id != root_id);
	CHECK(parse_num(q, &q) > 0);
	EXPECT(parse_num(q, &q), (long)major(dev));
	CHECK(*q == ':');
	EXPECT(parse_num(q + 1, &q), (long)minor(dev));
	CHECK(rt_memeq(q, " / /", 4));
	q += 3 + rt_strlen(dir);
	CHECK(rt_memeq(q, " rw,nosuid", 10));
	while (*q && !rt_memeq(q, " - ", 3))
		q++;
	CHECK(rt_memeq(q, " - tmpfs src rw", 15));
	EXPECT(S2(SYS_umount2, "a b", 0), 0);
	CHECK(slurp("/proc/self/mountinfo") > 0);
	CHECK(mountinfo_line(dir) == NULL);
	return CONF_PASS;
}

/*
 * Linux fs/proc_namespace.c mounts_poll(): a change of the mount table
 * raises POLLPRI|POLLERR on an open /proc/self/mountinfo. systemd reads
 * the table again only after that event; without it a mount unit stays
 * "mounting" and fails with "there is no mount".
 */
int procfs_mountinfo_poll(void)
{
	const struct timespec zero = { 0, 0 };
	const struct timespec wait = { 0, 200000000L };
	struct pollfd pfd;
	long fd;
	long n;

	ensure_proc();
	OK(fd, S4(SYS_openat, AT_FDCWD, "/proc/self/mountinfo", O_RDONLY, 0));
	pfd.fd = (int)fd;
	pfd.events = POLLPRI;
	pfd.revents = 0;
	EXPECT(S5(SYS_ppoll, &pfd, 1, &zero, 0, 8), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "mip", 0755), 0);
	EXPECT(S5(SYS_mount, "src", "mip", "tmpfs", 0, 0), 0);
	pfd.revents = 0;
	OK(n, S5(SYS_ppoll, &pfd, 1, &wait, 0, 8));
	CHECK(n > 0);
	CHECK(pfd.revents & POLLPRI);
	EXPECT(S2(SYS_umount2, "mip", 0), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* statm in pages, and the faults of stat and getrusage(2) as pages come in. */
int procfs_statm_and_faults(void)
{
	enum { PAGES = 64 };
	struct rusage before;
	struct rusage after;
	const char *q;
	long was[7];
	long now[7];
	long minflt;
	char *priv;
	char *shared;
	long i;

	ensure_proc();
	OK(i, S6(SYS_mmap, 0, PAGES * RT_PAGE, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	priv = (char *)i;
	OK(i, S6(SYS_mmap, 0, PAGES * RT_PAGE, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	shared = (char *)i;
	CHECK(slurp("/proc/self/stat") > 0);
	minflt = stat_field(g_buf, 10);
	EXPECT(S2(SYS_getrusage, RUSAGE_SELF, &before), 0);
	CHECK(slurp("/proc/self/statm") > 0);
	for (q = g_buf, i = 0; i < 7; i++)
		was[i] = parse_num(q, &q);
	for (i = 0; i < PAGES; i++)
	{
		priv[i * RT_PAGE] = 1;
		shared[i * RT_PAGE] = 1;
	}
	CHECK(slurp("/proc/self/statm") > 0);
	for (q = g_buf, i = 0; i < 7; i++)
		now[i] = parse_num(q, &q);
	/* size resident shared text lib data dt */
	EXPECT(now[0], was[0]);
	CHECK(now[1] >= was[1] + 2 * PAGES);
	CHECK(now[2] >= was[2] + PAGES && now[2] < was[2] + 2 * PAGES);
	CHECK(now[3] > 0 && now[3] < now[0]);
	EXPECT(now[4], 0);
	CHECK(now[5] >= PAGES && now[5] <= now[0]);
	EXPECT(now[6], 0);
	EXPECT(S2(SYS_getrusage, RUSAGE_SELF, &after), 0);
	CHECK(after.ru_minflt - before.ru_minflt >= 2);
	CHECK(slurp("/proc/self/stat") > 0);
	CHECK(stat_field(g_buf, 10) - minflt >= 2);
	CHECK(stat_field(g_buf, 10) >= after.ru_minflt);
	return CONF_PASS;
}

/* A stopped task is T, in stat and in status. */
int procfs_stopped_state(void)
{
	char path[64];
	const char *p;
	siginfo_t info;
	long pid;

	ensure_proc();
	OK(pid, rt_fork());
	if (pid == 0)
		for (;;)
			rt_sleep_ms(1000);
	EXPECT(S2(SYS_kill, pid, SIGSTOP), 0);
	EXPECT(S5(SYS_waitid, P_PID, pid, &info, WSTOPPED, 0), 0);
	pid_path(path, sizeof(path), pid, "/status");
	CHECK(slurp(path) > 0);
	CHECK((p = find_line(g_buf, "State:\t")) != NULL);
	CHECK(rt_memeq(p, "T (stopped)\n", 12));
	pid_path(path, sizeof(path), pid, "/stat");
	CHECK(slurp(path) > 0);
	for (p = g_buf; *p && *p != ')'; p++)
		;
	CHECK(rt_memeq(p, ") T ", 4));
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(rt_wait(pid, NULL, 0), pid);
	return CONF_PASS;
}

/* limits shows what setrlimit(2) set, in the columns of Linux. */
int procfs_limits(void)
{
	struct rlimit rl;
	const char *p;
	const char *q;

	ensure_proc();
	EXPECT(S4(SYS_prlimit64, 0, RLIMIT_NOFILE, 0, &rl), 0);
	rl.rlim_cur = 77;
	EXPECT(S4(SYS_prlimit64, 0, RLIMIT_NOFILE, &rl, 0), 0);
	CHECK(slurp("/proc/self/limits") > 0);
	CHECK(rt_memeq(g_buf, "Limit                     Soft Limit           "
			      "Hard Limit           Units     \n", 79));
	CHECK((p = find_line(g_buf, "Max open files            ")) != NULL);
	EXPECT(parse_num(p, &q), 77);
	EXPECT(q - p, 2);
	EXPECT(parse_num(p + 21, &q), (long)rl.rlim_max);
	CHECK(rt_memeq(p + 42, "files     \n", 11));
	CHECK(find_line(g_buf, "Max stack size            ") != NULL);
	CHECK(find_line(g_buf, "Max realtime timeout      ") != NULL);
	return CONF_PASS;
}

static int is_uuid(const char *s, long len)
{
	long i;

	if (len != 37 || s[36] != '\n' || s[14] != '4')
		return 0;
	for (i = 0; i < 36; i++)
	{
		int dash = i == 8 || i == 13 || i == 18 || i == 23;

		if (dash ? s[i] != '-' :
			   !(is_digit(s[i]) || (s[i] >= 'a' && s[i] <= 'f')))
			return 0;
	}
	return 1;
}

/* What libraries read of /proc/sys at start. */
int procfs_sys_values(void)
{
	char first[40];

	ensure_proc();
	CHECK(is_uuid(g_buf, slurp("/proc/sys/kernel/random/boot_id")));
	rt_copy(first, g_buf, 36);
	CHECK(slurp("/proc/sys/kernel/random/boot_id") > 0);
	CHECK(rt_memeq(first, g_buf, 36));
	CHECK(is_uuid(g_buf, slurp("/proc/sys/kernel/random/uuid")));
	rt_copy(first, g_buf, 36);
	CHECK(slurp("/proc/sys/kernel/random/uuid") > 0);
	CHECK(!rt_memeq(first, g_buf, 36));
	CHECK(slurp("/proc/sys/kernel/cap_last_cap") > 0);
	EXPECT(parse_num(g_buf, NULL), 40);
	CHECK(slurp("/proc/sys/kernel/overflowuid") > 0);
	EXPECT(parse_num(g_buf, NULL), 65534);
	CHECK(slurp("/proc/sys/kernel/overflowgid") > 0);
	EXPECT(parse_num(g_buf, NULL), 65534);
	CHECK(slurp("/proc/sys/kernel/ngroups_max") > 0);
	CHECK(parse_num(g_buf, NULL) > 0);
	CHECK(slurp("/proc/sys/kernel/threads-max") > 0);
	CHECK(parse_num(g_buf, NULL) > 0);
	CHECK(slurp("/proc/sys/kernel/hostname") > 0);
	CHECK(slurp("/proc/sys/fs/nr_open") > 0);
	CHECK(parse_num(g_buf, NULL) >= 1024);
	return CONF_PASS;
}

/* ps(1) sees every process: more than fit in one look at the list. */
int procfs_lists_every_pid(void)
{
	enum { CHILDREN = 80 };
	static char seen[CHILDREN];
	long pids[CHILDREN];
	char buf[1024];
	long fd;
	long n;
	long found = 0;
	int i;

	ensure_proc();
	for (i = 0; i < CHILDREN; i++)
	{
		pids[i] = rt_fork();
		if (pids[i] == 0)
			for (;;)
				rt_sleep_ms(1000);
		if (pids[i] < 0)
			break;
	}
	OK(fd, S4(SYS_openat, AT_FDCWD, "/proc", O_RDONLY | O_DIRECTORY, 0));
	while ((n = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
	{
		long off;

		/* d_ino 8, d_off 8, d_reclen 2, d_type 1, d_name */
		for (off = 0; off < n; off += *(unsigned short *)(buf + off + 16))
		{
			long pid = parse_num(buf + off + 19, NULL);

			for (i = 0; i < CHILDREN; i++)
				if (pids[i] > 0 && pids[i] == pid && !seen[i])
				{
					seen[i] = 1;
					found++;
				}
		}
	}
	(void)S1(SYS_close, fd);
	for (i = 0; i < CHILDREN; i++)
	{
		if (pids[i] <= 0)
			break;
		(void)S2(SYS_kill, pids[i], SIGKILL);
		(void)rt_wait(pids[i], NULL, 0);
	}
	EXPECT(i, CHILDREN);
	EXPECT(found, CHILDREN);
	return CONF_PASS;
}

/* Uses CPU for as long as the sum of it needs to be seen, then ends. */
static int burn_and_leave(void *arg)
{
	(void)arg;
	spin_ms(300);
	S1(SYS_exit, 0);
	return 0;
}

static long rusage_ms(const struct rusage *ru)
{
	return (long)(ru->ru_utime.tv_sec + ru->ru_stime.tv_sec) * 1000 +
	       (long)(ru->ru_utime.tv_usec + ru->ru_stime.tv_usec) / 1000;
}

/* The time of a thread stays with its process when it ends, and with wait4. */
int procfs_ended_thread_usage(void)
{
	static char stack[8192] __attribute__((aligned(16)));
	struct rusage ru;
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (rt_clone_fn(CLONE_VM | CLONE_FS | CLONE_FILES |
				CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM,
				stack + sizeof(stack), burn_and_leave, 0) < 0)
			rt_exit(8);
		rt_sleep_ms(800);
		if (S2(SYS_getrusage, RUSAGE_SELF, &ru) != 0)
			rt_exit(9);
		rt_exit(rusage_ms(&ru) >= 200 ? 0 : 1);
	}
	rt_fill(&ru, 0xff, sizeof(ru));
	EXPECT(S4(SYS_wait4, pid, &status, 0, &ru), pid);
	EXPECT(status, 0);
	CHECK(rusage_ms(&ru) >= 200 && rusage_ms(&ru) < 5000);
	EXPECT(S2(SYS_getrusage, RUSAGE_CHILDREN, &ru), 0);
	CHECK(rusage_ms(&ru) >= 200 && rusage_ms(&ru) < 5000);
	return CONF_PASS;
}

/* "@kind:[ino]" with the inode fstat(2) gives for @fd. */
static int fd_link_is(long fd, const char *kind)
{
	struct stat st;
	char want[64];
	char got[64];

	if (S2(SYS_fstat, fd, &st) != 0 || fd_link(fd, got, sizeof(got)) <= 0)
		return 0;
	want[0] = '\0';
	rt_cat(want, sizeof(want), kind);
	rt_cat(want, sizeof(want), ":[");
	rt_catn(want, sizeof(want), (long)st.st_ino);
	rt_cat(want, sizeof(want), "]");
	return rt_streq(got, want);
}

/*
 * Objects without a path: each pipe and each socket is an inode of its
 * own, and their fd links read as Linux d_path() names them:
 * "pipe:[ino]", "socket:[ino]", and "anon_inode:[eventfd]".
 */
int procfs_fd_link_names(void)
{
	struct stat a;
	struct stat b;
	char got[64];
	int p[2];
	int sv[2];
	long efd;

	ensure_proc();
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	OK(efd, S2(SYS_eventfd2, 0, 0));
	/* One pipe is one inode; another pipe or socket is another. */
	EXPECT(S2(SYS_fstat, p[0], &a), 0);
	EXPECT(S2(SYS_fstat, p[1], &b), 0);
	CHECK(S_ISFIFO(a.st_mode) && a.st_ino != 0 && a.st_ino == b.st_ino);
	EXPECT(S2(SYS_fstat, sv[0], &b), 0);
	CHECK(S_ISSOCK(b.st_mode) && b.st_ino != 0 && b.st_ino != a.st_ino);
	EXPECT(S2(SYS_fstat, sv[1], &a), 0);
	CHECK(S_ISSOCK(a.st_mode) && a.st_ino != b.st_ino);
	CHECK(fd_link_is(p[0], "pipe"));
	CHECK(fd_link_is(p[1], "pipe"));
	CHECK(fd_link_is(sv[0], "socket"));
	CHECK(fd_link(efd, got, sizeof(got)) > 0);
	CHECK(rt_streq(got, "anon_inode:[eventfd]"));
	/* An anonymous inode: 0600 and no file type. */
	EXPECT(S2(SYS_fstat, efd, &a), 0);
	EXPECT((long)a.st_mode, (long)(S_IRUSR | S_IWUSR));
	(void)S1(SYS_close, p[0]);
	(void)S1(SYS_close, p[1]);
	(void)S1(SYS_close, sv[0]);
	(void)S1(SYS_close, sv[1]);
	(void)S1(SYS_close, efd);
	return CONF_PASS;
}

/*
 * status keeps the peaks: VmPeak does not fall when memory is given back
 * (Linux hiwater_vm); VmHWM is never below VmRSS (Linux updates
 * hiwater_rss lazily, so it may fall back to VmRSS after munmap).
 */
int procfs_status_peaks(void)
{
	const unsigned long len = 8UL << 20;
	long rss;
	long n;
	char *m;
	unsigned long i;

	ensure_proc();
	m = (char *)S6(SYS_mmap, 0, len, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK((long)m > 0);
	for (i = 0; i < len; i += 4096)
		m[i] = 1;
	OK(n, slurp("/proc/self/status"));
	rss = key_num(g_buf, "VmRSS:");
	CHECK(key_num(g_buf, "VmPeak:") >= key_num(g_buf, "VmSize:"));
	CHECK(key_num(g_buf, "VmHWM:") >= rss);
	EXPECT(S2(SYS_munmap, m, len), 0);
	OK(n, slurp("/proc/self/status"));
	CHECK(key_num(g_buf, "VmHWM:") >= key_num(g_buf, "VmRSS:"));
	CHECK(key_num(g_buf, "VmPeak:") >=
	      key_num(g_buf, "VmSize:") + (long)(len >> 10));
	return CONF_PASS;
}

/* /proc/self/io counts the bytes and calls of read and write. */
int procfs_pid_io(void)
{
	char data[1000];
	long rchar;
	long wchar;
	long syscw;
	long n;
	int p[2];

	ensure_proc();
	rt_fill(data, 'x', sizeof(data));
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	OK(n, slurp("/proc/self/io"));
	rchar = key_num(g_buf, "rchar:");
	wchar = key_num(g_buf, "wchar:");
	syscw = key_num(g_buf, "syscw:");
	CHECK(rchar >= 0 && wchar >= 0 && syscw >= 0);
	CHECK(key_num(g_buf, "syscr:") >= 0);
	CHECK(key_num(g_buf, "read_bytes:") >= 0);
	CHECK(key_num(g_buf, "write_bytes:") >= 0);
	CHECK(key_num(g_buf, "cancelled_write_bytes:") >= 0);
	EXPECT(S3(SYS_write, p[1], data, sizeof(data)), (long)sizeof(data));
	EXPECT(S3(SYS_read, p[0], data, sizeof(data)), (long)sizeof(data));
	OK(n, slurp("/proc/self/io"));
	CHECK(key_num(g_buf, "wchar:") >= wchar + (long)sizeof(data));
	CHECK(key_num(g_buf, "syscw:") >= syscw + 1);
	/* The read of the file itself counts too. */
	CHECK(key_num(g_buf, "rchar:") >= rchar + (long)sizeof(data));
	(void)S1(SYS_close, p[0]);
	(void)S1(SYS_close, p[1]);
	return CONF_PASS;
}

/* VmLck of this process, in kB. */
static long locked_kb(void)
{
	if (slurp("/proc/self/status") <= 0)
		return -1;
	return key_num(g_buf, "VmLck:");
}

/* How many of the @pages pages at @addr are in memory. */
static long resident_pages(long addr, long pages)
{
	unsigned char vec[16];
	long i;
	long n = 0;

	if (pages > (long)sizeof(vec) ||
	    S3(SYS_mincore, addr, pages * RT_PAGE, vec) != 0)
		return -1;
	for (i = 0; i < pages; i++)
		n += vec[i] & 1;
	return n;
}

/*
 * mlock(2) locks the pages the range touches, faulted in; VmLck counts
 * them, a fork(2) child does not inherit them, and munlock(2) undoes it.
 * MLOCK_ONFAULT locks without faulting in. A hole in the range is ENOMEM.
 */
int mlock_range_locked(void)
{
	long before, a, pid;
	int status = 0;

	ensure_proc();
	OK(before, locked_kb());
	OK(a, S6(SYS_mmap, 0, 4 * RT_PAGE, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	EXPECT(resident_pages(a, 4), 0);
	EXPECT(S2(SYS_mlock, a + 100, 2 * RT_PAGE), 0);
	EXPECT(locked_kb(), before + 12);
	EXPECT(resident_pages(a, 4), 3);
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
		rt_exit(locked_kb() == 0 ? 0 : 1);
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);
	EXPECT(S2(SYS_munlock, a, 4 * RT_PAGE), 0);
	EXPECT(locked_kb(), before);
	EXPECT(S3(SYS_mlock2, a + 3 * RT_PAGE, RT_PAGE, MLOCK_ONFAULT), 0);
	EXPECT(locked_kb(), before + 4);
	EXPECT(resident_pages(a + 3 * RT_PAGE, 1), 0);
	EXPECT_ERR(S3(SYS_mlock2, a, RT_PAGE, 8), EINVAL);
	EXPECT(S2(SYS_munmap, a + RT_PAGE, RT_PAGE), 0);
	EXPECT_ERR(S2(SYS_mlock, a, 3 * RT_PAGE), ENOMEM);
	EXPECT_ERR(S2(SYS_munlock, a, 3 * RT_PAGE), ENOMEM);
	EXPECT(S2(SYS_munmap, a, 4 * RT_PAGE), 0);
	EXPECT(locked_kb(), before);
	return CONF_PASS;
}

/*
 * mlockall(MCL_FUTURE) locks, faulted in, what is mapped from then on;
 * munlockall(2) lets everything go. A child does it, to keep this
 * process unlocked.
 */
int mlock_all_future(void)
{
	int status = 0;
	long pid;

	ensure_proc();
	EXPECT_ERR(S1(SYS_mlockall, 0), EINVAL);
	EXPECT_ERR(S1(SYS_mlockall, MCL_ONFAULT), EINVAL);
	EXPECT_ERR(S1(SYS_mlockall, 8), EINVAL);
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		long a;

		if (S1(SYS_mlockall, MCL_FUTURE) != 0)
			rt_exit(1);
		a = S6(SYS_mmap, 0, 2 * RT_PAGE, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (a < 0 || locked_kb() != 8)
			rt_exit(2);
		if (resident_pages(a, 2) != 2)
			rt_exit(3);
		if (S0(SYS_munlockall) != 0 || locked_kb() != 0)
			rt_exit(4);
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}

/*
 * A tracee in a ptrace stop shows its tracer in TracerPid and the state
 * "t (tracing stop)"; let go, TracerPid is 0 again.
 */
int procfs_status_tracer(void)
{
	char path[64];
	const char *state;
	int status = 0;
	long pid;

	ensure_proc();
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		if (S4(SYS_ptrace, 0, 0, 0, 0) != 0)
			rt_exit(120);
		(void)S2(SYS_kill, S0(SYS_getpid), SIGSTOP);
		for (;;)
			(void)S0(SYS_sched_yield);
	}
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	CHECK((status & 0xff) == 0x7f);
	pid_path(path, sizeof(path), pid, "/status");
	CHECK(slurp(path) > 0);
	EXPECT(key_num(g_buf, "TracerPid:"), S0(SYS_getpid));
	state = find_line(g_buf, "State:");
	CHECK(state != 0);
	while (*state == ' ' || *state == '\t')
		state++;
	CHECK(rt_memeq(state, "t (tracing stop)", 16));
	EXPECT(S4(SYS_ptrace, 17, pid, 0, 0), 0);
	rt_sleep_ms(20);
	CHECK(slurp(path) > 0);
	EXPECT(key_num(g_buf, "TracerPid:"), 0);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	return CONF_PASS;
}

/* The next "0x..." number in @s; advances @s past it, -1 if none. */
static long next_hex(const char **s)
{
	const char *p = *s;
	long v = 0;

	while (*p == ' ')
		p++;
	if (p[0] != '0' || p[1] != 'x')
		return -1;
	for (p += 2; is_digit(*p) || (*p >= 'a' && *p <= 'f'); p++)
		v = v * 16 + (is_digit(*p) ? *p - '0' : *p - 'a' + 10);
	*s = p;
	return v;
}

/*
 * /proc/[pid]/syscall of a task blocked in read(2): the call number, its
 * six arguments in hex (the first is the fd), then the stack and program
 * counters. A child that has exited is gone from /proc.
 */
int procfs_pid_syscall_blocked(void)
{
	char path[64];
	const char *s;
	int pipefd[2];
	int status = 0;
	long pid, n, i;
	char c;

	ensure_proc();
	OK(n, S2(SYS_pipe2, pipefd, 0));
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		(void)S3(SYS_read, pipefd[0], &c, 1);
		rt_exit(0);
	}
	rt_sleep_ms(100);
	pid_path(path, sizeof(path), pid, "/syscall");
	OK(n, slurp(path));
	s = g_buf;
	n = 0;
	while (is_digit(*s))
		n = n * 10 + (*s++ - '0');
	EXPECT(n, SYS_read);
	EXPECT(next_hex(&s), pipefd[0]);
	for (i = 1; i < 6; i++)
		CHECK(next_hex(&s) >= 0);
	CHECK(next_hex(&s) > 0);	/* stack pointer */
	CHECK(next_hex(&s) > 0);	/* program counter */
	CHECK(*s == '\n');
	EXPECT(S3(SYS_write, pipefd[1], "x", 1), 1);
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	CHECK(status == 0);
	(void)S1(SYS_close, pipefd[0]);
	(void)S1(SYS_close, pipefd[1]);
	return CONF_PASS;
}

/*
 * sysfs opens as systemd's chase() walks it: a directory with or without
 * O_DIRECTORY or O_PATH, a link itself with O_PATH | O_NOFOLLOW, and the
 * link's target read through its directory or through the link.
 */
int sysfs_links_walk(void)
{
	static const char target[] = "../../../devices/system/cpu/cpu0";
	const long len = (long)sizeof(target) - 1;
	struct stat st;
	char buf[64];
	long dfd, fd;

	ensure_mount("/sys", "/sys/kernel", "sysfs");
	OK(fd, S4(SYS_openat, AT_FDCWD, "/sys/devices", O_RDONLY | O_CLOEXEC, 0));
	EXPECT(S1(SYS_close, fd), 0);
	OK(dfd, S4(SYS_openat, AT_FDCWD, "/sys/bus/cpu/devices", O_PATH | O_CLOEXEC, 0));
	EXPECT(S4(SYS_readlinkat, dfd, "cpu0", buf, sizeof(buf)), len);
	CHECK(rt_memeq(buf, target, (size_t)len));
	EXPECT(S4(SYS_newfstatat, dfd, "cpu0", &st, AT_SYMLINK_NOFOLLOW), 0);
	CHECK(S_ISLNK(st.st_mode));
	OK(fd, S4(SYS_openat, dfd, "cpu0", O_PATH | O_NOFOLLOW | O_CLOEXEC, 0));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	CHECK(S_ISLNK(st.st_mode));
	EXPECT(S4(SYS_readlinkat, fd, "", buf, sizeof(buf)), len);
	CHECK(rt_memeq(buf, target, (size_t)len));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_close, dfd), 0);
	return CONF_PASS;
}

/* @text has the line @line, a whole line. */
static int has_line(const char *text, const char *line)
{
	size_t len = rt_strlen(line);

	while (*text)
	{
		if (rt_memeq(text, line, len) && (text[len] == '\n' || text[len] == '\0'))
			return 1;
		while (*text && *text != '\n')
			text++;
		if (*text)
			text++;
	}
	return 0;
}

/* @text has a line starting with @prefix. */
static int has_prefix_line(const char *text, const char *prefix)
{
	size_t len = rt_strlen(prefix);

	while (*text)
	{
		if (rt_memeq(text, prefix, len))
			return 1;
		while (*text && *text != '\n')
			text++;
		if (*text)
			text++;
	}
	return 0;
}

/*
 * Each /dev/input/eventN is eventN of /sys/class/input as udev reads it:
 * its dev number, DEVNAME=input/eventN, and a parent input device with a
 * name, an id, the capability bitmaps input_id tests ("ev" has EV_SYN)
 * and PRODUCT and EV in its uevent.
 */
int sysfs_input_devices(void)
{
	char path[96];
	char want[32];
	struct stat st;
	long checked = 0;
	long n;
	int i;

	ensure_mount("/sys", "/sys/kernel", "sysfs");
	if (S4(SYS_newfstatat, AT_FDCWD, "/dev/null", &st, 0) != 0)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/dev", 0755);
		(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	}
	for (i = 0; i < 32; i++)
	{
		path[0] = '\0';
		rt_cat(path, sizeof(path), "/dev/input/event");
		rt_catn(path, sizeof(path), i);
		if (S4(SYS_newfstatat, AT_FDCWD, path, &st, 0) != 0)
			continue;
		rt_diag(path, (long)minor(st.st_rdev));
		want[0] = '\0';
		rt_catn(want, sizeof(want), (long)major(st.st_rdev));
		rt_cat(want, sizeof(want), ":");
		rt_catn(want, sizeof(want), (long)minor(st.st_rdev));
		rt_cat(want, sizeof(want), "\n");
		path[0] = '\0';
		rt_cat(path, sizeof(path), "/sys/class/input/event");
		rt_catn(path, sizeof(path), i);
		rt_cat(path, sizeof(path), "/dev");
		CHECK(slurp(path) > 0 && rt_streq(g_buf, want));
		path[0] = '\0';
		rt_cat(path, sizeof(path), "/sys/class/input/event");
		rt_catn(path, sizeof(path), i);
		rt_cat(path, sizeof(path), "/uevent");
		CHECK(slurp(path) > 0);
		want[0] = '\0';
		rt_cat(want, sizeof(want), "DEVNAME=input/event");
		rt_catn(want, sizeof(want), i);
		CHECK(has_line(g_buf, want));
		CHECK(!has_prefix_line(g_buf, "PRODUCT="));
		path[0] = '\0';
		rt_cat(path, sizeof(path), "/sys/class/input/event");
		rt_catn(path, sizeof(path), i);
		rt_cat(path, sizeof(path), "/device/");
		n = (long)rt_strlen(path);
		rt_cat(path, sizeof(path), "name");
		CHECK(slurp(path) > 1);
		path[n] = '\0';
		rt_cat(path, sizeof(path), "id/bustype");
		EXPECT(slurp(path), 5);
		path[n] = '\0';
		rt_cat(path, sizeof(path), "capabilities/ev");
		CHECK(slurp(path) > 1);
		/* The lowest word is the last one; EV_SYN is its bit 0. */
		CHECK(g_buf[rt_strlen(g_buf) - 1] == '\n');
		{
			char last = g_buf[rt_strlen(g_buf) - 2];
			int digit = last >= 'a' ? last - 'a' + 10 : last - '0';

			CHECK(digit & 1);
		}
		path[n] = '\0';
		rt_cat(path, sizeof(path), "capabilities/key");
		CHECK(slurp(path) > 1);
		path[n] = '\0';
		rt_cat(path, sizeof(path), "uevent");
		CHECK(slurp(path) > 0);
		CHECK(has_prefix_line(g_buf, "PRODUCT="));
		CHECK(has_prefix_line(g_buf, "EV="));
		CHECK(has_prefix_line(g_buf, "MODALIAS=input:b"));
		checked++;
	}
	if (!checked)
		return CONF_TCONF;
	return CONF_PASS;
}

/* g_buf, read from /proc/self/fdinfo/<fd>; length or -errno. */
static long slurp_fdinfo(long fd)
{
	char path[48];

	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/self/fdinfo/");
	rt_catn(path, sizeof(path), fd);
	return slurp(path);
}

/* The octal "flags:" of g_buf, or -1. */
static long fdinfo_flags(void)
{
	const char *p = find_line(g_buf, "flags:\t");
	long v = 0;

	if (!p || *p != '0')
		return -1;
	for (; *p >= '0' && *p <= '7'; p++)
		v = v * 8 + (*p - '0');
	return v;
}

/* @p past hex digits. */
static const char *skip_hex(const char *p)
{
	while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))
		p++;
	return p;
}

/*
 * The timerfd and inotify lines of fdinfo (Linux timerfd_show(),
 * inotify_fdinfo()): the clock, ticks, settime flags and times; one
 * "inotify wd:" line per watch with its inode, device and mask.
 */
static int fdinfo_timerfd_inotify(void)
{
	struct { long s, ns; } spec[2] = { { 1, 0 }, { 100, 0 } };
	const char *p;
	long tfd, ifd;
	int ok;

	tfd = S2(SYS_timerfd_create, CLOCK_MONOTONIC, 0);
	ifd = S1(SYS_inotify_init1, 0);
	if (tfd < 0 || ifd < 0 || S4(SYS_timerfd_settime, tfd, 0, spec, 0) != 0 ||
	    S3(SYS_inotify_add_watch, ifd, "/", IN_CREATE) != 1)
		return 0;
	ok = slurp_fdinfo(tfd) > 0 && has_line(g_buf, "clockid: 1") &&
	     has_line(g_buf, "ticks: 0") && has_line(g_buf, "settime flags: 00") &&
	     has_line(g_buf, "it_interval: (1, 0)") &&
	     find_line(g_buf, "it_value: (99, ");
	if (ok && slurp_fdinfo(ifd) > 0 && (p = find_line(g_buf, "inotify wd:1 ino:")))
	{
		p = skip_hex(p);
		ok = rt_memeq(p, " sdev:", 6);
		p = skip_hex(p + 6);
		ok = ok && rt_memeq(p, " mask:100 ignored_mask:0\n", 25);
	}
	else
		ok = 0;
	S1(SYS_close, ifd);
	S1(SYS_close, tfd);
	return ok;
}

/*
 * /proc/<pid>/fdinfo/<fd> (proc(5)): the position, the flags with
 * O_CLOEXEC, and the lines of the file's type (eventfd-count, the tfd of
 * each epoll watch, sigmask, timerfd and inotify state). A closed
 * descriptor has none.
 */
int procfs_pid_fdinfo(void)
{
	struct { uint32_t events; uint64_t data; } __attribute__((packed)) ev;
	uint64_t mask = 1ULL << (SIGUSR1 - 1);
	char line[64];
	char path[48];
	long self;
	long fd;
	long efd;
	long n;
	long ep;
	long sfd;

	ensure_proc();
	OK(fd, S4(SYS_openat, AT_FDCWD, "/proc/self/exe", O_RDONLY | O_CLOEXEC, 0));
	EXPECT(S3(SYS_lseek, fd, 5, SEEK_SET), 5);
	CHECK(slurp_fdinfo(fd) > 0);
	CHECK(has_line(g_buf, "pos:\t5"));
	CHECK((fdinfo_flags() & (O_CLOEXEC | O_ACCMODE)) == (O_CLOEXEC | O_RDONLY));
	CHECK(find_line(g_buf, "mnt_id:\t") && find_line(g_buf, "ino:\t"));
	OK(efd, S2(SYS_eventfd2, 3, 0));
	CHECK(slurp_fdinfo(efd) > 0);
	CHECK(has_line(g_buf, "eventfd-count:                3"));
	OK(ep, S1(SYS_epoll_create1, 0));
	ev.events = EPOLLIN;
	ev.data = 0x1234;
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, efd, &ev), 0);
	CHECK(slurp_fdinfo(ep) > 0);
	line[0] = '\0';
	rt_cat(line, sizeof(line), "tfd: ");
	rt_cat(line, sizeof(line), efd < 10 ? "       " : "      ");
	rt_catn(line, sizeof(line), efd);
	/* epoll_ctl ADD stores EPOLLIN|EPOLLERR|EPOLLHUP, as Linux does. */
	rt_cat(line, sizeof(line), " events:       19 data:             1234");
	CHECK(has_line(g_buf, line));
	OK(sfd, S4(SYS_signalfd4, -1, &mask, sizeof(mask), 0));
	CHECK(slurp_fdinfo(sfd) > 0);
	CHECK(has_line(g_buf, "sigmask:\t0000000000000200"));
	CHECK(fdinfo_timerfd_inotify());
	(void)S1(SYS_close, sfd);
	(void)S1(SYS_close, ep);
	(void)S1(SYS_close, efd);
	/* fdinfo/<fd> opened, then <fd> made that very file: it reads itself. */
	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/self/fdinfo/");
	rt_catn(path, sizeof(path), fd);
	OK(self, S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0));
	EXPECT(S3(SYS_dup3, self, fd, 0), fd);
	n = S3(SYS_read, self, g_buf, (long)sizeof(g_buf) - 1);
	CHECK(n > 0);
	g_buf[n] = '\0';
	CHECK(has_line(g_buf, "pos:\t0"));
	(void)S1(SYS_close, self);
	(void)S1(SYS_close, fd);
	EXPECT_ERR(slurp_fdinfo(fd), ENOENT);
	return CONF_PASS;
}

/*
 * /sys/kernel/uevent_seqnum is the number of the last event (Linux
 * uevent_seqnum_show()). Programs also take it as the sign of a sysfs.
 */
int sysfs_uevent_seqnum(void)
{
	const char *end;
	long before;
	long fd;

	ensure_mount("/sys", "/sys/class", "sysfs");
	CHECK(slurp("/sys/kernel/uevent_seqnum") > 1);
	before = parse_num(g_buf, &end);
	CHECK(before >= 0 && *end == '\n');
	OK(fd, S4(SYS_openat, AT_FDCWD, "/sys/class/input/mice/uevent", O_WRONLY, 0));
	EXPECT(S3(SYS_write, fd, "change", 6), 6);
	EXPECT(S1(SYS_close, fd), 0);
	CHECK(slurp("/sys/kernel/uevent_seqnum") > 1);
	/* Other devices may have events too. */
	CHECK(parse_num(g_buf, &end) > before);
	return CONF_PASS;
}

/*
 * mousedev in /sys/class/input as udev reads it (Linux mousedev_init(),
 * mousedev_create()): "mice", a virtual device with the dev number of
 * /dev/input/mice (13:63), and a mouseN (13:32+N) below the input device
 * of each pointer, whose /dev/input/mouseN reads that pointer alone.
 */
int sysfs_input_mousedev(void)
{
	char path[96];
	char want[32];
	struct stat st;
	char byte;
	long mice = 0;
	long fd;
	int i;

	ensure_mount("/sys", "/sys/kernel", "sysfs");
	if (S4(SYS_newfstatat, AT_FDCWD, "/dev/null", &st, 0) != 0)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/dev", 0755);
		(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	}
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/dev/input/mice", &st, 0), 0);
	CHECK(S_ISCHR(st.st_mode) && major(st.st_rdev) == 13 && minor(st.st_rdev) == 63);
	CHECK(slurp("/sys/class/input/mice/dev") > 0 && rt_streq(g_buf, "13:63\n"));
	CHECK(slurp("/sys/class/input/mice/uevent") > 0);
	CHECK(has_line(g_buf, "MAJOR=13") && has_line(g_buf, "MINOR=63"));
	CHECK(has_line(g_buf, "DEVNAME=input/mice"));
	/* Virtual: no parent device. */
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "/sys/class/input/mice/device", &st, 0), ENOENT);
	for (i = 0; i < 31; i++)
	{
		int node, sys;

		path[0] = '\0';
		rt_cat(path, sizeof(path), "/dev/input/mouse");
		rt_catn(path, sizeof(path), i);
		node = S4(SYS_newfstatat, AT_FDCWD, path, &st, 0) == 0;
		path[0] = '\0';
		rt_cat(path, sizeof(path), "/sys/class/input/mouse");
		rt_catn(path, sizeof(path), i);
		rt_cat(path, sizeof(path), "/dev");
		sys = slurp(path) > 0;
		CHECK(node == sys);
		if (!node || !sys)
			continue;
		mice++;
		want[0] = '\0';
		rt_cat(want, sizeof(want), "13:");
		rt_catn(want, sizeof(want), 32 + i);
		rt_cat(want, sizeof(want), "\n");
		CHECK(rt_streq(g_buf, want));
		CHECK(major(st.st_rdev) == 13 && minor(st.st_rdev) == (unsigned int)(32 + i));
		path[0] = '\0';
		rt_cat(path, sizeof(path), "/sys/class/input/mouse");
		rt_catn(path, sizeof(path), i);
		rt_cat(path, sizeof(path), "/uevent");
		CHECK(slurp(path) > 0);
		want[0] = '\0';
		rt_cat(want, sizeof(want), "DEVNAME=input/mouse");
		rt_catn(want, sizeof(want), i);
		CHECK(has_line(g_buf, want));
		/* Below a pointer: its input device moves relatively. */
		path[0] = '\0';
		rt_cat(path, sizeof(path), "/sys/class/input/mouse");
		rt_catn(path, sizeof(path), i);
		rt_cat(path, sizeof(path), "/device/capabilities/rel");
		CHECK(slurp(path) > 1);
		path[0] = '\0';
		rt_cat(path, sizeof(path), "/dev/input/mouse");
		rt_catn(path, sizeof(path), i);
		OK(fd, S4(SYS_openat, AT_FDCWD, path, O_RDONLY | O_NONBLOCK | O_CLOEXEC, 0));
		EXPECT_ERR(S3(SYS_read, fd, &byte, 1), EAGAIN);
		EXPECT(S1(SYS_close, fd), 0);
	}
	rt_diag("mouseN", mice);
	return CONF_PASS;
}

static int ends_with(const char *s, const char *end)
{
	const size_t n = rt_strlen(s);
	const size_t m = rt_strlen(end);

	return n >= m && rt_memeq(s + n - m, end, m);
}

/* The line of /proc/self/maps that begins at @at, terminated; or NULL. */
static char *maps_line(unsigned long at)
{
	char *line;
	char *end;
	char *p;

	if (slurp("/proc/self/maps") <= 0)
		return 0;
	for (line = g_buf; *line; line = end + 1)
	{
		unsigned long start = 0;

		for (end = line; *end && *end != '\n'; end++)
			;
		for (p = line; *p != '-' && p < end; p++)
			start = start * 16 + (unsigned long)(is_digit(*p) ?
					*p - '0' : *p - 'a' + 10);
		if (start == at)
		{
			*end = '\0';
			return line;
		}
		if (!*end)
			break;
	}
	return 0;
}

/* fd/ and maps have the name of now, and tell when it is gone (d_path()). */
int procfs_deleted_names(void)
{
	char link[256];
	char *line;
	long at;
	long fd;
	long r;

	ensure_proc();
	OK(fd, S4(SYS_openat, AT_FDCWD, "del-a", O_CREAT | O_RDWR, 0600));
	OK(r, S3(SYS_write, fd, "x", 1));
	OK(at, S6(SYS_mmap, 0, 4096, PROT_READ, MAP_PRIVATE, fd, 0));
	OK(r, fd_link(fd, link, sizeof(link)));
	CHECK(ends_with(link, "/del-a"));
	OK(r, S4(SYS_renameat, AT_FDCWD, "del-a", AT_FDCWD, "del-b"));
	OK(r, fd_link(fd, link, sizeof(link)));
	CHECK(ends_with(link, "/del-b"));
	line = maps_line((unsigned long)at);
	CHECK(line && ends_with(line, "/del-b"));
	OK(r, S3(SYS_unlinkat, AT_FDCWD, "del-b", 0));
	OK(r, fd_link(fd, link, sizeof(link)));
	CHECK(ends_with(link, "/del-b (deleted)"));
	line = maps_line((unsigned long)at);
	CHECK(line && ends_with(line, "/del-b (deleted)"));
	/* Another file with that name is not this one. */
	OK(r, S4(SYS_openat, AT_FDCWD, "del-b", O_CREAT | O_RDWR, 0600));
	S1(SYS_close, r);
	OK(r, fd_link(fd, link, sizeof(link)));
	CHECK(ends_with(link, "/del-b (deleted)"));
	OK(r, S3(SYS_unlinkat, AT_FDCWD, "del-b", 0));
	EXPECT(S2(SYS_munmap, at, 4096), 0);
	EXPECT(S1(SYS_close, fd), 0);

	OK(r, S3(SYS_mkdirat, AT_FDCWD, "del-d", 0700));
	OK(fd, S4(SYS_openat, AT_FDCWD, "del-d", O_RDONLY | O_DIRECTORY, 0));
	OK(r, S3(SYS_unlinkat, AT_FDCWD, "del-d", AT_REMOVEDIR));
	OK(r, fd_link(fd, link, sizeof(link)));
	CHECK(ends_with(link, "/del-d (deleted)"));
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * A value that is only to be read does not open to write, for root neither
 * (proc_sys_permission()); another file of /proc does, and the write is EIO.
 */
int procfs_sysctl_read_only(void)
{
	long fd;

	if (S0(SYS_getuid) != 0)
		return CONF_TCONF;
	ensure_proc();
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "/proc/sys/kernel/osrelease",
		      O_WRONLY, 0), EACCES);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "/proc/sys/kernel/overflowuid",
		      O_RDWR, 0), EACCES);
	OK(fd, S4(SYS_openat, AT_FDCWD, NR_OPEN_FILE, O_WRONLY, 0));
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "/proc/version", O_WRONLY, 0));
	EXPECT_ERR(S3(SYS_write, fd, "x", 1), EIO);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}
