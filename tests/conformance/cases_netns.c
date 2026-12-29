/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_netns.c
 * Description: Network namespaces (network_namespaces(7)): CLONE_NEWNET in
 *              unshare(2), clone(2) and setns(2), and what is private to
 *              each: devices, addresses, routes, ports, /proc/net and
 *              /sys/class/net.
 */

#include "conf.h"
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/un.h>

#define WAIT_MS 5000L
#define CHILD_UID 1000
#define CHILD_OK 7
#define CONF_CLONE_NEWNS 0x00020000UL
#define CONF_CLONE_NEWNET 0x40000000UL
#define CONF_MS_REC 16384UL
#define CONF_MS_BIND 4096UL
#define CONF_MS_SLAVE (1UL << 19)
#define CONF_MS_SHARED (1UL << 20)
#define CONF_MNT_DETACH 2
#define CONF_MS_PRIVATE (1UL << 18)
/* include/uapi/linux/sockios.h, if.h */
#define SIOCGIFFLAGS_ 0x8913
#define SIOCSIFFLAGS_ 0x8914
#define SIOCGIFINDEX_ 0x8933
#define IFF_UP_ 0x1
#define NET_BUF 4096
#define LINK_LEN 64
#define BACKLOG 4
/* rtnetlink: include/uapi/linux/{rtnetlink,netlink,if_link,veth}.h */
#define NL_ROUTE_ 0
#define NL_ERROR_ 2
#define NLF_ACK 0x5			/* REQUEST | ACK */
#define NLF_NEW 0x605			/* and EXCL | CREATE */
#define NLF_GET 0x1
#define RTM_NEWLINK_ 16
#define RTM_DELLINK_ 17
#define RTM_GETLINK_ 18
#define RTM_SETLINK_ 19
#define RTM_NEWADDR_ 20
#define IFLA_ADDRESS_ 1
#define IFLA_IFNAME_ 3
#define IFLA_LINK_ 5
#define IFLA_OPERSTATE_ 16
#define IFLA_LINKINFO_ 18
#define IFLA_NET_NS_PID_ 19
#define IFLA_NET_NS_FD_ 28
#define IFLA_LINK_NETNSID_ 37
#define IFLA_INFO_KIND_ 1
#define IFLA_INFO_DATA_ 2
#define VETH_INFO_PEER_ 1
#define IFA_LOCAL_ 2
#define OPER_LOWERLAYERDOWN 3
#define OPER_UP 6
#define ECHO_PORT 7077
#define MCAST_PORT 7078
#define KEEP_WAIT_S 10
#define TCP_USER_TIMEOUT_ 18
/* Longer than one retry (600 ms), and until the next of the default 8. */
#define ORPHAN_GONE_MS 2000
#define ORPHAN_WAIT_S 3
#define KEEP_ALIVE_MS 3500
#define KEEP_CHILD_MS 20000L
#define LOSSY_BYTES (1U << 20)
#define LOSSY_STEP 4096
#define LOSSY_ONE_IN 64
#define LOSSY_MS 20000L
#define MCAST_IGMP_LEN 40		/* header, router alert, one record */
#define MCAST_JOINED 4			/* CHANGE_TO_EXCLUDE_MODE */
#define MCAST_LEFT 3			/* CHANGE_TO_INCLUDE_MODE */
#define ETH_P_IP_BE 0x0008
#define POLL_STEP_MS 10

struct net_ifreq
{
	char name[16];
	union
	{
		short flags;
		int index;
		char pad[24];
	} u;
};

static struct sockaddr_in net_lo4(int port)
{
	struct sockaddr_in a;

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = __builtin_bswap16((unsigned short)port);
	a.sin_addr.s_addr = __builtin_bswap32(0x7f000001U);
	return a;
}

static struct sockaddr_in6 net_lo6(int port)
{
	struct sockaddr_in6 a;

	memset(&a, 0, sizeof(a));
	a.sin6_family = AF_INET6;
	a.sin6_port = __builtin_bswap16((unsigned short)port);
	a.sin6_addr.s6_addr[15] = 1;
	return a;
}

static void net_post(int fd)
{
	(void)S3(SYS_write, fd, "x", 1);
}

static int net_wait(int fd)
{
	char c;

	return S3(SYS_read, fd, &c, 1) == 1;
}

/* The exit code of the child @pid, or -1000 - what went wrong. */
static long net_exit_code(long pid)
{
	int status = 0;
	long ret = conf_child_status(pid, &status, WAIT_MS);

	if (ret != pid)
		return -1000 + ret;
	return RT_EXITED(status) ? RT_EXITCODE(status) : -RT_TERMSIG(status);
}

/* Does the file at @path hold @want? -errno when it cannot be read. */
static long net_file_has(const char *path, const char *want)
{
	static char text[NET_BUF];
	size_t wl = rt_strlen(want);
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	long len = 0;
	long n;

	if (fd < 0)
		return fd;
	while (len < NET_BUF && (n = S3(SYS_read, fd, text + len, NET_BUF - len)) > 0)
		len += n;
	S1(SYS_close, fd);
	for (long i = 0; i + (long)wl <= len; i++)
		if (rt_memeq(text + i, want, wl))
			return 1;
	return 0;
}

/* The interfaces of /proc/net/dev: its lines but the two of the heading. */
static long net_dev_count(void)
{
	static char text[NET_BUF];
	long fd = S4(SYS_openat, AT_FDCWD, "/proc/net/dev", O_RDONLY, 0);
	long len = 0;
	long lines = 0;
	long n;

	if (fd < 0)
		return fd;
	while (len < NET_BUF && (n = S3(SYS_read, fd, text + len, NET_BUF - len)) > 0)
		len += n;
	S1(SYS_close, fd);
	for (long i = 0; i < len; i++)
		lines += text[i] == '\n';
	return lines - 2;
}

/* /proc/<pid>/ns/net, or that of the caller for @pid 0. */
static char *net_ns_path(char *out, size_t cap, long pid)
{
	out[0] = '\0';
	rt_cat(out, cap, "/proc/");
	if (pid)
		rt_catn(out, cap, pid);
	else
		rt_cat(out, cap, "self");
	return rt_cat(out, cap, "/ns/net");
}

/* The namespace of @pid as its link names it: "net:[<inode>]". */
static int net_ns_link(long pid, char out[LINK_LEN])
{
	char path[LINK_LEN];
	long n = S4(SYS_readlinkat, AT_FDCWD, net_ns_path(path, sizeof(path), pid), out,
		    LINK_LEN - 1);

	if (n <= 5 || !rt_memeq(out, "net:[", 5))
		return 0;
	out[n] = '\0';
	return 1;
}

/* The flags of lo, or -errno. */
static long net_lo_flags(long s)
{
	struct net_ifreq r = { "lo", { 0 } };
	long ret = S3(SYS_ioctl, s, SIOCGIFFLAGS_, &r);

	return ret < 0 ? ret : (unsigned short)r.u.flags;
}

static long net_lo_up(long s)
{
	struct net_ifreq r = { "lo", { 0 } };

	r.u.flags = IFF_UP_;
	return S3(SYS_ioctl, s, SIOCSIFFLAGS_, &r);
}

/* connect(2) of a new TCP socket to 127.0.0.1:@port. */
static long net_connect4(int port)
{
	struct sockaddr_in a = net_lo4(port);
	long s = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);
	long ret = S3(SYS_connect, s, &a, sizeof(a));

	S1(SYS_close, s);
	return ret;
}

/* A TCP listener of @family on loopback at @port (0: any), into @port. */
static long net_listen(int family, int *port)
{
	struct sockaddr_in a4 = net_lo4(*port);
	struct sockaddr_in6 a6 = net_lo6(*port);
	void *a = family == AF_INET ? (void *)&a4 : (void *)&a6;
	socklen_t len = family == AF_INET ? sizeof(a4) : sizeof(a6);
	long s = S3(SYS_socket, family, SOCK_STREAM, 0);
	long ret;

	if (s < 0)
		return s;
	ret = S3(SYS_bind, s, a, len);
	if (ret == 0)
		ret = S2(SYS_listen, s, BACKLOG);
	if (ret == 0)
		ret = S3(SYS_getsockname, s, a, &len);
	if (ret < 0)
	{
		S1(SYS_close, s);
		return ret;
	}
	*port = __builtin_bswap16(family == AF_INET ? a4.sin_port : a6.sin6_port);
	return s;
}

/* The /proc/net/tcp form of 127.0.0.1:@port. */
static char *net_proc_name(char *out, int port)
{
	static const char hex[] = "0123456789ABCDEF";

	out[0] = '\0';
	rt_cat(out, LINK_LEN, "0100007F:");
	for (int i = 0; i < 4; i++)
		out[9 + i] = hex[port >> (12 - 4 * i) & 15];
	out[13] = '\0';
	return out;
}

/*
 * In a new network namespace: a lo of its own, down, and nothing else; no
 * way to 127.0.0.1 nor ::1 until it is up; the ports the parent listens on,
 * @p4 and @p6, are free.
 */
