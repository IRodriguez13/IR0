/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sock_udp.c
 * Description: AF_INET datagram sockets
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "sock_inet.h"
#include "udp.h"
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/net.h>
#include <ir0/netdevice.h>
#include <ir0/poll.h>
#include <ir0/sock_proc.h>
#include <ir0/spinlock.h>
#include <string.h>

#define UDP_RX_MAX  32U
#define UDP_PKT_MAX 1472U
#define UDP_LOOPBACK_ADDR 0x7F000001U /* 127.0.0.1, host order */

struct udp_rx_pkt
{
	struct udp_rx_pkt *next;
	uint32_t src_ip;
	uint16_t src_port;
	size_t len;
	uint8_t data[];
};

struct udp_sock
{
	struct socket sock; /* first: every family starts with it */
	struct udp_sock *next;
	struct inet_opt ip;
	uint32_t local_ip;
	uint16_t local_port; /* 0: not bound */
	int connected;
	uint32_t peer_ip;
	uint16_t peer_port;
	int shutdown;
	struct udp_rx_pkt *rx_head;
	struct udp_rx_pkt *rx_tail;
	unsigned int rx_count;
};

static const struct proto_ops udp_sock_ops;

/* The sockets and what is in them. The receive interrupt takes it too. */
static ir0_spinlock_t udp_sock_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
static struct udp_sock *udp_socks;
static uint16_t udp_next_ephemeral = INET_EPHEMERAL_FIRST;

static struct udp_sock *udp_sk(struct socket *sock)
{
	return (struct udp_sock *)sock;
}

int udp_sock_create(struct socket **res)
{
	struct udp_sock *u = kmalloc(sizeof(*u));
	uint64_t flags;

	if (!u)
		return -ENOMEM;
	memset(u, 0, sizeof(*u));
	u->sock.ops = &udp_sock_ops;
	flags = ir0_spin_lock_irqsave(&udp_sock_lock);
	u->next = udp_socks;
	udp_socks = u;
	ir0_spin_unlock_irqrestore(&udp_sock_lock, flags);
	*res = &u->sock;
	return 0;
}

static void udp_sock_release(struct socket *sock)
{
	struct udp_sock *u = udp_sk(sock);
	struct udp_sock **link;
	struct udp_rx_pkt *pkt;
	uint64_t flags;

	/* Out of the list no datagram reaches it. */
	flags = ir0_spin_lock_irqsave(&udp_sock_lock);
	for (link = &udp_socks; *link; link = &(*link)->next)
	{
		if (*link == u)
		{
			*link = u->next;
			break;
		}
	}
	ir0_spin_unlock_irqrestore(&udp_sock_lock, flags);
	while ((pkt = u->rx_head) != NULL)
	{
		u->rx_head = pkt->next;
		kfree(pkt);
	}
	kfree(u);
}

/* Who gets a datagram for @port of @src: the most exact. Lock held. */
static struct udp_sock *udp_sock_find(uint32_t src_ip, uint16_t src_port,
				      uint16_t port)
{
	struct udp_sock *any = NULL;
	struct udp_sock *u;

	for (u = udp_socks; u; u = u->next)
	{
		if (u->local_port != port)
			continue;
		if (!u->connected)
			any = any ? any : u;
		else if (u->peer_ip == src_ip && u->peer_port == src_port)
			return u;
	}
	return any;
}

