/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * File: procfs_net.c
 * Description: /proc/net interface and socket table entries.
 */

#include "procfs_internal.h"
#include <ir0/capability.h>
#include <ir0/netdevice.h>
#include <ir0/socket.h>


/*
 * /proc/netinfo: raw data only, one line per interface, tab-separated.
 * name\tmtu\tflags\tmac (mac as xx:xx:xx:xx:xx:xx)
 * Userspace does the formatting.
 */
int proc_netinfo_read(char *buf, size_t count)
{
#if CONFIG_ENABLE_NETWORKING
    if (!buf || count == 0)
        return -1;
    memset(buf, 0, count);
    struct net_device *dev = first_net_device();
    if (!dev)
        return 0;
    size_t off = 0;
    while (dev && off < count - 1)
    {
        char flags[32];
        size_t foff = 0;
        flags[0] = '\0';
        if (dev->flags & IFF_UP) foff += (size_t)snprintf(flags + foff, sizeof(flags) - foff, "UP");
        if (dev->flags & IFF_RUNNING) foff += (size_t)snprintf(flags + foff, sizeof(flags) - foff, "%sRUNNING", foff ? "," : "");
        if (dev->flags & IFF_BROADCAST) foff += (size_t)snprintf(flags + foff, sizeof(flags) - foff, "%sBROADCAST", foff ? "," : "");
        if (foff == 0) snprintf(flags, sizeof(flags), "-");
        int n = snprintf(buf + off, count - off,
                         "%s\t%u\t%s\t%02x:%02x:%02x:%02x:%02x:%02x\n",
                         dev->name ? dev->name : "", (unsigned)dev->mtu, flags,
                         (unsigned)dev->dev_addr[0], (unsigned)dev->dev_addr[1], (unsigned)dev->dev_addr[2],
                         (unsigned)dev->dev_addr[3], (unsigned)dev->dev_addr[4], (unsigned)dev->dev_addr[5]);
        if (n < 0) break;
        if (n >= (int)(count - off)) n = (int)(count - off) - 1;
        off += (size_t)n;
        dev = next_net_device(dev);
    }
    if (off < count) buf[off] = '\0';
    return (int)off;
#else
    if (!buf || count == 0)
        return -1;
    memset(buf, 0, count);
    return 0;
#endif
}

/*
 * /proc/net/dev: Linux-style per-interface summary.
 * Header lines mirror common tools that parse Inter-| / face | columns.
 */
int proc_net_dev_read(char *buf, size_t count)
{
#if CONFIG_ENABLE_NETWORKING
    if (!buf || count == 0)
        return -1;
    memset(buf, 0, count);
    size_t off = 0;
    /*
     * Linux /proc/net/dev columns (net/core/net-procfs.c dev_seq_show()),
     * header included: readers key on "bytes" and "compressed" in it.
     */
    int n = snprintf(buf, count,
                     "Inter-|   Receive                                                |  Transmit\n"
                     " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n");
    if (n < 0)
        return -1;
    if ((size_t)n >= count)
    {
        buf[count - 1] = '\0';
        return (int)(count - 1);
    }
    off = (size_t)n;

    struct net_device *dev = first_net_device();
    while (dev && off < count - 1)
    {
        char rxp_str[24];
        char rxe_str[24];
        char txp_str[24];
        char txe_str[24];
        char rxb_str[24];
        char txb_str[24];
        char rxd_str[24];
        char rxf_str[24];
        char rxm_str[24];

        proc_u64_to_dec(dev->stats.rx_bytes, rxb_str, sizeof(rxb_str));
        proc_u64_to_dec(dev->stats.rx_packets, rxp_str, sizeof(rxp_str));
        proc_u64_to_dec(dev->stats.rx_errors, rxe_str, sizeof(rxe_str));
        proc_u64_to_dec(dev->stats.tx_bytes, txb_str, sizeof(txb_str));
        proc_u64_to_dec(dev->stats.tx_packets, txp_str, sizeof(txp_str));
        proc_u64_to_dec(dev->stats.tx_errors, txe_str, sizeof(txe_str));
        proc_u64_to_dec(dev->stats.rx_dropped, rxd_str, sizeof(rxd_str));
        proc_u64_to_dec(dev->stats.rx_fifo_errors, rxf_str, sizeof(rxf_str));
        proc_u64_to_dec(dev->stats.multicast, rxm_str, sizeof(rxm_str));
        /*
         * bytes packets errs drop fifo frame compressed multicast | tx...
         * RX frame/compressed and every TX column past errs stay 0: no driver
         * accounts alignment errors, compression, TX drops, collisions or
         * carrier losses yet (would require reading NIC error registers).
         */
        n = snprintf(buf + off, count - off,
                     "  %s: %s %s %s %s %s 0 0 %s %s %s %s 0 0 0 0 0\n",
                     (dev->name && dev->name[0] != '\0') ? dev->name : "eth0",
                     rxb_str, rxp_str, rxe_str, rxd_str, rxf_str, rxm_str,
                     txb_str, txp_str, txe_str);
        if (n < 0)
            return -1;
        if ((size_t)n >= count - off)
            return (int)count;
        off += (size_t)n;
        dev = next_net_device(dev);
    }

    return (int)off;
#else
    if (!buf || count == 0)
        return -1;
    memset(buf, 0, count);
    return 0;
#endif
}

