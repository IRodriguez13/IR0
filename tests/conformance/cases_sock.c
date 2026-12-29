/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_sock.c
 * Description: Conformance cases for AF_UNIX sockets. Expected results
 *              follow Linux (net/socket.c, net/unix/af_unix.c) and unix(7).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <netinet/in.h>
#include <string.h>

/* sock_netlink_enobufs */
#define NL_FLOOD_MAX		4096
#define SOL_NETLINK_		270
#define NETLINK_NO_ENOBUFS_	5
#define NL_POLLIN		0x1
#define NL_POLLERR		0x8

#define WAIT_MS 5000L
/* The checked stream over the card. */
#define STREAM_BYTES	(16U << 20)
#define STREAM_STEP	8192
/* A bulk TCP stream over lo: larger than any window, written in big chunks. */
#define TCP_BULK_BYTES	(4L << 20)
#define TCP_BULK_WRITE	(128L << 10)
#define TCP_BULK_READ	8192L
#define TCP_BULK_WAIT_S	10
/* Open at once over lo: 2 ends each, far past a table of 64. */
#define TCP_MANY_CONNS	100
/* Closed at once, and what their TIME_WAITs may keep of memory. */
#define TCP_TW_CONNS	64
#define TCP_TW_SLACK_KB	2048
/* Streams written at once, before any is accepted (parallel downloads). */
#define TCP_PAR_CONNS	4
#define TCP_PAR_BYTES	(1L << 20)
/* The loopback rate of one stream, then of TCP_RATE_CONNS at once. */
#define TCP_RATE_BYTES	(8L << 20)
#define TCP_RATE_CONNS	4
#define TCP_NODELAY_ 1
#define TCP_MAXSEG_ 2
#define TCP_KEEPIDLE_ 4
#define TCP_KEEPINTVL_ 5
#define TCP_KEEPCNT_ 6
#define TCP_QUICKACK_ 12
#define SO_KEEPALIVE_ 9
#define SO_OOBINLINE_ 10
#define SO_LINGER_ 13
#define TCP_OPT_PORT 47021
/* ip(7) options of a datagram socket (Linux uapi in.h). */
#define IP_TOS_ 1
#define IP_PKTINFO_ 8
#define IP_MTU_DISCOVER_ 10
#define IP_RECVTOS_ 13
#define IP_PMTUDISC_DONT_ 0
#define IP_PMTUDISC_WANT_ 1
#define IP_PMTUDISC_DO_ 2
#define IP_PMTUDISC_OMIT_ 5
#define IP_DF_ 0x40
#define LOOPBACK_IFINDEX_ 1
#define TOS_TEST 0x28

static unsigned int unix_addr(struct sockaddr_un *a, const char *path)
{
	rt_fill(a, 0, sizeof(*a));
	a->sun_family = AF_UNIX;
	rt_copy(a->sun_path, path, rt_strlen(path));
	return (unsigned int)(sizeof(a->sun_family) + rt_strlen(path) + 1);
}

int sock_pair_stream(void)
{
	char buf[16];
	int sv[2];
	long r;

	OK(r, S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv));
	EXPECT(S3(SYS_write, sv[0], "ping", 4), 4);
	EXPECT(S3(SYS_read, sv[1], buf, sizeof(buf)), 4);
	CHECK(rt_memeq(buf, "ping", 4));
	EXPECT(S6(SYS_sendto, sv[1], "pong", 4, 0, 0, 0), 4);
	EXPECT(S6(SYS_recvfrom, sv[0], buf, sizeof(buf), 0, 0, 0), 4);
	CHECK(rt_memeq(buf, "pong", 4));
	return CONF_PASS;
}

int sock_pair_dgram_boundaries(void)
{
	char buf[16];
	int sv[2];
	long r;

	OK(r, S4(SYS_socketpair, AF_UNIX, SOCK_DGRAM, 0, sv));
	EXPECT(S3(SYS_write, sv[0], "abc", 3), 3);
	EXPECT(S3(SYS_write, sv[0], "defgh", 5), 5);
	EXPECT(S3(SYS_read, sv[1], buf, sizeof(buf)), 3);
	EXPECT(S3(SYS_read, sv[1], buf, sizeof(buf)), 5);
	CHECK(rt_memeq(buf, "defgh", 5));
	/* A short buffer truncates the datagram; the rest is discarded. */
	EXPECT(S3(SYS_write, sv[0], "123456", 6), 6);
	EXPECT(S3(SYS_write, sv[0], "z", 1), 1);
	EXPECT(S3(SYS_read, sv[1], buf, 2), 2);
	EXPECT(S3(SYS_read, sv[1], buf, sizeof(buf)), 1);
	CHECK(buf[0] == 'z');
	return CONF_PASS;
}

int sock_nonblock_eagain(void)
{
	char buf[4];
	int sv[2];
	long r;

	OK(r, S4(SYS_socketpair, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv));
	EXPECT_ERR(S3(SYS_read, sv[0], buf, sizeof(buf)), EAGAIN);
	OK(r, S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv));
	EXPECT_ERR(S6(SYS_recvfrom, sv[0], buf, sizeof(buf), MSG_DONTWAIT, 0, 0),
		   EAGAIN);
	return CONF_PASS;
}

int sock_shutdown_eof(void)
{
	char buf[4];
	int sv[2];
	long r;

	OK(r, S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv));
	EXPECT(S3(SYS_write, sv[0], "x", 1), 1);
	EXPECT(S2(SYS_shutdown, sv[0], SHUT_WR), 0);
	EXPECT(S3(SYS_read, sv[1], buf, sizeof(buf)), 1);
	EXPECT(S3(SYS_read, sv[1], buf, sizeof(buf)), 0);
	EXPECT_ERR(S6(SYS_sendto, sv[0], "y", 1, MSG_NOSIGNAL, 0, 0), EPIPE);
	EXPECT_ERR(S2(SYS_shutdown, sv[0], 7), EINVAL);
	return CONF_PASS;
}

int sock_peer_closed_epipe(void)
{
	char buf[4];
	int sv[2];
	long r;

	OK(r, S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv));
	EXPECT(S1(SYS_close, sv[1]), 0);
	EXPECT_ERR(S6(SYS_sendto, sv[0], "y", 1, MSG_NOSIGNAL, 0, 0), EPIPE);
	EXPECT(S3(SYS_read, sv[0], buf, sizeof(buf)), 0);
	return CONF_PASS;
}

int sock_create_errors(void)
{
	int sv[2];

	EXPECT_ERR(S3(SYS_socket, 9999, SOCK_STREAM, 0), EAFNOSUPPORT);
	EXPECT_ERR(S3(SYS_socket, AF_UNIX, 9999, 0), EINVAL);
	EXPECT_ERR(S3(SYS_socket, AF_UNIX, SOCK_STREAM, 99), EPROTONOSUPPORT);
	EXPECT_ERR(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, 0), EFAULT);
	EXPECT_ERR(S4(SYS_socketpair, 9999, SOCK_STREAM, 0, sv), EAFNOSUPPORT);
	return CONF_PASS;
}

int sock_not_a_socket(void)
{
	char buf[4];
	int p[2];
	long r;

	OK(r, S2(SYS_pipe2, p, 0));
	EXPECT_ERR(S6(SYS_sendto, p[1], "x", 1, 0, 0, 0), ENOTSOCK);
	EXPECT_ERR(S6(SYS_recvfrom, p[0], buf, 1, MSG_DONTWAIT, 0, 0), ENOTSOCK);
	EXPECT_ERR(S2(SYS_listen, p[0], 1), ENOTSOCK);
	EXPECT_ERR(S6(SYS_sendto, -1, "x", 1, 0, 0, 0), EBADF);
	return CONF_PASS;
}

int sock_bind_listen_accept(void)
{
	struct sockaddr_un addr;
	unsigned int len = unix_addr(&addr, "srv");
	char buf[8];
	int status = 0;
	long s;
	long c;
	long pid;

	OK(s, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, s, &addr, len), 0);
	EXPECT(S2(SYS_listen, s, 4), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		long fd = S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0);

		if (fd < 0 || S3(SYS_connect, fd, &addr, len) != 0)
			rt_exit(1);
		rt_exit(S3(SYS_write, fd, "hi!", 3) == 3 ? 0 : 2);
	}
	OK(c, S4(SYS_accept4, s, 0, 0, 0));
	EXPECT(S3(SYS_read, c, buf, 3), 3);
	CHECK(rt_memeq(buf, "hi!", 3));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

int sock_bind_errors(void)
{
	struct sockaddr_un addr;
	unsigned int len = unix_addr(&addr, "srv");
	long s;
	long t;

	OK(s, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	OK(t, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, s, &addr, len), 0);
	EXPECT_ERR(S3(SYS_bind, t, &addr, len), EADDRINUSE);
	len = unix_addr(&addr, "other");
	EXPECT_ERR(S3(SYS_bind, s, &addr, len), EINVAL);
	len = unix_addr(&addr, "missing/srv");
	EXPECT_ERR(S3(SYS_bind, t, &addr, len), ENOENT);
	EXPECT_ERR(S3(SYS_bind, t, 0, len), EFAULT);
	return CONF_PASS;
}

int sock_connect_errors(void)
{
	struct sockaddr_un addr;
	unsigned int len = unix_addr(&addr, "srv");
	long s;
	long c;

	OK(c, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT_ERR(S3(SYS_connect, c, &addr, len), ENOENT);
	OK(s, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, s, &addr, len), 0);
	/* Bound but not listening. */
	EXPECT_ERR(S3(SYS_connect, c, &addr, len), ECONNREFUSED);
	return CONF_PASS;
}

int sock_getsockname(void)
{
	struct sockaddr_un addr;
	struct sockaddr_un got;
	unsigned int len = unix_addr(&addr, "srv");
	unsigned int glen = sizeof(got);
	long s;

	OK(s, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, s, &addr, len), 0);
	rt_fill(&got, 0, sizeof(got));
	EXPECT(S3(SYS_getsockname, s, &got, &glen), 0);
	EXPECT(got.sun_family, AF_UNIX);
	CHECK(rt_streq(got.sun_path, "srv"));
	EXPECT(glen, len);
	return CONF_PASS;
}

int sock_dgram_bound_sendto(void)
{
	struct sockaddr_un addr;
	unsigned int len = unix_addr(&addr, "dg");
	char buf[8];
	long s;
	long c;

	OK(s, S3(SYS_socket, AF_UNIX, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, s, &addr, len), 0);
	OK(c, S3(SYS_socket, AF_UNIX, SOCK_DGRAM, 0));
	EXPECT(S6(SYS_sendto, c, "dgram", 5, 0, &addr, len), 5);
	EXPECT(S6(SYS_recvfrom, s, buf, sizeof(buf), 0, 0, 0), 5);
	CHECK(rt_memeq(buf, "dgram", 5));
	EXPECT_ERR(S6(SYS_sendto, c, "x", 1, 0, 0, 0), ENOTCONN);
	return CONF_PASS;
}

/* Send @fd over @sv[0], close it here, and return the descriptor received. */
static long pass_fd(const int *sv, long fd)
{
	union
	{
		struct cmsghdr hdr;
		char buf[CMSG_SPACE(sizeof(int))];
	} ctl = { .buf = { 0 } };
	char byte = 'r';
	struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
			      .msg_control = ctl.buf,
			      .msg_controllen = sizeof(ctl.buf) };
	long r;

	ctl.hdr.cmsg_len = CMSG_LEN(sizeof(int));
	ctl.hdr.cmsg_level = SOL_SOCKET;
	ctl.hdr.cmsg_type = SCM_RIGHTS;
	*(int *)CMSG_DATA(&ctl.hdr) = (int)fd;
	r = S3(SYS_sendmsg, sv[0], &msg, 0);
	if (r != 1)
		return r < 0 ? r : -EIO;
	(void)S1(SYS_close, fd);
	ctl.hdr.cmsg_len = 0;
	msg.msg_controllen = sizeof(ctl.buf);
	r = S3(SYS_recvmsg, sv[1], &msg, 0);
	if (r != 1)
		return r < 0 ? r : -EIO;
	return ctl.hdr.cmsg_type == SCM_RIGHTS &&
	       ctl.hdr.cmsg_len == CMSG_LEN(sizeof(int)) ?
		*(int *)CMSG_DATA(&ctl.hdr) : -EIO;
}

/* A passed descriptor keeps its eventfd alive once the sender closed it. */
int sock_scm_rights_eventfd(void)
{
	unsigned long v = 7, got = 0;
	int sv[2];
	long fd;

	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	OK(fd, S2(SYS_eventfd2, 0, 0));
	OK(fd, pass_fd(sv, fd));
	EXPECT(S3(SYS_write, fd, &v, sizeof(v)), sizeof(v));
	EXPECT(S3(SYS_read, fd, &got, sizeof(got)), sizeof(got));
	CHECK(got == 7);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* The same for an epoll instance, with the watch it holds. */
int sock_scm_rights_epoll(void)
{
	struct epoll_event ev = { .events = EPOLLIN, .data.u64 = 42 };
	struct epoll_event out;
	unsigned long v = 1;
	int sv[2];
	long ep, efd;

	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	OK(efd, S2(SYS_eventfd2, 0, 0));
	OK(ep, S1(SYS_epoll_create1, 0));
	EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, efd, &ev), 0);
	OK(ep, pass_fd(sv, ep));
	EXPECT(S3(SYS_write, efd, &v, sizeof(v)), sizeof(v));
	EXPECT(S6(SYS_epoll_pwait, ep, &out, 1, 1000, 0, 8), 1);
	CHECK(out.data.u64 == 42);
	return CONF_PASS;
}

/*
 * TCP over the NIC: the runner's closed user network has an echo server at
 * 10.0.2.100 port 7 (tests/tools/ir0_conformance.py). One process per CPU talks
 * to it in turn (the kernel has one outbound connection), so transmits on
 * every CPU meet the receive interrupt on its own. TCONF on a host and on a
 * guest without a NIC.
 */
#define ECHO_PEERS 4
#define ECHO_ROUNDS 40
#define ECHO_SIZE 700
#define ECHO_WAIT_MS 60000L

static int echo_client(int seed)
{
	struct
	{
		unsigned short family;
		unsigned short port;
		unsigned int addr;
		char zero[8];
	} to = { AF_INET, __builtin_bswap16(7),
		 __builtin_bswap32(10U << 24 | 2U << 8 | 100U), { 0 } };
	unsigned char out[ECHO_SIZE];
	unsigned char in[ECHO_SIZE];
	unsigned long cpu = 1UL << seed;
	long fd;
	long n;
	int round;
	int i;

	(void)S3(SYS_sched_setaffinity, 0, sizeof(cpu), &cpu);
	fd = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return 2;
	n = S3(SYS_connect, fd, &to, sizeof(to));
	if (n < 0)
		return n == -ENETUNREACH || n == -ENODEV ? 77 : 3;
	for (round = 0; round < ECHO_ROUNDS; round++)
	{
		for (i = 0; i < ECHO_SIZE; i++)
			out[i] = (unsigned char)(seed * 31 + round * 7 + i);
		for (i = 0; i < ECHO_SIZE; i += (int)n)
		{
			n = S3(SYS_write, fd, out + i, ECHO_SIZE - i);
			if (n <= 0)
				return 4;
		}
		/* Unless it is told the data came, the server sends it again. */
		if (seed == 0 && round == 2)
			rt_sleep_ms(3000);
		for (i = 0; i < ECHO_SIZE; i += (int)n)
		{
			n = S3(SYS_read, fd, in + i, ECHO_SIZE - i);
			if (n <= 0)
				return 5;
		}
		for (i = 0; i < ECHO_SIZE; i++)
		{
			if (in[i] != out[i])
			{
				rt_diag("round", round);
				rt_diag("byte", i);
				rt_diag("got", in[i]);
				rt_diag("want", out[i]);
				return 6;
			}
		}
	}
	return 0;
}

int net_tcp_echo_over_nic(void)
{
	int status = 0;
	long pid;
	int i;

	if (!conf_guest)
		return CONF_TCONF;
	for (i = 0; i < ECHO_PEERS; i++)
	{
		OK(pid, rt_fork());
		if (pid == 0)
			rt_exit(echo_client(i));
		EXPECT(conf_child_status(pid, &status, ECHO_WAIT_MS), pid);
		if (status == 77 << 8)
			return CONF_TCONF;
		EXPECT(status, 0);
	}
	return CONF_PASS;
}

/* An IPv4 address, without the libc headers for it. */
struct in_addr4
{
	unsigned short family;
	unsigned short port;
	unsigned int addr;
	char zero[8];
};

static struct in_addr4 loopback(int port)
{
	struct in_addr4 a = { AF_INET,
			      __builtin_bswap16((unsigned short)port),
			      __builtin_bswap32(0x7F000001U), { 0 } };

	return a;
}

static unsigned char stream_byte(unsigned int o)
{
	return (unsigned char)(o * 7 + (o >> 8) * 13 + (o >> 16) * 29);
}

/* STREAM_BYTES to the echo server of net_tcp_echo_over_nic() from one task, and back to another. */
static int stream_client(void)
{
	static unsigned char buf[STREAM_STEP];
	struct in_addr4 to = { AF_INET, __builtin_bswap16(7), __builtin_bswap32(0x0a000264U), { 0 } };
	unsigned int o = 0;
	unsigned int bad = 0;
	int status = 0;
	long fd = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);
	long pid, n, t0;

	n = S3(SYS_connect, fd, &to, sizeof(to));
	if (n < 0)
		return n == -ENETUNREACH || n == -ENODEV ? 77 : 3;
	t0 = rt_now_ms();
	pid = rt_fork();
	if (pid == 0)
	{
		for (; o < STREAM_BYTES; o += (unsigned int)n)
		{
			unsigned int len = STREAM_BYTES - o;

			if (len > sizeof(buf))
				len = sizeof(buf);
			for (unsigned int i = 0; i < len; i++)
				buf[i] = stream_byte(o + i);
			n = S3(SYS_write, fd, buf, len);
			if (n <= 0)
				rt_exit(4);
		}
		rt_exit(0);
	}
	while (o < STREAM_BYTES && (n = S3(SYS_read, fd, buf, sizeof(buf))) > 0)
	{
		for (long i = 0; i < n; i++)
			bad += buf[i] != stream_byte(o + (unsigned int)i);
		o += (unsigned int)n;
	}
	rt_diag("ms", rt_now_ms() - t0);
	rt_diag("bytes", o);
	rt_diag("wrong", bad);
	if (o != STREAM_BYTES || bad)
		return 5;
	return conf_child_status(pid, &status, 1000) == pid && status == 0 ? 0 : 6;
}

/* A stream both ways at once over the card: each byte, in its place. */
int net_tcp_stream_over_nic(void)
{
	int status = 0;
	long pid, ret;

	if (!conf_guest)
		return CONF_TCONF;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		S2(SYS_setpgid, 0, 0);
		rt_exit(stream_client());
	}
	ret = conf_child_status(pid, &status, ECHO_WAIT_MS);
	if (ret != pid)
		S2(SYS_kill, -pid, SIGKILL);
	EXPECT(ret, pid);
	if (status == 77 << 8)
		return CONF_TCONF;
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * A stream whose receiver does not read: a nonblocking send takes what fits
 * and is then EAGAIN, never 0. What was sent arrives whole, and makes room.
 */
int sock_stream_full_queue(void)
{
	static unsigned char buf[8192];
	long sent = 0;
	long got = 0;
	long want;
	int sv[2];
	long r;
	long i;

	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv), 0);
	for (;;)
	{
		for (i = 0; i < (long)sizeof(buf); i++)
			buf[i] = (unsigned char)((sent + i) * 7 + ((sent + i) >> 8));
		r = S6(SYS_sendto, sv[0], buf, sizeof(buf), 0, 0, 0);
		if (r < 0)
			break;
		CHECK(r > 0 && sent < 64L << 20);
		sent += r;
	}
	EXPECT(r, -EAGAIN);
	EXPECT(S3(SYS_write, sv[0], buf, 1), -EAGAIN);
	CHECK(sent >= 65536);
	/* MSG_PEEK reads and leaves. */
	want = sent;
	EXPECT(S6(SYS_recvfrom, sv[1], buf, 100, MSG_PEEK, 0, 0), 100);
	while (got < want)
	{
		OK(r, S3(SYS_read, sv[1], buf, 5000));
		CHECK(r > 0);
		for (i = 0; i < r; i++)
			CHECK(buf[i] == (unsigned char)((got + i) * 7 +
							((got + i) >> 8)));
		got += r;
	}
	EXPECT(S3(SYS_read, sv[1], buf, 1), -EAGAIN);
	EXPECT(S3(SYS_write, sv[0], buf, 1), 1);
	return CONF_PASS;
}

