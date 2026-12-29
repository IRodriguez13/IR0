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

/* rtnetlink dumps (Linux rtnetlink.c), as glibc's __check_pf makes them. */
#define NL_ROUTE_ 0
#define NL_DONE_ 3
#define NL_ERROR_ 2
#define NL_F_DUMP_REQ_ 0x301
#define RTM_NEWLINK_ 16
#define RTM_GETLINK_ 18
#define RTM_NEWADDR_ 20
#define RTM_GETADDR_ 22
#define RTM_NEWROUTE_ 24
#define RTM_GETROUTE_ 26
#define IFLA_ADDRESS_ 1
#define IFA_ADDRESS_ 1
#define RTA_DST_ 1
#define RTA_OIF_ 4
#define RT_SCOPE_HOST_ 254
#define RT_SCOPE_LINK_ 253
#define IFA_F_PERMANENT_ 0x80
#define NL_MAX_LINKS 8
#define SLAAC_WAIT_MS 15000L
#define CONNECT_WAIT_S 10

struct nl_req6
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
 * One dump of @type for @family: @see gets the payload of each answer of
 * @want. How many answers came, or -1 when the dump did not end well.
 */
static long dump6(long fd, uint16_t type, uint16_t want, uint8_t family,
		  void (*see)(const uint8_t *p, uint32_t len, void *ctx), void *ctx)
{
	static uint8_t buf[16384];
	static uint32_t seq = 600;
	struct nl_req6 req = { sizeof(req), type, NL_F_DUMP_REQ_, ++seq, 0, family, { 0 } };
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
			if (t == NL_DONE_)
				return seen;
			if (t == NL_ERROR_)
				return -1;
			if (t == want)
			{
				see(buf + off + 16, len - 16, ctx);
				seen++;
			}
			off += (len + 3) & ~3u;
		}
	}
}

/* Attribute @type of a payload with @hdr bytes of fixed header, and its length. */
static const uint8_t *attr6(const uint8_t *p, uint32_t len, uint32_t hdr, uint16_t type,
			    uint32_t *alen_out)
{
	uint32_t off = hdr;

	while (off + 4 <= len)
	{
		uint16_t alen = *(const uint16_t *)(p + off);

		if (alen < 4 || off + alen > len)
			return 0;
		if (*(const uint16_t *)(p + off + 2) == type)
		{
			if (alen_out)
				*alen_out = alen - 4u;
			return p + off + 4;
		}
		off += (alen + 3u) & ~3u;
	}
	return 0;
}

/* RFC 8200 8.1: the ICMPv6 checksum over the pseudo-header. */
static uint16_t csum6(const uint8_t *src, const uint8_t *dst, const uint8_t *msg, uint32_t len)
{
	uint32_t sum = 0;
	uint32_t i;

	for (i = 0; i < 16; i += 2)
		sum += (uint32_t)(src[i] << 8 | src[i + 1]) + (uint32_t)(dst[i] << 8 | dst[i + 1]);
	sum += len + IPPROTO_ICMPV6;
	for (i = 0; i + 1 < len; i += 2)
		sum += (uint32_t)(msg[i] << 8 | msg[i + 1]);
	if (len & 1)
		sum += (uint32_t)msg[len - 1] << 8;
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return (uint16_t)~sum;
}

#define PF_PACKET_ 17
#define ETH_P_IPV6_ 0x86dd
#define ICMPV6_ECHO_REQUEST_ 128
#define ICMPV6_ECHO_REPLY_ 129

struct sockaddr_ll6
{
	uint16_t family;
	uint16_t protocol;
	int32_t ifindex;
	uint16_t hatype;
	uint8_t pkttype;
	uint8_t halen;
	uint8_t addr[8];
};

/*
 * ICMPv6 echo (RFC 4443 4.1): an Echo Request to ::1, sent as a frame on
 * lo through an AF_PACKET socket, is answered by the kernel with an Echo
 * Reply carrying the same identifier, sequence and data, and a right
 * checksum.
 */
int inet6_icmpv6_echo_lo(void)
{
	struct sockaddr_ll6 lo = { PF_PACKET_, __builtin_bswap16(ETH_P_IPV6_), 1, 0, 0, 6, { 0 } };
	const uint8_t *one = in6addr_loopback.s6_addr;
	uint8_t frame[14 + 40 + 16];
	uint8_t in[256];
	uint8_t *ip = frame + 14;
	uint8_t *icmp = ip + 40;
	long deadline;
	uint16_t sum;
	long fd;
	long n;

	OK(fd, S3(SYS_socket, PF_PACKET_, SOCK_RAW | SOCK_NONBLOCK, __builtin_bswap16(ETH_P_IPV6_)));
	EXPECT(S3(SYS_bind, fd, &lo, sizeof(lo)), 0);
	memset(frame, 0, sizeof(frame));
	frame[12] = ETH_P_IPV6_ >> 8;
	frame[13] = ETH_P_IPV6_ & 0xff;
	ip[0] = 0x60;
	ip[5] = 16;
	ip[6] = IPPROTO_ICMPV6;
	ip[7] = 64;
	rt_copy(ip + 8, one, 16);
	rt_copy(ip + 24, one, 16);
	icmp[0] = ICMPV6_ECHO_REQUEST_;
	icmp[4] = 0x12;
	icmp[5] = 0x34;
	icmp[7] = 9;
	rt_copy(icmp + 8, "ir0-ipv6", 8);
	sum = csum6(one, one, icmp, 16);
	icmp[2] = (uint8_t)(sum >> 8);
	icmp[3] = (uint8_t)sum;
	EXPECT(S6(SYS_sendto, fd, frame, sizeof(frame), 0, &lo, sizeof(lo)), (long)sizeof(frame));
	deadline = rt_now_ms() + 3000;
	for (;;)
	{
		const uint8_t *rip = in + 14;
		const uint8_t *r = rip + 40;

		n = S6(SYS_recvfrom, fd, in, sizeof(in), 0, 0, 0);
		if (n == -EAGAIN)
		{
			CHECK(rt_now_ms() < deadline);
			rt_sleep_ms(10);
			continue;
		}
		CHECK(n > 0);
		if (n < 14 + 40 + 16 || rip[6] != IPPROTO_ICMPV6 || r[0] != ICMPV6_ECHO_REPLY_)
			continue;
		CHECK(rt_memeq(rip + 8, one, 16) && rt_memeq(rip + 24, one, 16));
		EXPECT(rip[4] << 8 | rip[5], 16);
		CHECK(r[1] == 0 && rt_memeq(r + 4, icmp + 4, 12));
		EXPECT(csum6(rip + 8, rip + 24, r, 16), 0);
		break;
	}
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

struct nic6
{
	int n;
	int32_t index[NL_MAX_LINKS];
	uint8_t mac[NL_MAX_LINKS][6];
	int ll[NL_MAX_LINKS];		/* fe80::/64 + EUI-64, link scope */
	int global[NL_MAX_LINKS];	/* fec0::/64 + EUI-64, from the RA */
};

static void see_link6(const uint8_t *p, uint32_t len, void *ctx)
{
	struct nic6 *s = ctx;
	uint32_t alen = 0;
	const uint8_t *mac = attr6(p, len, 16, IFLA_ADDRESS_, &alen);
	int32_t index = *(const int32_t *)(p + 4);
	static const uint8_t zero[6];

	if (index == 1 || !mac || alen != 6 || rt_memeq(mac, zero, 6) || s->n >= NL_MAX_LINKS)
		return;
	s->index[s->n] = index;
	rt_copy(s->mac[s->n], mac, 6);
	s->n++;
}

/* RFC 4291 2.5.1: the modified EUI-64 interface identifier of @mac. */
static void eui64(const uint8_t *mac, uint8_t *iid)
{
	iid[0] = mac[0] ^ 2;
	iid[1] = mac[1];
	iid[2] = mac[2];
	iid[3] = 0xff;
	iid[4] = 0xfe;
	iid[5] = mac[3];
	iid[6] = mac[4];
	iid[7] = mac[5];
}

/*
 * The MACs of the interfaces other than lo, from RTM_GETLINK; 0 when
 * there is none (TCONF), -1 when the dump failed.
 */
static int nic_macs(struct nic6 *s)
{
	long nl = S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE_);
	long n;

	memset(s, 0, sizeof(*s));
	if (nl < 0)
		return -1;
	n = dump6(nl, RTM_GETLINK_, RTM_NEWLINK_, AF_UNSPEC, see_link6, s);
	S1(SYS_close, nl);
	return n < 1 ? -1 : s->n;
}

/* Is the interface identifier of @a the EUI-64 of one of the MACs? */
static int iid_of_nic(const struct nic6 *s, const struct in6_addr *a)
{
	uint8_t iid[8];
	int i;

	for (i = 0; i < s->n; i++)
	{
		eui64(s->mac[i], iid);
		if (rt_memeq(a->s6_addr + 8, iid, 8))
			return 1;
	}
	return 0;
}

/*
 * IPv6 over a NIC on QEMU's user network, which sends Router
 * Advertisements for fec0::/64 (router fec0::2): the RA gives the
 * interface a route to fec0::/64 and an address in it with the EUI-64 of
 * its MAC (SLAAC, RFC 4862); a TCP connection to the router (Neighbor
 * Discovery first) goes from that address and is refused by it, as the
 * restricted user network refuses all. A link-local destination is
 * reached from fe80:: with the same interface identifier. The address is
 * a source once duplicate address detection is over.
 */