/*
 * /proc/net/route — Linux fib_trie format (net/ipv4/fib_trie.c
 * fib_route_seq_show()).
 * Iface Destination Gateway Flags RefCnt Use Metric Mask MTU Window IRTT
 */
#define IR0_RTF_UP      0x0001
#define IR0_RTF_GATEWAY 0x0002

#if CONFIG_ENABLE_NETWORKING
struct proc_route_fmt_ctx
{
	char *buf;
	size_t count;
	size_t off;
	int err;
};

/* One row as Linux fib_route_seq_show() prints it. */
static int proc_route_walk_cb(const struct ip_route_info *r, void *ctx)
{
	struct proc_route_fmt_ctx *c = ctx;
	struct net_device *dev = dev_get_by_index(r->ifindex);
	unsigned flags = IR0_RTF_UP;

	if (r->gateway)
		flags |= IR0_RTF_GATEWAY;
	if (proc_append(c->buf, c->count, &c->off,
			"%s\t%08X\t%08X\t%04X\t%d\t%u\t%u\t%08X\t%d\t%u\t%u\n",
			dev && dev->name ? dev->name : "*", (unsigned)r->dest,
			(unsigned)r->gateway, flags, 0, 0u, (unsigned)r->metric,
			(unsigned)r->mask, 0, 0u, 0u) != 0)
	{
		c->err = 1;
		return -1;
	}
	return 0;
}
#endif

/*
 * Linux-style /proc/net/{tcp,udp,raw,unix}{,6} (proc(5)).
 * IPv4 addresses are printed as %08X of the __be32 (sin_addr.s_addr) value —
 * same as Linux get_tcp4_sock — not ntohl()'d host integers; IPv6 ones as
 * the four 32-bit words of s6_addr32 the same way (get_tcp6_sock()).
 */
struct proc_sock_fmt_ctx
{
	char *buf;
	size_t count;
	size_t off;
	int sl;
	int v6;
	int sl_width;
};

static int proc_sock_append(struct proc_sock_fmt_ctx *c, const char *line)
{
	return proc_append(c->buf, c->count, &c->off, "%s", line);
}

static uint32_t proc_addr_word(const uint8_t *a, int w)
{
	uint32_t v;

	memcpy(&v, a + w * 4, sizeof(v));
	return v;
}

/* An address column: the IPv4 one of a mapped address, or all four words. */
static int proc_inet_addr_col(char *out, size_t len, const uint8_t *a, int v6)
{
	if (!v6)
		return snprintf(out, len, "%08X", (unsigned)proc_addr_word(a, 3));
	return snprintf(out, len, "%08X%08X%08X%08X", (unsigned)proc_addr_word(a, 0),
			(unsigned)proc_addr_word(a, 1), (unsigned)proc_addr_word(a, 2),
			(unsigned)proc_addr_word(a, 3));
}

static int proc_inet_row_cb(const struct sock_inet_snap *s, void *ctx)
{
	struct proc_sock_fmt_ctx *c = ctx;
	char local[33];
	char rem[33];
	char line[256];

	proc_inet_addr_col(local, sizeof(local), s->local_ip, c->v6);
	proc_inet_addr_col(rem, sizeof(rem), s->rem_ip, c->v6);
	snprintf(line, sizeof(line),
		 "%*d: %s:%04X %s:%04X %02X %08X:%08X %02X:%08X %08X %5u %8d %lu %d\n",
		 c->sl_width, c->sl++, local, (unsigned)s->local_port, rem,
		 (unsigned)s->rem_port, (unsigned)s->st,
		 0u, 0u, 0u, 0u, 0u, 0u, 0, s->inode, 1);
	return proc_sock_append(c, line);
}