static int new_child(const char *parent, int p4, int p6)
{
	struct sockaddr_in a4 = net_lo4(p4);
	struct sockaddr_in6 a6 = net_lo6(p6);
	struct net_ifreq r = { "lo", { 0 } };
	char link[LINK_LEN];
	char name[LINK_LEN];
	long s;

	if (!net_ns_link(0, link) || rt_streq(link, parent))
		return 20;
	s = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	if (s < 0 || net_dev_count() != 1 || net_file_has("/proc/net/dev", "lo:") != 1)
		return 21;
	if (net_lo_flags(s) & IFF_UP_)
		return 22;
	if (S3(SYS_ioctl, s, SIOCGIFINDEX_, &r) != 0 || r.u.index != 1)
		return 23;
	if (net_file_has("/proc/net/tcp", net_proc_name(name, p4)) != 0)
		return 24;
	if (net_connect4(p4) != -ENETUNREACH ||
	    S6(SYS_sendto, s, "x", 1, 0, &a4, sizeof(a4)) != -ENETUNREACH)
		return 25;
	if (net_lo_up(s) != 0 || !(net_lo_flags(s) & IFF_UP_))
		return 26;
	/* lo works now; the parent's listeners are not here. */
	if (net_connect4(p4) != -ECONNREFUSED)
		return 27;
	if (net_listen(AF_INET, &p4) < 0 || net_connect4(p4) != 0)
		return 28;
	if (net_listen(AF_INET6, &p6) < 0)
		return 29;
	s = S3(SYS_socket, AF_INET6, SOCK_STREAM, 0);
	if (S3(SYS_connect, s, &a6, sizeof(a6)) != 0)
		return 30;
	return net_file_has("/proc/net/tcp", net_proc_name(name, p4)) == 1 ? CHILD_OK : 31;
}

/* CLONE_NEWNET in unshare(2) and clone(2). */
int netns_new(void)
{
	char link[LINK_LEN];
	char now[LINK_LEN];
	int p4 = 0;
	int p6 = 0;
	long l4, l6, s;
	long devs;
	long pid;

	/* Without CAP_SYS_ADMIN no namespace is made. */
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresuid, CHILD_UID, CHILD_UID, CHILD_UID) != 0)
			rt_exit(20);
		rt_exit(S1(SYS_unshare, CONF_CLONE_NEWNET) == -EPERM ? CHILD_OK : 21);
	}
	EXPECT(net_exit_code(pid), CHILD_OK);

	CHECK(net_ns_link(0, link));
	OK(devs, net_dev_count());
	OK(l4, net_listen(AF_INET, &p4));
	OK(l6, net_listen(AF_INET6, &p6));
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S1(SYS_unshare, CONF_CLONE_NEWNET) != 0)
			rt_exit(10);
		rt_exit(new_child(link, p4, p6));
	}
	EXPECT(net_exit_code(pid), CHILD_OK);
	OK(pid, S5(SYS_clone, CONF_CLONE_NEWNET | SIGCHLD, 0, 0, 0, 0));
	if (pid == 0)
		rt_exit(new_child(link, p4, p6));
	EXPECT(net_exit_code(pid), CHILD_OK);

	/* Nothing changed here. */
	CHECK(net_ns_link(0, now) && rt_streq(link, now));
	EXPECT(net_dev_count(), devs);
	OK(s, S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
	CHECK(net_lo_flags(s) & IFF_UP_);
	EXPECT(net_connect4(p4), 0);
	S1(SYS_close, s);
	S1(SYS_close, l4);
	S1(SYS_close, l6);
	return CONF_PASS;
}

/* A new namespace with lo up, held until the parent says. */
static int setns_owner(int up, int down)
{
	long s;

	if (S1(SYS_unshare, CONF_CLONE_NEWNET) != 0)
		return 40;
	s = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	if (net_lo_up(s) != 0)
		return 41;
	net_post(up);
	return net_wait(down) ? CHILD_OK : 42;
}

/*
 * Joins the namespace of @ns by @flags: a socket stays in the one it was
 * made in, both the one made before and the listener made there, which
 * takes a connection from there once the caller is back at @home.
 */
static int setns_joiner(long ns, unsigned long flags, long home, const char *want)
{
	struct sockaddr_in a = net_lo4(0);
	char link[LINK_LEN];
	int port = 0;
	long before = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	long there;
	long listener;
	long c;

	if (S2(SYS_setns, ns, flags) != 0)
		return 50;
	if (!net_ns_link(0, link) || !rt_streq(link, want))
		return 51;
	if (net_dev_count() != 1)
		return 52;
	there = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);
	listener = net_listen(AF_INET, &port);
	if (there < 0 || listener < 0)
		return 53;
	if (S2(SYS_setns, home, CONF_CLONE_NEWNET) != 0)
		return 54;
	/* Free here, taken there. */
	a = net_lo4(port);
	if (S3(SYS_bind, before, &a, sizeof(a)) != 0 || net_connect4(port) != -ECONNREFUSED)
		return 55;
	if (S3(SYS_connect, there, &a, sizeof(a)) != 0)
		return 56;
	c = S3(SYS_accept, listener, 0, 0);
	return c >= 0 ? CHILD_OK : 57;
}

/*
 * setns(2) into a network namespace by /proc/<pid>/ns/net and by pidfd; an
 * open file of it keeps it, lo up, after its last task.
 */