int inet6_slaac_over_nic(void)
{
	struct sockaddr_in6 gw = in6(0, 7);
	struct sockaddr_in6 ll = in6(0, 9);
	struct sockaddr_in6 me;
	struct pollfd_
	{
		int fd;
		short events;
		short revents;
	} pfd;
	struct timespec wait = { CONNECT_WAIT_S, 0 };
	long deadline = rt_now_ms() + SLAAC_WAIT_MS;
	socklen_t elen = sizeof(int);
	struct nic6 s;
	int err = 0;
	long fd;
	long r;

	if (!conf_guest)
		return CONF_TCONF;
	r = nic_macs(&s);
	CHECK(r >= 0);
	if (r == 0)
		return CONF_TCONF;
	gw.sin6_addr.s6_addr[0] = 0xfe;
	gw.sin6_addr.s6_addr[1] = 0xc0;
	gw.sin6_addr.s6_addr[15] = 2;
	for (;;)
	{
		/*
		 * No route yet (the Router Advertisement did not come), or the
		 * address is still tentative (duplicate address detection):
		 * the source is not in fec0::/64 yet.
		 */
		OK(fd, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
		r = S3(SYS_connect, fd, &gw, sizeof(gw));
		if (r == 0)
			EXPECT(name6(fd, &me, 0), 0);
		S1(SYS_close, fd);
		if (r == 0 && me.sin6_addr.s6_addr[0] == 0xfe && me.sin6_addr.s6_addr[1] == 0xc0)
			break;
		if (r != -ENETUNREACH)
			EXPECT(r, 0);
		CHECK(rt_now_ms() < deadline);
		rt_sleep_ms(200);
	}
	OK(fd, S3(SYS_socket, AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, 0));
	r = S3(SYS_connect, fd, &gw, sizeof(gw));
	EXPECT(r, -EINPROGRESS);
	EXPECT(name6(fd, &me, 0), 0);
	CHECK(me.sin6_addr.s6_addr[0] == 0xfe && me.sin6_addr.s6_addr[1] == 0xc0);
	CHECK(iid_of_nic(&s, &me.sin6_addr));
	pfd.fd = (int)fd;
	pfd.events = 0x4;
	pfd.revents = 0;
	EXPECT(S5(SYS_ppoll, &pfd, 1, &wait, 0, 8), 1);
	EXPECT(S5(SYS_getsockopt, fd, SOL_SOCKET, SO_ERROR, &err, &elen), 0);
	EXPECT(err, ECONNREFUSED);
	EXPECT(S1(SYS_close, fd), 0);

	ll.sin6_addr.s6_addr[0] = 0xfe;
	ll.sin6_addr.s6_addr[1] = 0x80;
	ll.sin6_addr.s6_addr[15] = 2;
	OK(fd, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_connect, fd, &ll, sizeof(ll)), 0);
	EXPECT(name6(fd, &me, 0), 0);
	CHECK(me.sin6_addr.s6_addr[0] == 0xfe && me.sin6_addr.s6_addr[1] == 0x80);
	CHECK(iid_of_nic(&s, &me.sin6_addr));
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

static void see_slaac(const uint8_t *p, uint32_t len, void *ctx)
{
	static const uint8_t ll[8] = { 0xfe, 0x80 };
	static const uint8_t site[8] = { 0xfe, 0xc0 };
	struct nic6 *s = ctx;
	uint32_t alen = 0;
	const uint8_t *a = attr6(p, len, 8, IFA_ADDRESS_, &alen);
	int32_t index = *(const int32_t *)(p + 4);
	uint8_t iid[8];
	int i;

	if (p[0] != AF_INET6 || p[1] != 64 || !a || alen != 16)
		return;
	for (i = 0; i < s->n; i++)
	{
		if (s->index[i] != index)
			continue;
		eui64(s->mac[i], iid);
		if (!rt_memeq(a + 8, iid, 8))
			continue;
		if (rt_memeq(a, ll, 8) && p[3] == RT_SCOPE_LINK_)
			s->ll[i] = 1;
		if (rt_memeq(a, site, 8))
			s->global[i] = 1;
	}
}

struct seen6
{
	int v4;		/* AF_INET answers */
	int lo_addr;	/* ::1/128 on lo, host scope, permanent */
	int lo_route;	/* ::1/128 by lo */
};

static void see_addr6(const uint8_t *p, uint32_t len, void *ctx)
{
	struct seen6 *s = ctx;
	uint32_t alen = 0;
	const uint8_t *a = attr6(p, len, 8, IFA_ADDRESS_, &alen);

	if (p[0] == AF_INET)
		s->v4++;
	if (p[0] == AF_INET6 && p[1] == 128 && p[3] == RT_SCOPE_HOST_ &&
	    (p[2] & IFA_F_PERMANENT_) && *(const uint32_t *)(p + 4) == 1 && a && alen == 16 &&
	    rt_memeq(a, &in6addr_loopback, 16))
		s->lo_addr = 1;
}

static void see_route6(const uint8_t *p, uint32_t len, void *ctx)
{
	struct seen6 *s = ctx;
	uint32_t alen = 0;
	const uint8_t *dst = attr6(p, len, 12, RTA_DST_, &alen);
	const uint8_t *oif = attr6(p, len, 12, RTA_OIF_, 0);

	if (p[0] == AF_INET)
		s->v4++;
	if (p[0] == AF_INET6 && p[1] == 128 && dst && alen == 16 &&
	    rt_memeq(dst, &in6addr_loopback, 16) && oif && *(const uint32_t *)oif == 1)
		s->lo_route = 1;
}

/*
 * NETLINK_ROUTE carries the IPv6 addresses and routes (glibc AI_ADDRCONFIG
 * reads them): an AF_INET6 dump of the addresses has ::1/128 on lo, of host
 * scope, and no IPv4 one; the AF_INET6 routes have ::1/128 by lo; an
 * AF_UNSPEC dump has both families. With a NIC on QEMU's user network,
 * each interface shows fe80::/64 (link scope) and fec0::/64 from SLAAC,
 * both with the EUI-64 of its MAC.
 */
int inet6_rtnetlink_dumps(void)
{
	struct seen6 s = { 0, 0, 0 };
	struct nic6 nic;
	long deadline = rt_now_ms() + SLAAC_WAIT_MS;
	int done = 0;
	long fd;
	int i;

	OK(fd, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE_));
	CHECK(dump6(fd, RTM_GETADDR_, RTM_NEWADDR_, AF_INET6, see_addr6, &s) >= 1);
	EXPECT(s.lo_addr, 1);
	EXPECT(s.v4, 0);
	CHECK(dump6(fd, RTM_GETROUTE_, RTM_NEWROUTE_, AF_INET6, see_route6, &s) >= 1);
	EXPECT(s.lo_route, 1);
	EXPECT(s.v4, 0);
	s.lo_addr = 0;
	CHECK(dump6(fd, RTM_GETADDR_, RTM_NEWADDR_, AF_UNSPEC, see_addr6, &s) >= 2);
	CHECK(s.lo_addr == 1 && s.v4 >= 1);
	if (!conf_guest || nic_macs(&nic) <= 0)
	{
		EXPECT(S1(SYS_close, fd), 0);
		return CONF_PASS;
	}
	while (!done)
	{
		CHECK(dump6(fd, RTM_GETADDR_, RTM_NEWADDR_, AF_INET6, see_slaac, &nic) >= 1);
		done = 1;
		for (i = 0; i < nic.n; i++)
			done &= nic.ll[i] & nic.global[i];
		if (done)
			break;
		if (rt_now_ms() >= deadline)
		{
			for (i = 0; i < nic.n; i++)
			{
				rt_diag("ifindex", nic.index[i]);
				rt_diag("link-local", nic.ll[i]);
				rt_diag("global", nic.global[i]);
			}
			return CONF_FAIL;
		}
		rt_sleep_ms(200);
	}
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* Does the text of @path hold @want? */
static int file_has(const char *path, const char *want)
{
	static char text[8192];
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

/* @v as @digits upper-case hex digits at @p; the end. */
static char *put_hex(char *p, unsigned long v, int digits)
{
	for (int i = digits - 1; i >= 0; i--)
	{
		unsigned d = (v >> (i * 4)) & 0xf;

		*p++ = (char)(d < 10 ? '0' + d : 'A' + d - 10);
	}
	*p = '\0';
	return p;
}

/*
 * An address as /proc/net/tcp6 prints it (Linux get_tcp6_sock()): the four
 * 32-bit words of s6_addr32, each %08X in host order, then :port.
 */
static void sock6_col(char *p, const struct in6_addr *a, int port)
{
	for (int w = 0; w < 4; w++)
	{
		uint32_t v;

		rt_copy(&v, a->s6_addr + w * 4, 4);
		p = put_hex(p, v, 8);
	}
	*p++ = ':';
	put_hex(p, (unsigned long)port, 4);
}

/*
 * /proc/net/tcp6 and udp6 (Linux tcp6_seq_show(), udp6_seq_show()) list
 * the AF_INET6 sockets, addresses as four host-order words: a UDP socket
 * on [::1]:p in state 07, a TCP listener on [::]:q in state 0A; neither is
 * in /proc/net/udp or tcp, and an AF_INET socket is not in udp6.
 * /proc/net/if_inet6 (if6_seq_show()) has ::1/128 on lo with host scope
 * 10 and IFA_F_PERMANENT, and /proc/net/ipv6_route (ipv6_route_native_
 * seq_show()) its route, metric 256, RTF_UP, by lo.
 */
int inet6_proc_net(void)
{
	static const struct in6_addr any6;
	struct sockaddr_in6 u = lo6(0);
	struct sockaddr_in6 t = in6(0, 0);
	struct sockaddr_in v4 = lo4(0);
	struct sockaddr_in me4;
	socklen_t len4 = sizeof(me4);
	char want[128];
	char *p;
	long us;
	long ts;
	long s4;

	OK(us, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	OK(ts, S3(SYS_socket, AF_INET6, SOCK_STREAM, 0));
	OK(s4, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, us, &u, sizeof(u)), 0);
	EXPECT(S3(SYS_bind, ts, &t, sizeof(t)), 0);
	EXPECT(S2(SYS_listen, ts, 4), 0);
	EXPECT(S3(SYS_bind, s4, &v4, sizeof(v4)), 0);
	EXPECT(name6(us, &u, 0), 0);
	EXPECT(name6(ts, &t, 0), 0);
	EXPECT(S3(SYS_getsockname, s4, &me4, &len4), 0);

	sock6_col(want, &in6addr_loopback, port_of(&u));
	p = want + rt_strlen(want);
	*p++ = ' ';
	sock6_col(p, &any6, 0);
	rt_cat(want, sizeof(want), " 07 ");
	CHECK(file_has("/proc/net/udp6", "  sl  local_address                         remote_address"));
	CHECK(file_has("/proc/net/udp6", want));
	want[0] = ':';
	put_hex(want + 1, (unsigned long)port_of(&u), 4);
	rt_cat(want, sizeof(want), " 00000000:0000 07");
	CHECK(!file_has("/proc/net/udp", want));
	want[0] = ':';
	put_hex(want + 1, __builtin_bswap16(me4.sin_port), 4);
	rt_cat(want, sizeof(want), " 0000");
	CHECK(!file_has("/proc/net/udp6", want));

	sock6_col(want, &any6, port_of(&t));
	p = want + rt_strlen(want);
	*p++ = ' ';
	sock6_col(p, &any6, 0);
	rt_cat(want, sizeof(want), " 0A ");
	CHECK(file_has("/proc/net/tcp6", want));
	want[0] = ':';
	put_hex(want + 1, (unsigned long)port_of(&t), 4);
	rt_cat(want, sizeof(want), " 00000000:0000 0A");
	CHECK(!file_has("/proc/net/tcp", want));

	CHECK(file_has("/proc/net/if_inet6",
		       "00000000000000000000000000000001 01 80 10 80       lo\n"));
	CHECK(file_has("/proc/net/ipv6_route",
		       "00000000000000000000000000000001 80 00000000000000000000000000000000 00 "
		       "00000000000000000000000000000000 00000100 "));
	CHECK(file_has("/proc/net/ipv6_route", " 00000000 00000001       lo\n"));
	EXPECT(S1(SYS_close, us), 0);
	EXPECT(S1(SYS_close, ts), 0);
	EXPECT(S1(SYS_close, s4), 0);
	return CONF_PASS;
}

/*
 * connect(AF_UNSPEC) on UDP takes back the address and the port that the
 * last connect(2) chose, so the next one chooses again (getaddrinfo(3)
 * sorts its answers this way); what bind(2) named stays.
 */
int inet6_udp_disconnect(void)
{
	struct sockaddr_in6 none = in6(0, 0);
	struct sockaddr_in6 to6 = lo6(53);
	struct sockaddr_in6 to4 = mapped_lo(53);
	struct sockaddr_in6 me = lo6(0);
	int port;
	long s;

	none.sin6_family = AF_UNSPEC;
	OK(s, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_connect, s, &to6, sizeof(to6)), 0);
	EXPECT(name6(s, &me, 0), 0);
	CHECK(rt_memeq(&me.sin6_addr, &to6.sin6_addr, 16) && me.sin6_port);
	EXPECT(S3(SYS_connect, s, &none, sizeof(none)), 0);
	EXPECT(name6(s, &me, 0), 0);
	CHECK(rt_memeq(&me.sin6_addr, &none.sin6_addr, 16));
	EXPECT(me.sin6_port, 0);
	EXPECT(S3(SYS_connect, s, &to4, sizeof(to4)), 0);
	EXPECT(name6(s, &me, 0), 0);
	CHECK(rt_memeq(&me.sin6_addr, &to4.sin6_addr, 16) && me.sin6_port);
	port = me.sin6_port;
	EXPECT(S1(SYS_close, s), 0);

	/* The port is free again. */
	OK(s, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	me = lo6(0);
	me.sin6_port = (unsigned short)port;
	EXPECT(S3(SYS_bind, s, &me, sizeof(me)), 0);
	EXPECT(S3(SYS_connect, s, &to6, sizeof(to6)), 0);
	EXPECT(S3(SYS_connect, s, &none, sizeof(none)), 0);
	EXPECT(name6(s, &me, 0), 0);
	CHECK(rt_memeq(&me.sin6_addr, &to6.sin6_addr, 16));
	EXPECT(me.sin6_port, port);
	EXPECT(S1(SYS_close, s), 0);
	return CONF_PASS;
}

/*
 * A datagram to an AF_INET address from an AF_INET6 socket (Linux
 * udpv6_sendmsg() hands it to udp_sendmsg(), __ip6_datagram_connect() to
 * __ip4_datagram_connect()): sendto(2) and connect(2) take a sockaddr_in,
 * the peer then reads ::ffff:a.b.c.d. A sockaddr_in cut short is EINVAL,
 * as is an unknown family to sendto(2). With IPV6_V6ONLY, sendto(2) is
 * ENETUNREACH and connect(2) EAFNOSUPPORT.
 */
int inet6_udp_v4_dst(void)
{
	struct sockaddr_in6 me;
	struct sockaddr_in6 peer;
	struct sockaddr_in6 odd = lo6(9);
	struct sockaddr_in v4 = lo4(0);
	struct sockaddr_in from;
	socklen_t flen = sizeof(from);
	int one = 1;
	char buf[8];
	long s6;
	long s4;

	OK(s6, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	OK(s4, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, s4, &v4, sizeof(v4)), 0);
	flen = sizeof(v4);
	EXPECT(S3(SYS_getsockname, s4, &v4, &flen), 0);
	EXPECT(S6(SYS_sendto, s6, "v4", 2, 0, &v4, 8), -EINVAL);
	odd.sin6_family = 12345;
	EXPECT(S6(SYS_sendto, s6, "v4", 2, 0, &odd, sizeof(odd)), -EINVAL);
	EXPECT(S6(SYS_sendto, s6, "v4", 2, 0, &v4, sizeof(v4)), 2);
	EXPECT(name6(s6, &me, 0), 0);
	flen = sizeof(from);
	EXPECT(S6(SYS_recvfrom, s4, buf, sizeof(buf), MSG_DONTWAIT, &from, &flen), 2);
	CHECK(rt_memeq(buf, "v4", 2));
	CHECK(from.sin_port == me.sin6_port && from.sin_addr.s_addr == v4.sin_addr.s_addr);

	EXPECT(S3(SYS_connect, s6, &v4, sizeof(v4)), 0);
	EXPECT(name6(s6, &peer, 1), 0);
	CHECK(peer.sin6_port == v4.sin_port);
	CHECK(peer.sin6_addr.s6_addr[10] == 0xff && peer.sin6_addr.s6_addr[11] == 0xff &&
	      rt_memeq(peer.sin6_addr.s6_addr + 12, &v4.sin_addr, 4));
	EXPECT(S3(SYS_write, s6, "c4", 2), 2);
	EXPECT(S6(SYS_recvfrom, s4, buf, sizeof(buf), MSG_DONTWAIT, 0, 0), 2);
	CHECK(rt_memeq(buf, "c4", 2));
	EXPECT(S1(SYS_close, s6), 0);

	OK(s6, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	EXPECT(S5(SYS_setsockopt, s6, SOL_IPV6_, IPV6_V6ONLY_, &one, sizeof(one)), 0);
	EXPECT(S6(SYS_sendto, s6, "v4", 2, 0, &v4, sizeof(v4)), -ENETUNREACH);
	EXPECT(S3(SYS_connect, s6, &v4, sizeof(v4)), -EAFNOSUPPORT);
	EXPECT(S1(SYS_close, s6), 0);
	EXPECT(S1(SYS_close, s4), 0);
	return CONF_PASS;
}

#define IPV6_RECVPKTINFO_ 49
#define IPV6_PKTINFO_ 50
#define LOOPBACK_IFINDEX6_ 1

/*
 * The IPV6_PKTINFO message of the next datagram on @fd: 1 and the
 * in6_pktinfo at @pi, 0 when it brought no control message.
 */
static long pktinfo6(long fd, uint8_t *pi)
{
	union
	{
		struct cmsghdr h;
		char b[CMSG_SPACE(20) + CMSG_SPACE(12)];
	} ctl;
	struct iovec iov;
	struct msghdr m;
	struct cmsghdr *c;
	char buf[8];
	long n;

	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	memset(&m, 0, sizeof(m));
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = &ctl;
	m.msg_controllen = sizeof(ctl);
	n = S3(SYS_recvmsg, fd, &m, MSG_DONTWAIT);
	if (n < 0)
		return n;
	if (m.msg_controllen == 0)
		return 0;
	c = CMSG_FIRSTHDR(&m);
	if (!c || c->cmsg_level != SOL_IPV6_ || c->cmsg_type != IPV6_PKTINFO_ ||
	    c->cmsg_len != CMSG_LEN(20) || m.msg_controllen != CMSG_SPACE(20))
		return -1000;
	rt_copy(pi, CMSG_DATA(c), 20);
	return 1;
}

/*
 * IPV6_RECVPKTINFO (Linux ip6_datagram_recv_ctl()): each datagram brings
 * an IPV6_PKTINFO message, a struct in6_pktinfo with the destination of
 * its header and the interface it came in on; for an IPv4 datagram on a
 * dual-stack socket, the destination as ::ffff:a.b.c.d. Off, nothing.
 */
int inet6_udp_pktinfo(void)
{
	struct sockaddr_in6 any = in6(0, 0);
	struct sockaddr_in6 to6;
	struct sockaddr_in to4;
	struct sockaddr_in6 m4 = mapped_lo(0);
	uint8_t pi[20];
	int32_t ifindex;
	int one = 1;
	long rx;
	long t6;
	long t4;

	OK(rx, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	OK(t6, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	OK(t4, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, rx, &any, sizeof(any)), 0);
	EXPECT(name6(rx, &to6, 0), 0);
	to6 = lo6(port_of(&to6));
	to4 = lo4(port_of(&to6));
	EXPECT(int_opt6(rx, IPV6_RECVPKTINFO_), 0);
	EXPECT(S6(SYS_sendto, t6, "a", 1, 0, &to6, sizeof(to6)), 1);
	EXPECT(pktinfo6(rx, pi), 0);

	EXPECT(S5(SYS_setsockopt, rx, SOL_IPV6_, IPV6_RECVPKTINFO_, &one, sizeof(one)), 0);
	EXPECT(int_opt6(rx, IPV6_RECVPKTINFO_), 1);
	EXPECT(S6(SYS_sendto, t6, "b", 1, 0, &to6, sizeof(to6)), 1);
	EXPECT(pktinfo6(rx, pi), 1);
	CHECK(rt_memeq(pi, &in6addr_loopback, 16));
	rt_copy(&ifindex, pi + 16, 4);
	EXPECT(ifindex, LOOPBACK_IFINDEX6_);
	EXPECT(S6(SYS_sendto, t4, "c", 1, 0, &to4, sizeof(to4)), 1);
	EXPECT(pktinfo6(rx, pi), 1);
	CHECK(rt_memeq(pi, &m4.sin6_addr, 16));
	rt_copy(&ifindex, pi + 16, 4);
	EXPECT(ifindex, LOOPBACK_IFINDEX6_);
	EXPECT(S1(SYS_close, rx), 0);
	EXPECT(S1(SYS_close, t6), 0);
	EXPECT(S1(SYS_close, t4), 0);
	return CONF_PASS;
}

#define IPV6_MTU_ 24
#define SIOCGIFMTU_ 0x8921
#define RTM_NEWNDUSEROPT_ 68
#define RTNLGRP_ND_USEROPT_ 20
#define NDUSEROPT_SRCADDR_ 1
#define ND_OPT_MTU_ 5
#define ND_OPT_RDNSS_ 25

/* fe80::1, the router of the advertisements on lo. */
static const uint8_t ra_router[16] = { 0xfe, 0x80, [15] = 1 };
/* 2001:db8::53, the name server they announce. */
static const uint8_t ra_dns[16] = { 0x20, 0x01, 0x0d, 0xb8, [15] = 0x53 };

/*
 * A Router Advertisement from fe80::1 to ::1 on lo, router lifetime 0 (no
 * default route), with an MTU option of @mtu and an RDNSS option for
 * 2001:db8::53; sent as a frame through the AF_PACKET socket @fd.
 */
static long send_ra(long fd, uint32_t mtu)
{
	struct sockaddr_ll6 lo = { PF_PACKET_, __builtin_bswap16(ETH_P_IPV6_), 1, 0, 0, 6, { 0 } };
	uint8_t frame[14 + 40 + 48];
	uint8_t *ip = frame + 14;
	uint8_t *ra = ip + 40;
	uint16_t sum;

	memset(frame, 0, sizeof(frame));
	frame[12] = ETH_P_IPV6_ >> 8;
	frame[13] = ETH_P_IPV6_ & 0xff;
	ip[0] = 0x60;
	ip[5] = 48;
	ip[6] = IPPROTO_ICMPV6;
	ip[7] = 255;
	rt_copy(ip + 8, ra_router, 16);
	rt_copy(ip + 24, in6addr_loopback.s6_addr, 16);
	ra[0] = 134;
	ra[4] = 64;
	ra[16] = ND_OPT_MTU_;
	ra[17] = 1;
	ra[20] = (uint8_t)(mtu >> 24);
	ra[21] = (uint8_t)(mtu >> 16);
	ra[22] = (uint8_t)(mtu >> 8);
	ra[23] = (uint8_t)mtu;
	ra[24] = ND_OPT_RDNSS_;
	ra[25] = 3;
	ra[30] = 600 >> 8;
	ra[31] = 600 & 0xff;
	rt_copy(ra + 32, ra_dns, 16);
	sum = csum6(ip + 8, ip + 24, ra, 48);
	ra[2] = (uint8_t)(sum >> 8);
	ra[3] = (uint8_t)sum;
	return S6(SYS_sendto, fd, frame, sizeof(frame), 0, &lo, sizeof(lo));
}

/* IPV6_MTU of @fd once it shows @want, or what it shows at the deadline. */
static long mtu6_becomes(long fd, long want)
{
	long deadline = rt_now_ms() + 3000;
	long v;

	while ((v = int_opt6(fd, IPV6_MTU_)) != want && rt_now_ms() < deadline)
		rt_sleep_ms(10);
	return v;
}

/*
 * The RTM_NEWNDUSEROPT a socket of RTNLGRP_ND_USEROPT gets for the RDNSS
 * option (Linux ndisc_ra_useropt()): a struct nduseroptmsg (AF_INET6, the
 * option's length, lo, ICMPv6 type 134), the option as it came, then
 * NDUSEROPT_SRCADDR with the router. 1 when it came, 0 at the deadline.
 */
static int rdnss_came(long nl)
{
	static uint8_t buf[4096];
	long deadline = rt_now_ms() + 3000;

	while (rt_now_ms() < deadline)
	{
		long n = S6(SYS_recvfrom, nl, buf, sizeof(buf), MSG_DONTWAIT, 0, 0);
		const uint8_t *p = buf + 16;
		uint32_t len;
		uint16_t olen;
		int32_t ifindex;

		if (n == -EAGAIN)
		{
			rt_sleep_ms(10);
			continue;
		}
		if (n < 16 || *(const uint16_t *)(buf + 4) != RTM_NEWNDUSEROPT_)
			continue;
		len = *(const uint32_t *)buf;
		rt_copy(&olen, p + 2, 2);
		rt_copy(&ifindex, p + 4, 4);
		if (len != (uint32_t)n || len != 16 + 16 + 24 + 20 || p[0] != AF_INET6 || olen != 24 ||
		    ifindex != 1 || p[8] != 134 || p[9] != 0)
			return 0;
		if (p[16] != ND_OPT_RDNSS_ || p[17] != 3 || !rt_memeq(p + 24, ra_dns, 16))
			return 0;
		p += 16 + 24;
		return *(const uint16_t *)p == 20 && *(const uint16_t *)(p + 2) == NDUSEROPT_SRCADDR_ &&
		       rt_memeq(p + 4, ra_router, 16);
	}
	return 0;
}

/*
 * Router Advertisement options (RFC 4861 4.6.4, RFC 8106): the MTU option
 * sets the IPv6 MTU of the interface (Linux accept_ra_mtu: from 1280 to
 * the device's MTU, else ignored), which IPV6_MTU of a connected socket
 * reports (ENOTCONN unconnected); the RDNSS option is not the kernel's to
 * use: it goes to RTNLGRP_ND_USEROPT as RTM_NEWNDUSEROPT, with the router.
 * The advertisements come on lo; the last one gives lo its MTU back.
 */
int inet6_ra_mtu_rdnss(void)
{
	struct sockaddr_nl_
	{
		uint16_t family;
		uint16_t pad;
		uint32_t pid;
		uint32_t groups;
	} sa = { AF_NETLINK, 0, 0, 1U << (RTNLGRP_ND_USEROPT_ - 1) };
	struct
	{
		char name[16];
		int mtu;
		char pad[20];
	} ifr;
	struct sockaddr_in6 dst = lo6(9);
	long pk;
	long nl;
	long fd;

	memset(&ifr, 0, sizeof(ifr));
	rt_copy(ifr.name, "lo", 3);
	OK(fd, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_ioctl, fd, SIOCGIFMTU_, &ifr), 0);
	CHECK(ifr.mtu > 1400);
	EXPECT(int_opt6(fd, IPV6_MTU_), -ENOTCONN);
	EXPECT(S3(SYS_connect, fd, &dst, sizeof(dst)), 0);
	EXPECT(int_opt6(fd, IPV6_MTU_), ifr.mtu);
	OK(nl, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE_));
	EXPECT(S3(SYS_bind, nl, &sa, sizeof(sa)), 0);
	OK(pk, S3(SYS_socket, PF_PACKET_, SOCK_RAW, __builtin_bswap16(ETH_P_IPV6_)));

	EXPECT(send_ra(pk, 1400), 14 + 40 + 48);
	EXPECT(mtu6_becomes(fd, 1400), 1400);
	CHECK(rdnss_came(nl));
	/* Below the IPv6 minimum: ignored. */
	EXPECT(send_ra(pk, 1000), 14 + 40 + 48);
	CHECK(rdnss_came(nl));
	EXPECT(int_opt6(fd, IPV6_MTU_), 1400);
	EXPECT(send_ra(pk, (uint32_t)ifr.mtu), 14 + 40 + 48);
	EXPECT(mtu6_becomes(fd, ifr.mtu), ifr.mtu);
	EXPECT(S1(SYS_close, pk), 0);
	EXPECT(S1(SYS_close, nl), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

#define RTM_DELADDR_ 21
#define IFA_LOCAL_ 2
#define IFA_FLAGS_ 8
#define IFA_F_TENTATIVE_ 0x40

/* ip -6 addr add|del @a/64 dev @ifindex: the NLMSG_ERROR code. */
static long addr6_req(long fd, uint16_t type, int32_t ifindex, const uint8_t *a)
{
	struct
	{
		struct nl_req6 h;
		int32_t ifindex;
		uint16_t alen;
		uint16_t atype;
		uint8_t addr[16];
	} req;
	uint8_t ack[64];
	long n;

	memset(&req, 0, sizeof(req));
	req.h.len = sizeof(req);
	req.h.type = type;
	req.h.flags = 0x1 | 0x4 | 0x400;
	req.h.seq = 700;
	req.h.family = AF_INET6;
	req.h.pad[0] = 64;
	req.ifindex = ifindex;
	req.alen = 20;
	req.atype = IFA_LOCAL_;
	rt_copy(req.addr, a, 16);
	if (S6(SYS_sendto, fd, &req, sizeof(req), 0, 0, 0) != (long)sizeof(req))
		return -1000;
	n = S6(SYS_recvfrom, fd, ack, sizeof(ack), 0, 0, 0);
	if (n < 20 || *(uint16_t *)(ack + 4) != NL_ERROR_)
		return -1001;
	return *(int32_t *)(ack + 16);
}

struct dad6
{
	const uint8_t *addr;
	int found;
	uint32_t flags;
};

static void see_dad(const uint8_t *p, uint32_t len, void *ctx)
{
	struct dad6 *d = ctx;
	uint32_t alen = 0;
	const uint8_t *a = attr6(p, len, 8, IFA_ADDRESS_, &alen);
	const uint8_t *f = attr6(p, len, 8, IFA_FLAGS_, 0);

	if (p[0] != AF_INET6 || !a || alen != 16 || !rt_memeq(a, d->addr, 16))
		return;
	d->found = 1;
	d->flags = f ? *(const uint32_t *)f : p[2];
	/* ifa_flags is the low byte of IFA_FLAGS. */
	if ((d->flags & 0xff) != p[2])
		d->found = -1;
}

/*
 * Duplicate address detection (RFC 4862 5.4, Linux addrconf_dad_*): an
 * address added to an Ethernet interface is IFA_F_TENTATIVE until its
 * Neighbor Solicitation from :: goes unanswered (no one on QEMU's user
 * network has fec0::4:5), then the flag goes. While tentative it cannot
 * be bound (EADDRNOTAVAIL, as Linux's banned IFA_F_TENTATIVE).
 */
int inet6_dad_tentative(void)
{
	static const uint8_t addr[16] = { 0xfe, 0xc0, [13] = 4, [15] = 5 };
	struct sockaddr_in6 a = in6(0, 0);
	struct dad6 d = { addr, 0, 0 };
	struct nic6 nic;
	long deadline;
	long nl;
	long fd;
	long r;

	if (!conf_guest)
		return CONF_TCONF;
	r = nic_macs(&nic);
	CHECK(r >= 0);
	if (r == 0)
		return CONF_TCONF;
	rt_copy(&a.sin6_addr, addr, 16);
	OK(nl, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE_));
	OK(fd, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	EXPECT(addr6_req(nl, RTM_NEWADDR_, nic.index[0], addr), 0);
	CHECK(dump6(nl, RTM_GETADDR_, RTM_NEWADDR_, AF_INET6, see_dad, &d) >= 1);
	EXPECT(d.found, 1);
	CHECK(d.flags & IFA_F_TENTATIVE_);
	EXPECT(S3(SYS_bind, fd, &a, sizeof(a)), -EADDRNOTAVAIL);
	deadline = rt_now_ms() + 5000;
	while (d.flags & IFA_F_TENTATIVE_)
	{
		CHECK(rt_now_ms() < deadline);
		rt_sleep_ms(100);
		d.found = 0;
		CHECK(dump6(nl, RTM_GETADDR_, RTM_NEWADDR_, AF_INET6, see_dad, &d) >= 1);
		EXPECT(d.found, 1);
	}
	EXPECT(S3(SYS_bind, fd, &a, sizeof(a)), 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(addr6_req(nl, RTM_DELADDR_, nic.index[0], addr), 0);
	EXPECT(S1(SYS_close, nl), 0);
	return CONF_PASS;
}

#define NEXTHDR_HOP_ 0
#define NEXTHDR_ROUTING_ 43
#define NEXTHDR_FRAGMENT_ 44
#define NEXTHDR_DEST_ 60
#define ICMPV6_PARAMPROB_ 4
#define FRAG_DGRAM_LEN 3000

/* The checksum of an upper-layer message of protocol @proto, ::1 to ::1. */
static uint16_t csum6_lo(uint8_t proto, const uint8_t *msg, uint32_t len)
{
	const uint8_t *one = in6addr_loopback.s6_addr;
	uint32_t sum = 0;
	uint32_t i;

	for (i = 0; i < 16; i += 2)
		sum += 2 * (uint32_t)(one[i] << 8 | one[i + 1]);
	sum += len + proto;
	for (i = 0; i + 1 < len; i += 2)
		sum += (uint32_t)(msg[i] << 8 | msg[i + 1]);
	if (len & 1)
		sum += (uint32_t)msg[len - 1] << 8;
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return (uint16_t)~sum;
}

/*
 * An IPv6 packet ::1 to ::1 as a frame on lo through the AF_PACKET socket
 * @fd: @ext (@elen bytes of extension headers, the first named by @next)
 * then @len bytes of @data.
 */
static long send_lo6(long fd, uint8_t next, const uint8_t *ext, uint32_t elen,
		     const uint8_t *data, uint32_t len)
{
	static uint8_t frame[14 + 40 + 1500];
	struct sockaddr_ll6 lo = { PF_PACKET_, __builtin_bswap16(ETH_P_IPV6_), 1, 0, 0, 6, { 0 } };
	uint8_t *ip = frame + 14;
	uint32_t plen = elen + len;

	if (40 + plen > 1500)
		return -1000;
	memset(frame, 0, 14 + 40);
	frame[12] = ETH_P_IPV6_ >> 8;
	frame[13] = ETH_P_IPV6_ & 0xff;
	ip[0] = 0x60;
	ip[4] = (uint8_t)(plen >> 8);
	ip[5] = (uint8_t)plen;
	ip[6] = next;
	ip[7] = 64;
	rt_copy(ip + 8, in6addr_loopback.s6_addr, 16);
	rt_copy(ip + 24, in6addr_loopback.s6_addr, 16);
	rt_copy(ip + 40, ext, elen);
	rt_copy(ip + 40 + elen, data, len);
	return S6(SYS_sendto, fd, frame, 14 + 40 + plen, 0, &lo, sizeof(lo));
}

/*
 * Fragment @n of the datagram @dg (@total bytes, upper layer @proto),
 * cut at 1232 bytes: a hop-by-hop header of padding (unfragmentable),
 * then the fragment header of id @id, M set unless it ends the datagram.
 */
static long send_frag(long fd, const uint8_t *dg, uint32_t total, uint32_t off, uint32_t len,
		      uint32_t id, uint8_t proto)
{
	uint8_t ext[8 + 8];
	int more = off + len < total;

	memset(ext, 0, sizeof(ext));
	ext[0] = NEXTHDR_FRAGMENT_;
	ext[2] = 1;	/* PadN of 4 */
	ext[3] = 4;
	ext[8] = proto;
	ext[10] = (uint8_t)(off >> 8);
	ext[11] = (uint8_t)((off & 0xf8) | (more ? 1 : 0));
	ext[12] = (uint8_t)(id >> 24);
	ext[13] = (uint8_t)(id >> 16);
	ext[14] = (uint8_t)(id >> 8);
	ext[15] = (uint8_t)id;
	return send_lo6(fd, NEXTHDR_HOP_, ext, sizeof(ext), dg + off, len);
}

/* A datagram on @fd within a second: its length, or -EAGAIN. */
static long recv_wait(long fd, uint8_t *buf, long len)
{
	long deadline = rt_now_ms() + 1000;
	long n;

	while ((n = S6(SYS_recvfrom, fd, buf, len, MSG_DONTWAIT, 0, 0)) == -EAGAIN &&
	       rt_now_ms() < deadline)
		rt_sleep_ms(10);
	return n;
}

/*
 * Fragment reassembly (RFC 8200 4.5, Linux net/ipv6/reassembly.c) and
 * extension headers on receive: a UDP datagram of 3000 bytes to [::1]:p,
 * a destination options header before its UDP header, cut in three
 * fragments behind a hop-by-hop header and sent out of order, arrives
 * whole. Fragments that overlap discard the datagram (RFC 5722); an
 * atomic fragment (offset 0, no M) is taken as is; a routing header with
 * no segments left is skipped. One with segments left, of an unknown
 * type, is answered by a Parameter Problem pointing at its type
 * (ipv6_rthdr_rcv()).
 */
int inet6_frag_reassembly(void)
{
	static uint8_t dg[8 + 8 + FRAG_DGRAM_LEN];
	static uint8_t got[FRAG_DGRAM_LEN + 16];
	static uint8_t in[2048];
	struct sockaddr_in6 me = lo6(0);
	uint32_t total = sizeof(dg);
	uint8_t rt[8 + 8];
	uint16_t sum;
	long deadline;
	long pk;
	long fd;
	long n;

	OK(fd, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, fd, &me, sizeof(me)), 0);
	EXPECT(name6(fd, &me, 0), 0);
	OK(pk, S3(SYS_socket, PF_PACKET_, SOCK_RAW | SOCK_NONBLOCK, __builtin_bswap16(ETH_P_IPV6_)));

	/* Destination options (PadN), then UDP. */
	memset(dg, 0, sizeof(dg));
	dg[0] = IPPROTO_UDP;
	dg[2] = 1;
	dg[3] = 4;
	dg[8] = 0x12;
	dg[9] = 0x34;
	rt_copy(dg + 10, &me.sin6_port, 2);
	dg[12] = (uint8_t)((total - 8) >> 8);
	dg[13] = (uint8_t)(total - 8);
	for (uint32_t i = 0; i < FRAG_DGRAM_LEN; i++)
		dg[16 + i] = (uint8_t)(i * 7 + 3);
	sum = csum6_lo(IPPROTO_UDP, dg + 8, total - 8);
	dg[14] = (uint8_t)(sum >> 8);
	dg[15] = (uint8_t)sum;

	CHECK(send_frag(pk, dg, total, 2464, total - 2464, 77, NEXTHDR_DEST_) > 0);
	CHECK(send_frag(pk, dg, total, 0, 1232, 77, NEXTHDR_DEST_) > 0);
	EXPECT(S6(SYS_recvfrom, fd, got, sizeof(got), MSG_DONTWAIT, 0, 0), -EAGAIN);
	CHECK(send_frag(pk, dg, total, 1232, 1232, 77, NEXTHDR_DEST_) > 0);
	EXPECT(recv_wait(fd, got, sizeof(got)), FRAG_DGRAM_LEN);
	CHECK(rt_memeq(got, dg + 16, FRAG_DGRAM_LEN));

	/* Overlap: 0..1232, then 1224..2456, then the rest. */
	CHECK(send_frag(pk, dg, total, 0, 1232, 78, NEXTHDR_DEST_) > 0);
	CHECK(send_frag(pk, dg, total, 1224, 1232, 78, NEXTHDR_DEST_) > 0);
	CHECK(send_frag(pk, dg, total, 1232, 1232, 78, NEXTHDR_DEST_) > 0);
	CHECK(send_frag(pk, dg, total, 2464, total - 2464, 78, NEXTHDR_DEST_) > 0);
	EXPECT(recv_wait(fd, got, sizeof(got)), -EAGAIN);

	/* An atomic fragment of a small datagram, without the options. */
	dg[8 + 4] = 0;
	dg[8 + 5] = 8 + 4;
	rt_copy(dg + 8 + 8, "atom", 4);
	dg[8 + 6] = 0;
	dg[8 + 7] = 0;
	sum = csum6_lo(IPPROTO_UDP, dg + 8, 12);
	dg[8 + 6] = (uint8_t)(sum >> 8);
	dg[8 + 7] = (uint8_t)sum;
	CHECK(send_frag(pk, dg + 8, 12, 0, 12, 79, IPPROTO_UDP) > 0);
	EXPECT(recv_wait(fd, got, sizeof(got)), 4);
	CHECK(rt_memeq(got, "atom", 4));

	/* A routing header, type 0x99, no segments left: skipped. */
	memset(rt, 0, sizeof(rt));
	rt[0] = IPPROTO_UDP;
	rt[1] = 0;
	rt[2] = 0x99;
	CHECK(send_lo6(pk, NEXTHDR_ROUTING_, rt, 8, dg + 8, 12) > 0);
	EXPECT(recv_wait(fd, got, sizeof(got)), 4);
	CHECK(rt_memeq(got, "atom", 4));

	/* One segment left: Parameter Problem, code 0, pointer 42. */
	rt[3] = 1;
	while (S6(SYS_recvfrom, pk, in, sizeof(in), 0, 0, 0) > 0)
		;
	CHECK(send_lo6(pk, NEXTHDR_ROUTING_, rt, 8, dg + 8, 12) > 0);
	deadline = rt_now_ms() + 3000;
	for (;;)
	{
		const uint8_t *ip = in + 14;
		const uint8_t *ic = ip + 40;

		n = S6(SYS_recvfrom, pk, in, sizeof(in), 0, 0, 0);
		if (n == -EAGAIN)
		{
			CHECK(rt_now_ms() < deadline);
			rt_sleep_ms(10);
			continue;
		}
		CHECK(n > 0);
		if (n < 14 + 40 + 8 || ip[6] != IPPROTO_ICMPV6 || ic[0] != ICMPV6_PARAMPROB_)
			continue;
		EXPECT(ic[1], 0);
		EXPECT(ic[4] << 24 | ic[5] << 16 | ic[6] << 8 | ic[7], 42);
		CHECK(rt_memeq(ic + 8 + 40, rt, 8));
		break;
	}
	EXPECT(recv_wait(fd, got, sizeof(got)), -EAGAIN);
	EXPECT(S1(SYS_close, pk), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* A datagram and where it came from on @fd within a second, or -EAGAIN. */
static long recv6_from(long fd, uint8_t *buf, long len, struct sockaddr_in6 *from)
{
	long deadline = rt_now_ms() + 1000;
	socklen_t alen;
	long n;

	do
	{
		alen = sizeof(*from);
		n = S6(SYS_recvfrom, fd, buf, len, MSG_DONTWAIT, from, &alen);
		if (n != -EAGAIN)
			break;
		rt_sleep_ms(10);
	} while (rt_now_ms() < deadline);
	if (n >= 0 && alen != sizeof(*from))
		return -1000;
	return n;
}

static int inet6_ping_dgram_body(void)
{
	struct sockaddr_in6 to = lo6(0);
	struct sockaddr_in6 me;
	struct sockaddr_in6 from;
	struct sockaddr_in6 m4 = mapped_lo(0);
	struct sockaddr_in to4 = lo4(0);
	uint8_t req[16] = { ICMPV6_ECHO_REQUEST_, 0, 0, 0, 0x77, 0x77, 0, 3 };
	uint8_t got[64];
	long fd;

	EXPECT_ERR(S3(SYS_socket, AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6), EACCES);
	EXPECT(conf_ping_range("0 0"), 3);
	OK(fd, S3(SYS_socket, AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6));
	EXPECT(int_opt6(fd, IPV6_V6ONLY_), 1);
	rt_copy(req + 8, "ir0-ping", 8);
	EXPECT(S6(SYS_sendto, fd, req, sizeof(req), 0, &to, sizeof(to)), (long)sizeof(req));
	EXPECT(name6(fd, &me, 0), 0);
	CHECK(port_of(&me) != 0);
	EXPECT(recv6_from(fd, got, sizeof(got), &from), (long)sizeof(req));
	EXPECT(got[0], ICMPV6_ECHO_REPLY_);
	EXPECT(got[1], 0);
	CHECK(rt_memeq(got + 4, &me.sin6_port, 2));
	CHECK(got[6] == 0 && got[7] == 3 && rt_memeq(got + 8, "ir0-ping", 8));
	EXPECT(csum6(in6addr_loopback.s6_addr, in6addr_loopback.s6_addr, got, sizeof(req)), 0);
	CHECK(rt_memeq(&from.sin6_addr, &in6addr_loopback, 16));
	EXPECT(port_of(&from), 0);

	/* Only echo requests, only to IPv6 addresses. */
	req[0] = 1;
	EXPECT_ERR(S6(SYS_sendto, fd, req, sizeof(req), 0, &to, sizeof(to)), EINVAL);
	req[0] = ICMPV6_ECHO_REQUEST_;
	EXPECT_ERR(S6(SYS_sendto, fd, req, sizeof(req), 0, &m4, sizeof(m4)), EINVAL);
	EXPECT_ERR(S6(SYS_sendto, fd, req, sizeof(req), 0, &to4, sizeof(to4)), EINVAL);
	EXPECT(S3(SYS_connect, fd, &to, sizeof(to)), 0);
	req[7] = 4;
	EXPECT(S3(SYS_write, fd, req, sizeof(req)), (long)sizeof(req));
	EXPECT(recv6_from(fd, got, sizeof(got), &from), (long)sizeof(req));
	CHECK(got[0] == ICMPV6_ECHO_REPLY_ && got[7] == 4);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * IPv6 ping sockets (Linux net/ipv6/ping.c): SOCK_DGRAM with
 * IPPROTO_ICMPV6, IPV6_V6ONLY, gated by net.ipv4.ping_group_range as the
 * IPv4 ones. The kernel fills in the identifier (the port) and the
 * checksum of each echo request; recv(2) reads the echo reply for it.
 */
int inet6_ping_dgram(void)
{
	int r = inet6_ping_dgram_body();

	(void)conf_ping_range("1 0");
	return r;
}

#define SOL_RAW_ 255
#define SOL_ICMPV6_ 58
#define IPV6_CHECKSUM_ 7
#define ICMPV6_FILTER_ 1

/* A raw ICMPv6 message of @fd within a second whose type is not @skip. */
static long raw6_next(long fd, uint8_t *buf, long len, int skip)
{
	struct sockaddr_in6 from;
	long n;

	do
		n = recv6_from(fd, buf, len, &from);
	while (n > 0 && buf[0] == skip);
	if (n > 0 && !rt_memeq(&from.sin6_addr, &in6addr_loopback, 16))
		return -1001;
	return n;
}

/*
 * AF_INET6 SOCK_RAW (Linux net/ipv6/raw.c), privileged: a socket of
 * IPPROTO_ICMPV6 reads every ICMPv6 message for this host without the
 * IPv6 header, as ICMP6_FILTER lets it, and sends messages whose checksum
 * the kernel fills in (IPV6_CHECKSUM is 2, and the IPPROTO_IPV6 level may
 * not change it, RFC 3542). Another protocol has no checksum unless
 * IPV6_CHECKSUM names its even offset; then it is filled in on send and
 * checked on receive.
 */
int inet6_raw_icmpv6(void)
{
	struct sockaddr_in6 to = lo6(0);
	struct sockaddr_in6 port = lo6(0);
	struct sockaddr_in to4 = lo4(0);
	uint32_t filter[8];
	uint32_t back[8];
	socklen_t flen = sizeof(back);
	uint8_t req[16] = { ICMPV6_ECHO_REQUEST_, 0, 0, 0, 0x12, 0x34, 0, 1 };
	uint8_t dg[8 + 4] = { 0x0f, 0xa0 };
	uint8_t got[64];
	int v;
	long fd;
	long r17;
	long udp;

	OK(fd, S3(SYS_socket, AF_INET6, SOCK_RAW, IPPROTO_ICMPV6));
	v = 4;
	EXPECT_ERR(S5(SYS_setsockopt, fd, SOL_IPV6_, IPV6_CHECKSUM_, &v, sizeof(v)), EINVAL);
	EXPECT(int_opt6(fd, IPV6_CHECKSUM_), 2);

	/* Block all, pass echo replies. */
	memset(filter, 0xff, sizeof(filter));
	filter[ICMPV6_ECHO_REPLY_ >> 5] &= ~(1U << (ICMPV6_ECHO_REPLY_ & 31));
	EXPECT(S5(SYS_setsockopt, fd, SOL_ICMPV6_, ICMPV6_FILTER_, filter, sizeof(filter)), 0);
	EXPECT(S5(SYS_getsockopt, fd, SOL_ICMPV6_, ICMPV6_FILTER_, back, &flen), 0);
	EXPECT((long)flen, (long)sizeof(back));
	CHECK(rt_memeq(back, filter, sizeof(filter)));
	rt_copy(req + 8, "raw-icmp", 8);
	EXPECT(S6(SYS_sendto, fd, req, sizeof(req), 0, &to, sizeof(to)), (long)sizeof(req));
	EXPECT(raw6_next(fd, got, sizeof(got), -1), (long)sizeof(req));
	EXPECT(got[0], ICMPV6_ECHO_REPLY_);
	CHECK(rt_memeq(got + 4, req + 4, 12));
	EXPECT(csum6(in6addr_loopback.s6_addr, in6addr_loopback.s6_addr, got, sizeof(req)), 0);
	EXPECT(S6(SYS_recvfrom, fd, got, sizeof(got), MSG_DONTWAIT, 0, 0), -EAGAIN);

	/* Pass all: the request looped back is read too, then the reply. */
	memset(filter, 0, sizeof(filter));
	EXPECT(S5(SYS_setsockopt, fd, SOL_ICMPV6_, ICMPV6_FILTER_, filter, sizeof(filter)), 0);
	req[7] = 2;
	EXPECT(S6(SYS_sendto, fd, req, sizeof(req), 0, &to, sizeof(to)), (long)sizeof(req));
	EXPECT(raw6_next(fd, got, sizeof(got), -1), (long)sizeof(req));
	EXPECT(got[0], ICMPV6_ECHO_REQUEST_);
	EXPECT(csum6(in6addr_loopback.s6_addr, in6addr_loopback.s6_addr, got, sizeof(req)), 0);
	EXPECT(raw6_next(fd, got, sizeof(got), -1), (long)sizeof(req));
	CHECK(got[0] == ICMPV6_ECHO_REPLY_ && got[7] == 2);
	EXPECT_ERR(S6(SYS_sendto, fd, req, sizeof(req), 0, &to4, sizeof(to4)), EINVAL);
	EXPECT(S1(SYS_close, fd), 0);

	/* A raw UDP socket: the checksum at offset 6 when asked for. */
	OK(udp, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, udp, &port, sizeof(port)), 0);
	EXPECT(name6(udp, &port, 0), 0);
	OK(r17, S3(SYS_socket, AF_INET6, SOCK_RAW, IPPROTO_UDP));
	EXPECT(int_opt6(r17, IPV6_CHECKSUM_), -1);
	EXPECT_ERR(S5(SYS_getsockopt, r17, SOL_ICMPV6_, ICMPV6_FILTER_, back, &flen), EOPNOTSUPP);
	v = 5;
	EXPECT_ERR(S5(SYS_setsockopt, r17, SOL_IPV6_, IPV6_CHECKSUM_, &v, sizeof(v)), EINVAL);
	v = 6;
	EXPECT(S5(SYS_setsockopt, r17, SOL_RAW_, IPV6_CHECKSUM_, &v, sizeof(v)), 0);
	EXPECT(int_opt6(r17, IPV6_CHECKSUM_), 6);
	rt_copy(dg + 2, &port.sin6_port, 2);
	dg[5] = sizeof(dg);
	rt_copy(dg + 8, "raw6", 4);
	EXPECT(S6(SYS_sendto, r17, dg, sizeof(dg), 0, &to, sizeof(to)), (long)sizeof(dg));
	EXPECT(recv_wait(udp, got, sizeof(got)), 4);
	CHECK(rt_memeq(got, "raw6", 4));
	EXPECT(raw6_next(r17, got, sizeof(got), -1), (long)sizeof(dg));
	CHECK(rt_memeq(got + 8, "raw6", 4) && (got[6] | got[7]) != 0);
	EXPECT(csum6_lo(IPPROTO_UDP, got, sizeof(dg)), 0);
	v = 12;
	EXPECT(S5(SYS_setsockopt, r17, SOL_RAW_, IPV6_CHECKSUM_, &v, sizeof(v)), 0);
	EXPECT_ERR(S6(SYS_sendto, r17, dg, sizeof(dg), 0, &to, sizeof(to)), EINVAL);
	EXPECT(S1(SYS_close, r17), 0);
	EXPECT(S1(SYS_close, udp), 0);
	return CONF_PASS;
}

/*
 * What a raw socket sends by lo carries the checksum its caller wrote: a
 * wrong one drops the datagram there too, as only a segment whose checksum
 * the kernel itself left undone (CHECKSUM_PARTIAL) goes unchecked. Privileged.
 */
int inet6_lo_raw_bad_checksum(void)
{
	struct sockaddr_in6 to = lo6(0);
	struct sockaddr_in6 port = lo6(0);
	uint8_t dg[8 + 4] = { 0x0f, 0xa0 };
	uint8_t got[64];
	uint16_t sum;
	long raw;
	long udp;

	OK(udp, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, udp, &port, sizeof(port)), 0);
	EXPECT(name6(udp, &port, 0), 0);
	OK(raw, S3(SYS_socket, AF_INET6, SOCK_RAW, IPPROTO_UDP));
	rt_copy(dg + 2, &port.sin6_port, 2);
	dg[5] = sizeof(dg);
	rt_copy(dg + 8, "bad!", 4);
	sum = (uint16_t)(csum6_lo(IPPROTO_UDP, dg, sizeof(dg)) ^ 0x0101);
	dg[6] = (uint8_t)(sum >> 8);
	dg[7] = (uint8_t)sum;
	EXPECT(S6(SYS_sendto, raw, dg, sizeof(dg), 0, &to, sizeof(to)), (long)sizeof(dg));
	dg[6] = 0;
	dg[7] = 0;
	rt_copy(dg + 8, "good", 4);
	sum = csum6_lo(IPPROTO_UDP, dg, sizeof(dg));
	dg[6] = (uint8_t)(sum >> 8);
	dg[7] = (uint8_t)sum;
	EXPECT(S6(SYS_sendto, raw, dg, sizeof(dg), 0, &to, sizeof(to)), (long)sizeof(dg));
	EXPECT(recv_wait(udp, got, sizeof(got)), 4);
	CHECK(rt_memeq(got, "good", 4));
	EXPECT(S6(SYS_recvfrom, udp, got, sizeof(got), MSG_DONTWAIT, 0, 0), -EAGAIN);
	EXPECT(S1(SYS_close, raw), 0);
	EXPECT(S1(SYS_close, udp), 0);
	return CONF_PASS;
}

#define IPV6_DONTFRAG_ 62
#define IPV6_MTU_DISCOVER_ 23
#define IPV6_PMTUDISC_DONT_ 0
#define IPV6_PMTUDISC_DO_ 2
#define IPV6_PMTUDISC_PROBE_ 3
#define IPV6_PMTUDISC_OMIT_ 5
#define FRAG_SEND_LEN 3000
#define FRAG_PIECE 1232

/*
 * The fragments of one datagram from port @sport that @pk saw: 0 when
 * they are 0, 1232 and 2464 bytes in, of the same id, the last without M,
 * each within 1280 bytes of IPv6.
 */
static long seen_fragments(long pk, uint16_t sport)
{
	static uint8_t in[2048];
	uint32_t id = 0;
	int next = 0;
	long n;

	while (next < 3 && (n = recv_wait(pk, in, sizeof(in))) > 0)
	{
		const uint8_t *ip = in + 14;
		const uint8_t *fh = ip + 40;
		uint32_t off;
		uint32_t fid;

		if (n < 14 + 48 || ip[6] != NEXTHDR_FRAGMENT_ || fh[0] != IPPROTO_UDP)
			continue;
		off = (uint32_t)(fh[2] << 8 | (fh[3] & 0xf8));
		fid = (uint32_t)fh[4] << 24 | (uint32_t)fh[5] << 16 | (uint32_t)fh[6] << 8 | fh[7];
		if (off == 0 && __builtin_bswap16(*(const uint16_t *)(fh + 8)) != sport)
			continue;
		if (off != (uint32_t)next * FRAG_PIECE || n - 14 > 1280 || (next && fid != id) ||
		    (fh[3] & 1) != (next < 2))
			return -1000 - next;
		id = fid;
		next++;
	}
	return next == 3 ? 0 : -1;
}

/*
 * IPv6 fragments on send (Linux ip6_fragment(), __ip6_append_data()): a
 * UDP datagram above the path MTU (IPV6_MTU caps it, from 1280) goes in
 * fragments of 1232 bytes, 8-byte aligned, and arrives whole. IPV6_DONTFRAG,
 * or IPV6_MTU_DISCOVER DO or PROBE, make it EMSGSIZE instead; DONT and
 * OMIT fragment. A raw ICMPv6 echo request fragments the same way.
 */
int inet6_udp_frag_send(void)
{
	static uint8_t dg[FRAG_SEND_LEN];
	static uint8_t got[FRAG_SEND_LEN + 16];
	struct sockaddr_in6 to = lo6(0);
	struct sockaddr_in6 me;
	struct sockaddr_in6 from;
	int v;
	long rx;
	long tx;
	long pk;
	long raw;

	for (v = 0; v < FRAG_SEND_LEN; v++)
		dg[v] = (uint8_t)(v * 13 + 1);
	OK(rx, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, rx, &to, sizeof(to)), 0);
	EXPECT(name6(rx, &to, 0), 0);
	OK(tx, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	v = 1000;
	EXPECT_ERR(S5(SYS_setsockopt, tx, SOL_IPV6_, IPV6_MTU_, &v, sizeof(v)), EINVAL);
	v = 1280;
	EXPECT(S5(SYS_setsockopt, tx, SOL_IPV6_, IPV6_MTU_, &v, sizeof(v)), 0);
	OK(pk, S3(SYS_socket, PF_PACKET_, SOCK_RAW | SOCK_NONBLOCK, __builtin_bswap16(ETH_P_IPV6_)));
	EXPECT(S6(SYS_sendto, tx, dg, sizeof(dg), 0, &to, sizeof(to)), (long)sizeof(dg));
	EXPECT(name6(tx, &me, 0), 0);
	EXPECT(recv6_from(rx, got, sizeof(got), &from), (long)sizeof(dg));
	CHECK(rt_memeq(got, dg, sizeof(dg)));
	EXPECT(seen_fragments(pk, (uint16_t)port_of(&me)), 0);

	EXPECT(int_opt6(tx, IPV6_DONTFRAG_), 0);
	v = 1;
	EXPECT(S5(SYS_setsockopt, tx, SOL_IPV6_, IPV6_DONTFRAG_, &v, sizeof(v)), 0);
	EXPECT(int_opt6(tx, IPV6_DONTFRAG_), 1);
	EXPECT_ERR(S6(SYS_sendto, tx, dg, sizeof(dg), 0, &to, sizeof(to)), EMSGSIZE);
	EXPECT(S6(SYS_sendto, tx, dg, FRAG_PIECE, 0, &to, sizeof(to)), FRAG_PIECE);
	EXPECT(recv6_from(rx, got, sizeof(got), &from), FRAG_PIECE);
	v = 0;
	EXPECT(S5(SYS_setsockopt, tx, SOL_IPV6_, IPV6_DONTFRAG_, &v, sizeof(v)), 0);
	for (v = IPV6_PMTUDISC_DONT_; v <= IPV6_PMTUDISC_OMIT_; v++)
	{
		long want = v == IPV6_PMTUDISC_DO_ || v == IPV6_PMTUDISC_PROBE_ || v == 4 ?
			    -EMSGSIZE : (long)sizeof(dg);

		EXPECT(S5(SYS_setsockopt, tx, SOL_IPV6_, IPV6_MTU_DISCOVER_, &v, sizeof(v)), 0);
		EXPECT(S6(SYS_sendto, tx, dg, sizeof(dg), 0, &to, sizeof(to)), want);
		if (want > 0)
			EXPECT(recv6_from(rx, got, sizeof(got), &from), (long)sizeof(dg));
	}
	EXPECT_ERR(S5(SYS_setsockopt, tx, SOL_IPV6_, IPV6_MTU_DISCOVER_, &v, sizeof(v)), EINVAL);

	/* A raw echo request of 3000 bytes: fragments, then the reply whole. */
	OK(raw, S3(SYS_socket, AF_INET6, SOCK_RAW, IPPROTO_ICMPV6));
	v = 1280;
	EXPECT(S5(SYS_setsockopt, raw, SOL_IPV6_, IPV6_MTU_, &v, sizeof(v)), 0);
	memset(dg, 0, 8);
	dg[0] = ICMPV6_ECHO_REQUEST_;
	dg[4] = 0x56;
	dg[7] = 9;
	to.sin6_port = 0;
	EXPECT(S6(SYS_sendto, raw, dg, sizeof(dg), 0, &to, sizeof(to)), (long)sizeof(dg));
	EXPECT(raw6_next(raw, got, sizeof(got), ICMPV6_ECHO_REQUEST_), (long)sizeof(dg));
	CHECK(got[0] == ICMPV6_ECHO_REPLY_ && got[4] == 0x56 && got[7] == 9);
	CHECK(rt_memeq(got + 8, dg + 8, sizeof(dg) - 8));
	EXPECT(S1(SYS_close, raw), 0);
	EXPECT(S1(SYS_close, pk), 0);
	EXPECT(S1(SYS_close, tx), 0);
	EXPECT(S1(SYS_close, rx), 0);
	return CONF_PASS;
}

#define IPV6_RECVHOPLIMIT_ 51
#define IPV6_HOPLIMIT_ 52
#define IPV6_RECVTCLASS_ 66
#define IPV6_TCLASS_ 67

/* sendmsg(2) of @len bytes to @to with @clen bytes of control at @ctl. */
static long send6_ctl(long fd, const void *data, long len, const struct sockaddr_in6 *to,
		      const void *ctl, size_t clen)
{
	struct iovec iov = { (void *)data, (size_t)len };
	struct msghdr m;

	memset(&m, 0, sizeof(m));
	m.msg_name = (void *)to;
	m.msg_namelen = sizeof(*to);
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = (void *)ctl;
	m.msg_controllen = clen;
	return S3(SYS_sendmsg, fd, &m, 0);
}

/* One control message at @buf: its space. */
static size_t ctl6(void *buf, int level, int type, const void *data, size_t len)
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
 * The next datagram on @fd: its hop limit and traffic class as
 * hops << 8 | tclass, from IPV6_HOPLIMIT and IPV6_TCLASS messages that
 * follow IPV6_PKTINFO in that order; -1000 when they are not so.
 */
static long hops_tclass(long fd)
{
	union
	{
		struct cmsghdr h;
		char b[CMSG_SPACE(20) + CMSG_SPACE(4) * 2];
	} ctl;
	static const int order[3] = { IPV6_PKTINFO_, IPV6_HOPLIMIT_, IPV6_TCLASS_ };
	static const size_t size[3] = { 20, 4, 4 };
	struct iovec iov;
	struct msghdr m;
	struct cmsghdr *c;
	int val[3] = { 0, 0, 0 };
	char buf[8];
	long deadline = rt_now_ms() + 1000;
	long n;
	int i = 0;

	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	memset(&m, 0, sizeof(m));
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	do
	{
		m.msg_control = &ctl;
		m.msg_controllen = sizeof(ctl);
		n = S3(SYS_recvmsg, fd, &m, MSG_DONTWAIT);
		if (n == -EAGAIN)
			rt_sleep_ms(10);
	} while (n == -EAGAIN && rt_now_ms() < deadline);
	if (n < 0)
		return n;
	for (c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c), i++)
	{
		if (i >= 3 || c->cmsg_level != SOL_IPV6_ || c->cmsg_type != order[i] ||
		    c->cmsg_len != CMSG_LEN(size[i]))
			return -1000;
		if (i)
			rt_copy(&val[i], CMSG_DATA(c), 4);
	}
	return i == 3 ? val[1] << 8 | val[2] : -1000 - i;
}

/*
 * Control messages of an AF_INET6 datagram socket (Linux
 * ip6_datagram_send_ctl(), ip6_datagram_recv_ctl()): IPV6_HOPLIMIT and
 * IPV6_TCLASS set those of one datagram (a hop limit of -1 is the
 * socket's); with
 * IPV6_RECVHOPLIMIT and IPV6_RECVTCLASS each datagram brings them, after
 * IPV6_PKTINFO. IPV6_PKTINFO picks the source and interface of one
 * datagram (the interface must be there, ENODEV; the source ours), or
 * the interface of all as a socket option. IPV6_DONTFRAG is per datagram
 * too. Bad values, another
 * length or an unknown type are EINVAL; another level is not for IPv6.
 */
int inet6_cmsg_send(void)
{
	union
	{
		struct cmsghdr h;
		char b[CMSG_SPACE(20) + CMSG_SPACE(4) * 2];
	} ctl;
	static uint8_t big[2000];
	struct sockaddr_in6 to = lo6(0);
	uint8_t pi[20];
	uint8_t one8 = 1;
	int32_t ifindex;
	int v;
	size_t n;
	long rx;
	long tx;

	OK(rx, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, rx, &to, sizeof(to)), 0);
	EXPECT(name6(rx, &to, 0), 0);
	OK(tx, S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0));
	v = 1;
	EXPECT(S5(SYS_setsockopt, rx, SOL_IPV6_, IPV6_RECVPKTINFO_, &v, sizeof(v)), 0);
	EXPECT(S5(SYS_setsockopt, rx, SOL_IPV6_, IPV6_RECVHOPLIMIT_, &v, sizeof(v)), 0);
	EXPECT(S5(SYS_setsockopt, rx, SOL_IPV6_, IPV6_RECVTCLASS_, &v, sizeof(v)), 0);
	EXPECT(int_opt6(rx, IPV6_RECVHOPLIMIT_), 1);
	EXPECT(int_opt6(rx, IPV6_RECVTCLASS_), 1);

	EXPECT(send6_ctl(tx, "a", 1, &to, 0, 0), 1);
	EXPECT(hops_tclass(rx), 64 << 8 | 0);
	v = 0x10;
	EXPECT(S5(SYS_setsockopt, tx, SOL_IPV6_, IPV6_TCLASS_, &v, sizeof(v)), 0);
	EXPECT(send6_ctl(tx, "b", 1, &to, 0, 0), 1);
	EXPECT(hops_tclass(rx), 64 << 8 | 0x10);
	v = 7;
	n = ctl6(&ctl, SOL_IPV6_, IPV6_HOPLIMIT_, &v, 4);
	v = 0x28;
	n += ctl6(ctl.b + n, SOL_IPV6_, IPV6_TCLASS_, &v, 4);
	EXPECT(send6_ctl(tx, "c", 1, &to, &ctl, n), 1);
	EXPECT(hops_tclass(rx), 7 << 8 | 0x28);
	v = -1;
	n = ctl6(&ctl, SOL_IPV6_, IPV6_HOPLIMIT_, &v, 4);
	EXPECT(send6_ctl(tx, "d", 1, &to, &ctl, n), 1);
	EXPECT(hops_tclass(rx), 64 << 8 | 0x10);

	v = 256;
	n = ctl6(&ctl, SOL_IPV6_, IPV6_HOPLIMIT_, &v, 4);
	EXPECT_ERR(send6_ctl(tx, "e", 1, &to, &ctl, n), EINVAL);
	n = ctl6(&ctl, SOL_IPV6_, IPV6_TCLASS_, &one8, 1);
	EXPECT_ERR(send6_ctl(tx, "e", 1, &to, &ctl, n), EINVAL);
	v = 1;
	n = ctl6(&ctl, SOL_IPV6_, 99, &v, 4);
	EXPECT_ERR(send6_ctl(tx, "e", 1, &to, &ctl, n), EINVAL);
	n = ctl6(&ctl, IPPROTO_IP, 1, &v, 4);
	EXPECT(send6_ctl(tx, "f", 1, &to, &ctl, n), 1);
	EXPECT(hops_tclass(rx), 64 << 8 | 0x10);

	/* IPV6_PKTINFO on one datagram. */
	rt_copy(pi, &in6addr_loopback, 16);
	ifindex = LOOPBACK_IFINDEX6_;
	rt_copy(pi + 16, &ifindex, 4);
	n = ctl6(&ctl, SOL_IPV6_, IPV6_PKTINFO_, pi, 20);
	EXPECT(send6_ctl(tx, "g", 1, &to, &ctl, n), 1);
	EXPECT(hops_tclass(rx), 64 << 8 | 0x10);
	n = ctl6(&ctl, SOL_IPV6_, IPV6_PKTINFO_, pi, 16);
	EXPECT_ERR(send6_ctl(tx, "e", 1, &to, &ctl, n), EINVAL);
	ifindex = 9999;
	rt_copy(pi + 16, &ifindex, 4);
	n = ctl6(&ctl, SOL_IPV6_, IPV6_PKTINFO_, pi, 20);
	EXPECT_ERR(send6_ctl(tx, "e", 1, &to, &ctl, n), ENODEV);
	ifindex = 0;
	rt_copy(pi + 16, &ifindex, 4);
	pi[0] = 0x20;
	pi[1] = 0x01;
	pi[2] = 0x0d;
	pi[3] = 0xb8;
	n = ctl6(&ctl, SOL_IPV6_, IPV6_PKTINFO_, pi, 20);
	EXPECT_ERR(send6_ctl(tx, "e", 1, &to, &ctl, n), EINVAL);

	/* As a socket option. */
	rt_copy(pi, &in6addr_loopback, 16);
	ifindex = LOOPBACK_IFINDEX6_;
	rt_copy(pi + 16, &ifindex, 4);
	EXPECT_ERR(S5(SYS_setsockopt, tx, SOL_IPV6_, IPV6_PKTINFO_, pi, 16), EINVAL);
	EXPECT(S5(SYS_setsockopt, tx, SOL_IPV6_, IPV6_PKTINFO_, pi, 20), 0);
	EXPECT(send6_ctl(tx, "h", 1, &to, 0, 0), 1);
	EXPECT(hops_tclass(rx), 64 << 8 | 0x10);

	/* IPV6_DONTFRAG on one datagram. */
	v = 1280;
	EXPECT(S5(SYS_setsockopt, tx, SOL_IPV6_, IPV6_MTU_, &v, sizeof(v)), 0);
	v = 1;
	n = ctl6(&ctl, SOL_IPV6_, IPV6_DONTFRAG_, &v, 4);
	EXPECT_ERR(send6_ctl(tx, big, sizeof(big), &to, &ctl, n), EMSGSIZE);
	EXPECT(send6_ctl(tx, big, sizeof(big), &to, 0, 0), (long)sizeof(big));
	EXPECT(S1(SYS_close, tx), 0);
	EXPECT(S1(SYS_close, rx), 0);
	return CONF_PASS;
}