/* Linux unix_seq_show(). __SO_ACCEPTCON is the flag of a listener. */
static int proc_unix_row_cb(const struct sock_unix_snap *s, void *ctx)
{
	struct proc_sock_fmt_ctx *c = ctx;
	char path[sizeof(s->path) + 2];
	size_t n = 0;

	if (s->path_len)
	{
		path[n++] = ' ';
		if (s->is_abstract)
			path[n++] = '@';
		memcpy(path + n, s->path, s->path_len);
		n += s->path_len;
	}
	path[n < sizeof(path) ? n : sizeof(path) - 1] = '\0';
	return proc_append(c->buf, c->count, &c->off,
			   "%08lX: %08X %08X %08X %04X %02X %5lu%s\n",
			   s->inode, s->refcnt, 0u, s->listening ? 0x10000u : 0u,
			   (unsigned)s->type, (unsigned)s->st, s->inode, path);
}

static int proc_net_socktable_start(char *buf, size_t count, const char *header,
				    struct proc_sock_fmt_ctx *c)
{
	int n;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);
	memset(c, 0, sizeof(*c));
	c->buf = buf;
	c->count = count;
	if (!header)
		return 0;
	n = snprintf(buf, count, "%s", header);
	if (n < 0)
		return -1;
	if ((size_t)n >= count)
	{
		buf[count - 1] = '\0';
		c->off = count - 1;
		return (int)c->off;
	}
	c->off = (size_t)n;
	return 0;
}

#define PROC_INET4_HDR \
	"  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n"
#define PROC_INET6_HDR \
	"  sl  local_address                         remote_address                        st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n"

/* One /proc/net socket table of the inet sockets @walk lists for @family. */
static int proc_net_inet_read(char *buf, size_t count, int family, int sl_width,
			      int (*walk)(int family,
					  int (*cb)(const struct sock_inet_snap *s, void *ctx),
					  void *ctx))
{
	struct proc_sock_fmt_ctx c;
	int v6 = family == AF_INET6;

	if (proc_net_socktable_start(buf, count, v6 ? PROC_INET6_HDR : PROC_INET4_HDR, &c) < 0)
		return -1;
	c.v6 = v6;
	c.sl_width = sl_width;
	(void)walk(family, proc_inet_row_cb, &c);
	return (int)c.off;
}

int proc_net_tcp_read(char *buf, size_t count)
{
	return proc_net_inet_read(buf, count, AF_INET, 4, sock_tcp_walk);
}

int proc_net_udp_read(char *buf, size_t count)
{
	return proc_net_inet_read(buf, count, AF_INET, 4, sock_udp_walk);
}

int proc_net_raw_read(char *buf, size_t count)
{
	return proc_net_inet_read(buf, count, AF_INET, 4, sock_raw_walk);
}

int proc_net_tcp6_read(char *buf, size_t count)
{
	return proc_net_inet_read(buf, count, AF_INET6, 4, sock_tcp_walk);
}

/* Linux udp6_seq_show() pads the slot to five columns. */
int proc_net_udp6_read(char *buf, size_t count)
{
	return proc_net_inet_read(buf, count, AF_INET6, 5, sock_udp_walk);
}

int proc_net_unix_read(char *buf, size_t count)
{
	struct proc_sock_fmt_ctx c;
	const char *hdr =
		"Num       RefCount Protocol Flags    Type St Inode Path\n";

	if (proc_net_socktable_start(buf, count, hdr, &c) < 0)
		return -1;
	(void)sock_unix_walk(proc_unix_row_cb, &c);
	return (int)c.off;
}

/*
 * /proc/sys/net/ipv4/ping_group_range: the groups that may make ping
 * sockets (net/ping.rs). Root or CAP_NET_ADMIN writes it (Linux
 * net_ctl_permissions()).
 */
int proc_sys_net_ipv4_ping_group_range_read(char *buf, size_t count)
{
#if CONFIG_ENABLE_NETWORKING
	return ping_group_range_show(buf, count);
#else
	(void)buf;
	(void)count;
	return -ENOENT;
#endif
}

