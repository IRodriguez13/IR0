/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_inet6.c
 * Description: Conformance cases for AF_INET6 sockets. Expected results
 *              follow Linux (net/ipv6/af_inet6.c, datagram.c, ipv6_sockglue.c,
 *              tcp_ipv6.c, udp.c) and ipv6(7).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <sys/socket.h>
#include <netinet/in.h>
#include <string.h>

#define SOL_IPV6_ 41
#define IPV6_V6ONLY_ 26
#define IPV6_UNICAST_HOPS_ 16

static struct sockaddr_in6 in6(const struct in6_addr *addr, int port)
{
	struct sockaddr_in6 a;

	memset(&a, 0, sizeof(a));
	a.sin6_family = AF_INET6;
	a.sin6_port = __builtin_bswap16((unsigned short)port);
	if (addr)
		a.sin6_addr = *addr;
	return a;
}

static struct sockaddr_in6 lo6(int port)
{
	return in6(&in6addr_loopback, port);
}

/* ::ffff:127.0.0.1 */
static struct sockaddr_in6 mapped_lo(int port)
{
	struct sockaddr_in6 a = in6(0, port);

	a.sin6_addr.s6_addr[10] = 0xff;
	a.sin6_addr.s6_addr[11] = 0xff;
	a.sin6_addr.s6_addr[12] = 127;
	a.sin6_addr.s6_addr[15] = 1;
	return a;
}

static struct sockaddr_in lo4(int port)
{
	struct sockaddr_in a;

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = __builtin_bswap16((unsigned short)port);
	a.sin_addr.s_addr = __builtin_bswap32(0x7f000001U);
	return a;
}

static int port_of(const struct sockaddr_in6 *a)
{
	return __builtin_bswap16(a->sin6_port);
}

/* The bound name of @fd, which must be a whole sockaddr_in6. */
static long name6(long fd, struct sockaddr_in6 *a, int peer)
{
	socklen_t len = sizeof(*a) + 4;
	long r;

	memset(a, 0x55, sizeof(*a));
	r = S3(peer ? SYS_getpeername : SYS_getsockname, fd, a, &len);
	if (r == 0 && (len != sizeof(*a) || a->sin6_family != AF_INET6))
		return -1000;
	return r;
}

/*
 * UDP over ::1: a socket bound to [::1]:0 gets a port; a datagram from a
 * second socket arrives with that socket's address as sockaddr_in6; once
 * connected the peer is named. A name shorter than SIN6_LEN_RFC2133 is
 * EINVAL, a sockaddr_in to bind(2) of an AF_INET6 socket too.
 */
int inet6_udp_loopback(void)
{
	struct sockaddr_in6 a = lo6(0);
	struct sockaddr_in6 b;
	struct sockaddr_in6 from;
	struct sockaddr_in v4 = lo4(0);
	socklen_t flen = sizeof(from);
	char buf[16];
	long rx;
	long tx;

	OK(rx, S3(SYS_socket, AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0));
	OK(tx, S3(SYS_socket, AF_INET6, SOCK_DGRAM, IPPROTO_UDP));
	EXPECT(S3(SYS_bind, rx, &a, 8), -EINVAL);
	EXPECT(S3(SYS_bind, rx, &v4, sizeof(v4)), -EINVAL);
	EXPECT(S3(SYS_bind, rx, &a, sizeof(a)), 0);
	EXPECT(name6(rx, &a, 0), 0);
	CHECK(rt_memeq(&a.sin6_addr, &in6addr_loopback, 16) && port_of(&a) != 0);
	EXPECT(name6(rx, &b, 1), -ENOTCONN);
	EXPECT(S6(SYS_sendto, tx, "ping6", 5, 0, &a, sizeof(a)), 5);
	EXPECT(name6(tx, &b, 0), 0);
	CHECK(rt_memeq(&b.sin6_addr, &in6addr_any, 16) && port_of(&b) != 0);
	EXPECT(S6(SYS_recvfrom, rx, buf, sizeof(buf), 0, &from, &flen), 5);
	CHECK(rt_memeq(buf, "ping6", 5));
	EXPECT(flen, sizeof(from));
	CHECK(from.sin6_family == AF_INET6 && from.sin6_port == b.sin6_port);
	CHECK(rt_memeq(&from.sin6_addr, &in6addr_loopback, 16));
	EXPECT(S3(SYS_connect, tx, &a, sizeof(a)), 0);
	EXPECT(name6(tx, &b, 1), 0);
	CHECK(b.sin6_port == a.sin6_port && rt_memeq(&b.sin6_addr, &in6addr_loopback, 16));
	EXPECT(name6(tx, &b, 0), 0);
	CHECK(rt_memeq(&b.sin6_addr, &in6addr_loopback, 16));
	EXPECT(S3(SYS_write, tx, "pong", 4), 4);
	EXPECT(S3(SYS_read, rx, buf, sizeof(buf)), 4);
	CHECK(rt_memeq(buf, "pong", 4));
	EXPECT(S1(SYS_close, tx), 0);
	EXPECT(S1(SYS_close, rx), 0);
	return CONF_PASS;
}