int netns_setns(void)
{
	char path[LINK_LEN];
	char link[LINK_LEN];
	int up[2];
	int down[2];
	long home, ns, pfd, pid, joiner;

	OK(home, S4(SYS_openat, AT_FDCWD, "/proc/self/ns/net", O_RDONLY, 0));
	EXPECT(S2(SYS_pipe2, up, 0), 0);
	EXPECT(S2(SYS_pipe2, down, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(setns_owner(up[1], down[0]));
	S1(SYS_close, up[1]);
	S1(SYS_close, down[0]);
	if (!net_wait(up[0]))
		EXPECT(net_exit_code(pid), CHILD_OK);
	CHECK(net_ns_link(pid, link));
	OK(ns, S4(SYS_openat, AT_FDCWD, net_ns_path(path, sizeof(path), pid), O_RDONLY, 0));
	OK(pfd, S2(SYS_pidfd_open, pid, 0));
	EXPECT_ERR(S2(SYS_setns, ns, CONF_CLONE_NEWNS), EINVAL);
	/* /proc/<pid>/net is that of the task. */
	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/");
	rt_catn(path, sizeof(path), pid);
	rt_cat(path, sizeof(path), "/net/dev");
	EXPECT(net_file_has(path, "lo:"), 1);
	EXPECT(net_file_has(path, "eth0:"), 0);

	OK(joiner, rt_fork());
	if (joiner == 0)
		rt_exit(setns_joiner(pfd, CONF_CLONE_NEWNET, home, link));
	EXPECT(net_exit_code(joiner), CHILD_OK);
	net_post(down[1]);
	EXPECT(net_exit_code(pid), CHILD_OK);
	OK(joiner, rt_fork());
	if (joiner == 0)
		rt_exit(setns_joiner(ns, 0, home, link));
	EXPECT(net_exit_code(joiner), CHILD_OK);
	S1(SYS_close, up[0]);
	S1(SYS_close, down[1]);
	S1(SYS_close, pfd);
	S1(SYS_close, ns);
	S1(SYS_close, home);
	return CONF_PASS;
}

/* The entries of the directory @path but "." and "..", or -errno. */
static long net_dir_count(const char *path)
{
	static char buf[NET_BUF];
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY | O_DIRECTORY, 0);
	long count = 0;
	long n;

	if (fd < 0)
		return fd;
	while ((n = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
		for (long off = 0; off < n; off += *(unsigned short *)(buf + off + 16))
			count += buf[off + 19] != '.';
	S1(SYS_close, fd);
	return n < 0 ? n : count;
}

/* sysfs mounted in a new network namespace shows its devices. */
static int sysfs_child(long devs)
{
	if (S1(SYS_unshare, CONF_CLONE_NEWNET | CONF_CLONE_NEWNS) != 0)
		return 60;
	if (S5(SYS_mount, 0, "/", 0, CONF_MS_REC | CONF_MS_PRIVATE, 0) != 0)
		return 61;
	/* The mount made before still shows the parent's. */
	if (net_dir_count("/sys/class/net") != devs)
		return 62;
	if (S5(SYS_mount, "sysfs", "/sys", "sysfs", 0, 0) != 0)
		return 63;
	if (net_dir_count("/sys/class/net") != 1)
		return 64;
	if (net_file_has("/sys/class/net/lo/ifindex", "1\n") != 1)
		return 65;
	return net_file_has("/sys/class/net/lo/operstate", "down") == 1 ? CHILD_OK : 66;
}

/* /sys/class/net is that of the namespace that mounted sysfs. */
int netns_sysfs(void)
{
	long devs;
	long pid;

	OK(devs, net_dir_count("/sys/class/net"));
	EXPECT(net_dev_count(), devs);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(sysfs_child(devs));
	EXPECT(net_exit_code(pid), CHILD_OK);
	EXPECT(net_dir_count("/sys/class/net"), devs);
	return CONF_PASS;
}

/* An rtnetlink request being built. */
struct nl_msg
{
	uint8_t b[512];
	uint32_t len;
};

struct nl_ifinfo
{
	uint8_t family;
	uint8_t pad;
	uint16_t type;
	int32_t index;
	uint32_t flags;
	uint32_t change;
};

static void nlm_put(struct nl_msg *m, const void *p, uint32_t len)
{
	memcpy(m->b + m->len, p, len);
	m->len += (len + 3) & ~3u;
	*(uint32_t *)m->b = m->len;
}

static void nlm_start(struct nl_msg *m, uint16_t type, uint16_t flags, const void *fixed,
		      uint32_t len)
{
	uint32_t hdr[4] = { 0, type | (uint32_t)flags << 16, 1, 0 };

	memset(m, 0, sizeof(*m));
	nlm_put(m, hdr, sizeof(hdr));
	nlm_put(m, fixed, len);
}

static void nlm_attr(struct nl_msg *m, uint16_t type, const void *v, uint32_t len)
{
	uint16_t h[2] = { (uint16_t)(4 + len), type };

	nlm_put(m, h, sizeof(h));
	nlm_put(m, v, len);
}

static void nlm_str(struct nl_msg *m, uint16_t type, const char *s)
{
	nlm_attr(m, type, s, (uint32_t)rt_strlen(s) + 1);
}

/* A nested attribute: where it starts, for nlm_nest_end(). */
static uint32_t nlm_nest(struct nl_msg *m, uint16_t type)
{
	uint32_t at = m->len;

	nlm_attr(m, type, 0, 0);
	return at;
}

static void nlm_nest_end(struct nl_msg *m, uint32_t at)
{
	*(uint16_t *)(m->b + at) = (uint16_t)(m->len - at);
}

/* Send @m; the errno of its acknowledgement, or below -1000. */
static long nlm_send(struct nl_msg *m)
{
	uint8_t ack[256];
	long s = S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE_);
	long n;

	if (s < 0 || S6(SYS_sendto, s, m->b, m->len, 0, 0, 0) != (long)m->len)
		return -1001;
	n = S6(SYS_recvfrom, s, ack, sizeof(ack), 0, 0, 0);
	S1(SYS_close, s);
	return n >= 20 && *(uint16_t *)(ack + 4) == NL_ERROR_ ? *(int32_t *)(ack + 16) : -1002;
}

/*
 * ip link add @name type veth peer name @peer; the peer in the namespace of
 * @pid unless that is 0.
 */
static long veth_add(const char *name, const char *peer, long pid)
{
	static const uint8_t mac[6] = { 2, 0, 0, 0, 9, 1 };
	struct nl_ifinfo ifi = { 0 };
	uint32_t ns = (uint32_t)pid;
	struct nl_msg m;
	uint32_t info, data, end;

	nlm_start(&m, RTM_NEWLINK_, NLF_NEW, &ifi, sizeof(ifi));
	nlm_str(&m, IFLA_IFNAME_, name);
	nlm_attr(&m, IFLA_ADDRESS_, mac, sizeof(mac));
	info = nlm_nest(&m, IFLA_LINKINFO_);
	nlm_str(&m, IFLA_INFO_KIND_, "veth");
	data = nlm_nest(&m, IFLA_INFO_DATA_);
	end = nlm_nest(&m, VETH_INFO_PEER_);
	nlm_put(&m, &ifi, sizeof(ifi));
	nlm_str(&m, IFLA_IFNAME_, peer);
	if (pid)
		nlm_attr(&m, IFLA_NET_NS_PID_, &ns, sizeof(ns));
	nlm_nest_end(&m, end);
	nlm_nest_end(&m, data);
	nlm_nest_end(&m, info);
	return nlm_send(&m);
}

/* A change of @type to the link @name, with one u32 attribute if @attr. */
static long link_do(uint16_t type, const char *name, uint32_t up, uint16_t attr, uint32_t v)
{
	struct nl_ifinfo ifi = { 0, 0, 0, 0, up ? IFF_UP_ : 0, up ? IFF_UP_ : 0 };
	struct nl_msg m;

	nlm_start(&m, type, NLF_ACK, &ifi, sizeof(ifi));
	nlm_str(&m, IFLA_IFNAME_, name);
	if (attr)
		nlm_attr(&m, attr, &v, sizeof(v));
	return nlm_send(&m);
}

/* ip link set @name down */
static long link_down(const char *name)
{
	struct nl_ifinfo ifi = { 0, 0, 0, 0, 0, IFF_UP_ };
	struct nl_msg m;

	nlm_start(&m, RTM_SETLINK_, NLF_ACK, &ifi, sizeof(ifi));
	nlm_str(&m, IFLA_IFNAME_, name);
	return nlm_send(&m);
}

static long link_index(const char *name)
{
	struct net_ifreq r = { "", { 0 } };
	long s = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	long ret;

	rt_cat(r.name, sizeof(r.name), name);
	ret = S3(SYS_ioctl, s, SIOCGIFINDEX_, &r);
	S1(SYS_close, s);
	return ret < 0 ? ret : r.u.index;
}

/* ip addr add 10.9.0.@host/24 dev @name; ip link set @name up */
static long link_setup(const char *name, int host)
{
	uint8_t ifa[8] = { AF_INET, 24, 0, 0 };
	uint8_t ip[4] = { 10, 9, 0, (uint8_t)host };
	int32_t index = (int32_t)link_index(name);
	struct nl_msg m;
	long ret;

	memcpy(ifa + 4, &index, sizeof(index));
	nlm_start(&m, RTM_NEWADDR_, NLF_NEW, ifa, sizeof(ifa));
	nlm_attr(&m, IFA_LOCAL_, ip, sizeof(ip));
	ret = nlm_send(&m);
	return ret ? ret : link_do(RTM_SETLINK_, name, 1, 0, 0);
}

/* What RTM_GETLINK says of one link. */
struct link_seen
{
	int32_t link;
	int32_t netnsid;
	int operstate;
	int veth;
};

static long link_get(const char *name, struct link_seen *out)
{
	struct nl_ifinfo ifi = { 0 };
	uint8_t buf[1024];
	struct nl_msg m;
	long s = S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NL_ROUTE_);
	long n;

	nlm_start(&m, RTM_GETLINK_, NLF_GET, &ifi, sizeof(ifi));
	nlm_str(&m, IFLA_IFNAME_, name);
	(void)S6(SYS_sendto, s, m.b, m.len, 0, 0, 0);
	n = S6(SYS_recvfrom, s, buf, sizeof(buf), 0, 0, 0);
	S1(SYS_close, s);
	if (n < 32 || *(uint16_t *)(buf + 4) != RTM_NEWLINK_)
		return -1;
	memset(out, 0, sizeof(*out));
	out->netnsid = -1;
	for (long at = 32; at + 4 <= n; at += (*(uint16_t *)(buf + at) + 3) & ~3)
	{
		const uint8_t *v = buf + at + 4;

		switch (*(uint16_t *)(buf + at + 2) & 0x3fff)
		{
		case IFLA_LINK_:
			memcpy(&out->link, v, 4);
			break;
		case IFLA_LINK_NETNSID_:
			memcpy(&out->netnsid, v, 4);
			break;
		case IFLA_OPERSTATE_:
			out->operstate = *v;
			break;
		case IFLA_LINKINFO_:
			out->veth = *(const uint16_t *)(v + 2) == IFLA_INFO_KIND_ &&
				    rt_streq((const char *)v + 4, "veth");
			break;
		}
		if (*(uint16_t *)(buf + at) < 4)
			return -1;
	}
	return 0;
}

static struct sockaddr_in veth_addr(int host, int port)
{
	struct sockaddr_in a = net_lo4(port);

	a.sin_addr.s_addr = __builtin_bswap32(0x0a090000U | (unsigned int)host);
	return a;
}

/* @want devices in /proc/net/dev before long: a dead namespace ends later. */
static int net_devs_reach(long want)
{
	for (long t = 0; t < WAIT_MS; t += POLL_STEP_MS)
	{
		if (net_dev_count() == want)
			return 1;
		rt_sleep_ms(POLL_STEP_MS);
	}
	return 0;
}

/* No connection of /proc/net/tcp is in LAST_ACK (09) before long. */
static int tcp_closes_end(void)
{
	for (long t = 0; t < WAIT_MS; t += POLL_STEP_MS)
	{
		if (net_file_has("/proc/net/tcp", " 09 ") == 0)
			return 1;
		rt_sleep_ms(POLL_STEP_MS);
	}
	return 0;
}

/*
 * The namespace of the other end: gets "vb", answers one connection on it,
 * sees it go with its peer, then waits for a second pair and leaves.
 */
static int veth_far(int up, int down)
{
	struct sockaddr_in a = veth_addr(2, ECHO_PORT);
	char buf[8];
	long s, c, n;

	if (S1(SYS_unshare, CONF_CLONE_NEWNET) != 0)
		return 40;
	net_post(up);
	if (!net_wait(down) || net_dev_count() != 2)
		return 41;
	/* Down while the peer waits: the link is not up. */
	if (link_setup("vb", 2) != 0)
		return 42;
	s = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);
	if (S3(SYS_bind, s, &a, sizeof(a)) != 0 || S2(SYS_listen, s, BACKLOG) != 0)
		return 43;
	net_post(up);
	c = S3(SYS_accept, s, 0, 0);
	if (c < 0)
		return 44;
	n = S3(SYS_read, c, buf, sizeof(buf));
	if (n <= 0 || S3(SYS_write, c, buf, n) != n)
		return 45;
	/*
	 * Closed to the end while there is a peer to close with: a connection
	 * that waits for its last ACK keeps the namespace, as in Linux.
	 */
	n = S3(SYS_read, c, buf, sizeof(buf));
	S1(SYS_close, c);
	if (!tcp_closes_end())
		return 48;
	net_post(up);
	if (n != 0 || !net_wait(down) || net_dev_count() != 1)
		return 46;
	net_post(up);
	return net_wait(down) && net_dev_count() == 2 ? CHILD_OK : 47;
}

