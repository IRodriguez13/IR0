/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The socket calls of a static i386 program, direct and by socketcall(2),
 * for cases_x86_ia32.c: argv[1] says which part to run.
 */

#include "ia32.h"
#include <linux/net.h>

#define EBADF_		9
#define EAGAIN_		11
#define EFAULT_		14
#define EINVAL_		22

#define AF_UNIX_	1
#define AF_INET_	2
#define AF_NETLINK_	16
#define STREAM		1
#define DGRAM		2
#define SOL_SOCKET_	1
#define SO_PASSCRED_	16
#define SO_RCVTIMEO_	20
#define SO_ATTACH_FILTER_ 26
#define SO_TIMESTAMP_	29
#define SO_TIMESTAMP_NEW_ 63
#define SO_RCVTIMEO_NEW_ 66
#define SCM_RIGHTS_	1
#define SCM_CREDS_	2
#define DONTWAIT	0x40
#define CTRUNC		0x8
#define GUARD		0x5a5a5a5aU
#define BAD		0xfffffff8U
#define MS		1000000

struct iov
{
	const void *base;
	uint32_t len;
};

struct msg
{
	void *name;
	uint32_t namelen;
	struct iov *iov;
	uint32_t iovlen;
	void *control;
	uint32_t controllen;
	int32_t flags;
};

struct mmsg
{
	struct msg hdr;
	uint32_t len;
};

struct cmsg
{
	uint32_t len;
	int32_t level;
	int32_t type;
	uint32_t data[5];
};

struct sockaddr4
{
	uint16_t family;
	uint16_t port;
	uint32_t addr;
	uint32_t zero[2];
};

struct ifreq32
{
	char name[16];
	uint32_t u[4];
};

__asm__(".text\n"
	".globl _start\n"
	"_start:\n"
	"	mov %esp, %eax\n"
	"	and $-16, %esp\n"
	"	sub $12, %esp\n"
	"	push %eax\n"
	"	call start_c\n"
	"	hlt\n");

static long call(int nr, long a, long b, long c, long d, long e, long f)
{
	long args[6] = { a, b, c, d, e, f };

	return SC3(__NR_socketcall, nr, args, 0);
}

static void clear(void *p, uint32_t n)
{
	volatile char *c = p;

	while (n--)
		*c++ = 0;
}

static void pair(int type, int fd[2])
{
	CHECK(SC(__NR_socketpair, AF_UNIX_, type, 0, fd, 0, 0) == 0);
}

/* A message with descriptors and credentials, both ways of sending it. */
static void run_msg(void)
{
	char buf[8] = { 0 };
	struct iov out[2] = { { "ab", 2 }, { "cd", 2 } };
	struct iov in = { buf, sizeof(buf) };
	struct cmsg c[4];
	struct msg m;
	int fd[2];
	int one = 1;
	int p[2];
	int i;

	CHECK(SC3(__NR_pipe, p, 0, 0) == 0);
	pair(DGRAM, fd);
	CHECK(SC(__NR_setsockopt, fd[1], SOL_SOCKET_, SO_PASSCRED_, &one, 4,
		 0) == 0);
	for (i = 0; i < 2; i++)
	{
		clear(&m, sizeof(m));
		clear(c, sizeof(c));
		m.iov = out;
		m.iovlen = 2;
		m.control = c;
		m.controllen = 20;
		c[0].len = 20;
		c[0].level = SOL_SOCKET_;
		c[0].type = SCM_RIGHTS_;
		c[0].data[0] = (uint32_t)p[0];
		c[0].data[1] = (uint32_t)p[1];
		if (i == 0)
			CHECK(SC3(__NR_sendmsg, fd[0], &m, 0) == 4);
		else
			CHECK(call(SYS_SENDMSG, fd[0], (long)&m, 0, 0, 0, 0) ==
			      4);
		clear(c, sizeof(c));
		((uint32_t *)c)[11] = GUARD;
		m.iov = &in;
		m.iovlen = 1;
		m.controllen = 80;
		m.flags = -1;
		if (i == 0)
			CHECK(SC3(__NR_recvmsg, fd[1], &m, 0) == 4);
		else
			CHECK(call(SYS_RECVMSG, fd[1], (long)&m, 0, 0, 0, 0) ==
			      4);
		CHECK(buf[0] == 'a' && buf[3] == 'd' && m.flags == 0);
		/* 12 bytes of header and 12 of struct ucred, then 12 and 8. */
		CHECK(m.controllen == 44);
		CHECK(c[0].len == 24 && c[0].type == SCM_CREDS_ &&
		      c[0].data[0] == (uint32_t)SC3(__NR_getpid, 0, 0, 0));
		CHECK(((uint32_t *)c)[6] == 20 &&
		      ((uint32_t *)c)[8] == SCM_RIGHTS_);
		CHECK(((uint32_t *)c)[11] == GUARD);
		CHECK(SC3(__NR_write, ((uint32_t *)c)[10], "x", 1) == 1);
		CHECK(SC3(__NR_read, ((uint32_t *)c)[9], buf, 1) == 1 &&
		      buf[0] == 'x');
		CHECK(SC3(__NR_close, ((uint32_t *)c)[9], 0, 0) == 0);
		CHECK(SC3(__NR_close, ((uint32_t *)c)[10], 0, 0) == 0);
	}
}