static volatile int sock_signals;

static void on_sock_signal(int sig)
{
	sock_signals |= 1 << sig;
}

/* With the reader gone a send is EPIPE and SIGPIPE, or only EPIPE. */
int sock_stream_sigpipe(void)
{
	int sv[2];

	sock_signals = 0;
	EXPECT(rt_sigaction(SIGPIPE, on_sock_signal, 0, 0), 0);
	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	EXPECT(S1(SYS_close, sv[1]), 0);
	EXPECT_ERR(S6(SYS_sendto, sv[0], "y", 1, MSG_NOSIGNAL, 0, 0), EPIPE);
	CHECK(sock_signals == 0);
	EXPECT_ERR(S3(SYS_write, sv[0], "y", 1), EPIPE);
	CHECK(sock_signals == 1 << SIGPIPE);
	EXPECT(rt_sigaction(SIGPIPE, SIG_DFL, 0, 0), 0);
	return CONF_PASS;
}

/* A peer that closes without reading what it got: ECONNRESET, then the end. */
int sock_stream_unread_reset(void)
{
	char c;
	int sv[2];

	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	EXPECT(S3(SYS_write, sv[0], "lost", 4), 4);
	EXPECT(S1(SYS_close, sv[1]), 0);
	EXPECT_ERR(S3(SYS_read, sv[0], &c, 1), ECONNRESET);
	EXPECT(S3(SYS_read, sv[0], &c, 1), 0);
	return CONF_PASS;
}

#define PASS_FDS 10

union fd_cmsg
{
	struct cmsghdr hdr;
	char buf[CMSG_SPACE(PASS_FDS * sizeof(int))];
};

/* Send @len bytes of @data and @count times the descriptor @fd. */
static long send_fds(int sock, long fd, int count, const char *data, long len)
{
	union fd_cmsg ctl = { .buf = { 0 } };
	struct iovec iov = { .iov_base = (void *)data, .iov_len = (size_t)len };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
			      .msg_control = ctl.buf,
			      .msg_controllen =
				      CMSG_SPACE((size_t)count * sizeof(int)) };
	int i;

	ctl.hdr.cmsg_len = CMSG_LEN((size_t)count * sizeof(int));
	ctl.hdr.cmsg_level = SOL_SOCKET;
	ctl.hdr.cmsg_type = SCM_RIGHTS;
	for (i = 0; i < count; i++)
		((int *)CMSG_DATA(&ctl.hdr))[i] = (int)fd;
	return S3(SYS_sendmsg, sock, &msg, MSG_DONTWAIT);
}

/* recvmsg(2) with room for @room descriptors; how many came in *@count. */
static long recv_fds(int sock, char *data, long len, int room, int *fds,
		     int *count, int *flags)
{
	union fd_cmsg ctl = { .buf = { 0 } };
	struct iovec iov = { .iov_base = data, .iov_len = (size_t)len };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
			      .msg_control = room ? ctl.buf : 0,
			      .msg_controllen = room ?
				      CMSG_LEN((size_t)room * sizeof(int)) : 0 };
	long r = S3(SYS_recvmsg, sock, &msg, *flags);
	int i;

	*count = 0;
	*flags = msg.msg_flags;
	if (r < 0 || msg.msg_controllen < sizeof(struct cmsghdr))
		return r;
	*count = (int)((ctl.hdr.cmsg_len - CMSG_LEN(0)) / sizeof(int));
	for (i = 0; i < *count; i++)
		fds[i] = ((int *)CMSG_DATA(&ctl.hdr))[i];
	return r;
}

/*
 * Descriptors travel with the bytes they were sent with: many in a message,
 * a receive that ends at the message that brought some, MSG_CTRUNC and a
 * close for those without room, and all of them dropped by read(2).
 */
int sock_scm_rights_messages(void)
{
	int fds[PASS_FDS];
	char buf[16];
	int count;
	int flags;
	int sv[2];
	int p[2];
	long r;
	int i;

	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	EXPECT(send_fds(sv[0], p[1], PASS_FDS, "many", 4), 4);
	flags = MSG_CMSG_CLOEXEC;
	EXPECT(recv_fds(sv[1], buf, sizeof(buf), PASS_FDS, fds, &count, &flags), 4);
	EXPECT(count, PASS_FDS);
	CHECK((flags & MSG_CTRUNC) == 0);
	for (i = 0; i < count; i++)
	{
		EXPECT(S3(SYS_fcntl, fds[i], F_GETFD, 0), FD_CLOEXEC);
		EXPECT(S1(SYS_close, fds[i]), 0);
	}

	EXPECT(S3(SYS_write, sv[0], "ab", 2), 2);
	EXPECT(send_fds(sv[0], p[1], 1, "cd", 2), 2);
	EXPECT(S3(SYS_write, sv[0], "ef", 2), 2);
	flags = 0;
	EXPECT(recv_fds(sv[1], buf, sizeof(buf), 2, fds, &count, &flags), 4);
	CHECK(count == 1 && rt_memeq(buf, "abcd", 4));
	EXPECT(S1(SYS_close, fds[0]), 0);
	EXPECT(S3(SYS_read, sv[1], buf, sizeof(buf)), 2);

	EXPECT(send_fds(sv[0], p[1], 3, "t", 1), 1);
	flags = 0;
	EXPECT(recv_fds(sv[1], buf, sizeof(buf), 1, fds, &count, &flags), 1);
	CHECK(count == 1 && (flags & MSG_CTRUNC) != 0);
	EXPECT(S1(SYS_close, fds[0]), 0);

	for (i = 0; i < 2 * PASS_FDS; i++)
	{
		EXPECT(send_fds(sv[0], p[1], PASS_FDS, "r", 1), 1);
		EXPECT(S3(SYS_read, sv[1], buf, sizeof(buf)), 1);
	}
	/* Nobody holds the write end any more. */
	EXPECT(S1(SYS_close, p[1]), 0);
	OK(r, S3(SYS_read, p[0], buf, 1));
	EXPECT(r, 0);
	return CONF_PASS;
}

/* A datagram carries descriptors too. */
int sock_scm_rights_dgram(void)
{
	int fds[PASS_FDS];
	char buf[4];
	int count;
	int flags = 0;
	int sv[2];
	int p[2];

	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_DGRAM, 0, sv), 0);
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	EXPECT(send_fds(sv[0], p[1], 2, "dgram", 5), 5);
	EXPECT(recv_fds(sv[1], buf, sizeof(buf), 2, fds, &count, &flags), 4);
	CHECK(count == 2 && (flags & MSG_TRUNC) != 0);
	EXPECT(S3(SYS_write, fds[1], "x", 1), 1);
	EXPECT(S3(SYS_read, p[0], buf, 1), 1);
	return CONF_PASS;
}

/*
 * listen(2) with a backlog of 1 holds two connections. The next one is
 * EAGAIN without blocking, and otherwise waits until one is accepted. They
 * are accepted in order.
 */
int sock_backlog_waits(void)
{
	struct sockaddr_un addr;
	unsigned int len = unix_addr(&addr, "backlog");
	int status = 0;
	char c = 0;
	long lst;
	long pid;
	long fd;
	long s;
	int i;

	OK(lst, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, lst, &addr, len), 0);
	EXPECT(S2(SYS_listen, lst, 1), 0);
	for (i = 0; i < 2; i++)
	{
		OK(s, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
		EXPECT(S3(SYS_connect, s, &addr, len), 0);
		EXPECT(S3(SYS_write, s, i ? "b" : "a", 1), 1);
	}
	OK(s, S3(SYS_socket, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0));
	EXPECT_ERR(S3(SYS_connect, s, &addr, len), EAGAIN);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		fd = S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0);
		if (S3(SYS_connect, fd, &addr, len) != 0)
			rt_exit(2);
		rt_exit(S3(SYS_write, fd, "c", 1) == 1 ? 0 : 3);
	}
	rt_sleep_ms(100);
	EXPECT(S4(SYS_wait4, pid, &status, WNOHANG, 0), 0);
	for (i = 0; i < 3; i++)
	{
		OK(fd, S4(SYS_accept4, lst, 0, 0, 0));
		EXPECT(S3(SYS_read, fd, &c, 1), 1);
		CHECK(c == "abc"[i]);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/* SO_PEERCRED: who connected, who listens, and who made the pair. */
int sock_peercred(void)
{
	struct sockaddr_un addr;
	unsigned int len = unix_addr(&addr, "cred");
	unsigned int clen;
	int cred[3];
	int status = 0;
	int sv[2];
	long self = S0(SYS_getpid);
	long lst;
	long pid;
	long fd;

	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	clen = sizeof(cred);
	EXPECT(S5(SYS_getsockopt, sv[0], SOL_SOCKET, SO_PEERCRED, cred, &clen), 0);
	CHECK(clen == sizeof(cred) && cred[0] == self &&
	      cred[1] == S0(SYS_geteuid) && cred[2] == S0(SYS_getegid));
	OK(lst, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, lst, &addr, len), 0);
	EXPECT(S2(SYS_listen, lst, 1), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		fd = S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0);
		if (S3(SYS_connect, fd, &addr, len) != 0 ||
		    S5(SYS_getsockopt, fd, SOL_SOCKET, SO_PEERCRED, cred,
		       &clen) != 0)
			rt_exit(2);
		rt_exit(cred[0] == self ? 0 : 3);
	}
	OK(fd, S4(SYS_accept4, lst, 0, 0, 0));
	EXPECT(S5(SYS_getsockopt, fd, SOL_SOCKET, SO_PEERCRED, cred, &clen), 0);
	EXPECT(cred[0], pid);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * SO_ACCEPTCONN: 1 for a listener only, and read-only. sd-bus asks it before
 * it negotiates descriptor passing.
 */
int sock_acceptconn(void)
{
	struct sockaddr_un addr;
	unsigned int len = unix_addr(&addr, "acpt");
	unsigned int vlen = sizeof(int);
	int one = 1;
	int sv[2];
	int v = -1;
	long lst;
	long tcp;
	long fd;
	long c;

	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	EXPECT(S5(SYS_getsockopt, sv[0], SOL_SOCKET, SO_ACCEPTCONN, &v, &vlen), 0);
	EXPECT(v, 0);
	EXPECT(vlen, sizeof(int));
	OK(lst, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, lst, &addr, len), 0);
	EXPECT(S5(SYS_getsockopt, lst, SOL_SOCKET, SO_ACCEPTCONN, &v, &vlen), 0);
	EXPECT(v, 0);
	EXPECT(S2(SYS_listen, lst, 1), 0);
	EXPECT(S5(SYS_getsockopt, lst, SOL_SOCKET, SO_ACCEPTCONN, &v, &vlen), 0);
	EXPECT(v, 1);
	EXPECT(S5(SYS_setsockopt, lst, SOL_SOCKET, SO_ACCEPTCONN, &one,
		  sizeof(one)), -ENOPROTOOPT);
	OK(c, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT(S3(SYS_connect, c, &addr, len), 0);
	OK(fd, S4(SYS_accept4, lst, 0, 0, 0));
	EXPECT(S5(SYS_getsockopt, fd, SOL_SOCKET, SO_ACCEPTCONN, &v, &vlen), 0);
	EXPECT(v, 0);
	OK(tcp, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S2(SYS_listen, tcp, 1), 0);
	EXPECT(S5(SYS_getsockopt, tcp, SOL_SOCKET, SO_ACCEPTCONN, &v, &vlen), 0);
	EXPECT(v, 1);
	return CONF_PASS;
}

/* bind(2) with only the family picks an abstract name; FIONREAD; WAITALL. */
int sock_unix_details(void)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	unsigned int len = sizeof(addr);
	char buf[8];
	int status = 0;
	int n = 0;
	int sv[2];
	long pid;
	long s;

	OK(s, S3(SYS_socket, AF_UNIX, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, s, &addr, 2), 0);
	EXPECT(S3(SYS_getsockname, s, &addr, &len), 0);
	CHECK(len == 8 && addr.sun_path[0] == 0 && addr.sun_path[1] != 0);

	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	EXPECT(S3(SYS_write, sv[0], "abc", 3), 3);
	EXPECT(S3(SYS_ioctl, sv[1], 0x541B, &n), 0);
	EXPECT(n, 3);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		rt_sleep_ms(50);
		rt_exit(S3(SYS_write, sv[0], "defgh", 5) == 5 ? 0 : 2);
	}
	EXPECT(S6(SYS_recvfrom, sv[1], buf, sizeof(buf), MSG_WAITALL, 0, 0), 8);
	CHECK(rt_memeq(buf, "abcdefgh", 8));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * A blocking recvfrom(2) on UDP sleeps until a datagram comes, or as long as
 * SO_RCVTIMEO says; poll(2) does not call an empty socket readable.
 */
int sock_udp_blocking_recv(void)
{
	struct in_addr4 addr = loopback(0);
	struct in_addr4 from;
	unsigned int len = sizeof(addr);
	struct pollfd_
	{
		int fd;
		short events;
		short revents;
	} pfd = { .events = 1 };
	long tv[2] = { 0, 100000 };
	long ts[2] = { 0, 0 };
	int status = 0;
	char buf[8];
	long t0;
	long pid;
	long s;
	long c;

	OK(s, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	/* Port 0: the kernel picks one, and getsockname(2) tells it. */
	EXPECT(S3(SYS_bind, s, &addr, len), 0);
	EXPECT(S3(SYS_getsockname, s, &addr, &len), 0);
	CHECK(len == sizeof(addr) && addr.port != 0);
	pfd.fd = (int)s;
	EXPECT(S5(SYS_ppoll, &pfd, 1, ts, 0, 8), 0);
	EXPECT(S5(SYS_setsockopt, s, SOL_SOCKET, SO_RCVTIMEO, tv, sizeof(tv)), 0);
	t0 = rt_now_ms();
	EXPECT_ERR(S6(SYS_recvfrom, s, buf, sizeof(buf), 0, 0, 0), EAGAIN);
	t0 = rt_now_ms() - t0;
	CHECK(t0 >= 90 && t0 < 2000);
	tv[1] = 0;
	EXPECT(S5(SYS_setsockopt, s, SOL_SOCKET, SO_RCVTIMEO, tv, sizeof(tv)), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		c = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
		rt_sleep_ms(100);
		rt_exit(S6(SYS_sendto, c, "late", 4, 0, &addr, sizeof(addr)) == 4 ?
				0 : 2);
	}
	EXPECT(S6(SYS_recvfrom, s, buf, sizeof(buf), 0, &from, &len), 4);
	CHECK(rt_memeq(buf, "late", 4) && from.addr == loopback(0).addr);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/* sendmsg(2), recvmsg(2) and the names of IPv4 sockets, over loopback. */
static char tcp_bulk_buf[TCP_BULK_WRITE];

static int tcp_bulk_writer(long fd, long left)
{
	long n;

	memset(tcp_bulk_buf, 'b', sizeof(tcp_bulk_buf));
	while (left > 0)
	{
		n = S3(SYS_write, fd, tcp_bulk_buf,
		       left < TCP_BULK_WRITE ? left : TCP_BULK_WRITE);
		if (n <= 0)
			return 2;
		left -= n;
	}
	return S1(SYS_close, fd) == 0 ? 0 : 3;
}

/*
 * One side writes a stream far larger than the receive window in large
 * blocking writes while the other reads it in small ones: as the reader
 * frees the window the writer must go on (a JVM's socket copy stalled with
 * both ends blocked). Every read must come within the wait.
 */
int sock_tcp_bulk_lo(void)
{
	struct in_addr4 addr = loopback(0);
	unsigned int len = sizeof(addr);
	struct pollfd_
	{
		int fd;
		short events;
		short revents;
	} pfd = { .events = 1 };
	static char buf[TCP_BULK_READ];
	long total = 0;
	int status = 0;
	long lst;
	long pid;
	long fd;
	long c;
	long n;

	OK(lst, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, lst, &addr, len), 0);
	EXPECT(S3(SYS_getsockname, lst, &addr, &len), 0);
	EXPECT(S2(SYS_listen, lst, 1), 0);
	OK(c, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S3(SYS_connect, c, &addr, sizeof(addr)), 0);
	OK(fd, S4(SYS_accept4, lst, NULL, NULL, 0));
	OK(pid, rt_fork());
	if (pid == 0)
	{
		S1(SYS_close, c);
		rt_exit(tcp_bulk_writer(fd, TCP_BULK_BYTES));
	}
	EXPECT(S1(SYS_close, fd), 0);
	pfd.fd = (int)c;
	for (;;)
	{
		struct timespec ts = { TCP_BULK_WAIT_S, 0 };

		if (S5(SYS_ppoll, &pfd, 1, &ts, 0, 8) != 1)
		{
			rt_diag("tcp_bulk_stalled_at", total);
			S2(SYS_kill, pid, 9);
			conf_child_status(pid, &status, WAIT_MS);
			CHECK(0);
		}
		n = S3(SYS_read, c, buf, sizeof(buf));
		if (n <= 0)
			break;
		total += n;
	}
	EXPECT(n, 0);
	EXPECT(total, TCP_BULK_BYTES);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(S1(SYS_close, c), 0);
	EXPECT(S1(SYS_close, lst), 0);
	return CONF_PASS;
}

/*
 * Many TCP connections at once (a launcher fetching libraries in
 * parallel): each is accepted, carries its own bytes both ways, and the
 * right one answers.
 */
int sock_tcp_many_lo(void)
{
	static long cl[TCP_MANY_CONNS];
	static long sv[TCP_MANY_CONNS];
	struct in_addr4 addr = loopback(0);
	unsigned int len = sizeof(addr);
	unsigned char b;
	long lst;
	int i;

	OK(lst, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, lst, &addr, len), 0);
	EXPECT(S3(SYS_getsockname, lst, &addr, &len), 0);
	EXPECT(S2(SYS_listen, lst, TCP_MANY_CONNS), 0);
	for (i = 0; i < TCP_MANY_CONNS; i++)
	{
		OK(cl[i], S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
		EXPECT(S3(SYS_connect, cl[i], &addr, sizeof(addr)), 0);
		OK(sv[i], S4(SYS_accept4, lst, NULL, NULL, 0));
	}
	for (i = 0; i < TCP_MANY_CONNS; i++)
	{
		b = (unsigned char)i;
		EXPECT(S3(SYS_write, cl[i], &b, 1), 1);
	}
	for (i = 0; i < TCP_MANY_CONNS; i++)
	{
		EXPECT(S3(SYS_read, sv[i], &b, 1), 1);
		EXPECT(b, (unsigned char)i);
		b = (unsigned char)(255 - i);
		EXPECT(S3(SYS_write, sv[i], &b, 1), 1);
	}
	for (i = 0; i < TCP_MANY_CONNS; i++)
	{
		EXPECT(S3(SYS_read, cl[i], &b, 1), 1);
		EXPECT(b, (unsigned char)(255 - i));
		EXPECT(S1(SYS_close, cl[i]), 0);
		EXPECT(S1(SYS_close, sv[i]), 0);
	}
	EXPECT(S1(SYS_close, lst), 0);
	return CONF_PASS;
}

/* A connection over lo to @lst, bound to @addr: its ends in @c and @s. */
static int tcp_pair(long lst, const struct in_addr4 *addr, long *c, long *s)
{
	OK(*c, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S3(SYS_connect, *c, addr, sizeof(*addr)), 0);
	OK(*s, S4(SYS_accept4, lst, NULL, NULL, 0));
	return CONF_PASS;
}

/* A listener on a free port of lo, which goes to @addr. */
static int tcp_listener(long *lst, struct in_addr4 *addr)
{
	unsigned int len = sizeof(*addr);

	*addr = loopback(0);
	OK(*lst, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, *lst, addr, len), 0);
	EXPECT(S3(SYS_getsockname, *lst, addr, &len), 0);
	EXPECT(S2(SYS_listen, *lst, TCP_TW_CONNS), 0);
	return CONF_PASS;
}

static long mem_free_kb(void)
{
	struct sysinfo si;

	return S1(SYS_sysinfo, &si) == 0 ? (long)(si.freeram * si.mem_unit / 1024) : -1;
}

/*
 * A closed connection stays in TIME_WAIT for a minute, its buffers do not
 * (Linux keeps a tcp_timewait_sock): the memory is back long before that.
 */