static int veth_near(int up, int down, long far)
{
	struct sockaddr_in a = veth_addr(2, ECHO_PORT);
	struct link_seen seen;
	char path[LINK_LEN];
	char buf[8];
	long s, fd;

	if (S1(SYS_unshare, CONF_CLONE_NEWNET) != 0 || !net_wait(up))
		return 10;
	/* Both here first; then one end moves by the file of its namespace. */
	if (veth_add("va", "vb", 0) != 0 || net_dev_count() != 3)
		return 11;
	if (veth_add("va", "vc", 0) != -EEXIST || veth_add("vc", "vb", 0) != -EEXIST ||
	    net_dev_count() != 3)
		return 12;
	if (link_get("va", &seen) != 0 || !seen.veth || seen.link != link_index("vb") ||
	    seen.netnsid != -1)
		return 13;
	if (link_do(RTM_SETLINK_, "vb", 0, IFLA_NET_NS_FD_, 9999) != -EBADF ||
	    link_do(RTM_SETLINK_, "lo", 0, IFLA_NET_NS_PID_, (uint32_t)far) != -EINVAL)
		return 14;
	fd = S4(SYS_openat, AT_FDCWD, net_ns_path(path, sizeof(path), far), O_RDONLY, 0);
	if (link_do(RTM_SETLINK_, "vb", 0, IFLA_NET_NS_FD_, (uint32_t)fd) != 0 ||
	    net_dev_count() != 2)
		return 15;
	S1(SYS_close, fd);
	if (link_setup("va", 1) != 0 || link_get("va", &seen) != 0 ||
	    seen.operstate != OPER_LOWERLAYERDOWN || seen.netnsid < 0)
		return 16;
	net_post(down);
	if (!net_wait(up) || link_get("va", &seen) != 0 || seen.operstate != OPER_UP)
		return 17;
	s = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);
	if (S3(SYS_connect, s, &a, sizeof(a)) != 0)
		return 18;
	if (S3(SYS_write, s, "veth", 4) != 4 || S3(SYS_read, s, buf, sizeof(buf)) != 4 ||
	    !rt_memeq(buf, "veth", 4))
		return 19;
	S1(SYS_close, s);
	/* One end goes, and the other with it. */
	if (!net_wait(up) || link_do(RTM_DELLINK_, "va", 0, 0, 0) != 0 || net_dev_count() != 1 ||
	    link_do(RTM_DELLINK_, "va", 0, 0, 0) != -ENODEV ||
	    link_do(RTM_DELLINK_, "lo", 0, 0, 0) != -EOPNOTSUPP)
		return 20;
	net_post(down);
	/* Made with the peer there at once; the end of that namespace ends both. */
	if (!net_wait(up) || veth_add("va", "vb", far) != 0 || net_dev_count() != 2)
		return 21;
	net_post(down);
	return net_devs_reach(1) ? CHILD_OK : 22;
}

/* A veth pair (veth(4)) joins two network namespaces. */
int netns_veth(void)
{
	int up[2];
	int down[2];
	long far, near;

	EXPECT(S2(SYS_pipe2, up, 0), 0);
	EXPECT(S2(SYS_pipe2, down, 0), 0);
	OK(far, rt_fork());
	if (far == 0)
	{
		S1(SYS_close, up[0]);
		S1(SYS_close, down[1]);
		rt_exit(veth_far(up[1], down[0]));
	}
	OK(near, rt_fork());
	if (near == 0)
	{
		S1(SYS_close, up[1]);
		S1(SYS_close, down[0]);
		rt_exit(veth_near(up[0], down[1], far));
	}
	S1(SYS_close, up[0]);
	S1(SYS_close, up[1]);
	S1(SYS_close, down[0]);
	S1(SYS_close, down[1]);
	near = net_exit_code(near);
	far = net_exit_code(far);
	EXPECT(far, CHILD_OK);
	EXPECT(near, CHILD_OK);
	return CONF_PASS;
}

static long tcp_sysctl_open(const char *name, int flags)
{
	char path[64] = "/proc/sys/net/ipv4/";

	rt_copy(path + rt_strlen(path), name, rt_strlen(name) + 1);
	return S4(SYS_openat, AT_FDCWD, path, flags, 0);
}

static long tcp_sysctl_set(const char *name, const char *value)
{
	long fd = tcp_sysctl_open(name, O_WRONLY);
	long n = fd < 0 ? fd : S3(SYS_write, fd, value, rt_strlen(value));

	(void)S1(SYS_close, fd);
	return n;
}

static int tcp_sysctl_is(const char *name, const char *want)
{
	char text[32];
	long fd = tcp_sysctl_open(name, O_RDONLY);
	long n = fd < 0 ? fd : S3(SYS_read, fd, text, sizeof(text));

	(void)S1(SYS_close, fd);
	return n == (long)rt_strlen(want) && rt_memeq(text, want, (size_t)n);
}

/* What tells that the peer is gone. */
enum gone_by
{
	GONE_KEEP_OPTIONS,	/* SO_KEEPALIVE and TCP_KEEP* */
	GONE_KEEP_SYSCTL,	/* SO_KEEPALIVE and tcp_keepalive_* */
	GONE_RETRIES2,		/* data without an answer, and tcp_retries2 */
	GONE_USER_TIMEOUT,	/* data without an answer, and TCP_USER_TIMEOUT */
	GONE_SYN_RETRIES,	/* a new connection, and tcp_syn_retries */
	GONE_ORPHAN_DEFAULT,	/* a closed one, */
	GONE_ORPHAN_RETRIES,	/* and tcp_orphan_retries */
};

/*
 * What is written to a peer that is gone, by @s that closes, comes once it is
 * back, unless its retries ended before: does it?
 */
static int gone_orphan(long s, long c, long near, long far, const char *retries)
{
	struct timeval limit = { ORPHAN_WAIT_S, 0 };
	char b;

	if (S2(SYS_setns, near, 0) != 0 || tcp_sysctl_set("tcp_orphan_retries", retries) != 1 ||
	    S3(SYS_write, s, "x", 1) != 1 || S1(SYS_close, s) != 0)
		return 61;
	rt_sleep_ms(ORPHAN_GONE_MS);
	if (S2(SYS_setns, far, 0) != 0 || link_do(RTM_SETLINK_, "kb", 1, 0, 0) != 0 ||
	    S5(SYS_setsockopt, c, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) != 0)
		return 62;
	return S3(SYS_read, c, &b, 1) == (retries[0] == '0' ? 1 : -EAGAIN) ? CHILD_OK : 63;
}

/* A TCP connection between two namespaces, one of which is then cut off. */
static int gone_child(enum gone_by by)
{
	struct sockaddr_in a = veth_addr(2, ECHO_PORT);
	struct timeval limit = { KEEP_WAIT_S, 0 };
	int on = 1, count = 2, user_ms = 1500;
	int keep = by == GONE_KEEP_OPTIONS || by == GONE_KEEP_SYSCTL;
	char path[LINK_LEN];
	long near, far, l, s, c, t0;
	char b;

	if (S1(SYS_unshare, CONF_CLONE_NEWNET) != 0)
		return 50;
	near = S4(SYS_openat, AT_FDCWD, net_ns_path(path, sizeof(path), 0), O_RDONLY, 0);
	if (S1(SYS_unshare, CONF_CLONE_NEWNET) != 0)
		return 51;
	far = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	if (S2(SYS_setns, near, 0) != 0 || veth_add("ka", "kb", 0) != 0 ||
	    link_do(RTM_SETLINK_, "kb", 0, IFLA_NET_NS_FD_, (uint32_t)far) != 0 ||
	    link_setup("ka", 1) != 0)
		return 52;
	l = S2(SYS_setns, far, 0) ? -1 : S3(SYS_socket, AF_INET, SOCK_STREAM, 0);
	if (link_setup("kb", 2) != 0 || S3(SYS_bind, l, &a, sizeof(a)) != 0 ||
	    S2(SYS_listen, l, BACKLOG) != 0)
		return 53;
	s = S2(SYS_setns, near, 0) ? -1 : S3(SYS_socket, AF_INET, SOCK_STREAM, 0);
	/* Set before there is a connection, as most programs do. */
	if (keep && S5(SYS_setsockopt, s, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) != 0)
		return 54;
	if (by == GONE_KEEP_SYSCTL && (tcp_sysctl_set("tcp_keepalive_time", "1\n") != 2 ||
				       tcp_sysctl_set("tcp_keepalive_intvl", "1") != 1 ||
				       tcp_sysctl_set("tcp_keepalive_probes", "2") != 1))
		return 59;
	if (by == GONE_RETRIES2 && tcp_sysctl_set("tcp_retries2", "2") != 1)
		return 59;
	if (by == GONE_USER_TIMEOUT && S5(SYS_setsockopt, s, IPPROTO_TCP, TCP_USER_TIMEOUT_,
					  &user_ms, sizeof(user_ms)) != 0)
		return 59;
	if (by == GONE_KEEP_OPTIONS && (
	    S5(SYS_setsockopt, s, IPPROTO_TCP, 4 /* TCP_KEEPIDLE */, &on, sizeof(on)) != 0 ||
	    S5(SYS_setsockopt, s, IPPROTO_TCP, 5 /* TCP_KEEPINTVL */, &on, sizeof(on)) != 0 ||
	    S5(SYS_setsockopt, s, IPPROTO_TCP, 6 /* TCP_KEEPCNT */, &count, sizeof(count)) != 0))
		return 54;
	if (S3(SYS_connect, s, &a, sizeof(a)) != 0 || (c = S3(SYS_accept, l, 0, 0)) < 0)
		return 55;
	/* The peer answers the probes: still there after more than their time. */
	if (keep)
		rt_sleep_ms(KEEP_ALIVE_MS);
	if (S6(SYS_recvfrom, s, &b, 1, MSG_DONTWAIT, 0, 0) != -EAGAIN)
		return 56;
	/* It is gone: the read that waits is told. */
	if (S2(SYS_setns, far, 0) != 0 || link_down("kb") != 0 ||
	    S5(SYS_setsockopt, s, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) != 0)
		return 57;
	if (by == GONE_ORPHAN_DEFAULT || by == GONE_ORPHAN_RETRIES)
		return gone_orphan(s, c, near, far, by == GONE_ORPHAN_DEFAULT ? "0" : "1");
	if ((by == GONE_RETRIES2 || by == GONE_USER_TIMEOUT) && S3(SYS_write, s, "x", 1) != 1)
		return 60;
	t0 = rt_now_ms();
	if (by == GONE_SYN_RETRIES)
	{
		if (S2(SYS_setns, near, 0) != 0 || tcp_sysctl_set("tcp_syn_retries", "1") != 1)
			return 59;
		s = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);
		l = S5(SYS_setsockopt, s, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit)) ? -1 :
		    S3(SYS_connect, s, &a, sizeof(a));
	}
	else
		l = S3(SYS_read, s, &b, 1);
	rt_diag("read=", l);
	rt_diag("after ms=", rt_now_ms() - t0);
	return l == -ETIMEDOUT ? CHILD_OK : 58;
}

