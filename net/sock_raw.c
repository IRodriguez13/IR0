/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sock_raw.c
 * Description: AF_INET raw sockets, for ICMP
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "ip.h"
#include "sock_inet.h"
#include "sock_raw.h"
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/net.h>
#include <ir0/netdevice.h>
#include <ir0/poll.h>
#include <ir0/sock_proc.h>
#include <ir0/spinlock.h>
#include <string.h>

#define RAW_RX_MAX  32U
#define RAW_PKT_MAX 1500U
#define RAW_TTL     64

struct raw_rx_pkt
{
	struct raw_rx_pkt *next;
	uint32_t src_ip;
	size_t len;
	uint8_t data[];
};

struct raw_sock
{
	struct socket sock; /* first: every family starts with it */
	struct raw_sock *next;
	uint32_t bind_ip;  /* 0: any */
	uint32_t peer_ip;  /* connect(2), or 0 */
	uint32_t mcast_if; /* IP_MULTICAST_IF */
	uint32_t ttl;      /* IP_TTL */
	char bind_dev[16]; /* SO_BINDTODEVICE, or empty */
	struct raw_rx_pkt *rx_head;
	struct raw_rx_pkt *rx_tail;
	unsigned int rx_count;
};

static const struct proto_ops raw_sock_ops;

/* The sockets and what is in them. The receive interrupt takes it too. */
static ir0_spinlock_t raw_sock_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
static struct raw_sock *raw_socks;

static struct raw_sock *raw_sk(struct socket *sock)
{
	return (struct raw_sock *)sock;
}

static void raw_set_u32(uint32_t *field, uint32_t val)
{
	uint64_t flags = ir0_spin_lock_irqsave(&raw_sock_lock);

	*field = val;
	ir0_spin_unlock_irqrestore(&raw_sock_lock, flags);
}

int raw_sock_create(struct socket **res)
{
	struct raw_sock *r = kmalloc(sizeof(*r));
	uint64_t flags;

	if (!r)
		return -ENOMEM;
	memset(r, 0, sizeof(*r));
	r->sock.ops = &raw_sock_ops;
	r->ttl = RAW_TTL;
	flags = ir0_spin_lock_irqsave(&raw_sock_lock);
	r->next = raw_socks;
	raw_socks = r;
	ir0_spin_unlock_irqrestore(&raw_sock_lock, flags);
	*res = &r->sock;
	return 0;
}

static void raw_sock_release(struct socket *sock)
{
	struct raw_sock *r = raw_sk(sock);
	struct raw_sock **link;
	struct raw_rx_pkt *pkt;
	uint64_t flags;

	/* Out of the list no packet reaches it. */
	flags = ir0_spin_lock_irqsave(&raw_sock_lock);
	for (link = &raw_socks; *link; link = &(*link)->next)
	{
		if (*link == r)
		{
			*link = r->next;
			break;
		}
	}
	ir0_spin_unlock_irqrestore(&raw_sock_lock, flags);
	while ((pkt = r->rx_head) != NULL)
	{
		r->rx_head = pkt->next;
		kfree(pkt);
	}
	kfree(r);
}

/*
 * Linux raw_rcv(): a raw socket gets the IP header and what follows it
 * (raw(7)); readers take the header length and the TTL from there.
 */
void raw_sock_deliver(uint32_t src_ip, uint32_t dest_ip, uint8_t ttl,
		      const void *icmp, size_t len)
{
	size_t total = sizeof(struct ip_header) + len;
	struct ip_header ip;
	struct raw_sock *r;
	uint64_t flags;
	int woke = 0;

	if (total > RAW_PKT_MAX)
		return;
	memset(&ip, 0, sizeof(ip));
	ip.version_ihl = 0x45;
	ip.total_len = htons((uint16_t)total);
	ip.ttl = ttl;
	ip.protocol = IPPROTO_ICMP;
	ip.src_addr = src_ip;
	ip.dest_addr = dest_ip;
	ip.checksum = ip_checksum(&ip, sizeof(ip));

	flags = ir0_spin_lock_irqsave(&raw_sock_lock);
	for (r = raw_socks; r; r = r->next)
	{
		struct raw_rx_pkt *pkt;

		if (r->rx_count >= RAW_RX_MAX ||
		    (r->bind_ip && r->bind_ip != dest_ip) ||
		    (r->peer_ip && r->peer_ip != src_ip))
			continue;
		pkt = kmalloc(sizeof(*pkt) + total);
		if (!pkt)
			continue;
		pkt->next = NULL;
		pkt->src_ip = src_ip;
		pkt->len = total;
		memcpy(pkt->data, &ip, sizeof(ip));
		memcpy(pkt->data + sizeof(ip), icmp, len);
		if (r->rx_tail)
			r->rx_tail->next = pkt;
		else
			r->rx_head = pkt;
		r->rx_tail = pkt;
		r->rx_count++;
		woke = 1;
	}
	ir0_spin_unlock_irqrestore(&raw_sock_lock, flags);
	if (woke)
		poll_wake_check();
}