int sock_tcp_time_wait_memory(void)
{
	static long cl[TCP_TW_CONNS];
	static long sv[TCP_TW_CONNS];
	struct in_addr4 addr;
	long before;
	long lst;
	int i;

	if (!conf_guest)
		return CONF_TCONF;
	EXPECT(tcp_listener(&lst, &addr), CONF_PASS);
	/* Once first: what the first connection makes stays. */
	EXPECT(tcp_pair(lst, &addr, &cl[0], &sv[0]), CONF_PASS);
	before = mem_free_kb();
	for (i = 1; i < TCP_TW_CONNS; i++)
		EXPECT(tcp_pair(lst, &addr, &cl[i], &sv[i]), CONF_PASS);
	for (i = 0; i < TCP_TW_CONNS; i++)
	{
		EXPECT(S1(SYS_close, cl[i]), 0);
		EXPECT(S1(SYS_close, sv[i]), 0);
	}
	/* The last segments are still on their way. */
	for (i = 0; i < WAIT_MS / 50 && mem_free_kb() < before - TCP_TW_SLACK_KB; i++)
		rt_sleep_ms(50);
	rt_diag("time_wait_kb", before - mem_free_kb());
	CHECK(mem_free_kb() >= before - TCP_TW_SLACK_KB);
	EXPECT(S1(SYS_close, lst), 0);
	return CONF_PASS;
}

/* What came before the FIN is there to read in TIME_WAIT, then the end. */
int sock_tcp_time_wait_unread(void)
{
	struct in_addr4 addr;
	char buf[8];
	long lst, c, s;

	EXPECT(tcp_listener(&lst, &addr), CONF_PASS);
	EXPECT(tcp_pair(lst, &addr, &c, &s), CONF_PASS);
	EXPECT(S2(SYS_shutdown, c, SHUT_WR), 0);
	EXPECT(S3(SYS_read, s, buf, sizeof(buf)), 0);
	EXPECT(S3(SYS_write, s, "late", 4), 4);
	EXPECT(S1(SYS_close, s), 0);
	/* The FIN is in, too. */
	rt_sleep_ms(200);
	EXPECT(S3(SYS_read, c, buf, 2), 2);
	EXPECT(S3(SYS_read, c, buf + 2, sizeof(buf) - 2), 2);
	CHECK(rt_memeq(buf, "late", 4));
	EXPECT(S3(SYS_read, c, buf, sizeof(buf)), 0);
	EXPECT(S1(SYS_close, c), 0);
	EXPECT(S1(SYS_close, lst), 0);
	return CONF_PASS;
}

/*
 * Several clients connect and write at once, before the listener has
 * accepted any; each stream then arrives whole, read one after another.
 */
int sock_tcp_parallel_lo(void)
{
	static char buf[TCP_BULK_READ];
	struct in_addr4 addr = loopback(0);
	unsigned int len = sizeof(addr);
	long pid[TCP_PAR_CONNS];
	long lst, fd, n, total;
	int i, status;

	OK(lst, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, lst, &addr, len), 0);
	EXPECT(S3(SYS_getsockname, lst, &addr, &len), 0);
	EXPECT(S2(SYS_listen, lst, TCP_PAR_CONNS), 0);
	for (i = 0; i < TCP_PAR_CONNS; i++)
	{
		OK(pid[i], rt_fork());
		if (pid[i] == 0)
		{
			long c = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);

			if (c < 0 || S3(SYS_connect, c, &addr, sizeof(addr)) != 0)
				rt_exit(1);
			rt_exit(tcp_bulk_writer(c, TCP_PAR_BYTES));
		}
	}
	rt_sleep_ms(200);
	for (i = 0; i < TCP_PAR_CONNS; i++)
	{
		struct pollfd_
		{
			int fd;
			short events;
			short revents;
		} pfd = { .events = 1 };
		struct timespec wait = { TCP_BULK_WAIT_S, 0 };

		/* A connection the stack reset never reaches the queue. */
		pfd.fd = (int)lst;
		EXPECT(S5(SYS_ppoll, &pfd, 1, &wait, 0, 8), 1);
		OK(fd, S4(SYS_accept4, lst, NULL, NULL, 0));
		pfd.fd = (int)fd;
		total = 0;
		for (;;)
		{
			struct timespec ts = { TCP_BULK_WAIT_S, 0 };

			if (S5(SYS_ppoll, &pfd, 1, &ts, 0, 8) != 1)
				break;
			n = S3(SYS_read, fd, buf, sizeof(buf));
			if (n <= 0)
				break;
			total += n;
		}
		EXPECT(total, TCP_PAR_BYTES);
		EXPECT(S1(SYS_close, fd), 0);
	}
	for (i = 0; i < TCP_PAR_CONNS; i++)
	{
		EXPECT(conf_child_status(pid[i], &status, WAIT_MS), pid[i]);
		EXPECT(status, 0);
	}
	EXPECT(S1(SYS_close, lst), 0);
	return CONF_PASS;
}

/*
 * Read @n streams of @lst's clients, @each bytes apiece, all at once with
 * ppoll(2): how many ms it took, or -1 when one came short.
 */
static long tcp_rate_round(long lst, const struct in_addr4 *addr, int n,
			   long each)
{
	static char buf[TCP_BULK_READ];
	struct pollfd_
	{
		int fd;
		short events;
		short revents;
	} pfd[TCP_RATE_CONNS];
	long pid[TCP_RATE_CONNS], got[TCP_RATE_CONNS];
	long start = rt_now_ms(), left = n, ret;
	int i, status;

	for (i = 0; i < n; i++)
	{
		pid[i] = rt_fork();
		if (pid[i] == 0)
		{
			long c = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);

			if (c < 0 || S3(SYS_connect, c, addr, sizeof(*addr)) != 0)
				rt_exit(1);
			rt_exit(tcp_bulk_writer(c, each));
		}
		pfd[i].fd = (int)S4(SYS_accept4, lst, NULL, NULL, 0);
		pfd[i].events = 1;
		got[i] = 0;
	}
	while (left > 0)
	{
		struct timespec ts = { TCP_BULK_WAIT_S, 0 };

		if (S5(SYS_ppoll, pfd, n, &ts, 0, 8) <= 0)
			break;
		for (i = 0; i < n; i++)
		{
			long r;

			if (pfd[i].fd < 0 || !pfd[i].revents)
				continue;
			r = S3(SYS_read, pfd[i].fd, buf, sizeof(buf));
			if (r > 0)
			{
				got[i] += r;
				continue;
			}
			S1(SYS_close, pfd[i].fd);
			pfd[i].fd = -1;
			left--;
		}
	}
	ret = rt_now_ms() - start;
	for (i = 0; i < n; i++)
	{
		if (pfd[i].fd >= 0)
			S1(SYS_close, pfd[i].fd);
		if (conf_child_status(pid[i], &status, WAIT_MS) != pid[i] ||
		    status != 0 || got[i] != each)
			ret = -1;
	}
	return ret;
}

/*
 * The loopback rate of one TCP stream and of TCP_RATE_CONNS streams that
 * share the same bytes (a server's client threads): every byte arrives;
 * the rates, in KiB/s, are reported.
 */
int sock_tcp_streams_rate_lo(void)
{
	struct in_addr4 addr = loopback(0);
	unsigned int len = sizeof(addr);
	long lst, one, many;

	OK(lst, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, lst, &addr, len), 0);
	EXPECT(S3(SYS_getsockname, lst, &addr, &len), 0);
	EXPECT(S2(SYS_listen, lst, TCP_RATE_CONNS), 0);
	OK(one, tcp_rate_round(lst, &addr, 1, TCP_RATE_BYTES));
	OK(many, tcp_rate_round(lst, &addr, TCP_RATE_CONNS,
				TCP_RATE_BYTES / TCP_RATE_CONNS));
	rt_diag("tcp_lo_1_stream_kib_s=", (TCP_RATE_BYTES >> 10) * 1000 / (one + 1));
	rt_diag("tcp_lo_4_streams_kib_s=", (TCP_RATE_BYTES >> 10) * 1000 / (many + 1));
	EXPECT(S1(SYS_close, lst), 0);
	return CONF_PASS;
}

int sock_inet_names(void)
{
	struct in_addr4 addr = loopback(40131);
	struct in_addr4 got;
	struct in_addr4 from = { 0 };
	unsigned int len;
	char buf[8];
	struct iovec iov = { .iov_base = "hello", .iov_len = 5 };
	struct msghdr msg = { .msg_name = &addr, .msg_namelen = sizeof(addr),
			      .msg_iov = &iov, .msg_iovlen = 1 };
	long lst;
	long fd;
	long s;
	long c;

	OK(s, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	OK(c, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, s, &addr, sizeof(addr)), 0);
	EXPECT(S3(SYS_sendmsg, c, &msg, 0), 5);
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	msg.msg_name = &from;
	msg.msg_namelen = sizeof(from);
	EXPECT(S3(SYS_recvmsg, s, &msg, 0), 5);
	CHECK(msg.msg_namelen == sizeof(from) && from.port != 0 &&
	      from.addr == addr.addr);
	EXPECT(S3(SYS_connect, c, &addr, sizeof(addr)), 0);
	len = sizeof(got);
	EXPECT(S3(SYS_getpeername, c, &got, &len), 0);
	CHECK(got.port == addr.port && got.addr == addr.addr);
	EXPECT(S3(SYS_getpeername, s, &got, &len), -ENOTCONN);

	OK(lst, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, lst, &addr, sizeof(addr)), 0);
	EXPECT(S2(SYS_listen, lst, 1), 0);
	OK(c, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S3(SYS_connect, c, &addr, sizeof(addr)), 0);
	len = sizeof(from);
	OK(fd, S4(SYS_accept4, lst, &from, &len, 0));
	EXPECT(S3(SYS_getsockname, c, &got, &len), 0);
	CHECK(got.port == from.port && got.addr == from.addr && got.port != 0);
	EXPECT(S3(SYS_getpeername, c, &got, &len), 0);
	CHECK(got.port == addr.port && got.addr == addr.addr);
	EXPECT(S3(SYS_write, c, "tcp", 3), 3);
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), 3);
	EXPECT(S1(SYS_close, c), 0);
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), 0);
	return CONF_PASS;
}

static int net_unprivileged(void)
{
	struct in_addr4 low = loopback(80);
	char ifr[40] = "lo";
	long s;

	if (S0(SYS_geteuid) == 0 &&
	    (S1(SYS_setgid, 1000) != 0 || S1(SYS_setuid, 1000) != 0))
		return 2;
	if (S3(SYS_socket, AF_INET, SOCK_RAW, 1) != -EPERM)
		return 3;
	s = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	if (s < 0)
		return 4;
	if (S3(SYS_bind, s, &low, sizeof(low)) != -EACCES)
		return 5;
	/* SIOCSIFMTU and SIOCSIFADDR, for whatever device there is. */
	if (S3(SYS_ioctl, s, 0x8922, ifr) != -EPERM ||
	    S3(SYS_ioctl, s, 0x8916, ifr) != -EPERM)
		return 6;
	return 0;
}

/* Raw sockets, low ports and the interfaces are for the privileged. */
int sock_net_needs_privilege(void)
{
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(net_unprivileged());
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * A socket in flight on a socket that is in flight on the next, and so on:
 * closing the last descriptor takes the whole chain down.
 */
int sock_scm_rights_chain(void)
{
	long prev = -1;
	int sv[2];
	int i;

	for (i = 0; i < 2000; i++)
	{
		EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
		if (prev >= 0)
		{
			EXPECT(send_fds(sv[0], prev, 1, "c", 1), 1);
			EXPECT(S1(SYS_close, prev), 0);
		}
		EXPECT(S1(SYS_close, sv[0]), 0);
		prev = sv[1];
	}
	EXPECT(S1(SYS_close, prev), 0);
	return CONF_PASS;
}

/* writev(2) sends one datagram, readv(2) receives one. */
int sock_dgram_vectored(void)
{
	struct iovec iov[2];
	char a[2];
	char b[6];
	int sv[2];

	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, sv), 0);
	iov[0].iov_base = "abc";
	iov[0].iov_len = 3;
	iov[1].iov_base = "def";
	iov[1].iov_len = 3;
	EXPECT(S3(SYS_writev, sv[0], iov, 2), 6);
	iov[0].iov_base = a;
	iov[0].iov_len = sizeof(a);
	iov[1].iov_base = b;
	iov[1].iov_len = sizeof(b);
	EXPECT(S3(SYS_readv, sv[1], iov, 2), 6);
	CHECK(rt_memeq(a, "ab", 2) && rt_memeq(b, "cdef", 4));
	EXPECT_ERR(S3(SYS_readv, sv[1], iov, 2), EAGAIN);
	return CONF_PASS;
}

/* recvmsg(2) into @buf; the SCM_CREDENTIALS that came with it in @uc. */
static long recv_creds(long fd, char *buf, long len, struct ucred *uc,
		       int *got)
{
	union
	{
		struct cmsghdr h;
		char b[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(16)];
	} ctl;
	struct iovec iov = { buf, (size_t)len };
	struct msghdr m;
	struct cmsghdr *c;
	long n;

	memset(&m, 0, sizeof(m));
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = &ctl;
	m.msg_controllen = sizeof(ctl);
	n = S3(SYS_recvmsg, fd, &m, 0);
	*got = 0;
	for (c = n >= 0 ? CMSG_FIRSTHDR(&m) : 0; c; c = CMSG_NXTHDR(&m, c))
	{
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS)
		{
			memcpy(uc, CMSG_DATA(c), sizeof(*uc));
			*got = 1;
		}
	}
	return n;
}

/*
 * SO_PASSCRED: each receive brings the sender's credentials, and data of
 * two writers never comes in one read (Linux unix_stream_read_generic()).
 */
int sock_passcred(void)
{
	union
	{
		struct cmsghdr h;
		char b[CMSG_SPACE(sizeof(struct ucred))];
	} ctl;
	struct iovec iov = { "c", 1 };
	struct msghdr m;
	struct ucred uc;
	struct ucred mine;
	char buf[8];
	socklen_t vl = sizeof(int);
	long self = S0(SYS_getpid);
	int one = 1;
	int status = 0;
	int got = 0;
	int sv[2];
	int v = -1;
	long pid;

	mine.pid = (int)self;
	mine.uid = (unsigned)S0(SYS_getuid);
	mine.gid = (unsigned)S0(SYS_getgid);
	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	EXPECT(S5(SYS_getsockopt, sv[1], SOL_SOCKET, SO_PASSCRED, &v, &vl), 0);
	CHECK(v == 0);
	EXPECT(S5(SYS_setsockopt, sv[1], SOL_SOCKET, SO_PASSCRED, &one,
		  sizeof(one)), 0);
	EXPECT(S5(SYS_getsockopt, sv[1], SOL_SOCKET, SO_PASSCRED, &v, &vl), 0);
	CHECK(v == 1);
	EXPECT(S3(SYS_write, sv[0], "a", 1), 1);
	pid = rt_fork();
	if (pid == 0)
		rt_exit(S3(SYS_write, sv[0], "b", 1) == 1 ? 0 : 1);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(status == 0);
	EXPECT(recv_creds(sv[1], buf, sizeof(buf), &uc, &got), 1);
	CHECK(got && buf[0] == 'a' && uc.pid == mine.pid);
	CHECK(uc.uid == mine.uid && uc.gid == mine.gid);
	EXPECT(recv_creds(sv[1], buf, sizeof(buf), &uc, &got), 1);
	CHECK(got && buf[0] == 'b' && uc.pid == (int)pid);
	/* Credentials the sender names: its own pass the check. */
	memset(&m, 0, sizeof(m));
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = &ctl;
	m.msg_controllen = sizeof(ctl);
	CMSG_FIRSTHDR(&m)->cmsg_len = CMSG_LEN(sizeof(mine));
	CMSG_FIRSTHDR(&m)->cmsg_level = SOL_SOCKET;
	CMSG_FIRSTHDR(&m)->cmsg_type = SCM_CREDENTIALS;
	memcpy(CMSG_DATA(CMSG_FIRSTHDR(&m)), &mine, sizeof(mine));
	EXPECT(S3(SYS_sendmsg, sv[0], &m, 0), 1);
	EXPECT(recv_creds(sv[1], buf, sizeof(buf), &uc, &got), 1);
	CHECK(got && buf[0] == 'c' && uc.pid == mine.pid);
	(void)S1(SYS_close, sv[0]);
	(void)S1(SYS_close, sv[1]);
	/* A datagram brings them too. */
	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_DGRAM, 0, sv), 0);
	EXPECT(S5(SYS_setsockopt, sv[1], SOL_SOCKET, SO_PASSCRED, &one,
		  sizeof(one)), 0);
	EXPECT(S3(SYS_write, sv[0], "dd", 2), 2);
	EXPECT(recv_creds(sv[1], buf, sizeof(buf), &uc, &got), 2);
	CHECK(got && uc.pid == mine.pid && uc.uid == mine.uid);
	(void)S1(SYS_close, sv[0]);
	(void)S1(SYS_close, sv[1]);
	return CONF_PASS;
}

/*
 * Linux net/unix/af_unix.c unix_dgram_recvmsg(): SO_TIMESTAMP makes
 * setsockopt succeed and recvmsg deliver SCM_TIMESTAMP. systemd-journald
 * exits 1 when that setsockopt returns ENOPROTOOPT. A stream accepts the
 * option and does not stamp.
 */
int sock_timestamp_dgram(void)
{
	union
	{
		struct cmsghdr h;
		char b[CMSG_SPACE(sizeof(struct timeval)) + CMSG_SPACE(16)];
	} ctl;
	struct iovec iov;
	struct msghdr m;
	struct cmsghdr *c;
	struct timeval tv;
	struct timespec before;
	struct timespec after;
	char buf[4];
	socklen_t vl = sizeof(int);
	int one = 1;
	int v = -1;
	int sv[2];
	int stamped = 0;
	long n;

	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_DGRAM, 0, sv), 0);
	EXPECT_ERR(S5(SYS_setsockopt, sv[1], SOL_SOCKET, SO_TIMESTAMP, &one, 1),
		   EINVAL);
	EXPECT(S5(SYS_getsockopt, sv[1], SOL_SOCKET, SO_TIMESTAMP, &v, &vl), 0);
	CHECK(v == 0);
	EXPECT(S5(SYS_setsockopt, sv[1], SOL_SOCKET, SO_TIMESTAMP, &one,
		  sizeof(one)), 0);
	vl = sizeof(int);
	EXPECT(S5(SYS_getsockopt, sv[1], SOL_SOCKET, SO_TIMESTAMP, &v, &vl), 0);
	CHECK(v == 1);
	EXPECT(S2(SYS_clock_gettime, CLOCK_REALTIME, &before), 0);
	EXPECT(S3(SYS_write, sv[0], "ts", 2), 2);
	memset(&m, 0, sizeof(m));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = &ctl;
	m.msg_controllen = sizeof(ctl);
	OK(n, S3(SYS_recvmsg, sv[1], &m, 0));
	EXPECT(n, 2);
	EXPECT(S2(SYS_clock_gettime, CLOCK_REALTIME, &after), 0);
	for (c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
	{
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMP)
		{
			memcpy(&tv, CMSG_DATA(c), sizeof(tv));
			stamped = 1;
		}
	}
	CHECK(stamped);
	CHECK(tv.tv_sec > before.tv_sec ||
	      (tv.tv_sec == before.tv_sec &&
	       tv.tv_usec >= before.tv_nsec / 1000));
	CHECK(tv.tv_sec < after.tv_sec ||
	      (tv.tv_sec == after.tv_sec &&
	       tv.tv_usec <= after.tv_nsec / 1000 + 1));
	(void)S1(SYS_close, sv[0]);
	(void)S1(SYS_close, sv[1]);

	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	EXPECT(S5(SYS_setsockopt, sv[1], SOL_SOCKET, SO_TIMESTAMP, &one,
		  sizeof(one)), 0);
	EXPECT(S3(SYS_write, sv[0], "s", 1), 1);
	memset(&m, 0, sizeof(m));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = &ctl;
	m.msg_controllen = sizeof(ctl);
	OK(n, S3(SYS_recvmsg, sv[1], &m, 0));
	EXPECT(n, 1);
	stamped = 0;
	for (c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
	{
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMP)
			stamped = 1;
	}
	CHECK(!stamped);
	(void)S1(SYS_close, sv[0]);
	(void)S1(SYS_close, sv[1]);
	return CONF_PASS;
}