int udp_sock_deliver(uint32_t src_ip, uint16_t src_port, uint16_t dest_port,
		     const void *data, size_t len)
{
	struct udp_rx_pkt *drop = NULL;
	struct udp_rx_pkt *pkt;
	struct udp_sock *u;
	uint64_t flags;

	/* Allocated before the lock; freed after it when nobody takes it. */
	pkt = len <= UDP_PKT_MAX ? kmalloc(sizeof(*pkt) + len) : NULL;
	if (pkt)
	{
		pkt->next = NULL;
		pkt->src_ip = src_ip;
		pkt->src_port = src_port;
		pkt->len = len;
		memcpy(pkt->data, data, len);
	}

	flags = ir0_spin_lock_irqsave(&udp_sock_lock);
	u = udp_sock_find(src_ip, src_port, dest_port);
	/* A socket has the port even when this datagram cannot be queued. */
	if (!u || !pkt || u->rx_count >= UDP_RX_MAX)
		drop = pkt;
	else
	{
		if (u->rx_tail)
			u->rx_tail->next = pkt;
		else
			u->rx_head = pkt;
		u->rx_tail = pkt;
		u->rx_count++;
	}
	ir0_spin_unlock_irqrestore(&udp_sock_lock, flags);
	if (drop)
		kfree(drop);
	else if (pkt)
		poll_wake_check();
	return u != NULL;
}

static int udp_port_conflict(const struct udp_sock *u, uint16_t port)
{
	const struct udp_sock *o;

	for (o = udp_socks; o; o = o->next)
	{
		if (o != u && o->local_port == port &&
		    !(u->sock.reuseaddr && o->sock.reuseaddr))
			return 1;
	}
	return 0;
}

/* Give @u the port @port, or a free one for 0. Lock held. */
static int udp_bind_locked(struct udp_sock *u, uint32_t ip, uint16_t port)
{
	int tries;

	if (u->local_port)
		return -EINVAL;
	if (port && udp_port_conflict(u, port))
		return -EADDRINUSE;
	for (tries = INET_EPHEMERAL_FIRST;
	     !port && tries <= INET_EPHEMERAL_LAST; tries++)
	{
		uint16_t next = udp_next_ephemeral++;

		if (udp_next_ephemeral > INET_EPHEMERAL_LAST)
			udp_next_ephemeral = INET_EPHEMERAL_FIRST;
		if (!udp_port_conflict(u, next))
			port = next;
	}
	if (!port)
		return -EADDRINUSE;
	u->local_ip = ip;
	u->local_port = port;
	return 0;
}

static int udp_sock_bind(struct socket *sock, const union sock_kaddr *addr,
			 socklen_t len)
{
	int err = inet_bind_check(addr, len);
	uint64_t flags;

	if (err != 0)
		return err;
	flags = ir0_spin_lock_irqsave(&udp_sock_lock);
	err = udp_bind_locked(udp_sk(sock), addr->sin.sin_addr,
			      ntohs(addr->sin.sin_port));
	ir0_spin_unlock_irqrestore(&udp_sock_lock, flags);
	return err;
}

static int udp_sock_connect(struct socket *sock, const union sock_kaddr *addr,
			    socklen_t len, int nonblock)
{
	struct udp_sock *u = udp_sk(sock);
	int connect = addr->sa.sa_family != AF_UNSPEC;
	uint32_t local = htonl(UDP_LOOPBACK_ADDR);
	struct ip_config cfg;
	uint64_t flags;
	int err = 0;

	(void)nonblock;
	if (connect)
		err = inet_addr_check(addr, len);
	if (err != 0)
		return err;
	ip_get_config(&cfg);
	if (connect && !inet_addr_local(addr->sin.sin_addr))
		local = cfg.addr;
	flags = ir0_spin_lock_irqsave(&udp_sock_lock);
	if (connect && !u->local_port)
		err = udp_bind_locked(u, 0, 0);
	if (err == 0)
	{
		u->connected = connect;
		u->peer_ip = connect ? addr->sin.sin_addr : 0;
		u->peer_port = connect ? ntohs(addr->sin.sin_port) : 0;
		if (connect && !u->local_ip)
			u->local_ip = local;
	}
	ir0_spin_unlock_irqrestore(&udp_sock_lock, flags);
	return err == -EADDRINUSE ? -EAGAIN : err;
}