static int raw_sock_bind(struct socket *sock, const union sock_kaddr *addr,
			 socklen_t len)
{
	int err = inet_addr_check(addr, len);

	if (err != 0)
		return err;
	if (!inet_addr_local(addr->sin.sin_addr))
		return -EADDRNOTAVAIL;
	raw_set_u32(&raw_sk(sock)->bind_ip, addr->sin.sin_addr);
	return 0;
}

static int raw_sock_connect(struct socket *sock, const union sock_kaddr *addr,
			    socklen_t len, int nonblock)
{
	int connect = addr->sa.sa_family != AF_UNSPEC;
	int err = connect ? inet_addr_check(addr, len) : 0;

	(void)nonblock;
	if (err != 0)
		return err;
	raw_set_u32(&raw_sk(sock)->peer_ip, connect ? addr->sin.sin_addr : 0);
	return 0;
}

static int raw_sock_getname(struct socket *sock, union sock_kaddr *addr, int peer)
{
	struct raw_sock *r = raw_sk(sock);
	uint64_t flags = ir0_spin_lock_irqsave(&raw_sock_lock);
	uint32_t ip = peer ? r->peer_ip : r->bind_ip;

	ir0_spin_unlock_irqrestore(&raw_sock_lock, flags);
	if (peer && !ip)
		return -ENOTCONN;
	return inet_name_fill(addr, ip, peer ? 0 : IPPROTO_ICMP);
}

static ssize_t raw_sock_sendmsg(struct socket *sock, struct sock_msg *msg)
{
	struct raw_sock *r = raw_sk(sock);
	size_t len = iov_iter_count(&msg->iter);
	struct net_device *dev;
	char name[sizeof(r->bind_dev)];
	uint64_t flags;
	uint8_t *kbuf;
	uint32_t ttl;
	uint32_t ip;
	int err;

	flags = ir0_spin_lock_irqsave(&raw_sock_lock);
	memcpy(name, r->bind_dev, sizeof(name));
	ip = r->peer_ip;
	ttl = r->ttl;
	ir0_spin_unlock_irqrestore(&raw_sock_lock, flags);
	if (msg->namelen)
	{
		err = inet_addr_check(&msg->name, msg->namelen);
		if (err != 0)
			return err;
		ip = msg->name.sin.sin_addr;
	}
	else if (!ip)
		return -EDESTADDRREQ;
	if (len > RAW_PKT_MAX)
		return -EMSGSIZE;

	dev = name[0] ? dev_get_by_name(name) : first_net_device();
	if (!dev)
		return name[0] ? -ENODEV : -ENETUNREACH;

	kbuf = kmalloc(len ? len : 1);
	if (!kbuf)
		return -ENOBUFS;
	if (copy_from_iter(kbuf, len, &msg->iter) != len)
		err = -EFAULT;
	else
		err = ip_send_ttl(dev, ip, IPPROTO_ICMP, kbuf, len,
				  (uint8_t)ttl) ? -EIO : 0;
	kfree(kbuf);
	return err ? err : (ssize_t)len;
}

static ssize_t raw_sock_recvmsg(struct socket *sock, struct sock_msg *msg)
{
	struct raw_sock *r = raw_sk(sock);
	struct raw_rx_pkt *pkt;
	uint64_t flags;
	size_t take;
	ssize_t n;

	net_stack_poll();
	flags = ir0_spin_lock_irqsave(&raw_sock_lock);
	pkt = r->rx_head;
	if (pkt && (msg->flags & MSG_PEEK))
	{
		struct raw_rx_pkt *copy = kmalloc(sizeof(*pkt) + pkt->len);

		if (copy)
			memcpy(copy, pkt, sizeof(*pkt) + pkt->len);
		pkt = copy;
	}
	else if (pkt)
	{
		r->rx_head = pkt->next;
		if (!r->rx_head)
			r->rx_tail = NULL;
		r->rx_count--;
	}
	ir0_spin_unlock_irqrestore(&raw_sock_lock, flags);
	if (!pkt)
		return -EAGAIN;
	take = pkt->len < iov_iter_count(&msg->iter) ?
		pkt->len : iov_iter_count(&msg->iter);
	n = (ssize_t)((msg->flags & MSG_TRUNC) ? pkt->len : take);
	if (take < pkt->len)
		msg->out_flags |= MSG_TRUNC;
	msg->namelen = (socklen_t)inet_name_fill(&msg->name, pkt->src_ip, 0);
	if (copy_to_iter(pkt->data, take, &msg->iter) != take)
		n = -EFAULT;
	kfree(pkt);
	return n;
}

