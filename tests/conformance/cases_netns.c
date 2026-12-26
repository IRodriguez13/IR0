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
#include <string.h>
#include <sys/socket.h>

#define WAIT_MS 5000L
#define CHILD_UID 1000
#define CHILD_OK 7
#define CONF_CLONE_NEWNS 0x00020000UL
#define CONF_CLONE_NEWNET 0x40000000UL
#define CONF_MS_REC 16384UL
#define CONF_MS_PRIVATE (1UL << 18)
/* include/uapi/linux/sockios.h, if.h */
#define SIOCGIFFLAGS_ 0x8913
#define SIOCSIFFLAGS_ 0x8914
#define SIOCGIFINDEX_ 0x8933
#define IFF_UP_ 0x1
#define NET_BUF 4096
#define LINK_LEN 64
#define BACKLOG 4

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