/* Accept one connection on @lst; check its peer is @want, echo a byte. */
static int accept_from(long lst, long cli, const struct in6_addr *want)
{
	struct sockaddr_in6 peer;
	socklen_t plen = sizeof(peer);
	char c = 0;
	long fd;

	OK(fd, S3(SYS_accept, lst, &peer, &plen));
	EXPECT(plen, sizeof(peer));
	CHECK(peer.sin6_family == AF_INET6 && rt_memeq(&peer.sin6_addr, want, 16));
	EXPECT(name6(fd, &peer, 1), 0);
	CHECK(rt_memeq(&peer.sin6_addr, want, 16));
	EXPECT(S3(SYS_write, cli, "6", 1), 1);
	EXPECT(S3(SYS_read, fd, &c, 1), 1);
	CHECK(c == '6');
	EXPECT(S3(SYS_write, fd, "!", 1), 1);
	EXPECT(S3(SYS_read, cli, &c, 1), 1);
	CHECK(c == '!');
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * TCP, dual stack: a listener on [::] (IPV6_V6ONLY 0) takes a connection
 * from an AF_INET6 socket to ::1 and one from an AF_INET socket to
 * 127.0.0.1, whose peer it names ::ffff:127.0.0.1.
 */
int inet6_tcp_dual_stack(void)
{
	struct sockaddr_in6 any = in6(0, 0);
	struct sockaddr_in6 to;
	struct sockaddr_in6 me;
	struct sockaddr_in v4;
	struct sockaddr_in6 m = mapped_lo(0);
	long lst;
	long cli;
	int r;

	OK(lst, S3(SYS_socket, AF_INET6, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, lst, &any, sizeof(any)), 0);
	EXPECT(S2(SYS_listen, lst, 4), 0);
	EXPECT(name6(lst, &me, 0), 0);
	CHECK(port_of(&me) != 0 && rt_memeq(&me.sin6_addr, &in6addr_any, 16));

	to = lo6(port_of(&me));
	OK(cli, S3(SYS_socket, AF_INET6, SOCK_STREAM, 0));
	EXPECT(S3(SYS_connect, cli, &to, sizeof(to)), 0);
	EXPECT(name6(cli, &me, 0), 0);
	CHECK(rt_memeq(&me.sin6_addr, &in6addr_loopback, 16));
	EXPECT(name6(cli, &me, 1), 0);
	CHECK(me.sin6_port == to.sin6_port);
	r = accept_from(lst, cli, &in6addr_loopback);
	if (r)
		return r;
	EXPECT(S1(SYS_close, cli), 0);

	v4 = lo4(port_of(&to));
	OK(cli, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S3(SYS_connect, cli, &v4, sizeof(v4)), 0);
	r = accept_from(lst, cli, &m.sin6_addr);
	if (r)
		return r;
	EXPECT(S1(SYS_close, cli), 0);
	EXPECT(S1(SYS_close, lst), 0);
	return CONF_PASS;
}

static long int_opt6(long fd, int name)
{
	int v = -7;
	socklen_t len = sizeof(v);
	long r = S5(SYS_getsockopt, fd, SOL_IPV6_, name, &v, &len);

	return r < 0 ? r : len != sizeof(v) ? -1000 : v;
}

/*
 * IPV6_V6ONLY: 0 by default, then a [::] socket also holds the port for
 * IPv4 and hears IPv4 datagrams from ::ffff:127.0.0.1; set (only before
 * bind), the IPv4 port stays free and a v4-mapped peer is ENETUNREACH.
 * An AF_INET socket has no SOL_IPV6 options.
 */
int inet6_v6only(void)
{
	struct sockaddr_in6 any = in6(0, 0);
	struct sockaddr_in6 me;
	struct sockaddr_in6 from;
	struct sockaddr_in6 m = mapped_lo(0);
	struct sockaddr_in v4;
	socklen_t flen = sizeof(from);
	int one = 1;
	char buf[8];
	long s6;
	long s4;

	OK(s6, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	OK(s4, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	EXPECT(int_opt6(s6, IPV6_V6ONLY_), 0);
	EXPECT(int_opt6(s6, IPV6_UNICAST_HOPS_), 64);
	EXPECT(int_opt6(s4, IPV6_V6ONLY_), -ENOPROTOOPT);
	EXPECT(S5(SYS_setsockopt, s4, SOL_IPV6_, IPV6_V6ONLY_, &one, sizeof(one)), -ENOPROTOOPT);
	EXPECT(S3(SYS_bind, s6, &any, sizeof(any)), 0);
	EXPECT(S5(SYS_setsockopt, s6, SOL_IPV6_, IPV6_V6ONLY_, &one, sizeof(one)), -EINVAL);
	EXPECT(name6(s6, &me, 0), 0);
	v4 = lo4(port_of(&me));
	EXPECT(S3(SYS_bind, s4, &v4, sizeof(v4)), -EADDRINUSE);
	/* An IPv4 datagram reaches the dual-stack socket. */
	EXPECT(S6(SYS_sendto, s4, "v4", 2, 0, &v4, sizeof(v4)), 2);
	EXPECT(S6(SYS_recvfrom, s6, buf, sizeof(buf), 0, &from, &flen), 2);
	CHECK(rt_memeq(buf, "v4", 2));
	CHECK(rt_memeq(&from.sin6_addr, &m.sin6_addr, 16));
	EXPECT(S1(SYS_close, s6), 0);
	EXPECT(S1(SYS_close, s4), 0);

	OK(s6, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	OK(s4, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	EXPECT(S5(SYS_setsockopt, s6, SOL_IPV6_, IPV6_V6ONLY_, &one, sizeof(one)), 0);
	EXPECT(int_opt6(s6, IPV6_V6ONLY_), 1);
	EXPECT(S3(SYS_bind, s6, &any, sizeof(any)), 0);
	EXPECT(name6(s6, &me, 0), 0);
	v4 = lo4(port_of(&me));
	EXPECT(S3(SYS_bind, s4, &v4, sizeof(v4)), 0);
	m = mapped_lo(port_of(&me));
	EXPECT(S3(SYS_connect, s6, &m, sizeof(m)), -ENETUNREACH);
	EXPECT(S1(SYS_close, s6), 0);
	EXPECT(S1(SYS_close, s4), 0);
	return CONF_PASS;
}