/* Control data with room for part of it, and lengths that lie. */
static void run_control(void)
{
	static uint32_t big[33000];
	char buf[8] = { 0 };
	struct iov iov = { buf, 1 };
	struct cmsg c[2];
	struct msg m;
	int fd[2];
	int p[2];
	unsigned int i;

	/* The lengths of a message and of its buffer that are EINVAL. */
	static const uint32_t bad[][2] = {
		{ 0, 16 },	    { 11, 16 },		{ 17, 16 },
		{ 0x80000000U, 16 }, { 0xffffffffU, 16 }, { 16, 1 },
		{ 16, 11 },
	};

	CHECK(SC3(__NR_pipe, p, 0, 0) == 0);
	pair(DGRAM, fd);
	clear(&m, sizeof(m));
	clear(c, sizeof(c));
	m.iov = &iov;
	m.iovlen = 1;
	m.control = c;
	c[0].level = SOL_SOCKET_;
	c[0].type = SCM_RIGHTS_;
	c[0].data[0] = (uint32_t)p[0];
	c[0].data[1] = (uint32_t)p[1];
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
	{
		c[0].len = bad[i][0];
		m.controllen = bad[i][1];
		CHECK(SC3(__NR_sendmsg, fd[0], &m, 0) == -EINVAL_);
	}
	/* The second message is not one. */
	c[0].len = 16;
	((uint32_t *)c)[4] = 4;
	((uint32_t *)c)[5] = SOL_SOCKET_;
	((uint32_t *)c)[6] = SCM_RIGHTS_;
	m.controllen = 28;
	CHECK(SC3(__NR_sendmsg, fd[0], &m, 0) == -EINVAL_);
	c[0].data[0] = 999;
	m.controllen = 16;
	CHECK(SC3(__NR_sendmsg, fd[0], &m, 0) == -EBADF_);
	m.control = (void *)BAD;
	CHECK(SC3(__NR_sendmsg, fd[0], &m, 0) == -EFAULT_);
	m.control = big;
	m.controllen = 0x7fffffff;
	CHECK(SC3(__NR_sendmsg, fd[0], &m, 0) < 0);
	/* Nothing went out. */
	CHECK(SC(__NR_recvfrom, fd[1], buf, 8, DONTWAIT, 0, 0) == -EAGAIN_);

	/* Room for one descriptor of the two. */
	m.control = c;
	c[0].len = 20;
	c[0].data[0] = (uint32_t)p[0];
	c[0].data[1] = (uint32_t)p[1];
	m.controllen = 20;
	CHECK(SC3(__NR_sendmsg, fd[0], &m, 0) == 1);
	clear(c, sizeof(c));
	c[0].data[1] = GUARD;
	m.controllen = 16;
	CHECK(SC3(__NR_recvmsg, fd[1], &m, 0) == 1);
	CHECK(m.flags == CTRUNC && m.controllen == 16 && c[0].len == 16);
	CHECK(c[0].data[0] > 2 && c[0].data[1] == GUARD);

	CHECK(SC3(__NR_sendmsg, fd[0], BAD - 16, 0) == -EFAULT_);
	CHECK(SC3(__NR_recvmsg, fd[1], BAD, DONTWAIT) == -EFAULT_);
	m.control = 0;
	m.controllen = 0;
	m.iov = (struct iov *)BAD;
	m.iovlen = 2;
	CHECK(SC3(__NR_sendmsg, fd[0], &m, 0) == -EFAULT_);
	iov.len = 0x80000000U;
	m.iov = &iov;
	m.iovlen = 1;
	CHECK(SC3(__NR_sendmsg, fd[0], &m, 0) == -EINVAL_);
}