static int gone_case(enum gone_by by)
{
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(gone_child(by));
	EXPECT(conf_child_status(pid, &status, KEEP_CHILD_MS), pid);
	EXPECT(RT_EXITED(status) ? RT_EXITCODE(status) : -1, CHILD_OK);
	return CONF_PASS;
}

/* SO_KEEPALIVE finds out that the peer is gone (tcp(7)). */
int netns_tcp_keepalive(void)
{
	return gone_case(GONE_KEEP_OPTIONS);
}

static int tcp_sysctl_child(void)
{
	int seven = 7, v = 0;
	unsigned int len = sizeof(v);
	long s;

	if (S1(SYS_unshare, CONF_CLONE_NEWNET) != 0)
		return 50;
	if (!tcp_sysctl_is("tcp_keepalive_time", "7200\n") || !tcp_sysctl_is("tcp_keepalive_intvl", "75\n") ||
	    !tcp_sysctl_is("tcp_keepalive_probes", "9\n") || !tcp_sysctl_is("tcp_retries2", "15\n") ||
	    !tcp_sysctl_is("tcp_syn_retries", "6\n") || !tcp_sysctl_is("tcp_orphan_retries", "0\n"))
		return 51;
	if (tcp_sysctl_set("tcp_retries2", "256") != -EINVAL ||
	    tcp_sysctl_set("tcp_keepalive_probes", "256") != -EINVAL ||
	    tcp_sysctl_set("tcp_syn_retries", "0") != -EINVAL ||
	    tcp_sysctl_set("tcp_syn_retries", "128") != -EINVAL ||
	    tcp_sysctl_set("tcp_orphan_retries", "256") != -EINVAL ||
	    tcp_sysctl_set("tcp_keepalive_time", "2147483648") != -EINVAL ||
	    tcp_sysctl_set("tcp_keepalive_intvl", "x") != -EINVAL)
		return 52;
	/* A socket has the namespace's until it sets its own. */
	s = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);
	if (tcp_sysctl_set("tcp_keepalive_time", "600\n") != 4 || !tcp_sysctl_is("tcp_keepalive_time", "600\n") ||
	    S5(SYS_getsockopt, s, IPPROTO_TCP, 4 /* TCP_KEEPIDLE */, &v, &len) != 0 || v != 600)
		return 53;
	if (S5(SYS_setsockopt, s, IPPROTO_TCP, 4, &seven, sizeof(seven)) != 0 ||
	    tcp_sysctl_set("tcp_keepalive_time", "601") != 3 ||
	    S5(SYS_getsockopt, s, IPPROTO_TCP, 4, &v, &len) != 0 || v != 7)
		return 54;
	/* Another namespace has its own. */
	if (S1(SYS_unshare, CONF_CLONE_NEWNET) != 0 || !tcp_sysctl_is("tcp_keepalive_time", "7200\n"))
		return 55;
	return CHILD_OK;
}

/* net.ipv4.tcp_keepalive_* and tcp_retries2 (tcp(7)), of each namespace. */
int netns_tcp_sysctl(void)
{
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(tcp_sysctl_child());
	EXPECT(conf_child_status(pid, &status, KEEP_CHILD_MS), pid);
	EXPECT(RT_EXITED(status) ? RT_EXITCODE(status) : -1, CHILD_OK);
	return CONF_PASS;
}

/* A connection that only the sysctls end. */
int netns_tcp_sysctl_keepalive(void)
{
	return gone_case(GONE_KEEP_SYSCTL);
}

int netns_tcp_sysctl_retries2(void)
{
	return gone_case(GONE_RETRIES2);
}

int netns_tcp_user_timeout(void)
{
	return gone_case(GONE_USER_TIMEOUT);
}

int netns_tcp_sysctl_syn_retries(void)
{
	return gone_case(GONE_SYN_RETRIES);
}

int netns_tcp_sysctl_orphan_retries(void)
{
	EXPECT(gone_case(GONE_ORPHAN_DEFAULT), CONF_PASS);
	return gone_case(GONE_ORPHAN_RETRIES);
}

/* A peer that lives and does not read: TCP_USER_TIMEOUT ends that too. */
int sock_tcp_user_timeout_window(void)
{
	struct sockaddr_in a = { 0 };
	static uint8_t buf[4096];
	unsigned int len = sizeof(a), vlen = sizeof(int);
	int ms = 1000, bad = -1, v = -1;
	long l, s, c, r;

	a.sin_family = AF_INET;
	a.sin_addr.s_addr = __builtin_bswap32(0x7F000001U);
	OK(l, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S3(SYS_bind, l, &a, sizeof(a)), 0);
	EXPECT(S2(SYS_listen, l, 1), 0);
	EXPECT(S3(SYS_getsockname, l, &a, &len), 0);
	OK(s, S3(SYS_socket, AF_INET, SOCK_STREAM, 0));
	EXPECT(S5(SYS_getsockopt, s, IPPROTO_TCP, TCP_USER_TIMEOUT_, &v, &vlen), 0);
	EXPECT(v, 0);
	EXPECT(S5(SYS_setsockopt, s, IPPROTO_TCP, TCP_USER_TIMEOUT_, &bad, sizeof(bad)), -EINVAL);
	EXPECT(S5(SYS_setsockopt, s, IPPROTO_TCP, TCP_USER_TIMEOUT_, &ms, sizeof(ms)), 0);
	EXPECT(S5(SYS_getsockopt, s, IPPROTO_TCP, TCP_USER_TIMEOUT_, &v, &vlen), 0);
	EXPECT(v, ms);
	EXPECT(S3(SYS_connect, s, &a, sizeof(a)), 0);
	OK(c, S3(SYS_accept, l, 0, 0));
	do
		r = S6(SYS_sendto, s, buf, sizeof(buf), MSG_DONTWAIT, 0, 0);
	while (r > 0);
	EXPECT(r, -EAGAIN);
	for (long t = 0; r == -EAGAIN && t < KEEP_WAIT_S * 1000; t += POLL_STEP_MS)
	{
		rt_sleep_ms(POLL_STEP_MS);
		r = S6(SYS_sendto, s, buf, 1, MSG_DONTWAIT, 0, 0);
	}
	EXPECT(r, -ETIMEDOUT);
	S1(SYS_close, c);
	S1(SYS_close, s);
	S1(SYS_close, l);
	return CONF_PASS;
}

struct lossy_ll
{
	uint16_t family;
	uint16_t protocol;
	int32_t ifindex;
	uint16_t hatype;
	uint8_t pkttype;
	uint8_t halen;
	uint8_t addr[8];
};

/* The byte at @o of the stream: a piece out of its place does not match. */
static uint8_t lossy_byte(uint32_t o)
{
	return (uint8_t)(o * 7 + (o >> 8) * 13 + (o >> 16) * 29);
}

static uint32_t lossy_rand(uint32_t *x)
{
	*x ^= *x << 13;
	*x ^= *x >> 17;
	*x ^= *x << 5;
	return *x;
}

/* An end of the link, @host of 10.9.0.0/24, in a namespace of its own. */
static int lossy_up(int up, int down, const char *name, int host)
{
	if (S1(SYS_unshare, CONF_CLONE_NEWNET) != 0)
		return 30;
	net_post(up);
	return net_wait(down) && link_setup(name, host) == 0 ? 0 : 31;
}

static int lossy_sender(int up, int down)
{
	struct sockaddr_in a = veth_addr(2, ECHO_PORT);
	static uint8_t buf[LOSSY_STEP];
	uint32_t o = 0;
	int ret = lossy_up(up, down, "la", 1);
	long s = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);

	if (ret)
		return ret;
	if (!net_wait(down) || S3(SYS_connect, s, &a, sizeof(a)) != 0)
		return 32;
	while (o < LOSSY_BYTES)
	{
		long n;

		for (uint32_t i = 0; i < sizeof(buf); i++)
			buf[i] = lossy_byte(o + i);
		n = S3(SYS_write, s, buf, sizeof(buf));
		if (n <= 0)
			return 33;
		o += (uint32_t)n;
	}
	S1(SYS_close, s);
	return tcp_closes_end() ? CHILD_OK : 34;
}