/* An abstract name of one's choice: bound, reached, freed on close. */
int sock_unix_abstract(void)
{
	static const char name[] = "\0ir0-conformance-abstract";
	struct sockaddr_un a;
	struct sockaddr_un peer;
	socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
				    sizeof(name) - 1);
	socklen_t plen = sizeof(peer);
	long lst;
	long c;
	long s;

	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	memcpy(a.sun_path, name, sizeof(name) - 1);
	OK(lst, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, lst, &a, len), 0);
	EXPECT(S2(SYS_listen, lst, 1), 0);
	OK(c, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT(S3(SYS_connect, c, &a, len), 0);
	OK(s, S3(SYS_accept4, lst, 0, 0));
	EXPECT(S3(SYS_getpeername, c, &peer, &plen), 0);
	CHECK(plen == len && memcmp(peer.sun_path, name, sizeof(name) - 1) == 0);
	OK(s, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT_ERR(S3(SYS_bind, s, &a, len), EADDRINUSE);
	EXPECT(S1(SYS_close, lst), 0);
	EXPECT_ERR(S3(SYS_connect, s, &a, len), ECONNREFUSED);
	(void)S1(SYS_close, s);
	(void)S1(SYS_close, c);
	return CONF_PASS;
}


/*
 * A seqpacket pair keeps its records: whole, cut by a short buffer
 * (MSG_TRUNC), with descriptors; with the peer gone a send is EPIPE without
 * SIGPIPE and a receive is the end, even one that would not wait.
 */
int sock_seqpacket_records(void)
{
	int fds[1];
	char buf[16];
	int count;
	int flags = 0;
	int sv[2];
	int p[2];
	long s;

	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_SEQPACKET, 0, sv), 0);
	EXPECT(S3(SYS_write, sv[0], "abc", 3), 3);
	EXPECT(S3(SYS_write, sv[0], "defgh", 5), 5);
	EXPECT(S3(SYS_read, sv[1], buf, sizeof(buf)), 3);
	EXPECT(S3(SYS_read, sv[1], buf, sizeof(buf)), 5);
	CHECK(rt_memeq(buf, "defgh", 5));
	EXPECT(S3(SYS_write, sv[0], "123456", 6), 6);
	EXPECT(S3(SYS_write, sv[0], "z", 1), 1);
	EXPECT(recv_fds(sv[1], buf, 2, 0, fds, &count, &flags), 2);
	CHECK(flags & MSG_TRUNC);
	EXPECT(S3(SYS_read, sv[1], buf, sizeof(buf)), 1);
	CHECK(buf[0] == 'z');
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	EXPECT(send_fds(sv[0], p[1], 1, "fd", 2), 2);
	flags = 0;
	EXPECT(recv_fds(sv[1], buf, sizeof(buf), 1, fds, &count, &flags), 2);
	EXPECT(count, 1);
	EXPECT(S1(SYS_close, fds[0]), 0);
	EXPECT(S1(SYS_close, p[0]), 0);
	EXPECT(S1(SYS_close, p[1]), 0);
	EXPECT_ERR(S6(SYS_recvfrom, sv[1], buf, 1, MSG_DONTWAIT, 0, 0), EAGAIN);
	sock_signals = 0;
	EXPECT(rt_sigaction(SIGPIPE, on_sock_signal, 0, 0), 0);
	EXPECT(S1(SYS_close, sv[1]), 0);
	EXPECT_ERR(S3(SYS_write, sv[0], "y", 1), EPIPE);
	CHECK(sock_signals == 0);
	EXPECT(rt_sigaction(SIGPIPE, SIG_DFL, 0, 0), 0);
	EXPECT(S6(SYS_recvfrom, sv[0], buf, 1, MSG_DONTWAIT, 0, 0), 0);
	EXPECT(S1(SYS_close, sv[0]), 0);
	OK(s, S3(SYS_socket, AF_UNIX, SOCK_SEQPACKET, 0));
	EXPECT_ERR(S3(SYS_write, s, "y", 1), ENOTCONN);
	EXPECT_ERR(S6(SYS_recvfrom, s, buf, 1, MSG_DONTWAIT, 0, 0), ENOTCONN);
	EXPECT(S1(SYS_close, s), 0);
	return CONF_PASS;
}

/*
 * A seqpacket listener: a stream cannot connect to it (EPROTOTYPE), a
 * seqpacket can, and its records arrive one by one, then the end.
 */
int sock_seqpacket_listen_accept(void)
{
	struct sockaddr_un addr;
	unsigned int len = unix_addr(&addr, "seq");
	char buf[16];
	int status = 0;
	long s;
	long c;
	long pid;

	OK(s, S3(SYS_socket, AF_UNIX, SOCK_SEQPACKET, 0));
	EXPECT(S3(SYS_bind, s, &addr, len), 0);
	EXPECT(S2(SYS_listen, s, 4), 0);
	EXPECT_ERR(S6(SYS_recvfrom, s, buf, 1, MSG_DONTWAIT, 0, 0), ENOTCONN);
	OK(c, S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0));
	EXPECT_ERR(S3(SYS_connect, c, &addr, len), EPROTOTYPE);
	EXPECT(S1(SYS_close, c), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		long fd = S3(SYS_socket, AF_UNIX, SOCK_SEQPACKET, 0);

		if (fd < 0 || S3(SYS_connect, fd, &addr, len) != 0)
			rt_exit(1);
		if (S3(SYS_write, fd, "one", 3) != 3 ||
		    S3(SYS_write, fd, "two!", 4) != 4)
			rt_exit(2);
		rt_exit(0);
	}
	OK(c, S4(SYS_accept4, s, 0, 0, 0));
	EXPECT(S3(SYS_read, c, buf, sizeof(buf)), 3);
	EXPECT(S3(SYS_read, c, buf, sizeof(buf)), 4);
	CHECK(rt_memeq(buf, "two!", 4));
	EXPECT(S3(SYS_read, c, buf, sizeof(buf)), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(S1(SYS_close, c), 0);
	EXPECT(S1(SYS_close, s), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "seq", 0), 0);
	return CONF_PASS;
}

/* The reader of @fd sees the end within @ms: its last writer is closed. */
static int pipe_ends_within(int fd, long ms)
{
	struct
	{
		int fd;
		short events;
		short revents;
	} pfd = { .fd = fd, .events = 1 /* POLLIN */ };
	long ts[2] = { ms / 1000, ms % 1000 * 1000000 };
	char c;

	if (S5(SYS_ppoll, &pfd, 1, ts, 0, 8) != 1)
		return 0;
	return S3(SYS_read, fd, &c, 1) == 0;
}

/*
 * Sockets that only descriptors in flight reach are freed (Linux unix
 * garbage collection, run when a socket is released), and what was queued
 * in them is closed: a pipe's writer queued in a socket that holds itself.
 * A cycle still named by a descriptor stays, and gives its descriptors back.
 */
int sock_unix_gc_cycles(void)
{
	int fds[1];
	char buf[8];
	int count;
	int flags;
	int sv[2];
	int p[2];
	long keep;

	EXPECT(S2(SYS_pipe2, p, O_CLOEXEC), 0);
	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	EXPECT(send_fds(sv[1], p[1], 1, "w", 1), 1);
	EXPECT(send_fds(sv[1], sv[0], 1, "s", 1), 1);
	EXPECT(S1(SYS_close, p[1]), 0);
	EXPECT(S1(SYS_close, sv[0]), 0);
	EXPECT(S1(SYS_close, sv[1]), 0);
	CHECK(pipe_ends_within(p[0], WAIT_MS));
	EXPECT(S1(SYS_close, p[0]), 0);

	/* The same cycle in datagrams, between two sockets. */
	EXPECT(S2(SYS_pipe2, p, O_CLOEXEC), 0);
	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_DGRAM, 0, sv), 0);
	EXPECT(send_fds(sv[0], p[1], 1, "w", 1), 1);
	EXPECT(send_fds(sv[0], sv[0], 1, "a", 1), 1);
	EXPECT(send_fds(sv[1], sv[1], 1, "b", 1), 1);
	EXPECT(S1(SYS_close, p[1]), 0);
	EXPECT(S1(SYS_close, sv[0]), 0);
	EXPECT(S1(SYS_close, sv[1]), 0);
	/* Both in flight, no close released one: the next release collects. */
	OK(keep, S3(SYS_socket, AF_UNIX, SOCK_DGRAM, 0));
	EXPECT(S1(SYS_close, keep), 0);
	CHECK(pipe_ends_within(p[0], WAIT_MS));
	EXPECT(S1(SYS_close, p[0]), 0);

	/* Named by a descriptor: nothing goes. */
	EXPECT(S2(SYS_pipe2, p, O_CLOEXEC), 0);
	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	OK(keep, S1(SYS_dup, sv[0]));
	EXPECT(send_fds(sv[1], p[1], 1, "w", 1), 1);
	EXPECT(send_fds(sv[1], sv[0], 1, "s", 1), 1);
	EXPECT(S1(SYS_close, p[1]), 0);
	EXPECT(S1(SYS_close, sv[0]), 0);
	EXPECT(S1(SYS_close, sv[1]), 0);
	CHECK(!pipe_ends_within(p[0], 200));
	flags = 0;
	EXPECT(recv_fds((int)keep, buf, 1, 1, fds, &count, &flags), 1);
	EXPECT(count, 1);
	EXPECT(S3(SYS_write, fds[0], "x", 1), 1);
	EXPECT(S3(SYS_read, p[0], buf, 1), 1);
	CHECK(buf[0] == 'x');
	EXPECT(S1(SYS_close, fds[0]), 0);
	EXPECT(S1(SYS_close, keep), 0);
	CHECK(pipe_ends_within(p[0], WAIT_MS));
	EXPECT(S1(SYS_close, p[0]), 0);
	return CONF_PASS;
}

/* rtnetlink, as getifaddrs(3) talks to it: a dump request, then datagrams to NLMSG_DONE. */
#define NL_ROUTE	0
#define NL_KOBJECT_UEVENT	15
#define NL_DONE		3
#define NL_ERROR	2
#define NL_F_REQ_DUMP	0x301
#define RTM_NEWLINK_	16
#define RTM_GETLINK_	18
#define RTM_NEWADDR_	20
#define RTM_GETADDR_	22
#define IFLA_IFNAME_	3
#define IFA_LOCAL_	2
#define RTM_DELADDR_	21
#define RTM_NEWROUTE_	24
#define RTM_DELROUTE_	25
#define RTM_GETROUTE_	26
#define NL_F_ACK_NEW	0x605		/* REQUEST|ACK|EXCL|CREATE */
#define NL_F_ACK	0x5
#define RTA_DST_	1
#define RTA_OIF_	4
#define RTMGRP_IFADDR_ROUTE	0x50	/* RTMGRP_IPV4_IFADDR | RTMGRP_IPV4_ROUTE */

struct nl_req
{
	uint32_t len;
	uint16_t type;
	uint16_t flags;
	uint32_t seq;
	uint32_t pid;
	uint8_t family;
	uint8_t pad[3];
};

/*
 * Run one dump of @type; for each answer of @want, call @see on its
 * payload. Returns how many it saw, or -1 when the dump did not end well.
 */
static long nl_dump(long fd, uint16_t type, uint16_t want, uint32_t seq,
		    void (*see)(const uint8_t *p, uint32_t len, long *state), long *state)
{
	static uint8_t buf[8192];
	struct nl_req req = { sizeof(req), type, NL_F_REQ_DUMP, seq, 0, 0, { 0 } };
	long seen = 0;

	if (S6(SYS_sendto, fd, &req, sizeof(req), 0, 0, 0) != (long)sizeof(req))
		return -1;
	for (;;)
	{
		long n = S6(SYS_recvfrom, fd, buf, sizeof(buf), 0, 0, 0);
		long off = 0;

		if (n <= 0)
			return -1;
		while (off + 16 <= n)
		{
			uint32_t len = *(uint32_t *)(buf + off);
			uint16_t t = *(uint16_t *)(buf + off + 4);

			if (len < 16 || off + len > (uint32_t)n || *(uint32_t *)(buf + off + 8) != seq)
				return -1;
			if (t == NL_DONE)
				return seen;
			if (t == NL_ERROR)
				return -1;
			if (t == want)
			{
				see(buf + off + 16, len - 16, state);
				seen++;
			}
			off += (len + 3) & ~3u;
		}
	}
}

/* An attribute @type of the payload after @hdr bytes of fixed header. */
static const uint8_t *nl_attr(const uint8_t *p, uint32_t len, uint32_t hdr, uint16_t type)
{
	uint32_t off = hdr;

	while (off + 4 <= len)
	{
		uint16_t alen = *(const uint16_t *)(p + off);

		if (alen < 4 || off + alen > len)
			return 0;
		if (*(const uint16_t *)(p + off + 2) == type)
			return p + off + 4;
		off += (alen + 3u) & ~3u;
	}
	return 0;
}

/* lo: ifindex 1, LOOPBACK and UP. */
static void see_link(const uint8_t *p, uint32_t len, long *state)
{
	const char *name = (const char *)nl_attr(p, len, 16, IFLA_IFNAME_);
	int32_t index = *(const int32_t *)(p + 4);
	uint32_t flags = *(const uint32_t *)(p + 8);

	if (name && rt_streq(name, "lo") && index == 1 && (flags & 0x9) == 0x9)
		*state |= 1;
}

/* 127.0.0.1/8 on ifindex 1. */
static void see_addr(const uint8_t *p, uint32_t len, long *state)
{
	const uint8_t *local = nl_attr(p, len, 8, IFA_LOCAL_);

	if (p[0] == AF_INET && p[1] == 8 && *(const uint32_t *)(p + 4) == 1 && local &&
	    local[0] == 127 && local[1] == 0 && local[2] == 0 && local[3] == 1)
		*state |= 2;
}

/*
 * NETLINK_ROUTE answers the two dumps getifaddrs(3) makes: lo is the first
 * interface, up, with 127.0.0.1/8; an unknown request gets NLMSG_ERROR.
 */
int sock_rtnetlink_dumps(void)
{
	struct nl_req bad = { sizeof(bad), 999, 0x5, 9, 0, 0, { 0 } };
	uint8_t buf[64];
	long state = 0;
	long fd;

	OK(fd, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE));
	CHECK(nl_dump(fd, RTM_GETLINK_, RTM_NEWLINK_, 1, see_link, &state) >= 1);
	CHECK(nl_dump(fd, RTM_GETADDR_, RTM_NEWADDR_, 2, see_addr, &state) >= 1);
	EXPECT(state, 3);
	EXPECT(S6(SYS_sendto, fd, &bad, sizeof(bad), 0, 0, 0), (long)sizeof(bad));
	EXPECT(S6(SYS_recvfrom, fd, buf, sizeof(buf), 0, 0, 0), 36);
	EXPECT(*(uint16_t *)(buf + 4), NL_ERROR);
	EXPECT(*(int32_t *)(buf + 16), -EOPNOTSUPP);
	EXPECT_ERR(S3(SYS_socket, AF_NETLINK, SOCK_RAW, 99), EPROTONOSUPPORT);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

#define NL_GENERIC	16
#define SOL_NETLINK_	270
#define NL_ADD_MEMBERSHIP	1
#define NL_DROP_MEMBERSHIP	2
#define NL_BROADCAST_ERROR	4
#define NL_NO_ENOBUFS	5

struct sockaddr_nl_
{
	uint16_t family;
	uint16_t pad;
	uint32_t pid;
	uint32_t groups;
};

/*
 * A NETLINK_ROUTE socket joins multicast groups by bind(2) (the first 32)
 * and NETLINK_ADD_MEMBERSHIP (any), as dhcpcd's and ip monitor's do; any
 * user may listen to rtnetlink. getsockname(2) reports the first 32.
 */
int sock_netlink_groups(void)
{
	struct sockaddr_nl_ a = { AF_NETLINK, 0, 0, 0x555 };
	unsigned int alen = sizeof(a);
	long state = 0;
	int v = 1;
	long fd;
	long pid;
	int status;

	OK(fd, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE));
	EXPECT(S3(SYS_bind, fd, &a, sizeof(a)), 0);
	a.groups = 0;
	EXPECT(S3(SYS_getsockname, fd, &a, &alen), 0);
	EXPECT(a.groups, 0x555);
	CHECK(a.pid != 0);
	v = 33;
	EXPECT(S5(SYS_setsockopt, fd, SOL_NETLINK_, NL_ADD_MEMBERSHIP, &v, sizeof(v)), 0);
	EXPECT(S5(SYS_setsockopt, fd, SOL_NETLINK_, NL_DROP_MEMBERSHIP, &v, sizeof(v)), 0);
	v = 1;
	EXPECT(S5(SYS_setsockopt, fd, SOL_NETLINK_, NL_DROP_MEMBERSHIP, &v, sizeof(v)), 0);
	alen = sizeof(a);
	EXPECT(S3(SYS_getsockname, fd, &a, &alen), 0);
	EXPECT(a.groups, 0x554);
	v = 0;
	EXPECT_ERR(S5(SYS_setsockopt, fd, SOL_NETLINK_, NL_ADD_MEMBERSHIP, &v, sizeof(v)),
		   EINVAL);
	v = 1;
	EXPECT(S5(SYS_setsockopt, fd, SOL_NETLINK_, NL_BROADCAST_ERROR, &v, sizeof(v)), 0);
	EXPECT(S5(SYS_setsockopt, fd, SOL_NETLINK_, NL_NO_ENOBUFS, &v, sizeof(v)), 0);
	/* A socket in groups still answers requests. */
	CHECK(nl_dump(fd, RTM_GETLINK_, RTM_NEWLINK_, 1, see_link, &state) >= 1);
	EXPECT(S1(SYS_close, fd), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		struct sockaddr_nl_ b = { AF_NETLINK, 0, 0, 0x10 };
		long s;

		if (S3(SYS_setresuid, 65534, 65534, 65534) != 0)
			S1(SYS_exit, 2);
		s = S3(SYS_socket, AF_NETLINK, SOCK_RAW, NL_ROUTE);
		S1(SYS_exit, s >= 0 && S3(SYS_bind, s, &b, sizeof(b)) == 0 ? 0 : 1);
	}
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}

/* A NETLINK_KOBJECT_UEVENT socket bound to a port id of its own: its id. */
static long nl_uevent_socket(int flags, uint32_t *portid)
{
	struct sockaddr_nl_ a = { AF_NETLINK, 0, 0, 0 };
	unsigned int alen = sizeof(a);
	long fd = S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | flags, NL_KOBJECT_UEVENT);

	if (fd < 0 || S3(SYS_bind, fd, &a, sizeof(a)) != 0 ||
	    S3(SYS_getsockname, fd, &a, &alen) != 0)
		return -1;
	*portid = a.pid;
	return fd;
}

/*
 * Netlink between sockets (Linux netlink_unicast()), as udevd's manager
 * hands devices to its workers: a datagram to a port id reaches the socket
 * bound to it, from the sender's port id; no such socket is ECONNREFUSED;
 * a full queue is EAGAIN for a sender that does not wait, while one that
 * waits sleeps until the receiver takes a datagram; a blocked receiver
 * wakes for it.
 */
int sock_netlink_unicast(void)
{
	static char big[4096];
	struct sockaddr_nl_ to = { AF_NETLINK, 0, 0, 0 };
	struct sockaddr_nl_ from;
	unsigned int flen = sizeof(from);
	long tv[2] = { 5, 0 };
	uint32_t pa, pb, pc, pd;
	char buf[16];
	long a, b, c, d;
	long pid;
	long n;
	long t0;
	int status;
	int sent;

	OK(a, nl_uevent_socket(SOCK_NONBLOCK, &pa));
	OK(b, nl_uevent_socket(SOCK_NONBLOCK, &pb));
	CHECK(pa != pb);
	to.pid = pb;
	EXPECT(S6(SYS_sendto, a, "hello", 5, 0, &to, sizeof(to)), 5);
	EXPECT(S6(SYS_recvfrom, b, buf, sizeof(buf), 0, &from, &flen), 5);
	CHECK(rt_memeq(buf, "hello", 5));
	CHECK(flen == sizeof(from) && from.family == AF_NETLINK);
	EXPECT(from.pid, pa);
	EXPECT(from.groups, 0);
	EXPECT_ERR(S6(SYS_recvfrom, b, buf, sizeof(buf), 0, 0, 0), EAGAIN);
	/* Nobody at that port. */
	to.pid = 0x7ffffff0u;
	EXPECT_ERR(S6(SYS_sendto, a, "x", 1, 0, &to, sizeof(to)), ECONNREFUSED);

	/* Fill b: EAGAIN, and one taken makes room for one. */
	to.pid = pb;
	for (sent = 0; sent < 4096; sent++)
	{
		n = S6(SYS_sendto, a, big, sizeof(big), 0, &to, sizeof(to));
		if (n != (long)sizeof(big))
			break;
	}
	EXPECT(n, -EAGAIN);
	CHECK(sent > 1);
	EXPECT(S6(SYS_recvfrom, b, big, sizeof(big), 0, 0, 0), (long)sizeof(big));
	EXPECT(S6(SYS_sendto, a, big, sizeof(big), 0, &to, sizeof(to)), (long)sizeof(big));
	EXPECT_ERR(S6(SYS_sendto, a, big, sizeof(big), 0, &to, sizeof(to)), EAGAIN);

	/* A sender that waits sleeps until the receiver takes one. */
	OK(d, nl_uevent_socket(0, &pd));
	EXPECT(S5(SYS_setsockopt, d, SOL_SOCKET, SO_SNDTIMEO, tv, sizeof(tv)), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		rt_sleep_ms(100);
		S1(SYS_exit, S6(SYS_recvfrom, b, big, sizeof(big), 0, 0, 0) == (long)sizeof(big) ?
			     0 : 1);
	}
	t0 = rt_now_ms();
	EXPECT(S6(SYS_sendto, d, big, sizeof(big), 0, &to, sizeof(to)), (long)sizeof(big));
	CHECK(rt_now_ms() - t0 >= 50);
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(RT_EXITCODE(status), 0);

	/* A receiver blocked in recvfrom(2) wakes for a datagram. */
	OK(c, nl_uevent_socket(0, &pc));
	EXPECT(S5(SYS_setsockopt, c, SOL_SOCKET, SO_RCVTIMEO, tv, sizeof(tv)), 0);
	OK(pid, rt_fork());
	if (pid == 0)
		S1(SYS_exit, S6(SYS_recvfrom, c, buf, sizeof(buf), 0, 0, 0) == 3 ? 0 : 1);
	rt_sleep_ms(100);
	to.pid = pc;
	t0 = rt_now_ms();
	EXPECT(S6(SYS_sendto, a, "abc", 3, 0, &to, sizeof(to)), 3);
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(RT_EXITCODE(status), 0);
	CHECK(rt_now_ms() - t0 < 2000);

	/* Its port is free once the socket is closed. */
	EXPECT(S1(SYS_close, c), 0);
	EXPECT_ERR(S6(SYS_sendto, a, "x", 1, 0, &to, sizeof(to)), ECONNREFUSED);
	EXPECT(S1(SYS_close, d), 0);
	EXPECT(S1(SYS_close, b), 0);
	EXPECT(S1(SYS_close, a), 0);
	return CONF_PASS;
}