/* Several messages a call, and their time in both layouts. */
static void run_mmsg(void)
{
	char buf[2][4] = { { 0 } };
	struct iov out[2] = { { "a", 1 }, { "bcd", 3 } };
	struct iov in[2] = { { buf[0], 4 }, { buf[1], 4 } };
	struct mmsg v[3];
	int32_t t32[2] = { 0, 20 * MS };
	uint32_t t64[4] = { 0, 0, 20 * MS, GUARD };
	int32_t tv[2] = { 0, 20000 };
	int fd[2];
	int i;

	pair(DGRAM, fd);
	for (i = 0; i < 2; i++)
	{
		clear(v, sizeof(v));
		v[0].hdr.iov = &out[0];
		v[1].hdr.iov = &out[1];
		v[0].hdr.iovlen = v[1].hdr.iovlen = 1;
		CHECK(SC(__NR_sendmmsg, fd[0], v, 2, 0, 0, 0) == 2);
		CHECK(v[0].len == 1 && v[1].len == 3);
		v[0].hdr.iov = &in[0];
		v[1].hdr.iov = &in[1];
		v[0].len = v[1].len = 0;
		v[2].hdr.iov = (struct iov *)GUARD;
		if (i == 0)
			CHECK(SC(__NR_recvmmsg, fd[1], v, 2, 0, t32, 0) == 2);
		else
			CHECK(SC(__NR_recvmmsg_time64, fd[1], v, 2, 0, t64,
				 0) == 2);
		CHECK(v[0].len == 1 && v[1].len == 3 && buf[1][2] == 'd');
		CHECK((uint32_t)v[2].hdr.iov == GUARD);
	}
	/* What was left of each time. */
	CHECK(t32[0] == 0 && t32[1] > 0 && t32[1] <= 20 * MS);
	CHECK(t64[1] == 0 && t64[2] > 0 && t64[2] <= 20 * MS && t64[3] == 0);
	CHECK(SC(__NR_setsockopt, fd[1], SOL_SOCKET_, SO_RCVTIMEO_, tv, 8,
		 0) == 0);
	t32[1] = -1;
	CHECK(SC(__NR_recvmmsg, fd[1], v, 1, 0, t32, 0) == -EINVAL_);
	t32[1] = 0;
	CHECK(call(SYS_RECVMMSG, fd[1], (long)v, 1, 0, (long)t32, 0) ==
	      -EAGAIN_);
	CHECK(SC(__NR_recvmmsg_time64, fd[1], v, 1, 0, BAD, 0) == -EFAULT_);
}