/* Reads faster than it comes, in pieces of every size: an empty queue often. */
static int lossy_reader(int up, int down)
{
	struct sockaddr_in a = veth_addr(2, ECHO_PORT);
	static uint8_t buf[LOSSY_STEP];
	uint32_t o = 0, bad = 0;
	int ret = lossy_up(up, down, "lb", 2);
	long s = S3(SYS_socket, AF_INET, SOCK_STREAM, 0);
	long c, n;

	if (ret)
		return ret;
	if (S3(SYS_bind, s, &a, sizeof(a)) != 0 || S2(SYS_listen, s, BACKLOG) != 0)
		return 35;
	net_post(up);
	c = S3(SYS_accept, s, 0, 0);
	while ((n = S3(SYS_read, c, buf, 1 + o * 31 % sizeof(buf))) > 0)
	{
		for (long i = 0; i < n; i++)
			bad += buf[i] != lossy_byte(o + (uint32_t)i);
		o += (uint32_t)n;
	}
	S1(SYS_close, c);
	if (bad)
		rt_diag("wrong bytes=", (long)bad);
	return n != 0 || o < LOSSY_BYTES ? 36 : bad ? 37 : CHILD_OK;
}

/* The frame that was kept, if any, goes now. */
static void lossy_late(long s, struct lossy_ll *to, const uint8_t *held, long *len, int32_t index)
{
	if (*len == 0)
		return;
	to->ifindex = index;
	S6(SYS_sendto, s, held, *len, 0, to, sizeof(*to));
	*len = 0;
}

/*
 * The wire between them: every frame of one end to the other, but one in
 * LOSSY_ONE_IN is lost, and another one goes after the next.
 */
static int lossy_wire(int up, int down_a, int down_b, long a, long b)
{
	struct timespec step;
	static uint8_t frame[2048], held[2048];
	struct lossy_ll from, to = { 17 /* PF_PACKET */, 0, 0, 0, 0, 6, { 0 } };
	struct pollfd p = { 0, POLLIN, 0 };
	unsigned int len;
	int32_t ia, ib;
	long hlen = 0, ended = 0;
	int32_t hto = 0;
	uint32_t seed = 0x9e3779b9U ^ (uint32_t)rt_now_ms();
	int ok = 1;
	long s, n;

	if (veth_add("ma", "la", a) != 0 || veth_add("mb", "lb", b) != 0 ||
	    link_do(RTM_SETLINK_, "ma", 1, 0, 0) != 0 || link_do(RTM_SETLINK_, "mb", 1, 0, 0) != 0)
		return 20;
	ia = (int32_t)link_index("ma");
	ib = (int32_t)link_index("mb");
	s = S3(SYS_socket, 17 /* PF_PACKET */, SOCK_RAW, 0x0300 /* ETH_P_ALL */);
	if (s < 0)
		return 21;
	net_post(down_a);
	net_post(down_b);
	if (!net_wait(up))		/* the reader listens */
		return 22;
	net_post(down_a);
	p.fd = (int)s;
	while (ended < 2)
	{
		int status;
		long pid = S4(SYS_wait4, -1, &status, WNOHANG, 0);
		uint32_t r;

		if (pid > 0)
		{
			ended++;
			ok &= RT_EXITED(status) && RT_EXITCODE(status) == CHILD_OK;
			if (!RT_EXITED(status) || RT_EXITCODE(status) != CHILD_OK)
				rt_diag("end left with ", RT_EXITED(status) ? RT_EXITCODE(status) : -1);
			continue;
		}
		/* ppoll(2) leaves in it what was left. */
		step.tv_sec = 0;
		step.tv_nsec = POLL_STEP_MS * 1000000L;
		if (S5(SYS_ppoll, &p, 1, &step, 0, 8) <= 0)
		{
			/* Late, not lost, when no other one follows. */
			lossy_late(s, &to, held, &hlen, hto);
			continue;
		}
		len = sizeof(from);
		n = S6(SYS_recvfrom, s, frame, sizeof(frame), 0, &from, &len);
		if (n <= 0 || from.pkttype == 4 /* PACKET_OUTGOING */ ||
		    (from.ifindex != ia && from.ifindex != ib))
			continue;
		to.ifindex = from.ifindex == ia ? ib : ia;
		r = lossy_rand(&seed) % LOSSY_ONE_IN;
		if (r == 0)
			continue;
		if (r == 1 && hlen == 0)
		{
			memcpy(held, frame, (unsigned long)n);
			hlen = n;
			hto = to.ifindex;
			continue;
		}
		S6(SYS_sendto, s, frame, n, 0, &to, sizeof(to));
		lossy_late(s, &to, held, &hlen, hto);
	}
	return ok ? CHILD_OK : 23;
}

/*
 * TCP over a link that loses frames and delivers some out of order: every
 * byte comes, once and in its place, to a reader that empties the queue.
 */
int netns_tcp_lossy_link(void)
{
	int up[2], down_a[2], down_b[2];
	int status = 0;
	long t0 = rt_now_ms();
	long mid, ret;

	OK(mid, rt_fork());
	if (mid == 0)
	{
		long a, b;

		S2(SYS_setpgid, 0, 0);
		if (S1(SYS_unshare, CONF_CLONE_NEWNET) != 0 || S2(SYS_pipe2, up, 0) != 0 ||
		    S2(SYS_pipe2, down_a, 0) != 0 || S2(SYS_pipe2, down_b, 0) != 0)
			rt_exit(10);
		a = rt_fork();
		if (a == 0)
			rt_exit(lossy_sender(up[1], down_a[0]));
		b = rt_fork();
		if (b == 0)
			rt_exit(lossy_reader(up[1], down_b[0]));
		if (!net_wait(up[0]) || !net_wait(up[0]))
			rt_exit(11);
		rt_exit(lossy_wire(up[0], down_a[1], down_b[1], a, b));
	}
	ret = conf_child_status(mid, &status, LOSSY_MS);
	rt_diag("lossy_ms=", rt_now_ms() - t0);
	if (ret != mid)
		S2(SYS_kill, -mid, SIGKILL);
	EXPECT(ret, mid);
	EXPECT(RT_EXITED(status) ? RT_EXITCODE(status) : -1, CHILD_OK);
	return CONF_PASS;
}

/* The byte of the next datagram of @fd, with its sender in @from. */
static long mc_recv(long fd, void *from, unsigned int len)
{
	char c;

	for (long t = 0; t < WAIT_MS; t += POLL_STEP_MS)
	{
		unsigned int n = len;
		long ret = S6(SYS_recvfrom, fd, &c, 1, MSG_DONTWAIT, from, from ? &n : 0);

		if (ret != -EAGAIN)
			return ret == 1 ? c : -1;
		rt_sleep_ms(POLL_STEP_MS);
	}
	return -EAGAIN;
}

static long mc_int(long fd, int level, int name, int v)
{
	return S5(SYS_setsockopt, fd, level, name, &v, sizeof(v));
}

/* An IGMPv3 report that the last change to @group is @kind, on the wire. */
static int mc_reported(long sniff, const uint8_t group[4], int kind)
{
	uint8_t f[128];

	for (long t = 0; t < WAIT_MS; t += POLL_STEP_MS)
	{
		long n = S6(SYS_recvfrom, sniff, f, sizeof(f), MSG_DONTWAIT, 0, 0);

		if (n == -EAGAIN)
		{
			rt_sleep_ms(POLL_STEP_MS);
			continue;
		}
		/* 224.0.0.22, TTL 1, IGMP: type 0x22, one record. */
		if (n >= 14 + MCAST_IGMP_LEN && f[14 + 8] == 1 && f[14 + 9] == 2 &&
		    rt_memeq(f + 14 + 16, "\340\0\0\026", 4) && f[14 + 24] == 0x22 &&
		    f[14 + 32] == kind && rt_memeq(f + 14 + 36, group, 4))
			return 1;
	}
	return 0;
}

static long mc_socket(const struct sockaddr_in *at)
{
	long s = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);

	mc_int(s, SOL_SOCKET, SO_REUSEADDR, 1);
	return S3(SYS_bind, s, at, sizeof(*at)) == 0 ? s : -1;
}