struct genl_req
{
	uint32_t len;
	uint16_t type;
	uint16_t flags;
	uint32_t seq;
	uint32_t pid;
	uint8_t cmd;
	uint8_t version;
	uint16_t reserved;
	uint16_t alen;
	uint16_t atype;
	char name[12];
};

/* Ask the controller for family @name: the answer's length, or -1. */
static long genl_getfamily(long fd, const char *name, uint16_t flags, uint8_t *buf,
			   size_t cap)
{
	struct genl_req req = { 0, 0x10, flags, 7, 0, 3, 1, 0, 0, 2, { 0 } };
	size_t n = rt_strlen(name) + 1;

	__builtin_memcpy(req.name, name, n);
	req.alen = (uint16_t)(4 + n);
	req.len = (uint32_t)(20 + ((req.alen + 3u) & ~3u));
	if (S6(SYS_sendto, fd, &req, req.len, 0, 0, 0) != (long)req.len)
		return -1;
	return S6(SYS_recvfrom, fd, buf, cap, 0, 0, 0);
}

/*
 * NETLINK_GENERIC: the controller, nlctrl (family 0x10), describes itself
 * when asked by name or in a dump; a family IR0 does not have, as nl80211
 * without wireless, answers ENOENT (Linux ctrl_getfamily()).
 */
int sock_genetlink_ctrl(void)
{
	static uint8_t buf[4096];
	const uint8_t *id;
	const char *name;
	long fd, n, off;

	OK(fd, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_GENERIC));
	OK(n, genl_getfamily(fd, "nlctrl", 0x5, buf, sizeof(buf)));
	CHECK(n >= 20);
	EXPECT(*(uint16_t *)(buf + 4), 0x10);
	EXPECT(buf[16], 1);
	id = nl_attr(buf + 16, (uint32_t)n - 16, 4, 1);
	name = (const char *)nl_attr(buf + 16, (uint32_t)n - 16, 4, 2);
	CHECK(id && *(const uint16_t *)id == 0x10);
	CHECK(name && rt_streq(name, "nlctrl"));
	/* NLM_F_ACK: the answer, then the ack. */
	OK(n, S6(SYS_recvfrom, fd, buf, sizeof(buf), 0, 0, 0));
	EXPECT(*(uint16_t *)(buf + 4), NL_ERROR);
	EXPECT(*(int32_t *)(buf + 16), 0);
	OK(n, genl_getfamily(fd, "nl80211", 0x1, buf, sizeof(buf)));
	EXPECT(*(uint16_t *)(buf + 4), NL_ERROR);
	EXPECT(*(int32_t *)(buf + 16), -ENOENT);
	OK(n, genl_getfamily(fd, "", NL_F_REQ_DUMP, buf, sizeof(buf)));
	EXPECT(*(uint16_t *)(buf + 4), 0x10);
	EXPECT(*(uint16_t *)(buf + 6) & 0x2, 0x2);
	/* The dump ends with NLMSG_DONE, in the same datagram or the next. */
	off = (*(uint32_t *)buf + 3u) & ~3u;
	if (off >= n)
	{
		OK(n, S6(SYS_recvfrom, fd, buf, sizeof(buf), 0, 0, 0));
		off = 0;
	}
	EXPECT(*(uint16_t *)(buf + off + 4), NL_DONE);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

#define PF_PACKET_	17
#define ETH_P_ALL_	0x0003
#define ETH_P_TEST	0x88b5		/* IEEE local experimental */
#define SO_ATTACH_FILTER_	26
#define SO_DETACH_FILTER_	27
#define SO_LOCK_FILTER_	44

struct sockaddr_ll_
{
	uint16_t family;
	uint16_t protocol;
	int32_t ifindex;
	uint16_t hatype;
	uint8_t pkttype;
	uint8_t halen;
	uint8_t addr[8];
};

struct sock_filter_
{
	uint16_t code;
	uint8_t jt;
	uint8_t jf;
	uint32_t k;
};

struct sock_fprog_
{
	uint16_t len;
	struct sock_filter_ *filter;
};

static uint16_t be16(uint16_t v)
{
	return (uint16_t)(v << 8 | v >> 8);
}

/* A packet socket of @type hearing @proto on lo (ifindex 1). */
static long packet_on_lo(int type, uint16_t proto)
{
	struct sockaddr_ll_ a = { PF_PACKET_, be16(proto), 1, 0, 0, 0, { 0 } };
	long fd = S3(SYS_socket, PF_PACKET_, type | SOCK_NONBLOCK, be16(proto));

	if (fd >= 0 && S3(SYS_bind, fd, &a, sizeof(a)) != 0)
	{
		S1(SYS_close, fd);
		return -1;
	}
	return fd;
}

/* Send one ETH_P_TEST frame carrying @tag on lo from @fd. */
static long packet_send_test(long fd, uint8_t tag)
{
	struct sockaddr_ll_ to = { PF_PACKET_, be16(ETH_P_TEST), 1, 0, 0, 6, { 0 } };
	uint8_t frame[60] = { 0 };

	frame[12] = ETH_P_TEST >> 8;
	frame[13] = ETH_P_TEST & 0xff;
	frame[14] = tag;
	return S6(SYS_sendto, fd, frame, sizeof(frame), 0, &to, sizeof(to));
}

/*
 * AF_PACKET (Linux af_packet.c), over lo: a SOCK_RAW socket sends a whole
 * frame, a SOCK_DGRAM one bound to its EtherType gets what follows the
 * link header with a sockaddr_ll naming lo, an ETH_P_ALL one hears it too;
 * getsockname(2) reports the binding, and opening one needs CAP_NET_RAW.
 */
int sock_packet_lo(void)
{
	struct sockaddr_ll_ from;
	unsigned int alen = sizeof(from);
	uint8_t buf[128];
	long raw, dgram, all, n, pid;
	int status;

	OK(raw, packet_on_lo(SOCK_RAW, ETH_P_TEST));
	OK(dgram, packet_on_lo(SOCK_DGRAM, ETH_P_TEST));
	OK(all, packet_on_lo(SOCK_RAW, ETH_P_ALL_));
	EXPECT(S3(SYS_getsockname, dgram, &from, &alen), 0);
	EXPECT(from.family, PF_PACKET_);
	EXPECT(from.ifindex, 1);
	EXPECT(from.protocol, be16(ETH_P_TEST));
	EXPECT(packet_send_test(raw, 0x5a), 60);
	rt_sleep_ms(50);
	alen = sizeof(from);
	OK(n, S6(SYS_recvfrom, dgram, buf, sizeof(buf), 0, &from, &alen));
	EXPECT(n, 46);
	EXPECT(buf[0], 0x5a);
	EXPECT(alen, 18);
	EXPECT(from.family, PF_PACKET_);
	EXPECT(from.ifindex, 1);
	EXPECT(from.protocol, be16(ETH_P_TEST));
	EXPECT(from.halen, 6);
	/* The sender does not hear its own frame back as outgoing. */
	OK(n, S6(SYS_recvfrom, raw, buf, sizeof(buf), 0, 0, 0));
	EXPECT(n, 60);
	EXPECT(buf[14], 0x5a);
	EXPECT_ERR(S6(SYS_recvfrom, raw, buf, sizeof(buf), 0, 0, 0), EAGAIN);
	/* ETH_P_ALL: the frame leaving lo, then arriving. */
	alen = sizeof(from);
	OK(n, S6(SYS_recvfrom, all, buf, sizeof(buf), 0, &from, &alen));
	EXPECT(n, 60);
	EXPECT(from.pkttype, 4);
	OK(n, S6(SYS_recvfrom, all, buf, sizeof(buf), 0, &from, &alen));
	EXPECT(from.pkttype, 0);
	EXPECT_ERR(S6(SYS_sendto, raw, buf, 10, 0, 0, 0), EINVAL);
	EXPECT(S1(SYS_close, raw), 0);
	EXPECT(S1(SYS_close, dgram), 0);
	EXPECT(S1(SYS_close, all), 0);
	EXPECT_ERR(S3(SYS_socket, PF_PACKET_, SOCK_STREAM, 0), ESOCKTNOSUPPORT);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresuid, 65534, 65534, 65534) != 0)
			S1(SYS_exit, 2);
		S1(SYS_exit, S3(SYS_socket, PF_PACKET_, SOCK_RAW, 0) == -EPERM ? 0 : 1);
	}
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}

/*
 * SO_ATTACH_FILTER on a packet socket (Linux sk_attach_filter()): the
 * classic BPF program decides how much of each frame the socket keeps;
 * bpf_check_classic() refuses a jump past the end and a read of scratch
 * memory never written; SO_LOCK_FILTER freezes it.
 */
int sock_packet_filter(void)
{
	/* Keep 15 bytes of an ETH_P_TEST frame whose tag is 0x11. */
	struct sock_filter_ tag11[] = {
		{ 0x28, 0, 0, 12 },		/* ldh [12] */
		{ 0x15, 0, 3, ETH_P_TEST },	/* jeq #ETH_P_TEST, 0, drop */
		{ 0x30, 0, 0, 14 },		/* ldb [14] */
		{ 0x15, 0, 1, 0x11 },		/* jeq #0x11, 0, drop */
		{ 0x06, 0, 0, 15 },		/* ret #15 */
		{ 0x06, 0, 0, 0 },		/* drop: ret #0 */
	};
	struct sock_filter_ past_end[] = { { 0x05, 0, 0, 5 }, { 0x06, 0, 0, 0 } };
	struct sock_filter_ unwritten[] = { { 0x60, 0, 0, 3 }, { 0x16, 0, 0, 0 } };
	struct sock_fprog_ prog = { 6, tag11 };
	uint8_t buf[128];
	long tx, rx, n;
	int on = 1;

	OK(tx, packet_on_lo(SOCK_RAW, ETH_P_TEST));
	OK(rx, packet_on_lo(SOCK_RAW, ETH_P_TEST));
	EXPECT_ERR(S5(SYS_setsockopt, rx, SOL_SOCKET, SO_DETACH_FILTER_, &on, sizeof(on)), ENOENT);
	EXPECT(S5(SYS_setsockopt, rx, SOL_SOCKET, SO_ATTACH_FILTER_, &prog, sizeof(prog)), 0);
	EXPECT(packet_send_test(tx, 0x22), 60);
	EXPECT(packet_send_test(tx, 0x11), 60);
	rt_sleep_ms(50);
	OK(n, S6(SYS_recvfrom, rx, buf, sizeof(buf), 0, 0, 0));
	EXPECT(n, 15);
	EXPECT(buf[14], 0x11);
	EXPECT_ERR(S6(SYS_recvfrom, rx, buf, sizeof(buf), 0, 0, 0), EAGAIN);
	prog.len = 2;
	prog.filter = past_end;
	EXPECT_ERR(S5(SYS_setsockopt, rx, SOL_SOCKET, SO_ATTACH_FILTER_, &prog, sizeof(prog)), EINVAL);
	prog.filter = unwritten;
	EXPECT_ERR(S5(SYS_setsockopt, rx, SOL_SOCKET, SO_ATTACH_FILTER_, &prog, sizeof(prog)), EINVAL);
	prog.filter = (struct sock_filter_ *)8;
	EXPECT_ERR(S5(SYS_setsockopt, rx, SOL_SOCKET, SO_ATTACH_FILTER_, &prog, sizeof(prog)), EFAULT);
	EXPECT(S5(SYS_setsockopt, rx, SOL_SOCKET, SO_LOCK_FILTER_, &on, sizeof(on)), 0);
	EXPECT_ERR(S5(SYS_setsockopt, rx, SOL_SOCKET, SO_DETACH_FILTER_, &on, sizeof(on)), EPERM);
	EXPECT(S1(SYS_close, tx), 0);
	EXPECT(S1(SYS_close, rx), 0);
	return CONF_PASS;
}

/* setsockopt(2) of the program of @len instructions at @insns, by @fd. */
static long attach_filter(long fd, struct sock_filter_ *insns, uint16_t len)
{
	struct sock_fprog_ prog = { len, insns };

	return S5(SYS_setsockopt, fd, SOL_SOCKET, SO_ATTACH_FILTER_, &prog,
		  sizeof(prog));
}

/*
 * What bpf_check_classic() refuses besides jumps and scratch memory, and a
 * shift by X, of which the low 5 bits count.
 */
int sock_filter_checks(void)
{
	struct sock_filter_ ret_x[] = { { 0x0e, 0, 0, 0 } };
	struct sock_filter_ lsh_32[] = { { 0x64, 0, 0, 32 }, { 0x06, 0, 0, 0 } };
	struct sock_filter_ rsh_32[] = { { 0x74, 0, 0, 32 }, { 0x06, 0, 0, 0 } };
	struct sock_filter_ lsh_31[] = { { 0x64, 0, 0, 31 }, { 0x06, 0, 0, 0 } };
	struct sock_filter_ anc_none[] = {
		{ 0x20, 0, 0, 0xfffff000U + 64 }, { 0x06, 0, 0, 0 },
	};
	struct sock_filter_ anc_cpu[] = {
		{ 0x20, 0, 0, 0xfffff000U + 36 }, { 0x06, 0, 0, 0 },
	};
	struct sock_filter_ ja_last[] = { { 0x05, 0, 0, 0 }, { 0x06, 0, 0, 0 } };
	struct sock_filter_ ja_out[] = { { 0x05, 0, 0, 1 }, { 0x06, 0, 0, 0 } };
	struct sock_filter_ ja_back[] = {
		{ 0x05, 0, 0, 0xffffffffU }, { 0x06, 0, 0, 0 },
	};
	struct sock_filter_ ja_back_2[] = {
		{ 0x00, 0, 0, 0 }, { 0x05, 0, 0, 0xfffffffeU }, { 0x06, 0, 0, 0 },
	};
	struct sock_filter_ lsh_x[] = {
		{ 0x00, 0, 0, 5 },		/* ld #5 */
		{ 0x01, 0, 0, 33 },		/* ldx #33 */
		{ 0x6c, 0, 0, 0 },		/* lsh x */
		{ 0x16, 0, 0, 0 },		/* ret a: 10 */
	};
	uint8_t buf[128];
	long tx;
	long rx;

	OK(tx, packet_on_lo(SOCK_RAW, ETH_P_TEST));
	OK(rx, packet_on_lo(SOCK_RAW, ETH_P_TEST));
	EXPECT_ERR(attach_filter(rx, ret_x, 1), EINVAL);
	EXPECT_ERR(attach_filter(rx, lsh_32, 2), EINVAL);
	EXPECT_ERR(attach_filter(rx, rsh_32, 2), EINVAL);
	EXPECT(attach_filter(rx, lsh_31, 2), 0);
	EXPECT_ERR(attach_filter(rx, anc_none, 2), EINVAL);
	EXPECT(attach_filter(rx, anc_cpu, 2), 0);
	/* Jumps go forward, and end inside: none wraps to go back. */
	EXPECT(attach_filter(rx, ja_last, 2), 0);
	EXPECT_ERR(attach_filter(rx, ja_out, 2), EINVAL);
	EXPECT_ERR(attach_filter(rx, ja_back, 2), EINVAL);
	EXPECT_ERR(attach_filter(rx, ja_back_2, 3), EINVAL);
	EXPECT(attach_filter(rx, lsh_x, 4), 0);
	EXPECT(packet_send_test(tx, 1), 60);
	rt_sleep_ms(50);
	EXPECT(S6(SYS_recvfrom, rx, buf, sizeof(buf), 0, 0, 0), 10);
	EXPECT(S1(SYS_close, tx), 0);
	EXPECT(S1(SYS_close, rx), 0);
	return CONF_PASS;
}

#define SIOCGIFNAME_	0x8910
#define SIOCGIFFLAGS_	0x8913
#define SIOCSIFFLAGS_	0x8914
#define SIOCGIFHWADDR_	0x8927
#define IFF_UP_		0x1
#define ETH_P_ARP_	0x0806
#define ARP_LEN		42
#define NIC_MAX_INDEX	16
#define NIC_WAIT_MS	5000

/* struct ifreq: the name, then the union's members used here. */
struct ifreq_
{
	char name[16];
	union
	{
		int32_t index;
		int16_t flags;
		uint8_t hwaddr[24];	/* struct sockaddr: the MAC at 2 */
	} u;
};

/* How many Ethernet functions (class 0x020000) the PCI bus has. */
static long pci_nics(void)
{
	static char ents[4096];
	char path[128];
	char class[16];
	long dir = S4(SYS_openat, AT_FDCWD, "/sys/bus/pci/devices", O_RDONLY, 0);
	long count = 0;
	long n, off, fd;

	if (dir < 0)
		return 0;
	while ((n = S3(SYS_getdents64, dir, ents, sizeof(ents))) > 0)
	{
		for (off = 0; off < n; off += *(uint16_t *)(ents + off + 16))
		{
			path[0] = '\0';
			rt_cat(path, sizeof(path), "/sys/bus/pci/devices/");
			rt_cat(path, sizeof(path), ents + off + 19);
			rt_cat(path, sizeof(path), "/class");
			fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
			if (fd < 0)
				continue;
			memset(class, 0, sizeof(class));
			if (S3(SYS_read, fd, class, 8) == 8 && rt_streq(class, "0x020000"))
				count++;
			S1(SYS_close, fd);
		}
	}
	S1(SYS_close, dir);
	return count;
}

/*
 * Ask on interface @index who has 10.0.2.2, the router of QEMU's user
 * network, which answers. 0, or a negative errno.
 */
static long nic_arp(int index, const uint8_t *mac)
{
	struct sockaddr_ll_ a = { PF_PACKET_, be16(ETH_P_ARP_), index, 0, 0, 0, { 0 } };
	uint8_t f[128] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	static const uint8_t fixed[] = { 0x08, 0x06, 0, 1, 8, 0, 6, 4, 0, 1 };
	static const uint8_t me[] = { 10, 0, 2, 15 };
	static const uint8_t router[] = { 10, 0, 2, 2 };
	long end = rt_now_ms() + NIC_WAIT_MS;
	long fd = S3(SYS_socket, PF_PACKET_, SOCK_RAW | SOCK_NONBLOCK, be16(ETH_P_ARP_));
	long n;

	if (fd < 0)
		return fd;
	n = S3(SYS_bind, fd, &a, sizeof(a));
	memcpy(f + 6, mac, 6);
	memcpy(f + 12, fixed, sizeof(fixed));
	memcpy(f + 22, mac, 6);
	memcpy(f + 28, me, 4);
	memcpy(f + 38, router, 4);
	if (n == 0)
		n = S3(SYS_write, fd, f, ARP_LEN);
	while (n >= 0)
	{
		n = S3(SYS_read, fd, f, sizeof(f));
		/* A reply, from the router. */
		if (n >= ARP_LEN && f[21] == 2 && rt_memeq(f + 28, router, 4))
		{
			n = 0;
			break;
		}
		if (n == -EAGAIN)
		{
			n = rt_now_ms() < end ? 0 : -ETIMEDOUT;
			rt_sleep_ms(5);
		}
	}
	S1(SYS_close, fd);
	return n;
}