static int udp_sock_getname(struct socket *sock, union sock_kaddr *addr, int peer)
{
	struct udp_sock *u = udp_sk(sock);
	uint64_t flags = ir0_spin_lock_irqsave(&udp_sock_lock);
	int len = -ENOTCONN;

	if (!peer)
		len = inet_name_fill(addr, u->local_ip, u->local_port);
	else if (u->connected)
		len = inet_name_fill(addr, u->peer_ip, u->peer_port);
	ir0_spin_unlock_irqrestore(&udp_sock_lock, flags);
	return len;
}

static int udp_sock_shutdown(struct socket *sock, int how)
{
	struct udp_sock *u = udp_sk(sock);
	uint64_t flags = ir0_spin_lock_irqsave(&udp_sock_lock);
	int err = u->connected ? 0 : -ENOTCONN;

	if (err == 0)
		u->shutdown |= how + 1; /* RCV_SHUTDOWN 1, SEND_SHUTDOWN 2 */
	ir0_spin_unlock_irqrestore(&udp_sock_lock, flags);
	poll_wake_check();
	return err;
}

static ssize_t udp_sock_sendmsg(struct socket *sock, struct sock_msg *msg)
{
	struct udp_sock *u = udp_sk(sock);
	size_t len = iov_iter_count(&msg->iter);
	struct net_device *dev;
	uint16_t src_port;
	uint16_t port = 0;
	uint32_t ip = 0;
	uint64_t flags;
	uint8_t *kbuf;
	int err = 0;

	if (msg->namelen)
	{
		err = inet_addr_check(&msg->name, msg->namelen);
		if (err != 0)
			return err;
		ip = msg->name.sin.sin_addr;
		port = ntohs(msg->name.sin.sin_port);
		if (!port)
			return -EINVAL;
	}
	if (len > UDP_PKT_MAX)
		return -EMSGSIZE;
	kbuf = kmalloc(len ? len : 1);
	if (!kbuf)
		return -ENOBUFS;
	if (copy_from_iter(kbuf, len, &msg->iter) != len)
		err = -EFAULT;

	flags = ir0_spin_lock_irqsave(&udp_sock_lock);
	if (err == 0 && (u->shutdown & 2))
		err = -EPIPE;
	if (err == 0 && !msg->namelen)
	{
		if (!u->connected)
			err = -EDESTADDRREQ;
		ip = u->peer_ip;
		port = u->peer_port;
	}
	if (err == 0 && !u->local_port)
		err = udp_bind_locked(u, 0, 0) ? -EAGAIN : 0;
	src_port = u->local_port;
	ir0_spin_unlock_irqrestore(&udp_sock_lock, flags);

	/*
	 * To this host: without a socket on that port it is lost. Linux tells
	 * only a connected sender (ICMP port unreachable).
	 */
	if (err == 0 && inet_addr_local(ip))
		(void)udp_sock_deliver((ntohl(ip) >> 24) == 127 || ip == 0 ?
					       htonl(UDP_LOOPBACK_ADDR) : ip,
				       src_port, port, kbuf, len);
	else if (err == 0)
	{
		dev = ip_output_dev();
		if (!dev)
			err = -ENETUNREACH;
		else if (udp_send(dev, ip, src_port, port, kbuf, len) < 0)
			err = -EIO;
	}
	kfree(kbuf);
	return err ? err : (ssize_t)len;
}