/* IPv4: @near and @tx on va, @rx and @other on vb, the other namespace. */
static int mc_child4(long tx, long near, long rx, long other, long sniff, int vb)
{
	static const uint8_t group[4] = { 239, 1, 2, 3 };
	struct ip_mreqn m = { { 0 }, { 0 }, vb };
	struct sockaddr_in to = net_lo4(MCAST_PORT);
	struct sockaddr_in uni = veth_addr(2, MCAST_PORT);
	struct sockaddr_in me = veth_addr(1, 0);
	struct sockaddr_in from;
	unsigned int len = sizeof(from.sin_addr);

	memcpy(&to.sin_addr, group, 4);
	memcpy(&m.imr_multiaddr, group, 4);
	if (S5(SYS_setsockopt, tx, IPPROTO_IP, IP_MULTICAST_IF, &me.sin_addr, 4) != 0 ||
	    S5(SYS_getsockopt, tx, IPPROTO_IP, IP_MULTICAST_IF, &from.sin_addr, &len) != 0 ||
	    from.sin_addr.s_addr != me.sin_addr.s_addr)
		return 30;
	if (mc_int(other, IPPROTO_IP, IP_MULTICAST_ALL, 0) != 0 ||
	    mc_int(tx, IPPROTO_IP, IP_MULTICAST_TTL, 256) != -EINVAL)
		return 31;
	/* Nobody is in the group yet. */
	S6(SYS_sendto, tx, "0", 1, 0, &to, sizeof(to));
	S6(SYS_sendto, tx, "u", 1, 0, &uni, sizeof(uni));
	if (mc_recv(rx, 0, 0) != 'u')
		return 32;
	if (S5(SYS_setsockopt, rx, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof(m)) != 0 ||
	    S5(SYS_setsockopt, rx, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof(m)) != -EADDRINUSE)
		return 33;
	if (!mc_reported(sniff, group, MCAST_JOINED))
		return 34;
	/* By the address of the interface. */
	m.imr_address = me.sin_addr;
	m.imr_ifindex = 0;
	if (S5(SYS_setsockopt, near, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, 8) != 0)
		return 35;
	S6(SYS_sendto, tx, "2", 1, 0, &to, sizeof(to));
	mc_int(tx, IPPROTO_IP, IP_MULTICAST_LOOP, 0);
	S6(SYS_sendto, tx, "3", 1, 0, &to, sizeof(to));
	mc_int(tx, IPPROTO_IP, IP_MULTICAST_LOOP, 1);
	mc_int(tx, IPPROTO_IP, IP_MULTICAST_TTL, 0);
	S6(SYS_sendto, tx, "4", 1, 0, &to, sizeof(to));
	mc_int(tx, IPPROTO_IP, IP_MULTICAST_TTL, 1);
	S6(SYS_sendto, tx, "5", 1, 0, &to, sizeof(to));
	if (mc_recv(rx, &from, sizeof(from)) != '2' || from.sin_addr.s_addr != me.sin_addr.s_addr)
		return 36;
	if (mc_recv(rx, 0, 0) != '3' || mc_recv(rx, 0, 0) != '5')
		return 37;
	if (mc_recv(near, 0, 0) != '2' || mc_recv(near, 0, 0) != '4' || mc_recv(near, 0, 0) != '5')
		return 38;
	m.imr_address.s_addr = 0;
	m.imr_ifindex = vb;
	if (S5(SYS_setsockopt, rx, IPPROTO_IP, IP_DROP_MEMBERSHIP, &m, sizeof(m)) != 0 ||
	    S5(SYS_setsockopt, rx, IPPROTO_IP, IP_DROP_MEMBERSHIP, &m, sizeof(m)) != -EADDRNOTAVAIL)
		return 39;
	if (!mc_reported(sniff, group, MCAST_LEFT))
		return 40;
	S6(SYS_sendto, tx, "6", 1, 0, &to, sizeof(to));
	S6(SYS_sendto, tx, "v", 1, 0, &uni, sizeof(uni));
	if (mc_recv(rx, 0, 0) != 'v')
		return 41;
	/* It joined nothing and does not take the groups of others. */
	if (S6(SYS_recvfrom, other, &from, 1, MSG_DONTWAIT, 0, 0) != -EAGAIN)
		return 42;
	return CHILD_OK;
}

/* IPv6: ff02::1234 from the link-local address of va to vb. */
static int mc_child6(long tx, long rx, int va, int vb)
{
	struct sockaddr_in6 at = net_lo6(MCAST_PORT);
	struct sockaddr_in6 from;
	struct ipv6_mreq m;

	memset(&at.sin6_addr, 0, 16);
	if (S3(SYS_bind, rx, &at, sizeof(at)) != 0)
		return 50;
	at.sin6_addr.s6_addr[0] = 0xff;
	at.sin6_addr.s6_addr[1] = 2;
	at.sin6_addr.s6_addr[14] = 0x12;
	at.sin6_addr.s6_addr[15] = 0x34;
	m.ipv6mr_multiaddr = at.sin6_addr;
	m.ipv6mr_interface = (unsigned int)vb;
	if (S5(SYS_setsockopt, rx, IPPROTO_IPV6, IPV6_JOIN_GROUP, &m, sizeof(m)) != 0 ||
	    S5(SYS_setsockopt, rx, IPPROTO_IPV6, IPV6_JOIN_GROUP, &m, sizeof(m)) != -EADDRINUSE)
		return 51;
	if (mc_int(tx, IPPROTO_IPV6, IPV6_MULTICAST_IF, 9999) != -ENODEV)
		return 52;
	at.sin6_scope_id = (unsigned int)va;
	/* Until duplicate address detection ends va has no address. */
	for (long t = 0; t < WAIT_MS; t += 10 * POLL_STEP_MS)
	{
		unsigned int n = sizeof(from);
		char c;

		S6(SYS_sendto, tx, "6", 1, 0, &at, sizeof(at));
		rt_sleep_ms(10 * POLL_STEP_MS);
		if (S6(SYS_recvfrom, rx, &c, 1, MSG_DONTWAIT, &from, &n) == 1 &&
		    from.sin6_addr.s6_addr[0] == 0xfe)
		{
			if (from.sin6_scope_id != (unsigned int)vb)
				return 53;
			return S5(SYS_setsockopt, rx, IPPROTO_IPV6, IPV6_LEAVE_GROUP, &m,
				  sizeof(m)) == 0 ? CHILD_OK : 54;
		}
	}
	return 55;
}

static int mc_child(void)
{
	struct sockaddr_in any = net_lo4(MCAST_PORT);
	struct sockaddr_in group = any;
	long na, nb, rx, rx6, other, near, tx, tx6, sniff;
	int va, vb, ret;

	any.sin_addr.s_addr = 0;
	memcpy(&group.sin_addr, "\357\1\2\3", 4);
	if (S1(SYS_unshare, CONF_CLONE_NEWNET) != 0)
		return 20;
	na = S4(SYS_openat, AT_FDCWD, "/proc/self/ns/net", O_RDONLY, 0);
	if (na < 0 || S1(SYS_unshare, CONF_CLONE_NEWNET) != 0 || veth_add("va", "vb", 0) != 0 ||
	    link_do(RTM_SETLINK_, "va", 0, IFLA_NET_NS_FD_, (uint32_t)na) != 0)
		return 21;
	nb = S4(SYS_openat, AT_FDCWD, "/proc/self/ns/net", O_RDONLY, 0);
	vb = (int)link_index("vb");
	rx = mc_socket(&any);
	other = mc_socket(&group);
	rx6 = S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0);
	if (nb < 0 || link_setup("vb", 2) != 0 || rx < 0 || other < 0 || rx6 < 0)
		return 22;
	/* The IPv4 socket has the port. */
	mc_int(rx6, IPPROTO_IPV6, IPV6_V6ONLY, 1);
	if (S2(SYS_setns, na, CONF_CLONE_NEWNET) != 0 || link_setup("va", 1) != 0)
		return 23;
	va = (int)link_index("va");
	tx = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	tx6 = S3(SYS_socket, AF_INET6, SOCK_DGRAM, 0);
	near = mc_socket(&group);
	sniff = S3(SYS_socket, AF_PACKET, SOCK_RAW, ETH_P_IP_BE);
	if (tx < 0 || tx6 < 0 || near < 0 || sniff < 0)
		return 24;
	ret = mc_child4(tx, near, rx, other, sniff, vb);
	return ret == CHILD_OK ? mc_child6(tx6, rx6, va, vb) : ret;
}

/*
 * Multicast over a veth pair, as avahi-daemon uses it: who joined a group
 * hears it, on both ends, and the link is told by IGMP who listens.
 */
int netns_multicast(void)
{
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(mc_child());
	EXPECT(net_exit_code(pid), CHILD_OK);
	return CONF_PASS;
}

/* An AF_UNIX stream socket with @name: abstract, or the path @name. */
static long un_name(struct sockaddr_un *a, const char *name, int abstract)
{
	size_t len = rt_strlen(name);

	memset(a, 0, sizeof(*a));
	a->sun_family = AF_UNIX;
	memcpy(a->sun_path + (abstract ? 1 : 0), name, len);
	return (long)(__builtin_offsetof(struct sockaddr_un, sun_path) + len + 1);
}

static long un_listen(const char *name, int abstract)
{
	struct sockaddr_un a;
	long len = un_name(&a, name, abstract);
	long s = S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0);
	long ret = S3(SYS_bind, s, &a, len);

	if (ret == 0)
		ret = S2(SYS_listen, s, BACKLOG);
	return ret < 0 ? ret : s;
}

static long un_connect(const char *name, int abstract)
{
	struct sockaddr_un a;
	long len = un_name(&a, name, abstract);
	long s = S3(SYS_socket, AF_UNIX, SOCK_STREAM, 0);
	long ret = S3(SYS_connect, s, &a, len);

	S1(SYS_close, s);
	return ret;
}

static int unix_child(void)
{
	if (S1(SYS_unshare, CONF_CLONE_NEWNET) != 0)
		return 70;
	if (net_file_has("/proc/net/unix", "@netns-name") != 0)
		return 71;
	if (un_connect("netns-name", 1) != -ECONNREFUSED)
		return 72;
	if (un_listen("netns-name", 1) < 0 || un_connect("netns-name", 1) != 0)
		return 73;
	if (net_file_has("/proc/net/unix", "@netns-name") != 1)
		return 74;
	return un_connect("un-path", 0) == 0 ? CHILD_OK : 75;
}

/*
 * unix(7): an abstract name is one of the network namespace of its socket; a
 * path is reached from any.
 */
int netns_unix(void)
{
	long abstract, path, pid;

	OK(abstract, un_listen("netns-name", 1));
	OK(path, un_listen("un-path", 0));
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(unix_child());
	EXPECT(net_exit_code(pid), CHILD_OK);
	EXPECT_ERR(un_listen("netns-name", 1), EADDRINUSE);
	EXPECT(un_connect("netns-name", 1), 0);
	S1(SYS_close, abstract);
	S1(SYS_close, path);
	return CONF_PASS;
}