/*
 * Every network card of the machine has a driver, and each one sends and
 * receives: the runner attaches one of each kind it can, all on QEMU user
 * networks. The PCI cards are counted, so one without an interface fails.
 */
int net_every_nic_answers(void)
{
	struct ifreq_ r;
	uint8_t mac[6];
	int16_t flags;
	long nics = 0;
	long fd;
	int i;

	if (!conf_guest)
		return CONF_TCONF;
	OK(fd, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	for (i = 2; i < NIC_MAX_INDEX; i++)
	{
		memset(&r, 0, sizeof(r));
		r.u.index = i;
		if (S3(SYS_ioctl, fd, SIOCGIFNAME_, &r) != 0 ||
		    !rt_memeq(r.name, "eth", 3))
			continue;
		nics++;
		EXPECT(S3(SYS_ioctl, fd, SIOCGIFHWADDR_, &r), 0);
		memcpy(mac, r.u.hwaddr + 2, 6);
		EXPECT(S3(SYS_ioctl, fd, SIOCGIFFLAGS_, &r), 0);
		flags = r.u.flags;
		r.u.flags = (int16_t)(flags | IFF_UP_);
		EXPECT(S3(SYS_ioctl, fd, SIOCSIFFLAGS_, &r), 0);
		rt_diag("ifindex", i);
		EXPECT(nic_arp(i, mac), 0);
		r.u.flags = flags;
		EXPECT(S3(SYS_ioctl, fd, SIOCSIFFLAGS_, &r), 0);
	}
	EXPECT(S1(SYS_close, fd), 0);
	rt_diag("interfaces", nics);
	i = (int)pci_nics();
	rt_diag("pci_cards", i);
	if (nics == 0 && i == 0)
		return CONF_TCONF;
	CHECK(nics >= i);
	return CONF_PASS;
}

/* Write @text to the sysfs attribute @path: what write(2) returned. */
static long sysfs_write(const char *path, const char *text)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_WRONLY, 0);
	long n;

	if (fd < 0)
		return fd;
	n = S3(SYS_write, fd, text, rt_strlen(text));
	(void)S1(SYS_close, fd);
	return n;
}

/*
 * SO_ATTACH_FILTER on a netlink socket, as libudev's monitor sets one
 * (Linux sk_filter() in netlink_broadcast() and netlink_unicast()): the
 * program runs on each message, 0 drops it, less than its length keeps
 * that much. Detached, all of it comes; SO_LOCK_FILTER freezes it.
 */
int sock_netlink_filter(void)
{
	static const char cpu_uevent[] = "/sys/bus/cpu/devices/cpu0/uevent";
	/* Kernel uevents: "change@..." whole, nothing else. */
	struct sock_filter_ change[] = {
		{ 0x30, 0, 0, 0 },		/* ldb [0] */
		{ 0x15, 0, 1, 'c' },		/* jeq #'c', 0, drop */
		{ 0x06, 0, 0, 0xffffffff },	/* ret #-1 */
		{ 0x06, 0, 0, 0 },		/* drop: ret #0 */
	};
	struct sock_filter_ first20[] = { { 0x06, 0, 0, 20 } };
	struct sock_fprog_ prog = { 4, change };
	struct sockaddr_nl_ a = { AF_NETLINK, 0, 0, 1 };
	struct nl_req req = { sizeof(req), RTM_GETLINK_, NL_F_REQ_DUMP, 1, 0, 0, { 0 } };
	uint8_t buf[2048];
	long ue, fd, n;
	int on = 1;

	if (S3(SYS_faccessat, AT_FDCWD, "/sys/kernel", F_OK) != 0)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/sys", 0555);
		(void)S5(SYS_mount, "sysfs", "/sys", "sysfs", 0, 0);
	}
	OK(ue, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_KOBJECT_UEVENT));
	EXPECT(S3(SYS_bind, ue, &a, sizeof(a)), 0);
	EXPECT(S5(SYS_setsockopt, ue, SOL_SOCKET, SO_ATTACH_FILTER_, &prog, sizeof(prog)), 0);
	EXPECT(sysfs_write(cpu_uevent, "add"), 3);
	EXPECT(sysfs_write(cpu_uevent, "change"), 6);
	OK(n, S6(SYS_recvfrom, ue, buf, sizeof(buf), MSG_DONTWAIT, 0, 0));
	CHECK(n > 7 && rt_memeq(buf, "change@", 7));
	EXPECT_ERR(S6(SYS_recvfrom, ue, buf, sizeof(buf), MSG_DONTWAIT, 0, 0), EAGAIN);
	EXPECT(S5(SYS_setsockopt, ue, SOL_SOCKET, SO_DETACH_FILTER_, &on, sizeof(on)), 0);
	EXPECT(sysfs_write(cpu_uevent, "add"), 3);
	OK(n, S6(SYS_recvfrom, ue, buf, sizeof(buf), MSG_DONTWAIT, 0, 0));
	CHECK(n > 4 && rt_memeq(buf, "add@", 4));
	EXPECT(S1(SYS_close, ue), 0);

	/* rtnetlink's answers to this socket: the first 20 bytes of each. */
	OK(fd, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE));
	prog.len = 1;
	prog.filter = first20;
	EXPECT(S5(SYS_setsockopt, fd, SOL_SOCKET, SO_ATTACH_FILTER_, &prog, sizeof(prog)), 0);
	EXPECT(S6(SYS_sendto, fd, &req, sizeof(req), 0, 0, 0), (long)sizeof(req));
	EXPECT(S6(SYS_recvfrom, fd, buf, sizeof(buf), 0, 0, 0), 20);
	EXPECT(*(uint16_t *)(buf + 4), RTM_NEWLINK_);
	while ((n = S6(SYS_recvfrom, fd, buf, sizeof(buf), MSG_DONTWAIT, 0, 0)) > 0)
		EXPECT(n, 20);
	EXPECT(n, -EAGAIN);
	EXPECT(S5(SYS_setsockopt, fd, SOL_SOCKET, SO_DETACH_FILTER_, &on, sizeof(on)), 0);
	EXPECT_ERR(S5(SYS_setsockopt, fd, SOL_SOCKET, SO_DETACH_FILTER_, &on, sizeof(on)), ENOENT);
	EXPECT(S5(SYS_setsockopt, fd, SOL_SOCKET, SO_ATTACH_FILTER_, &prog, sizeof(prog)), 0);
	EXPECT(S5(SYS_setsockopt, fd, SOL_SOCKET, SO_LOCK_FILTER_, &on, sizeof(on)), 0);
	EXPECT_ERR(S5(SYS_setsockopt, fd, SOL_SOCKET, SO_DETACH_FILTER_, &on, sizeof(on)), EPERM);
	EXPECT_ERR(S5(SYS_setsockopt, fd, SOL_SOCKET, SO_ATTACH_FILTER_, &prog, sizeof(prog)), EPERM);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* An rtnetlink change being built: header, fixed part, attributes. */
struct nl_change
{
	uint8_t b[96];
	uint32_t len;
};

static void nlc_start(struct nl_change *m, uint16_t type, uint16_t flags, uint32_t seq,
		      const void *fixed, uint32_t flen)
{
	uint32_t hdr[4] = { 0, type | (uint32_t)flags << 16, seq, 0 };

	__builtin_memset(m->b, 0, sizeof(m->b));
	__builtin_memcpy(m->b, hdr, sizeof(hdr));
	__builtin_memcpy(m->b + 16, fixed, flen);
	m->len = 16 + ((flen + 3) & ~3u);
	*(uint32_t *)m->b = m->len;
}

static void nlc_attr(struct nl_change *m, uint16_t type, uint32_t v)
{
	uint16_t h[2] = { 8, type };

	__builtin_memcpy(m->b + m->len, h, 4);
	__builtin_memcpy(m->b + m->len + 4, &v, 4);
	m->len += 8;
	*(uint32_t *)m->b = m->len;
}

/* Send @m on @fd: the errno of the acknowledgement (0, or -E...). */
static long nlc_send(long fd, struct nl_change *m)
{
	uint8_t ack[128];

	if (S6(SYS_sendto, fd, m->b, m->len, 0, 0, 0) != (long)m->len)
		return -1000;
	if (S6(SYS_recvfrom, fd, ack, sizeof(ack), 0, 0, 0) < 20 ||
	    *(uint16_t *)(ack + 4) != NL_ERROR)
		return -1001;
	return *(int32_t *)(ack + 16);
}

/* The next notification on @fd: its type, 0 when none is waiting. */
static long nl_note(long fd, uint8_t *buf, size_t cap)
{
	long n = S6(SYS_recvfrom, fd, buf, cap, MSG_DONTWAIT, 0, 0);

	return n >= 16 ? *(uint16_t *)(buf + 4) : 0;
}

/* Does the file at @path hold @want? */
static int file_has(const char *path, const char *want)
{
	static char text[4096];
	size_t wl = rt_strlen(want);
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	long len = 0;
	long n;

	if (fd < 0)
		return 0;
	while (len < (long)sizeof(text) && (n = S3(SYS_read, fd, text + len, sizeof(text) - len)) > 0)
		len += n;
	(void)S1(SYS_close, fd);
	for (long i = 0; i + (long)wl <= len; i++)
		if (rt_memeq(text + i, want, wl))
			return 1;
	return 0;
}

/* 10.77.0.1/24 on lo. */
static void see_addr77(const uint8_t *p, uint32_t len, long *state)
{
	const uint8_t *local = nl_attr(p, len, 8, IFA_LOCAL_);

	if (p[1] == 24 && *(const uint32_t *)(p + 4) == 1 && local && local[0] == 10 &&
	    local[1] == 77 && local[3] == 1)
		*state |= 1;
}

/* 10.78.0.0/24 by lo. */
static void see_route78(const uint8_t *p, uint32_t len, long *state)
{
	const uint8_t *dst = nl_attr(p, len, 12, RTA_DST_);
	const uint8_t *oif = nl_attr(p, len, 12, RTA_OIF_);

	if (p[1] == 24 && dst && dst[0] == 10 && dst[1] == 78 && oif && *(const uint32_t *)oif == 1)
		*state |= 2;
}

/*
 * What a DHCP client does through rtnetlink: an address on an interface
 * (RTM_NEWADDR, EEXIST again with NLM_F_EXCL), a route by it
 * (RTM_NEWROUTE), both in the dumps and /proc/net/route, announced to the
 * groups the listener joined, and taken away again; an interface comes
 * up by RTM_NEWLINK; changes need CAP_NET_ADMIN.
 */
int sock_rtnetlink_config(void)
{
	struct sockaddr_nl_ a = { AF_NETLINK, 0, 0, RTMGRP_IFADDR_ROUTE };
	uint8_t ifa[8] = { AF_INET, 24, 0, 0, 1, 0, 0, 0 };
	uint8_t rtm[12] = { AF_INET, 24, 0, 0, 254, 3, 253, 1, 0, 0, 0, 0 };
	uint32_t a77 = 0x01004d0a, n78 = 0x00004e0a;	/* 10.77.0.1, 10.78.0.0 */
	/* struct ifinfomsg of lo: IFF_UP under the IFF_UP mask. */
	uint32_t ifi_up[4] = { 0, 1, 0x1, 0x1 };
	struct nl_req match = { sizeof(match), RTM_GETROUTE_, 0x205, 10, 0, AF_INET, { 0 } };
	struct nl_change m;
	uint8_t note[256];
	long state = 0;
	long mon, fd, pid;
	int status;

	OK(mon, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE));
	EXPECT(S3(SYS_bind, mon, &a, sizeof(a)), 0);
	OK(fd, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE));

	nlc_start(&m, RTM_NEWADDR_, NL_F_ACK_NEW, 1, ifa, sizeof(ifa));
	nlc_attr(&m, IFA_LOCAL_, a77);
	EXPECT(nlc_send(fd, &m), 0);
	EXPECT(nlc_send(fd, &m), -EEXIST);
	EXPECT(nl_note(mon, note, sizeof(note)), RTM_NEWADDR_);
	see_addr77(note + 16, *(uint32_t *)note - 16, &state);
	CHECK(nl_dump(fd, RTM_GETADDR_, RTM_NEWADDR_, 2, see_addr77, &state) >= 1);
	EXPECT(state, 1);

	nlc_start(&m, RTM_NEWROUTE_, NL_F_ACK_NEW, 3, rtm, sizeof(rtm));
	nlc_attr(&m, RTA_DST_, n78);
	nlc_attr(&m, RTA_OIF_, 1);
	EXPECT(nlc_send(fd, &m), 0);
	EXPECT(nlc_send(fd, &m), -EEXIST);
	EXPECT(nl_note(mon, note, sizeof(note)), RTM_NEWROUTE_);
	CHECK(nl_dump(fd, RTM_GETROUTE_, RTM_NEWROUTE_, 4, see_route78, &state) >= 1);
	EXPECT(state, 3);
	CHECK(file_has("/proc/net/route", "lo\t00004E0A\t00000000\t0001"));

	nlc_start(&m, RTM_DELROUTE_, NL_F_ACK, 5, rtm, sizeof(rtm));
	nlc_attr(&m, RTA_DST_, n78);
	EXPECT(nlc_send(fd, &m), 0);
	EXPECT(nlc_send(fd, &m), -ESRCH);
	EXPECT(nl_note(mon, note, sizeof(note)), RTM_DELROUTE_);
	nlc_start(&m, RTM_DELADDR_, NL_F_ACK, 6, ifa, sizeof(ifa));
	nlc_attr(&m, IFA_LOCAL_, a77);
	EXPECT(nlc_send(fd, &m), 0);
	EXPECT(nlc_send(fd, &m), -EADDRNOTAVAIL);
	EXPECT(nl_note(mon, note, sizeof(note)), RTM_DELADDR_);
	EXPECT(nl_note(mon, note, sizeof(note)), 0);

	/* ip link set lo up: ifi_flags under ifi_change; no such index. */
	nlc_start(&m, RTM_NEWLINK_, NL_F_ACK, 8, ifi_up, sizeof(ifi_up));
	EXPECT(nlc_send(fd, &m), 0);
	ifi_up[1] = 9999;
	nlc_start(&m, RTM_NEWLINK_, NL_F_ACK, 9, ifi_up, sizeof(ifi_up));
	EXPECT(nlc_send(fd, &m), -ENODEV);
	/* A GET with NLM_F_MATCH alone is a dump too, and is not acked. */
	EXPECT(S6(SYS_sendto, fd, &match, sizeof(match), 0, 0, 0), (long)sizeof(match));
	CHECK(S6(SYS_recvfrom, fd, note, sizeof(note), 0, 0, 0) >= 16);
	CHECK(*(uint16_t *)(note + 4) == RTM_NEWROUTE_ || *(uint16_t *)(note + 4) == NL_DONE);

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresuid, 65534, 65534, 65534) != 0)
			S1(SYS_exit, 2);
		nlc_start(&m, RTM_NEWADDR_, NL_F_ACK_NEW, 7, ifa, sizeof(ifa));
		nlc_attr(&m, IFA_LOCAL_, a77);
		S1(SYS_exit, nlc_send(fd, &m) == -EPERM ? 0 : 1);
	}
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(RT_EXITCODE(status), 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_close, mon), 0);
	return CONF_PASS;
}

/*
 * A raw socket of any protocol: IPPROTO_UDP with IP_HDRINCL sends a whole
 * IP packet (source, length, id and checksum left 0 for the kernel), which
 * the UDP socket it is for gets; the raw socket reads a copy of it, IP
 * header first. IPPROTO_RAW has IP_HDRINCL on; protocol 0 is none.
 */
int sock_raw_any_protocol(void)
{
	struct in_addr4 to = loopback(0);
	unsigned int len = sizeof(to);
	uint8_t pkt[32] = { 0x45, 0, 0, 0, 0, 0, 0x40, 0, 64, 17 };
	uint8_t buf[64];
	int v = 1;
	unsigned int vlen = sizeof(v);
	long raw, udp, r255;

	EXPECT_ERR(S3(SYS_socket, AF_INET, SOCK_RAW, 0), EPROTONOSUPPORT);
	OK(r255, S3(SYS_socket, AF_INET, SOCK_RAW, 255));
	v = 0;
	EXPECT(S5(SYS_getsockopt, r255, IPPROTO_IP, 3, &v, &vlen), 0);
	EXPECT(v, 1);
	EXPECT(S1(SYS_close, r255), 0);

	OK(udp, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, udp, &to, sizeof(to)), 0);
	EXPECT(S3(SYS_getsockname, udp, &to, &len), 0);
	OK(raw, S3(SYS_socket, AF_INET, SOCK_RAW, 17));
	v = 1;
	EXPECT(S5(SYS_setsockopt, raw, IPPROTO_IP, 3, &v, sizeof(v)), 0);
	v = 0;
	EXPECT(S5(SYS_getsockopt, raw, IPPROTO_IP, 3, &v, &vlen), 0);
	EXPECT(v, 1);
	/* 127.0.0.1 -> 127.0.0.1, UDP 4000 -> the bound port, "raw!". */
	__builtin_memcpy(pkt + 16, &to.addr, 4);
	pkt[20] = 4000 >> 8;
	pkt[21] = 4000 & 0xff;
	__builtin_memcpy(pkt + 22, &to.port, 2);
	pkt[25] = 12;
	__builtin_memcpy(pkt + 28, "raw!", 4);
	EXPECT(S6(SYS_sendto, raw, pkt, sizeof(pkt), 0, &to, sizeof(to)), (long)sizeof(pkt));
	EXPECT(S6(SYS_recvfrom, raw, buf, sizeof(buf), MSG_DONTWAIT, 0, 0), 32);
	CHECK(buf[0] == 0x45 && buf[9] == 17 && buf[3] == 32 && (buf[4] | buf[5]) != 0);
	CHECK(rt_memeq(buf + 28, "raw!", 4));
	EXPECT(S6(SYS_recvfrom, udp, buf, sizeof(buf), MSG_DONTWAIT, 0, 0), 4);
	CHECK(rt_memeq(buf, "raw!", 4));
	EXPECT(S1(SYS_close, raw), 0);
	EXPECT(S1(SYS_close, udp), 0);
	return CONF_PASS;
}

/*
 * A datagram sent over lo is there for the sender's next non-blocking
 * receive, while another CPU's traffic keeps the backlog being drained
 * elsewhere (Linux delivers it in the softirq that ends the send).
 */
int sock_lo_send_then_recv_smp(void)
{
	struct in_addr4 a = loopback(0), b = loopback(0);
	unsigned int len = sizeof(a);
	long r, c, noise, pid;
	int status = 0;
	int misses = 0;
	char buf[8];

	OK(r, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, r, &a, sizeof(a)), 0);
	EXPECT(S3(SYS_getsockname, r, &a, &len), 0);
	OK(noise, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, noise, &b, sizeof(b)), 0);
	len = sizeof(b);
	EXPECT(S3(SYS_getsockname, noise, &b, &len), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		long s = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);

		/* Traffic and receives of its own, until killed. */
		for (;;)
		{
			(void)S6(SYS_sendto, s, "n", 1, 0, &b, sizeof(b));
			(void)S6(SYS_recvfrom, noise, buf, sizeof(buf), MSG_DONTWAIT, 0, 0);
		}
	}
	OK(c, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	for (int i = 0; i < 3000; i++)
	{
		if (S6(SYS_sendto, c, "lo", 2, 0, &a, sizeof(a)) != 2 ||
		    S6(SYS_recvfrom, r, buf, sizeof(buf), MSG_DONTWAIT, 0, 0) != 2)
			misses++;
	}
	(void)S2(SYS_kill, pid, 9);
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT(misses, 0);
	return CONF_PASS;
}

/* What getsockopt(2) says of @name on @s, or -1. */
static long sock_buf(long s, int name)
{
	int v = -1;
	unsigned int len = sizeof(v);

	if (S5(SYS_getsockopt, s, SOL_SOCKET, name, &v, &len) != 0 || len != sizeof(v))
		return -1;
	return v;
}

/*
 * SO_SNDBUF and SO_RCVBUF on every family (Linux sock_setsockopt()): the
 * kernel keeps twice the request, at least SOCK_MIN_SNDBUF 4608 and
 * SOCK_MIN_RCVBUF 2304, the request capped by net.core.wmem_max and
 * rmem_max (212992); the *FORCE twins skip the cap.
 */