static unsigned int raw_sock_poll(struct socket *sock)
{
	struct raw_sock *r = raw_sk(sock);
	uint64_t flags;
	int ready;

	net_stack_poll();
	flags = ir0_spin_lock_irqsave(&raw_sock_lock);
	ready = r->rx_head != NULL;
	ir0_spin_unlock_irqrestore(&raw_sock_lock, flags);
	/* A card without an interrupt line delivers only when it is polled. */
	return POLL_BUSY_LOOP | POLL_WRITABLE | (ready ? POLL_READABLE : 0);
}

/*
 * ip(7) IP_MULTICAST_IF: a struct in_addr, or from 8 bytes up a struct
 * ip_mreq or ip_mreqn, whose second field is the address of the interface.
 */
static int raw_set_mcast_if(struct raw_sock *r, const void *val, socklen_t len)
{
	uint32_t ip;

	if (len < sizeof(ip))
		return -EINVAL;
	memcpy(&ip, (const uint8_t *)val + (len >= 8 ? 4 : 0), sizeof(ip));
	raw_set_u32(&r->mcast_if, ip);
	return 0;
}

/* Linux sock_setbindtodevice(): a name, or a struct ifreq that starts so. */
static int raw_set_bind_device(struct raw_sock *r, const void *val, socklen_t len)
{
	char name[sizeof(r->bind_dev)] = { 0 };
	uint64_t flags;

	if (len > sizeof(name) - 1)
		len = sizeof(name) - 1;
	memcpy(name, val, len);
	if (name[0] && !dev_get_by_name(name))
		return -ENODEV;
	flags = ir0_spin_lock_irqsave(&raw_sock_lock);
	memcpy(r->bind_dev, name, sizeof(name));
	ir0_spin_unlock_irqrestore(&raw_sock_lock, flags);
	return 0;
}

static int raw_sock_setsockopt(struct socket *sock, int level, int name,
			       const void *val, socklen_t len)
{
	struct raw_sock *r = raw_sk(sock);
	int v = 0;

	if (level == SOL_SOCKET && name == SO_BINDTODEVICE)
		return raw_set_bind_device(r, val, len);
	if (level != IPPROTO_IP)
		return -ENOPROTOOPT;
	if (name == IP_MULTICAST_IF)
		return raw_set_mcast_if(r, val, len);
	if (name != IP_TTL)
		return -ENOPROTOOPT;
	if (len < sizeof(v))
		return -EINVAL;
	memcpy(&v, val, sizeof(v));
	/* -1 is the default again. */
	if (v != -1 && (v < 1 || v > 255))
		return -EINVAL;
	raw_set_u32(&r->ttl, v == -1 ? RAW_TTL : (uint32_t)v);
	return 0;
}

static int raw_sock_getsockopt(struct socket *sock, int level, int name,
			       void *val, socklen_t *len)
{
	uint64_t flags = ir0_spin_lock_irqsave(&raw_sock_lock);
	int ttl = (int)raw_sk(sock)->ttl;

	ir0_spin_unlock_irqrestore(&raw_sock_lock, flags);
	if (level != IPPROTO_IP || name != IP_TTL)
		return -ENOPROTOOPT;
	if (*len > sizeof(ttl))
		*len = sizeof(ttl);
	memcpy(val, &ttl, *len);
	return 0;
}

int sock_raw_walk(int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx)
{
	struct sock_inet_snap snap;
	const struct raw_sock *r;
	uint64_t flags;
	int err = 0;

	flags = ir0_spin_lock_irqsave(&raw_sock_lock);
	for (r = raw_socks; r && !err; r = r->next)
	{
		memset(&snap, 0, sizeof(snap));
		snap.local_ip = r->bind_ip;
		snap.local_port = IPPROTO_ICMP;
		snap.rem_ip = r->peer_ip;
		snap.st = r->peer_ip ? 1 : 7; /* TCP_ESTABLISHED, TCP_CLOSE */
		snap.inode = (unsigned long)(uintptr_t)r;
		err = cb(&snap, ctx);
	}
	ir0_spin_unlock_irqrestore(&raw_sock_lock, flags);
	return err;
}

static const struct proto_ops raw_sock_ops = {
	.family = AF_INET,
	.release = raw_sock_release,
	.bind = raw_sock_bind,
	.connect = raw_sock_connect,
	.getname = raw_sock_getname,
	.sendmsg = raw_sock_sendmsg,
	.recvmsg = raw_sock_recvmsg,
	.poll = raw_sock_poll,
	.setsockopt = raw_sock_setsockopt,
	.getsockopt = raw_sock_getsockopt,
};