/* The options with a structure that is not the same. */
static void run_sockopt(void)
{
	/* ret #0: nothing passes. */
	static const uint32_t drop[2] = { 0x06, 0 };
	struct
	{
		uint16_t len;
		const uint32_t *filter;
	} prog = { 1, drop };
	int32_t tv[3] = { 5, 250000, (int32_t)GUARD };
	uint32_t tv64[5] = { 0, 0, 0, 0, GUARD };
	uint32_t len = 8;
	uint32_t ctl[12];
	char buf[4];
	struct iov in = { buf, 4 };
	struct msg m;
	int one = 1;
	int fd[2];

	pair(DGRAM, fd);
	CHECK(SC(__NR_setsockopt, fd[1], SOL_SOCKET_, SO_RCVTIMEO_, tv, 8,
		 0) == 0);
	tv[0] = tv[1] = 0;
	CHECK(SC(__NR_getsockopt, fd[1], SOL_SOCKET_, SO_RCVTIMEO_, tv, &len,
		 0) == 0);
	CHECK(len == 8 && tv[0] == 5 && tv[1] == 250000 &&
	      tv[2] == (int32_t)GUARD);
	len = 16;
	CHECK(SC(__NR_getsockopt, fd[1], SOL_SOCKET_, SO_RCVTIMEO_NEW_, tv64,
		 &len, 0) == 0);
	CHECK(len == 16 && tv64[0] == 5 && tv64[1] == 0 &&
	      tv64[2] == 250000 && tv64[3] == 0 && tv64[4] == GUARD);
	/* Room for the seconds only. */
	len = 4;
	tv[0] = 0;
	tv[1] = 77;
	CHECK(call(SYS_GETSOCKOPT, fd[1], SOL_SOCKET_, SO_RCVTIMEO_, (long)tv,
		   (long)&len, 0) == 0);
	CHECK(len == 4 && tv[0] == 5 && tv[1] == 77);
	CHECK(SC(__NR_setsockopt, fd[1], SOL_SOCKET_, SO_RCVTIMEO_, tv, 7,
		 0) == -EINVAL_);
	tv64[2] = 20000;
	tv64[0] = 0;
	CHECK(SC(__NR_setsockopt, fd[1], SOL_SOCKET_, SO_RCVTIMEO_NEW_, tv64,
		 16, 0) == 0);
	CHECK(SC(__NR_recvfrom, fd[1], buf, 4, 0, 0, 0) == -EAGAIN_);

	clear(&m, sizeof(m));
	m.iov = &in;
	m.iovlen = 1;
	m.control = ctl;
	m.controllen = sizeof(ctl);
	CHECK(SC(__NR_setsockopt, fd[1], SOL_SOCKET_, SO_TIMESTAMP_, &one, 4,
		 0) == 0);
	CHECK(call(SYS_SEND, fd[0], (long)"a", 1, 0, 0, 0) == 1);
	CHECK(SC3(__NR_recvmsg, fd[1], &m, 0) == 1);
	CHECK(m.controllen == 20 && ctl[0] == 20 && ctl[2] == SO_TIMESTAMP_ &&
	      ctl[3] > 1000000000 && ctl[4] < 1000000);
	CHECK(SC(__NR_setsockopt, fd[1], SOL_SOCKET_, SO_TIMESTAMP_NEW_, &one,
		 4, 0) == 0);
	m.controllen = sizeof(ctl);
	CHECK(SC(__NR_sendto, fd[0], "a", 1, 0, 0, 0) == 1);
	CHECK(SC3(__NR_recvmsg, fd[1], &m, 0) == 1);
	CHECK(m.controllen == 28 && ctl[0] == 28 &&
	      ctl[2] == SO_TIMESTAMP_NEW_ && ctl[3] > 1000000000 &&
	      ctl[4] == 0 && ctl[5] < 1000000 && ctl[6] == 0);

	fd[0] = (int)SC3(__NR_socket, AF_NETLINK_, DGRAM, 0);
	CHECK(fd[0] > 0);
	CHECK(SC(__NR_setsockopt, fd[0], SOL_SOCKET_, SO_ATTACH_FILTER_,
		 &prog, 16, 0) == -EINVAL_);
	CHECK(SC(__NR_setsockopt, fd[0], SOL_SOCKET_, SO_ATTACH_FILTER_,
		 &prog, 8, 0) == 0);
	prog.filter = (const uint32_t *)BAD;
	CHECK(SC(__NR_setsockopt, fd[0], SOL_SOCKET_, SO_ATTACH_FILTER_,
		 &prog, 8, 0) == -EFAULT_);
}