#define NETNS_DIR "/run/netns"
#define NETNS_NAME NETNS_DIR "/conf"
#define NSFS_MAGIC_ 0x6e736673

/* The directory of ip(8), a shared mount of its own (iproute2 netns_add()). */
static int bind_dir(void)
{
	long ret;

	(void)S3(SYS_mkdirat, AT_FDCWD, "/run", 0755);
	(void)S3(SYS_mkdirat, AT_FDCWD, NETNS_DIR, 0755);
	ret = S5(SYS_mount, "", NETNS_DIR, "none", CONF_MS_SHARED | CONF_MS_REC, 0);
	if (ret != -EINVAL)
		return 60;
	if (S5(SYS_mount, NETNS_DIR, NETNS_DIR, "none", CONF_MS_BIND | CONF_MS_REC, 0) != 0)
		return 61;
	ret = S5(SYS_mount, "", NETNS_DIR, "none", CONF_MS_SHARED | CONF_MS_REC, 0);
	return ret == 0 ? 0 : 62;
}

/* ip netns add: a new namespace, with lo up, kept by its name alone. */
static int bind_add(long home, struct stat *ns)
{
	long fd = S4(SYS_openat, AT_FDCWD, NETNS_NAME, O_RDONLY | O_CREAT | O_EXCL, 0);
	long s;

	if (fd < 0 || S1(SYS_close, fd) != 0)
		return 65;
	if (S1(SYS_unshare, CONF_CLONE_NEWNET) != 0)
		return 66;
	s = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	if (s < 0 || net_lo_up(s) != 0 || S1(SYS_close, s) != 0)
		return 67;
	if (S4(SYS_newfstatat, AT_FDCWD, "/proc/self/ns/net", ns, 0) != 0)
		return 68;
	if (S5(SYS_mount, "/proc/self/ns/net", NETNS_NAME, "none", CONF_MS_BIND, 0) != 0)
		return 69;
	return S2(SYS_setns, home, CONF_CLONE_NEWNET) == 0 ? 0 : 70;
}

/* ip netns exec: the namespace of the name, and a /sys that shows it. */
static int bind_exec(const struct stat *ns)
{
	struct stat st;
	long fd = S4(SYS_openat, AT_FDCWD, NETNS_NAME, O_RDONLY | O_CLOEXEC, 0);
	long s;

	if (fd < 0)
		return 80;
	if (S2(SYS_fstat, fd, &st) != 0 || st.st_ino != ns->st_ino || st.st_dev != ns->st_dev)
		return 81;
	if (S2(SYS_setns, fd, CONF_CLONE_NEWNET) != 0)
		return 82;
	if (S4(SYS_newfstatat, AT_FDCWD, "/proc/self/ns/net", &st, 0) != 0 ||
	    st.st_ino != ns->st_ino)
		return 83;
	s = S3(SYS_socket, AF_INET, SOCK_DGRAM, 0);
	if (s < 0 || !(net_lo_flags(s) & IFF_UP_))
		return 84;
	if (S1(SYS_unshare, CONF_CLONE_NEWNS) != 0 ||
	    S5(SYS_mount, "", "/", "none", CONF_MS_SLAVE | CONF_MS_REC, 0) != 0)
		return 85;
	if (S2(SYS_umount2, "/sys", CONF_MNT_DETACH) != 0)
		return 86;
	/* The directory under it, which the disk of the tests has not. */
	(void)S3(SYS_mkdirat, AT_FDCWD, "/sys", 0755);
	if (S5(SYS_mount, "conf", "/sys", "sysfs", 0, 0) != 0)
		return 87;
	return net_dir_count("/sys/class/net") == 1 ? CHILD_OK : 88;
}

/* unshare --mount=@name: the name keeps the mount namespace of a task. */
static int bind_mnt_ns(const char *name)
{
	char path[LINK_LEN];
	int up[2];
	int down[2];
	long pid;
	int ok;

	if (S2(SYS_pipe2, up, 0) != 0 || S2(SYS_pipe2, down, 0) != 0)
		return 100;
	pid = rt_fork();
	if (pid == 0) {
		ok = S1(SYS_unshare, CONF_CLONE_NEWNS) == 0 &&
		     S3(SYS_mkdirat, AT_FDCWD, "ns/d", 0755) == 0 &&
		     S5(SYS_mount, "none", "ns/d", "tmpfs", 0, 0) == 0 &&
		     S3(SYS_mkdirat, AT_FDCWD, "ns/d/in", 0755) == 0;
		net_post(up[1]);
		(void)net_wait(down[0]);
		rt_exit(ok ? CHILD_OK : 1);
	}
	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/");
	rt_catn(path, sizeof(path), pid);
	rt_cat(path, sizeof(path), "/ns/mnt");
	ok = net_wait(up[0]);
	ok = ok && S5(SYS_mount, path, "ns", 0, CONF_MS_BIND, 0) == -ENOTDIR;
	ok = ok && S5(SYS_mount, path, name, 0, CONF_MS_BIND, 0) == 0;
	net_post(down[1]);
	if (net_exit_code(pid) != CHILD_OK || !ok)
		return 101;
	pid = rt_fork();
	if (pid == 0) {
		/* The tmpfs the ended task mounted is there. */
		long ns = S4(SYS_openat, AT_FDCWD, name, O_RDONLY, 0);
		long mounts;

		ok = S2(SYS_setns, ns, CONF_CLONE_NEWNS) == 0;
		mounts = ok ? net_file_has("/proc/mounts", "/ns/d tmpfs") : 0;
		rt_exit(mounts == 1 ? CHILD_OK : 1);
	}
	if (net_exit_code(pid) != CHILD_OK)
		return 102;
	return S2(SYS_umount2, name, 0) == 0 ? 0 : 103;
}

/* What the name is while the namespace is mounted on it. */
static int bind_seen(const struct stat *ns)
{
	struct statfs sfs;
	struct stat st;

	if (S4(SYS_newfstatat, AT_FDCWD, NETNS_NAME, &st, 0) != 0)
		return 90;
	if (st.st_ino != ns->st_ino || st.st_dev != ns->st_dev || !S_ISREG(st.st_mode))
		return 91;
	if (S2(SYS_statfs, NETNS_NAME, &sfs) != 0 || sfs.f_type != NSFS_MAGIC_)
		return 92;
	if (net_file_has("/proc/mounts", "nsfs " NETNS_NAME " nsfs ") != 1)
		return 93;
	if (net_file_has("/proc/self/mountinfo", " net:[") != 1)
		return 94;
	/* The name leads to the same file from another name too. */
	if (S3(SYS_mkdirat, AT_FDCWD, "ns", 0755) != 0 ||
	    S1(SYS_close, S4(SYS_openat, AT_FDCWD, "ns/b", O_RDONLY | O_CREAT, 0)) != 0)
		return 95;
	if (S5(SYS_mount, NETNS_NAME, "ns/b", 0, CONF_MS_BIND, 0) != 0 ||
	    S4(SYS_newfstatat, AT_FDCWD, "ns/b", &st, 0) != 0 || st.st_ino != ns->st_ino)
		return 96;
	if (S2(SYS_umount2, "ns/b", 0) != 0)
		return 97;
	/* Linux mnt_ns_loop(): no mount namespace holds itself. */
	if (S5(SYS_mount, "/proc/self/ns/mnt", "ns/b", 0, CONF_MS_BIND, 0) != -EINVAL)
		return 98;
	return bind_mnt_ns("ns/b");
}

/* The iproute2 sequence, in a mount namespace of its own. */
static int bind_child(void)
{
	struct stat ns;
	struct stat st;
	long home = S4(SYS_openat, AT_FDCWD, "/proc/self/ns/net", O_RDONLY, 0);
	long fd, pid;
	int ret;

	if (S1(SYS_unshare, CONF_CLONE_NEWNS) != 0 ||
	    S5(SYS_mount, 0, "/", 0, CONF_MS_REC | CONF_MS_PRIVATE, 0) != 0)
		return 58;
	ret = bind_dir();
	if (ret == 0)
		ret = bind_add(home, &ns);
	if (ret == 0)
		ret = bind_seen(&ns);
	if (ret != 0)
		return ret;
	pid = rt_fork();
	if (pid == 0)
		rt_exit(bind_exec(&ns));
	ret = (int)net_exit_code(pid);
	if (ret != CHILD_OK)
		return ret;
	/* ip netns delete: a file open on it keeps the namespace. */
	fd = S4(SYS_openat, AT_FDCWD, NETNS_NAME, O_RDONLY, 0);
	if (fd < 0 || S2(SYS_umount2, NETNS_NAME, CONF_MNT_DETACH) != 0)
		return 72;
	if (S4(SYS_newfstatat, AT_FDCWD, NETNS_NAME, &st, 0) != 0 || st.st_ino == ns.st_ino)
		return 73;
	if (S3(SYS_unlinkat, AT_FDCWD, NETNS_NAME, 0) != 0)
		return 74;
	if (S2(SYS_setns, fd, CONF_CLONE_NEWNET) != 0)
		return 75;
	return S1(SYS_close, fd) == 0 ? CHILD_OK : 76;
}

/* A namespace kept by a mount of its nsfs file, as ip-netns(8) does it. */
int netns_bind(void)
{
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(bind_child());
	EXPECT(net_exit_code(pid), CHILD_OK);
	return CONF_PASS;
}