static ssize_t udp_sock_recvmsg(struct socket *sock, struct sock_msg *msg)
{
	struct udp_sock *u = udp_sk(sock);
	struct udp_rx_pkt *pkt;
	uint64_t flags;
	size_t take;
	ssize_t n;
	int shut;

	net_stack_poll();
	flags = ir0_spin_lock_irqsave(&udp_sock_lock);
	pkt = u->rx_head;
	shut = u->shutdown & 1;
	if (pkt && (msg->flags & MSG_PEEK))
	{
		struct udp_rx_pkt *copy = kmalloc(sizeof(*pkt) + pkt->len);

		if (copy)
			memcpy(copy, pkt, sizeof(*pkt) + pkt->len);
		pkt = copy;
	}
	else if (pkt)
	{
		u->rx_head = pkt->next;
		if (!u->rx_head)
			u->rx_tail = NULL;
		u->rx_count--;
	}
	ir0_spin_unlock_irqrestore(&udp_sock_lock, flags);
	if (!pkt)
		return shut && !(msg->flags & MSG_DONTWAIT) ? 0 : -EAGAIN;

	/* User memory may sleep, so the datagram is out of the queue first. */
	take = pkt->len < iov_iter_count(&msg->iter) ?
		pkt->len : iov_iter_count(&msg->iter);
	n = (ssize_t)((msg->flags & MSG_TRUNC) ? pkt->len : take);
	if (take < pkt->len)
		msg->out_flags |= MSG_TRUNC;
	msg->namelen = (socklen_t)inet_name_fill(&msg->name, pkt->src_ip,
						 pkt->src_port);
	if (copy_to_iter(pkt->data, take, &msg->iter) != take)
		n = -EFAULT;
	kfree(pkt);
	return n;
}

static unsigned int udp_sock_poll(struct socket *sock)
{
	struct udp_sock *u = udp_sk(sock);
	/* A card without an interrupt line delivers only when it is polled. */
	unsigned int mask = POLL_BUSY_LOOP | POLL_WRITABLE;
	uint64_t flags;

	net_stack_poll();
	flags = ir0_spin_lock_irqsave(&udp_sock_lock);
	if (u->rx_head)
		mask |= POLL_READABLE;
	if (u->shutdown & 1)
		mask |= POLL_READABLE | POLLRDHUP;
	if (u->shutdown == 3)
		mask |= POLLHUP;
	ir0_spin_unlock_irqrestore(&udp_sock_lock, flags);
	return mask;
}

static int udp_sock_readable(struct socket *sock)
{
	struct udp_sock *u = udp_sk(sock);
	uint64_t flags = ir0_spin_lock_irqsave(&udp_sock_lock);
	int n = u->rx_head ? (int)u->rx_head->len : 0;

	ir0_spin_unlock_irqrestore(&udp_sock_lock, flags);
	return n;
}

int sock_udp_walk(int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx)
{
	struct sock_inet_snap snap;
	const struct udp_sock *u;
	uint64_t flags;
	int err = 0;

	flags = ir0_spin_lock_irqsave(&udp_sock_lock);
	for (u = udp_socks; u && !err; u = u->next)
	{
		if (!u->local_port)
			continue;
		memset(&snap, 0, sizeof(snap));
		snap.local_ip = u->local_ip;
		snap.local_port = u->local_port;
		snap.rem_ip = u->peer_ip;
		snap.rem_port = u->peer_port;
		snap.st = u->connected ? 1 : 7; /* TCP_ESTABLISHED, TCP_CLOSE */
		snap.inode = (unsigned long)(uintptr_t)u;
		err = cb(&snap, ctx);
	}
	ir0_spin_unlock_irqrestore(&udp_sock_lock, flags);
	return err;
}

static int udp_sock_setsockopt(struct socket *sock, int level, int name,
			      const void *val, socklen_t len)
{
	return inet_setsockopt(&udp_sk(sock)->ip, level, name, val, len);
}

static int udp_sock_getsockopt(struct socket *sock, int level, int name,
			      void *val, socklen_t *len)
{
	return inet_getsockopt(&udp_sk(sock)->ip, level, name, val, len);
}

static const struct proto_ops udp_sock_ops = {
	.family = AF_INET,
	.release = udp_sock_release,
	.bind = udp_sock_bind,
	.connect = udp_sock_connect,
	.getname = udp_sock_getname,
	.shutdown = udp_sock_shutdown,
	.sendmsg = udp_sock_sendmsg,
	.recvmsg = udp_sock_recvmsg,
	.poll = udp_sock_poll,
	.readable = udp_sock_readable,
	.setsockopt = udp_sock_setsockopt,
	.getsockopt = udp_sock_getsockopt,
};