/* A connection by socketcall(2) alone, and calls that are none. */
static void run_socketcall(void)
{
	struct sockaddr4 a = { AF_INET_, 0, 0x0100007f, { 0, 0 } };
	uint32_t len = sizeof(a);
	char buf[4] = { 0 };
	long srv;
	long cli;
	long acc;

	srv = call(SYS_SOCKET, AF_INET_, STREAM, 0, 0, 0, 0);
	CHECK(srv > 0);
	CHECK(call(SYS_BIND, srv, (long)&a, sizeof(a), 0, 0, 0) == 0);
	CHECK(call(SYS_LISTEN, srv, 1, 0, 0, 0, 0) == 0);
	CHECK(call(SYS_GETSOCKNAME, srv, (long)&a, (long)&len, 0, 0, 0) == 0);
	CHECK(len == sizeof(a) && a.port != 0);
	cli = call(SYS_SOCKET, AF_INET_, STREAM, 0, 0, 0, 0);
	CHECK(call(SYS_CONNECT, cli, (long)&a, sizeof(a), 0, 0, 0) == 0);
	acc = call(SYS_ACCEPT, srv, 0, 0, 0, 0, 0);
	CHECK(acc > 0);
	CHECK(call(SYS_SENDTO, cli, (long)"xyz", 3, 0, 0, 0) == 3);
	CHECK(call(SYS_RECVFROM, acc, (long)buf, 4, 0, 0, 0) == 3 &&
	      buf[2] == 'z');
	CHECK(call(SYS_GETPEERNAME, cli, (long)&a, (long)&len, 0, 0, 0) == 0);
	CHECK(call(SYS_SHUTDOWN, cli, 1, 0, 0, 0, 0) == 0);
	CHECK(call(SYS_RECV, acc, (long)buf, 4, 0, 0, 0) == 0);
	CHECK(call(0, 0, 0, 0, 0, 0, 0) == -EINVAL_);
	CHECK(call(21, 0, 0, 0, 0, 0, 0) == -EINVAL_);
	CHECK(call(-1, 0, 0, 0, 0, 0, 0) == -EINVAL_);
	CHECK(SC3(__NR_socketcall, SYS_SOCKET, BAD, 0) == -EFAULT_);
	CHECK(call(SYS_SEND, acc, BAD, 64, DONTWAIT, 0, 0) == -EFAULT_);
}

/* The requests of netdevice(7) with a struct ifreq of 32 bytes. */
static void run_ifreq(void)
{
	struct ifreq32 r[9];
	struct
	{
		int32_t len;
		void *buf;
	} conf = { sizeof(r) - sizeof(r[0]), r };
	struct ifreq32 lo[2];
	long fd = SC3(__NR_socket, AF_INET_, DGRAM, 0);
	int i;

	clear(lo, sizeof(lo));
	lo[0].name[0] = 'l';
	lo[0].name[1] = 'o';
	lo[1].name[0] = 'G';
	CHECK(SC3(__NR_ioctl, fd, 0x8913, lo) == 0 && (lo[0].u[0] & 8));
	CHECK(SC3(__NR_ioctl, fd, 0x8915, lo) == 0 && lo[0].u[1] == 0x0100007f);
	CHECK(SC3(__NR_ioctl, fd, 0x8933, lo) == 0 && lo[0].u[0] == 1);
	lo[0].name[0] = 0;
	CHECK(SC3(__NR_ioctl, fd, 0x8910, lo) == 0 && lo[0].name[1] == 'o');
	CHECK(lo[1].name[0] == 'G' && lo[1].name[1] == 0);
	clear(r, sizeof(r));
	r[8].name[0] = 'G';
	CHECK(SC3(__NR_ioctl, fd, 0x8912, &conf) == 0);
	CHECK(conf.len >= 32 && conf.len % 32 == 0 && conf.buf == r);
	for (i = 0; r[i].name[0] != 'l' || r[i].name[1] != 'o'; i++)
		CHECK(i < conf.len / 32 - 1);
	CHECK(r[i].u[1] == 0x0100007f);
	CHECK(r[8].name[0] == 'G');
	conf.buf = 0;
	CHECK(SC3(__NR_ioctl, fd, 0x8912, &conf) == 0 && conf.len >= 32);
	CHECK(SC3(__NR_ioctl, fd, 0x8913, BAD) == -EFAULT_);
}

static __attribute__((used, noreturn)) void start_c(uint32_t *sp)
{
	const char *what = sp[0] > 1 ? (const char *)sp[2] : "";

	if (same(what, "msg"))
		run_msg();
	else if (same(what, "control"))
		run_control();
	else if (same(what, "mmsg"))
		run_mmsg();
	else if (same(what, "sockopt"))
		run_sockopt();
	else if (same(what, "socketcall"))
		run_socketcall();
	else if (same(what, "ifreq"))
		run_ifreq();
	else
		fail(__FILE__, __LINE__);
	SC3(__NR_write, 1, "# ia32net ok\n", length("# ia32net ok\n"));
	quit(0);
}