int proc_sys_net_ipv4_ping_group_range_write(const char *buf, size_t count)
{
#if CONFIG_ENABLE_NETWORKING
	int err;

	if (ir0_current_cred()->euid != ROOT_UID && !capable(CAP_NET_ADMIN))
		return -EACCES;
	err = ping_group_range_store(buf, count);
	return err ? err : (int)count;
#else
	(void)buf;
	(void)count;
	return -ENOENT;
#endif
}

/* /proc/net/pnp: how the address came, and the DHCP name server (proc(5)). */
int proc_net_pnp_read(char *buf, size_t count)
{
#if CONFIG_ENABLE_NETWORKING
	int n = ip_pnp_show(buf, count);

	return n < 0 ? -1 : n;
#else
	(void)buf;
	(void)count;
	return -1;
#endif
}

int proc_net_route_read(char *buf, size_t count)
{
#if CONFIG_ENABLE_NETWORKING
	struct proc_route_fmt_ctx ctx;
	int n;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	n = snprintf(buf, count,
		     "Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n");
	if (n < 0)
		return -1;
	if ((size_t)n >= count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}

	ctx.buf = buf;
	ctx.count = count;
	ctx.off = (size_t)n;
	ctx.err = 0;

	(void)ip_route_walk(proc_route_walk_cb, &ctx);
	return (int)ctx.off;
#else
	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);
	return 0;
#endif
}

#if CONFIG_ENABLE_NETWORKING
struct proc_ip6_fmt_ctx
{
	char *buf;
	size_t count;
	size_t off;
};

/* %pi6: the 16 bytes as 32 lower-case hex digits. */
static void proc_ip6_hex(char *out, const uint8_t *a)
{
	static const char hex[] = "0123456789abcdef";

	for (int i = 0; i < 16; i++)
	{
		out[i * 2] = hex[a[i] >> 4];
		out[i * 2 + 1] = hex[a[i] & 0xf];
	}
	out[32] = '\0';
}

static const char *proc_dev_name(int ifindex)
{
	struct net_device *dev = dev_get_by_index(ifindex);

	return dev && dev->name ? dev->name : "";
}

/* Linux if6_seq_show(). */
static int proc_if_inet6_cb(const struct inet6_ifaddr_info *a, void *ctx)
{
	struct proc_ip6_fmt_ctx *c = ctx;
	char addr[33];

	proc_ip6_hex(addr, a->addr);
	return proc_append(c->buf, c->count, &c->off, "%s %02x %02x %02x %02x %8s\n",
			   addr, (unsigned)a->ifindex, (unsigned)a->prefixlen,
			   (unsigned)a->scope, (unsigned)(a->flags & 0xff),
			   proc_dev_name(a->ifindex));
}

/*
 * Linux ipv6_route_native_seq_show(): no source routing (subtrees), the
 * reference count as 1.
 */
static int proc_ipv6_route_cb(const struct ip6_route_info *r, void *ctx)
{
	struct proc_ip6_fmt_ctx *c = ctx;
	char dst[33];
	char gw[33];

	proc_ip6_hex(dst, r->dst);
	proc_ip6_hex(gw, r->gateway);
	return proc_append(c->buf, c->count, &c->off,
			   "%s %02x 00000000000000000000000000000000 00 %s %08x %08x %08x %08x %8s\n",
			   dst, (unsigned)r->prefixlen, gw, (unsigned)r->metric, 1u, 0u,
			   (unsigned)r->flags, proc_dev_name(r->ifindex));
}
#endif

static int proc_net_ip6_read(char *buf, size_t count, int routes)
{
	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);
#if CONFIG_ENABLE_NETWORKING
	struct proc_ip6_fmt_ctx c = { buf, count, 0 };

	if (routes)
		(void)ip6_route_walk(proc_ipv6_route_cb, &c);
	else
		(void)inet6_addr_walk(proc_if_inet6_cb, &c);
	return (int)c.off;
#else
	(void)routes;
	return 0;
#endif
}

int proc_net_if_inet6_read(char *buf, size_t count)
{
	return proc_net_ip6_read(buf, count, 0);
}

int proc_net_ipv6_route_read(char *buf, size_t count)
{
	return proc_net_ip6_read(buf, count, 1);
}