int sock_buffer_sizes(void)
{
	long fds[3];
	int sv[2];
	int v;
	int i;

	OK(fds[0], S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	fds[1] = sv[0];
	OK(fds[2], S3(SYS_socket, AF_NETLINK, SOCK_RAW, 0));
	for (i = 0; i < 3; i++)
	{
		CHECK(sock_buf(fds[i], SO_SNDBUF) > 0 && sock_buf(fds[i], SO_RCVBUF) > 0);
		v = 65536;
		EXPECT(S5(SYS_setsockopt, fds[i], SOL_SOCKET, SO_SNDBUF, &v, sizeof(v)), 0);
		EXPECT(sock_buf(fds[i], SO_SNDBUF), 131072);
		EXPECT(S5(SYS_setsockopt, fds[i], SOL_SOCKET, SO_RCVBUF, &v, sizeof(v)), 0);
		EXPECT(sock_buf(fds[i], SO_RCVBUF), 131072);
		v = 1;
		EXPECT(S5(SYS_setsockopt, fds[i], SOL_SOCKET, SO_SNDBUF, &v, sizeof(v)), 0);
		EXPECT(sock_buf(fds[i], SO_SNDBUF), 4608);
		EXPECT(S5(SYS_setsockopt, fds[i], SOL_SOCKET, SO_RCVBUF, &v, sizeof(v)), 0);
		EXPECT(sock_buf(fds[i], SO_RCVBUF), 2304);
		v = 1 << 24;
		EXPECT(S5(SYS_setsockopt, fds[i], SOL_SOCKET, SO_SNDBUF, &v, sizeof(v)), 0);
		EXPECT(sock_buf(fds[i], SO_SNDBUF), 425984);
		/* The tests run as root: CAP_NET_ADMIN lifts the cap. */
		EXPECT(S5(SYS_setsockopt, fds[i], SOL_SOCKET, SO_RCVBUFFORCE, &v, sizeof(v)), 0);
		EXPECT(sock_buf(fds[i], SO_RCVBUF), 1 << 25);
		EXPECT_ERR(S5(SYS_setsockopt, fds[i], SOL_SOCKET, SO_SNDBUF, &v, 2), EINVAL);
	}
	return CONF_PASS;
}

/* RTM_GETLINK for one interface, as `ip link show lo` sends it. */
struct nl_getlink
{
	uint32_t len;
	uint16_t type;
	uint16_t flags;
	uint32_t seq;
	uint32_t pid;
	uint8_t ifi[16];	/* struct ifinfomsg, ifi_index 0 */
	uint16_t mask_len;	/* IFLA_EXT_MASK = RTEXT_FILTER_VF | _SKIP_STATS */
	uint16_t mask_type;
	uint32_t mask;
	uint16_t name_len;	/* IFLA_IFNAME */
	uint16_t name_type;
	char name[8];
};

/* The answer to one RTM_GETLINK naming @name: ifindex, or -errno. */
static long nl_getlink_name(long fd, const char *name, int with_name)
{
	struct nl_getlink req = { sizeof(req), RTM_GETLINK_, 0x1, 7, 0, { 0 },
				  8, 29, 9, 4, IFLA_IFNAME_, { 0 } };
	static uint8_t buf[2048];
	int i;
	long n;

	for (i = 0; name[i] && i < 7; i++)
		req.name[i] = name[i];
	req.name_len = (uint16_t)(4 + i + 1);
	if (!with_name)
		req.len = sizeof(req) - 12;
	if (S6(SYS_sendto, fd, &req, req.len, 0, 0, 0) != (long)req.len)
		return -1000;
	n = S6(SYS_recvfrom, fd, buf, sizeof(buf), 0, 0, 0);
	if (n < 20 || *(uint32_t *)(buf + 8) != 7)
		return -1001;
	if (*(uint16_t *)(buf + 4) == NL_ERROR)
		return *(int32_t *)(buf + 16);
	if (*(uint16_t *)(buf + 4) != RTM_NEWLINK_ || n < 32)
		return -1002;
	return *(int32_t *)(buf + 20);
}

/*
 * RTM_GETLINK of one interface with ifi_index 0 names it by IFLA_IFNAME
 * (Linux rtnl_getlink()): ifup and `ip link set lo up` find lo that way.
 */
int sock_rtnetlink_getlink_by_name(void)
{
	long fd;

	OK(fd, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE));
	EXPECT(nl_getlink_name(fd, "lo", 1), 1);
	EXPECT(nl_getlink_name(fd, "nosuch0", 1), -ENODEV);
	EXPECT(nl_getlink_name(fd, "lo", 0), -EINVAL);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* Ask for lo @n times without reading: the answers fill the queue. */
static int nl_flood(long fd, int n)
{
	struct nl_getlink req = { sizeof(req), RTM_GETLINK_, 0x1, 7, 0, { 0 },
				  8, 29, 9, 7, IFLA_IFNAME_, "lo" };
	int i;

	for (i = 0; i < n; i++)
	{
		if (S6(SYS_sendto, fd, &req, req.len, MSG_DONTWAIT, 0, 0) != (long)req.len)
			return 0;
	}
	return 1;
}

static long nl_so_error(long fd)
{
	int v = -1;
	unsigned int len = sizeof(v);

	if (S5(SYS_getsockopt, fd, SOL_SOCKET, SO_ERROR, &v, &len) != 0)
		return -1;
	return v;
}

/* Datagrams queued on @fd, taken until there are none. */
static long nl_drain(long fd, uint8_t *buf, size_t cap)
{
	long n = 0;

	while (S6(SYS_recvfrom, fd, buf, cap, MSG_DONTWAIT, 0, 0) > 0)
		n++;
	return n;
}

/*
 * A netlink receive queue that overflows drops what does not fit and
 * reports it once (Linux netlink_overrun()): the next recvmsg fails with
 * ENOBUFS, which also clears SO_ERROR, and poll says POLLERR until then.
 * The socket stays congested, dropping, until its queue is empty.
 * NETLINK_NO_ENOBUFS turns the report off.
 */
int sock_netlink_enobufs(void)
{
	static uint8_t buf[4096];
	struct
	{
		int fd;
		short events;
		short revents;
	} p = { .events = NL_POLLIN };
	long ts[2] = { 0, 0 };
	long fd;
	long n;
	int on = 1;

	OK(fd, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE));
	CHECK(nl_flood(fd, NL_FLOOD_MAX));
	p.fd = (int)fd;
	EXPECT(S5(SYS_ppoll, &p, 1, ts, 0, 8), 1);
	CHECK((p.revents & (NL_POLLIN | NL_POLLERR)) == (NL_POLLIN | NL_POLLERR));
	EXPECT_ERR(S6(SYS_recvfrom, fd, buf, sizeof(buf), MSG_DONTWAIT, 0, 0), ENOBUFS);
	EXPECT(nl_so_error(fd), 0);
	/* What was queued before the overflow is still there. */
	n = S6(SYS_recvfrom, fd, buf, sizeof(buf), MSG_DONTWAIT, 0, 0);
	CHECK(n >= 32 && *(uint16_t *)(buf + 4) == RTM_NEWLINK_);
	/* Congested: one more answer is dropped, and not reported again. */
	CHECK(nl_flood(fd, 1));
	CHECK(nl_drain(fd, buf, sizeof(buf)) > 0);
	EXPECT_ERR(S6(SYS_recvfrom, fd, buf, sizeof(buf), MSG_DONTWAIT, 0, 0), EAGAIN);
	EXPECT(nl_so_error(fd), 0);
	/* An empty queue ends the congestion. */
	EXPECT(nl_getlink_name(fd, "lo", 1), 1);
	EXPECT(S1(SYS_close, fd), 0);

	/* Overflowed again, SO_ERROR reports it once. */
	OK(fd, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE));
	CHECK(nl_flood(fd, NL_FLOOD_MAX));
	EXPECT(nl_so_error(fd), ENOBUFS);
	EXPECT(nl_so_error(fd), 0);
	n = S6(SYS_recvfrom, fd, buf, sizeof(buf), MSG_DONTWAIT, 0, 0);
	CHECK(n >= 32);
	EXPECT(S1(SYS_close, fd), 0);

	/* NETLINK_NO_ENOBUFS: the overflow drops, silently. */
	OK(fd, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE));
	EXPECT(S5(SYS_setsockopt, fd, SOL_NETLINK_, NETLINK_NO_ENOBUFS_, &on, sizeof(on)), 0);
	CHECK(nl_flood(fd, NL_FLOOD_MAX));
	p.fd = (int)fd;
	p.revents = 0;
	EXPECT(S5(SYS_ppoll, &p, 1, ts, 0, 8), 1);
	CHECK(p.revents == NL_POLLIN);
	EXPECT(nl_so_error(fd), 0);
	n = nl_drain(fd, buf, sizeof(buf));
	CHECK(n > 0 && n < NL_FLOOD_MAX);
	EXPECT(nl_getlink_name(fd, "lo", 1), 1);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* IP_RECVERR as getsockopt(2) reports it, or -1. */
static long ip_recverr(long s)
{
	int v = -1;
	unsigned int len = sizeof(v);

	if (S5(SYS_getsockopt, s, IPPROTO_IP, IP_RECVERR, &v, &len) != 0)
		return -1;
	return v;
}

/*
 * IP_RECVERR is an option of every IPv4 socket (Linux ip_setsockopt()):
 * off by default, any non-zero int turns it on. glibc's resolver sets it
 * on its UDP socket and gives up the lookup when it fails.
 */
int sock_ip_recverr(void)
{
	long s[2];
	int v;
	int i;

	OK(s[0], S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	OK(s[1], S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	for (i = 0; i < 2; i++)
	{
		EXPECT(ip_recverr(s[i]), 0);
		v = 5;
		EXPECT(S5(SYS_setsockopt, s[i], IPPROTO_IP, IP_RECVERR, &v, sizeof(v)), 0);
		EXPECT(ip_recverr(s[i]), 1);
		v = 0;
		EXPECT(S5(SYS_setsockopt, s[i], IPPROTO_IP, IP_RECVERR, &v, sizeof(v)), 0);
		EXPECT(ip_recverr(s[i]), 0);
		EXPECT(S1(SYS_close, s[i]), 0);
	}
	return CONF_PASS;
}

/* An int option as getsockopt(2) reports it, or -errno. */
static long int_opt(long s, int level, int name)
{
	int v = -1;
	unsigned int len = sizeof(v);
	long r = S5(SYS_getsockopt, s, level, name, &v, &len);

	return r != 0 ? r : v;
}

static long set_int_opt(long s, int level, int name, int v)
{
	return S5(SYS_setsockopt, s, level, name, &v, sizeof(v));
}

/*
 * The socket options Java (Netty), Qt and curl set on a TCP socket
 * (Linux sock_setsockopt(), do_tcp_setsockopt()): SO_KEEPALIVE,
 * SO_OOBINLINE and SO_LINGER on every socket; TCP_NODELAY, the keepalive
 * times within their bounds, TCP_QUICKACK, TCP_MAXSEG read. An accepted
 * socket starts with its listener's.
 */
int sock_tcp_options(void)
{
	struct { int onoff, secs; } lg;
	struct in_addr4 a = loopback(TCP_OPT_PORT);
	unsigned int len = sizeof(lg);
	long s, u, c, l, n;
	short two = 1;

	OK(s, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(int_opt(s, IPPROTO_TCP, TCP_NODELAY_), 0);
	EXPECT(int_opt(s, SOL_SOCKET, SO_KEEPALIVE_), 0);
	EXPECT(int_opt(s, SOL_SOCKET, SO_OOBINLINE_), 0);
	EXPECT(int_opt(s, IPPROTO_TCP, TCP_KEEPIDLE_), 7200);
	EXPECT(int_opt(s, IPPROTO_TCP, TCP_KEEPINTVL_), 75);
	EXPECT(int_opt(s, IPPROTO_TCP, TCP_KEEPCNT_), 9);
	EXPECT(int_opt(s, IPPROTO_TCP, TCP_MAXSEG_), 536);
	EXPECT(set_int_opt(s, IPPROTO_TCP, TCP_NODELAY_, 7), 0);
	EXPECT(int_opt(s, IPPROTO_TCP, TCP_NODELAY_), 1);
	EXPECT_ERR(S5(SYS_setsockopt, s, IPPROTO_TCP, TCP_NODELAY_, &two, sizeof(two)),
		   EINVAL);
	EXPECT(set_int_opt(s, SOL_SOCKET, SO_KEEPALIVE_, 1), 0);
	EXPECT(int_opt(s, SOL_SOCKET, SO_KEEPALIVE_), 1);
	EXPECT(set_int_opt(s, SOL_SOCKET, SO_OOBINLINE_, 1), 0);
	EXPECT(int_opt(s, SOL_SOCKET, SO_OOBINLINE_), 1);
	EXPECT_ERR(set_int_opt(s, IPPROTO_TCP, TCP_KEEPIDLE_, 0), EINVAL);
	EXPECT_ERR(set_int_opt(s, IPPROTO_TCP, TCP_KEEPIDLE_, 32768), EINVAL);
	EXPECT_ERR(set_int_opt(s, IPPROTO_TCP, TCP_KEEPCNT_, 128), EINVAL);
	EXPECT(set_int_opt(s, IPPROTO_TCP, TCP_KEEPIDLE_, 60), 0);
	EXPECT(set_int_opt(s, IPPROTO_TCP, TCP_KEEPINTVL_, 10), 0);
	EXPECT(set_int_opt(s, IPPROTO_TCP, TCP_KEEPCNT_, 3), 0);
	EXPECT(int_opt(s, IPPROTO_TCP, TCP_KEEPIDLE_), 60);
	EXPECT(set_int_opt(s, IPPROTO_TCP, TCP_QUICKACK_, 1), 0);
	EXPECT(int_opt(s, IPPROTO_TCP, TCP_QUICKACK_), 1);
	/* SO_LINGER off keeps its time. */
	lg.onoff = 1;
	lg.secs = 5;
	EXPECT(S5(SYS_setsockopt, s, SOL_SOCKET, SO_LINGER_, &lg, sizeof(lg)), 0);
	EXPECT_ERR(S5(SYS_setsockopt, s, SOL_SOCKET, SO_LINGER_, &lg, 4), EINVAL);
	lg.onoff = 0;
	lg.secs = 9;
	EXPECT(S5(SYS_setsockopt, s, SOL_SOCKET, SO_LINGER_, &lg, sizeof(lg)), 0);
	EXPECT(S5(SYS_getsockopt, s, SOL_SOCKET, SO_LINGER_, &lg, &len), 0);
	CHECK(len == sizeof(lg) && lg.onoff == 0 && lg.secs == 5);
	EXPECT(set_int_opt(s, SOL_SOCKET, SO_REUSEADDR, 1), 0);

	/* What a listener has, the socket it accepts has. */
	EXPECT(S3(SYS_bind, s, &a, sizeof(a)), 0);
	EXPECT(S2(SYS_listen, s, 1), 0);
	l = s;
	OK(c, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S3(SYS_connect, c, &a, sizeof(a)), 0);
	OK(n, S3(SYS_accept, l, 0, 0));
	EXPECT(int_opt(n, IPPROTO_TCP, TCP_NODELAY_), 1);
	EXPECT(int_opt(n, SOL_SOCKET, SO_KEEPALIVE_), 1);
	EXPECT(int_opt(n, IPPROTO_TCP, TCP_KEEPIDLE_), 60);
	EXPECT(int_opt(c, IPPROTO_TCP, TCP_NODELAY_), 0);
	CHECK(int_opt(c, IPPROTO_TCP, TCP_MAXSEG_) > 0);
	EXPECT(S1(SYS_close, n), 0);
	EXPECT(S1(SYS_close, c), 0);
	EXPECT(S1(SYS_close, l), 0);

	/* A UDP socket has the socket's options, not TCP's. */
	OK(u, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	EXPECT(set_int_opt(u, SOL_SOCKET, SO_KEEPALIVE_, 1), 0);
	EXPECT(int_opt(u, SOL_SOCKET, SO_KEEPALIVE_), 1);
	EXPECT_ERR(set_int_opt(u, IPPROTO_TCP, TCP_NODELAY_, 1), ENOPROTOOPT);
	EXPECT(S1(SYS_close, u), 0);
	return CONF_PASS;
}

/*
 * sendmmsg(2)/recvmmsg(2): glibc's resolver sends its A and AAAA queries
 * with one sendmmsg, and IR0 had none: every getaddrinfo() of a name
 * failed with EAI_AGAIN ("unknown host" in Java programs).
 */
int sock_udp_mmsg_batch(void)
{
	struct sockaddr_in a;
	struct mmsghdr out[3], in[4];
	struct iovec oiov[3], iiov[4];
	char obuf[3][8], ibuf[4][16];
	struct timespec ts = { 0, 0 };
	socklen_t alen = sizeof(a);
	long rx, tx;
	int i;

	rx = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	tx = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	CHECK(rx >= 0 && tx >= 0);
	rt_fill(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = __builtin_bswap32(0x7F000001U);
	EXPECT(S3(SYS_bind, rx, &a, sizeof(a)), 0);
	EXPECT(S3(SYS_getsockname, rx, &a, &alen), 0);
	EXPECT(S3(SYS_connect, tx, &a, sizeof(a)), 0);
	rt_fill(out, 0, sizeof(out));
	rt_fill(in, 0, sizeof(in));
	for (i = 0; i < 3; i++)
	{
		rt_fill(obuf[i], 'a' + i, sizeof(obuf[i]));
		oiov[i].iov_base = obuf[i];
		oiov[i].iov_len = (size_t)(i + 2);
		out[i].msg_hdr.msg_iov = &oiov[i];
		out[i].msg_hdr.msg_iovlen = 1;
	}
	for (i = 0; i < 4; i++)
	{
		iiov[i].iov_base = ibuf[i];
		iiov[i].iov_len = sizeof(ibuf[i]);
		in[i].msg_hdr.msg_iov = &iiov[i];
		in[i].msg_hdr.msg_iovlen = 1;
	}
	EXPECT(S4(SYS_sendmmsg, tx, out, 3, 0), 3);
	for (i = 0; i < 3; i++)
		EXPECT(out[i].msg_len, (unsigned int)(i + 2));
	/* All three are queued: the fourth slot is left once they are read. */
	EXPECT(S5(SYS_recvmmsg, rx, in, 4, MSG_WAITFORONE, 0), 3);
	for (i = 0; i < 3; i++)
	{
		EXPECT(in[i].msg_len, (unsigned int)(i + 2));
		CHECK(ibuf[i][0] == 'a' + i);
	}
	/* Nothing queued, nonblocking: EAGAIN, the timeout left as it was. */
	EXPECT_ERR(S5(SYS_recvmmsg, rx, in, 4, MSG_DONTWAIT, &ts), EAGAIN);
	S1(SYS_close, rx);
	S1(SYS_close, tx);
	return CONF_PASS;
}

/* Two UDP sockets on lo: @rx bound to a port, @tx sending to it as @to. */
static int udp_lo_pair(long *rx, long *tx, struct in_addr4 *to)
{
	unsigned int len = sizeof(*to);

	*to = loopback(0);
	*rx = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	*tx = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	if (*rx < 0 || *tx < 0 || S3(SYS_bind, *rx, to, sizeof(*to)) != 0 ||
	    S3(SYS_getsockname, *rx, to, &len) != 0)
		return -1;
	return 0;
}

/*
 * recvmsg(2) of one datagram into @buf with @ctllen bytes of control
 * buffer at @ctl: its length, or -errno; *@ctlout and *@flags as returned.
 */
static long recv_ctl(long fd, char *buf, long len, void *ctl, size_t ctllen,
		     size_t *ctlout, int *flags)
{
	struct iovec iov = { buf, (size_t)len };
	struct msghdr m;
	long n;

	memset(&m, 0, sizeof(m));
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = ctl;
	m.msg_controllen = ctllen;
	n = S3(SYS_recvmsg, fd, &m, MSG_DONTWAIT);
	*ctlout = m.msg_controllen;
	*flags = m.msg_flags;
	return n;
}

/*
 * IP_PKTINFO (Linux ip_cmsg_recv_pktinfo()): each datagram brings a struct
 * in_pktinfo with the interface it came in on, the address a reply goes
 * from and the destination of its header. Off, no control message; a
 * buffer too small for it cuts it with MSG_CTRUNC. QUIC (quinn-udp) fails
 * to open its socket without the option.
 */
int sock_udp_pktinfo(void)
{
	union
	{
		struct cmsghdr h;
		char b[CMSG_SPACE(12)];
	} ctl;
	struct in_addr4 to;
	struct cmsghdr *c;
	struct msghdr m;
	unsigned int pi[3];
	char buf[8];
	size_t clen;
	int flags;
	long rx, tx;

	CHECK(udp_lo_pair(&rx, &tx, &to) == 0);
	EXPECT(int_opt(rx, IPPROTO_IP, IP_PKTINFO_), 0);
	EXPECT(S6(SYS_sendto, tx, "pi", 2, 0, &to, sizeof(to)), 2);
	EXPECT(recv_ctl(rx, buf, sizeof(buf), &ctl, sizeof(ctl), &clen, &flags), 2);
	EXPECT((long)clen, 0);

	EXPECT(set_int_opt(rx, IPPROTO_IP, IP_PKTINFO_, 1), 0);
	EXPECT(int_opt(rx, IPPROTO_IP, IP_PKTINFO_), 1);
	EXPECT(S6(SYS_sendto, tx, "pi", 2, 0, &to, sizeof(to)), 2);
	EXPECT(recv_ctl(rx, buf, sizeof(buf), &ctl, sizeof(ctl), &clen, &flags), 2);
	EXPECT((long)clen, (long)CMSG_SPACE(12));
	EXPECT(flags & MSG_CTRUNC, 0);
	memset(&m, 0, sizeof(m));
	m.msg_control = &ctl;
	m.msg_controllen = clen;
	c = CMSG_FIRSTHDR(&m);
	CHECK(c != 0);
	EXPECT(c->cmsg_level, IPPROTO_IP);
	EXPECT(c->cmsg_type, IP_PKTINFO_);
	EXPECT((long)c->cmsg_len, (long)CMSG_LEN(12));
	memcpy(pi, CMSG_DATA(c), sizeof(pi));
	EXPECT(pi[0], LOOPBACK_IFINDEX_);
	EXPECT(pi[1], to.addr);
	EXPECT(pi[2], to.addr);

	EXPECT(S6(SYS_sendto, tx, "pi", 2, 0, &to, sizeof(to)), 2);
	EXPECT(recv_ctl(rx, buf, sizeof(buf), &ctl, CMSG_LEN(4), &clen, &flags), 2);
	CHECK(flags & MSG_CTRUNC);
	EXPECT(S1(SYS_close, rx), 0);
	EXPECT(S1(SYS_close, tx), 0);
	return CONF_PASS;
}

/*
 * IP_TOS sets the TOS byte of what a socket sends, IP_RECVTOS brings that
 * of each datagram received as an IP_TOS control message of one byte
 * (Linux ip_cmsg_recv_tos()): how QUIC reads ECN.
 */
int sock_udp_recvtos(void)
{
	union
	{
		struct cmsghdr h;
		char b[CMSG_SPACE(4)];
	} ctl;
	struct in_addr4 to;
	struct cmsghdr *c;
	struct msghdr m;
	char buf[8];
	size_t clen;
	int flags;
	long rx, tx;

	CHECK(udp_lo_pair(&rx, &tx, &to) == 0);
	EXPECT(int_opt(tx, IPPROTO_IP, IP_TOS_), 0);
	EXPECT(set_int_opt(tx, IPPROTO_IP, IP_TOS_, TOS_TEST), 0);
	EXPECT(int_opt(tx, IPPROTO_IP, IP_TOS_), TOS_TEST);
	EXPECT(int_opt(rx, IPPROTO_IP, IP_RECVTOS_), 0);
	EXPECT(set_int_opt(rx, IPPROTO_IP, IP_RECVTOS_, 1), 0);
	EXPECT(int_opt(rx, IPPROTO_IP, IP_RECVTOS_), 1);
	EXPECT(S6(SYS_sendto, tx, "tos", 3, 0, &to, sizeof(to)), 3);
	EXPECT(recv_ctl(rx, buf, sizeof(buf), &ctl, sizeof(ctl), &clen, &flags), 3);
	EXPECT((long)clen, (long)CMSG_SPACE(1));
	memset(&m, 0, sizeof(m));
	m.msg_control = &ctl;
	m.msg_controllen = clen;
	c = CMSG_FIRSTHDR(&m);
	CHECK(c != 0);
	EXPECT(c->cmsg_level, IPPROTO_IP);
	EXPECT(c->cmsg_type, IP_TOS_);
	EXPECT((long)c->cmsg_len, (long)CMSG_LEN(1));
	EXPECT(*CMSG_DATA(c), TOS_TEST);
	EXPECT(S1(SYS_close, rx), 0);
	EXPECT(S1(SYS_close, tx), 0);
	return CONF_PASS;
}

/* The DF bit of the next datagram @tx sends to @to, as @raw sees it. */
static long sent_df(long raw, long tx, const struct in_addr4 *to)
{
	uint8_t buf[64];
	long n;

	if (S6(SYS_sendto, tx, "df", 2, 0, to, sizeof(*to)) != 2)
		return -1;
	n = S6(SYS_recvfrom, raw, buf, sizeof(buf), MSG_DONTWAIT, 0, 0);
	if (n < 28 || !rt_memeq(buf + 22, &to->port, 2))
		return -1;
	return (buf[6] & IP_DF_) != 0;
}

/*
 * IP_MTU_DISCOVER (Linux do_ip_setsockopt(), __ip_make_skb()): starts as
 * IP_PMTUDISC_WANT, takes IP_PMTUDISC_DONT to IP_PMTUDISC_OMIT and else
 * EINVAL. DONT sends without DF, DO with it.
 */
int sock_ip_mtu_discover(void)
{
	struct in_addr4 to;
	long rx, tx, raw;
	int v;

	CHECK(udp_lo_pair(&rx, &tx, &to) == 0);
	EXPECT(int_opt(tx, IPPROTO_IP, IP_MTU_DISCOVER_), IP_PMTUDISC_WANT_);
	for (v = IP_PMTUDISC_DONT_; v <= IP_PMTUDISC_OMIT_; v++)
	{
		EXPECT(set_int_opt(tx, IPPROTO_IP, IP_MTU_DISCOVER_, v), 0);
		EXPECT(int_opt(tx, IPPROTO_IP, IP_MTU_DISCOVER_), v);
	}
	EXPECT_ERR(set_int_opt(tx, IPPROTO_IP, IP_MTU_DISCOVER_, IP_PMTUDISC_OMIT_ + 1), EINVAL);
	EXPECT_ERR(set_int_opt(tx, IPPROTO_IP, IP_MTU_DISCOVER_, -1), EINVAL);
	EXPECT(int_opt(tx, IPPROTO_IP, IP_MTU_DISCOVER_), IP_PMTUDISC_OMIT_);

	OK(raw, S3(SYS_socket, AF_INET, SOCK_RAW, IPPROTO_UDP));
	EXPECT(set_int_opt(tx, IPPROTO_IP, IP_MTU_DISCOVER_, IP_PMTUDISC_DONT_), 0);
	EXPECT(sent_df(raw, tx, &to), 0);
	EXPECT(set_int_opt(tx, IPPROTO_IP, IP_MTU_DISCOVER_, IP_PMTUDISC_DO_), 0);
	EXPECT(sent_df(raw, tx, &to), 1);
	EXPECT(S1(SYS_close, raw), 0);
	EXPECT(S1(SYS_close, rx), 0);
	EXPECT(S1(SYS_close, tx), 0);
	return CONF_PASS;
}

#define PING_RANGE "/proc/sys/net/ipv4/ping_group_range"
#define ICMP_ECHO_ 8
#define ICMP_ECHOREPLY_ 0
#define ICMP_TIMESTAMP_ 13

long conf_ping_range(const char *range)
{
	return sysfs_write(PING_RANGE, range);
}

/* Does /proc/sys/net/ipv4/ping_group_range read @want? */
static int ping_range_is(const char *want)
{
	char text[64];
	long fd = S4(SYS_openat, AT_FDCWD, PING_RANGE, O_RDONLY, 0);
	long n;

	if (fd < 0)
		return 0;
	n = S3(SYS_read, fd, text, sizeof(text));
	(void)S1(SYS_close, fd);
	return n == (long)rt_strlen(want) && rt_memeq(text, want, (size_t)n);
}

/* An echo reply of @len bytes for @id and @seq on @fd within a second. */
static long ping_reply(long fd, uint8_t *buf, long len, struct in_addr4 *from)
{
	unsigned int alen = sizeof(*from);
	long deadline = rt_now_ms() + 1000;
	long n;

	while ((n = S6(SYS_recvfrom, fd, buf, len, MSG_DONTWAIT, from, &alen)) == -EAGAIN &&
	       rt_now_ms() < deadline)
		rt_sleep_ms(10);
	return n;
}

static int sock_ping_dgram_body(void)
{
	struct in_addr4 to = loopback(0), me, from;
	uint8_t req[16] = { ICMP_ECHO_, 0, 0, 0, 0x99, 0x99, 0, 7 };
	uint8_t got[64];
	unsigned int len = sizeof(me);
	long fd, fd2, fd3;

	EXPECT_ERR(S3(SYS_socket, AF_INET, SOCK_DGRAM, IPPROTO_ICMP), EACCES);
	EXPECT(conf_ping_range("5 2\n"), 4);
	CHECK(ping_range_is("1\t0\n"));
	EXPECT_ERR(S3(SYS_socket, AF_INET, SOCK_DGRAM, IPPROTO_ICMP), EACCES);
	EXPECT_ERR(conf_ping_range("0 4294967295"), EINVAL);
	EXPECT(conf_ping_range("0 0"), 3);
	CHECK(ping_range_is("0\t0\n"));

	OK(fd, S3(SYS_socket, AF_INET, SOCK_DGRAM, IPPROTO_ICMP));
	EXPECT(int_opt(fd, SOL_SOCKET, SO_PROTOCOL), IPPROTO_ICMP);
	EXPECT(S3(SYS_getsockname, fd, &me, &len), 0);
	EXPECT(me.port, 0);
	rt_copy(req + 8, "ir0-ping", 8);
	EXPECT(S6(SYS_sendto, fd, req, sizeof(req), 0, &to, sizeof(to)), (long)sizeof(req));
	len = sizeof(me);
	EXPECT(S3(SYS_getsockname, fd, &me, &len), 0);
	CHECK(me.port != 0);
	EXPECT(ping_reply(fd, got, sizeof(got), &from), (long)sizeof(req));
	EXPECT(got[0], ICMP_ECHOREPLY_);
	EXPECT(got[1], 0);
	CHECK(rt_memeq(got + 4, &me.port, 2));
	CHECK(got[6] == 0 && got[7] == 7 && rt_memeq(got + 8, "ir0-ping", 8));
	EXPECT(from.addr, to.addr);
	EXPECT(from.port, 0);

	req[0] = ICMP_TIMESTAMP_;
	EXPECT_ERR(S6(SYS_sendto, fd, req, sizeof(req), 0, &to, sizeof(to)), EINVAL);
	req[0] = ICMP_ECHO_;
	EXPECT_ERR(S6(SYS_sendto, fd, req, 4, 0, &to, sizeof(to)), EINVAL);
	EXPECT_ERR(S6(SYS_sendto, fd, req, sizeof(req), 0, 0, 0), EDESTADDRREQ);

	/* The identifier is the bound port, which one socket holds. */
	OK(fd2, S3(SYS_socket, AF_INET, SOCK_DGRAM, IPPROTO_ICMP));
	OK(fd3, S3(SYS_socket, AF_INET, SOCK_DGRAM, IPPROTO_ICMP));
	me = loopback(4242);
	EXPECT(S3(SYS_bind, fd2, &me, sizeof(me)), 0);
	EXPECT_ERR(S3(SYS_bind, fd3, &me, sizeof(me)), EADDRINUSE);
	EXPECT(S3(SYS_connect, fd2, &to, sizeof(to)), 0);
	EXPECT(S3(SYS_write, fd2, req, sizeof(req)), (long)sizeof(req));
	EXPECT(ping_reply(fd2, got, sizeof(got), &from), (long)sizeof(req));
	CHECK(got[0] == ICMP_ECHOREPLY_ && got[4] == 4242 >> 8 && got[5] == (4242 & 0xff));
	EXPECT(S6(SYS_recvfrom, fd, got, sizeof(got), MSG_DONTWAIT, 0, 0), -EAGAIN);
	EXPECT(S1(SYS_close, fd3), 0);
	EXPECT(S1(SYS_close, fd2), 0);
	EXPECT(S1(SYS_close, fd), 0);

	/* The range is checked when the socket is made. */
	EXPECT(conf_ping_range("1 0"), 3);
	EXPECT_ERR(S3(SYS_socket, AF_INET, SOCK_DGRAM, IPPROTO_ICMP), EACCES);
	return CONF_PASS;
}

/*
 * Ping sockets (Linux net/ipv4/ping.c): SOCK_DGRAM with IPPROTO_ICMP, for
 * the groups of net.ipv4.ping_group_range, which starts as "1 0": nobody,
 * root included. A range that ends below its start is "1 0" again. Only
 * echo requests go; the identifier is the socket's port, picked on the
 * first send, and the echo reply for it is what recv(2) reads, from the
 * address it came from, port 0.
 */
int sock_ping_dgram(void)
{
	int r;

	if (!ping_range_is("1\t0\n"))
		return CONF_FAIL;
	r = sock_ping_dgram_body();
	(void)conf_ping_range("1 0");
	return r;
}

#define IP_TTL_ 2
#define IP_RECVTTL_ 12

/*
 * sendmsg(2) of @len bytes at @data to @to with @clen bytes of control
 * messages at @ctl.
 */
static long send_ctl(long fd, const void *data, long len, const void *to, unsigned int tolen,
		     const void *ctl, size_t clen)
{
	struct iovec iov = { (void *)data, (size_t)len };
	struct msghdr m;

	memset(&m, 0, sizeof(m));
	m.msg_name = (void *)to;
	m.msg_namelen = tolen;
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = (void *)ctl;
	m.msg_controllen = clen;
	return S3(SYS_sendmsg, fd, &m, 0);
}

/* One control message of @level, @type and @len bytes of @data at @buf. */
static size_t put_ctl(void *buf, int level, int type, const void *data, size_t len)
{
	struct cmsghdr *c = buf;

	memset(buf, 0, CMSG_SPACE(len));
	c->cmsg_level = level;
	c->cmsg_type = type;
	c->cmsg_len = CMSG_LEN(len);
	rt_copy(CMSG_DATA(c), data, len);
	return CMSG_SPACE(len);
}

/*
 * The TOS and TTL of the next datagram to @to that @raw sees, as
 * tos << 8 | ttl, or -1.
 */
static long seen_tos_ttl(long raw, const struct in_addr4 *to)
{
	uint8_t buf[64];
	long n;

	while ((n = S6(SYS_recvfrom, raw, buf, sizeof(buf), MSG_DONTWAIT, 0, 0)) >= 28)
		if (rt_memeq(buf + 22, &to->port, 2))
			return buf[1] << 8 | buf[8];
	return -1;
}

/*
 * Control messages of sendmsg(2) on an AF_INET datagram socket (Linux
 * ip_cmsg_send()): IP_TOS (an int, or one byte) and IP_TTL set those of
 * that datagram only; IP_PKTINFO picks its source (ipi_spec_dst) and
 * interface. A bad value, another length, an interface that is not there
 * (ENODEV), a source that is not ours (ENETUNREACH, Linux
 * ip_route_output_key_hash_rcu()) or an unknown type are errors;
 * messages of another level are not for IP. IP_RECVTTL brings the TTL
 * of each datagram received.
 */
int sock_ip_cmsg_send(void)
{
	union
	{
		struct cmsghdr h;
		char b[CMSG_SPACE(12) + CMSG_SPACE(4) * 2];
	} ctl;
	struct in_addr4 to;
	unsigned int pi[3];
	char buf[8];
	uint8_t tos8 = 0x30;
	int v;
	size_t n;
	long rx, tx, raw;

	CHECK(udp_lo_pair(&rx, &tx, &to) == 0);
	OK(raw, S3(SYS_socket, AF_INET, SOCK_RAW, IPPROTO_UDP));
	v = TOS_TEST;
	n = put_ctl(&ctl, IPPROTO_IP, IP_TOS_, &v, 4);
	v = 9;
	n += put_ctl(ctl.b + n, IPPROTO_IP, IP_TTL_, &v, 4);
	EXPECT(send_ctl(tx, "c1", 2, &to, sizeof(to), &ctl, n), 2);
	EXPECT(seen_tos_ttl(raw, &to), TOS_TEST << 8 | 9);
	EXPECT(S6(SYS_sendto, tx, "c2", 2, 0, &to, sizeof(to)), 2);
	EXPECT(seen_tos_ttl(raw, &to), 64);
	n = put_ctl(&ctl, IPPROTO_IP, IP_TOS_, &tos8, 1);
	EXPECT(send_ctl(tx, "c3", 2, &to, sizeof(to), &ctl, n), 2);
	EXPECT(seen_tos_ttl(raw, &to), 0x30 << 8 | 64);

	v = 256;
	n = put_ctl(&ctl, IPPROTO_IP, IP_TOS_, &v, 4);
	EXPECT_ERR(send_ctl(tx, "e", 1, &to, sizeof(to), &ctl, n), EINVAL);
	v = 0;
	n = put_ctl(&ctl, IPPROTO_IP, IP_TTL_, &v, 4);
	EXPECT_ERR(send_ctl(tx, "e", 1, &to, sizeof(to), &ctl, n), EINVAL);
	n = put_ctl(&ctl, IPPROTO_IP, IP_TTL_, &tos8, 1);
	EXPECT_ERR(send_ctl(tx, "e", 1, &to, sizeof(to), &ctl, n), EINVAL);
	v = 1;
	n = put_ctl(&ctl, IPPROTO_IP, IP_RECVTTL_, &v, 4);
	EXPECT_ERR(send_ctl(tx, "e", 1, &to, sizeof(to), &ctl, n), EINVAL);
	n = put_ctl(&ctl, IPPROTO_TCP, 1, &v, 4);
	EXPECT(send_ctl(tx, "ok", 2, &to, sizeof(to), &ctl, n), 2);

	pi[0] = LOOPBACK_IFINDEX_;
	pi[1] = to.addr;
	pi[2] = 0;
	n = put_ctl(&ctl, IPPROTO_IP, IP_PKTINFO_, pi, 12);
	EXPECT(send_ctl(tx, "pi", 2, &to, sizeof(to), &ctl, n), 2);
	pi[0] = 9999;
	n = put_ctl(&ctl, IPPROTO_IP, IP_PKTINFO_, pi, 12);
	EXPECT_ERR(send_ctl(tx, "e", 1, &to, sizeof(to), &ctl, n), ENODEV);
	pi[0] = 0;
	pi[1] = __builtin_bswap32(0xc0000201U);	/* 192.0.2.1, TEST-NET-1 */
	n = put_ctl(&ctl, IPPROTO_IP, IP_PKTINFO_, pi, 12);
	EXPECT_ERR(send_ctl(tx, "e", 1, &to, sizeof(to), &ctl, n), ENETUNREACH);
	n = put_ctl(&ctl, IPPROTO_IP, IP_PKTINFO_, pi, 8);
	EXPECT_ERR(send_ctl(tx, "e", 1, &to, sizeof(to), &ctl, n), EINVAL);

	/* What was sent arrived; the errors sent nothing. */
	for (v = 0; v < 5; v++)
		EXPECT(S6(SYS_recvfrom, rx, buf, sizeof(buf), MSG_DONTWAIT, 0, 0), 2);
	EXPECT(S6(SYS_recvfrom, rx, buf, sizeof(buf), MSG_DONTWAIT, 0, 0), -EAGAIN);

	/* IP_RECVTTL brings the TTL of each datagram, an int. */
	EXPECT(set_int_opt(rx, IPPROTO_IP, IP_RECVTTL_, 1), 0);
	EXPECT(int_opt(rx, IPPROTO_IP, IP_RECVTTL_), 1);
	v = 9;
	n = put_ctl(&ctl, IPPROTO_IP, IP_TTL_, &v, 4);
	EXPECT(send_ctl(tx, "tt", 2, &to, sizeof(to), &ctl, n), 2);
	EXPECT(recv_ctl(rx, buf, sizeof(buf), &ctl, sizeof(ctl), &n, &v), 2);
	EXPECT((long)n, (long)CMSG_SPACE(4));
	EXPECT(ctl.h.cmsg_level, IPPROTO_IP);
	EXPECT(ctl.h.cmsg_type, IP_TTL_);
	EXPECT((long)ctl.h.cmsg_len, (long)CMSG_LEN(4));
	rt_copy(&v, CMSG_DATA(&ctl.h), 4);
	EXPECT(v, 9);
	EXPECT(S1(SYS_close, raw), 0);
	EXPECT(S1(SYS_close, rx), 0);
	EXPECT(S1(SYS_close, tx), 0);
	return CONF_PASS;
}
