/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: af_netlink.c
 * Description: AF_NETLINK sockets (Linux net/netlink/af_netlink.c): a port
 * id per socket, requests to the kernel answered at once by the handler of
 * the socket's protocol (netlink_kernels[]), the multicast groups a socket
 * joins, and what it receives queued as datagrams that recvmsg(2) takes one
 * at a time, MSG_PEEK and MSG_TRUNC as Linux has them.
 */

#include "sock.h"

#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/rtnetlink.h>
#include <string.h>

#define NETLINK_ROUTE		0
#define NETLINK_GENERIC		16
#define SOL_NETLINK		270
#define NETLINK_ADD_MEMBERSHIP	1
#define NETLINK_DROP_MEMBERSHIP	2
#define NETLINK_BROADCAST_ERROR	4
#define NETLINK_NO_ENOBUFS	5
#define NETLINK_EXT_ACK		11
#define NETLINK_GET_STRICT_CHK	12
/* The groups a socket can join: rtnetlink's go up to RTNLGRP_MAX (40s). */
#define NETLINK_GROUPS		64u
#define NETLINK_REQ_MAX		(32u * 1024u)
/* A dump datagram, as Linux sizes them (min(PAGE_SIZE, 8192)). */
#define NETLINK_DUMP_SIZE	4096u
#define NETLINK_QUEUE_MAX	(256u * 1024u)

struct sockaddr_nl
{
	uint16_t nl_family;
	uint16_t nl_pad;
	uint32_t nl_pid;
	uint32_t nl_groups;
};

struct nl_dgram
{
	struct nl_dgram *next;
	size_t len;
	uint8_t data[];
};

/* Linux struct netlink_kernel_cfg: a protocol the kernel answers. */
struct netlink_kernel
{
	int protocol;
	netlink_rcv_t rcv;
};

/* The protocols socket(AF_NETLINK) creates; a new one is a new entry. */
static const struct netlink_kernel netlink_kernels[] = {
	{ NETLINK_ROUTE, rtnetlink_rcv },
	{ NETLINK_GENERIC, genetlink_rcv },
};

struct netlink_sock
{
	struct socket sock;
	const struct netlink_kernel *kernel;
	uint32_t portid;		/* 0 until bound */
	uint64_t groups;		/* bit n-1: group n joined */
	struct nl_dgram *head;
	struct nl_dgram **tail;
	size_t queued;
	struct netlink_sock *next_bound;
};

static DEFINE_MUTEX(nl_lock);		/* port ids and every queue */
static struct netlink_sock *nl_bound;
static int32_t nl_rover = -4096;	/* Linux's autobind ids, downwards */

static struct netlink_sock *nl_sk(struct socket *sock)
{
	return (struct netlink_sock *)sock;
}

static bool portid_used(uint32_t portid)
{
	const struct netlink_sock *n;

	for (n = nl_bound; n; n = n->next_bound)
	{
		if (n->portid == portid)
			return true;
	}
	return false;
}

/* Give @nl @portid, or (0) the caller's tgid, else a free negative id. nl_lock held. */
static int nl_insert(struct netlink_sock *nl, uint32_t portid)
{
	if (nl->portid)
		return portid && portid != nl->portid ? -EINVAL : 0;
	if (!portid)
	{
		portid = (uint32_t)process_get_current()->tgid;
		while (portid_used(portid))
			portid = (uint32_t)nl_rover--;
	}
	else if (portid_used(portid))
		return -EADDRINUSE;
	nl->portid = portid;
	nl->next_bound = nl_bound;
	nl_bound = nl;
	return 0;
}

static int netlink_bind(struct socket *sock, const union sock_kaddr *addr, socklen_t len)
{
	const struct sockaddr_nl *nla = (const struct sockaddr_nl *)addr;
	int ret;

	if (len < sizeof(*nla) || nla->nl_family != AF_NETLINK)
		return -EINVAL;
	/*
	 * Linux netlink_bind(): nl_groups replaces the first 32 groups. Both
	 * protocols let any user listen (NL_CFG_F_NONROOT_RECV).
	 */
	mutex_lock(&nl_lock);
	ret = nl_insert(nl_sk(sock), nla->nl_pid);
	if (!ret)
		nl_sk(sock)->groups = (nl_sk(sock)->groups & ~0xffffffffull) | nla->nl_groups;
	mutex_unlock(&nl_lock);
	return ret;
}

static int netlink_getname(struct socket *sock, union sock_kaddr *addr, int peer)
{
	struct sockaddr_nl *nla = (struct sockaddr_nl *)addr;

	memset(nla, 0, sizeof(*nla));
	nla->nl_family = AF_NETLINK;
	/* The peer is the kernel, port 0. */
	nla->nl_pid = peer ? 0 : nl_sk(sock)->portid;
	nla->nl_groups = peer ? 0 : (uint32_t)nl_sk(sock)->groups;
	return sizeof(*nla);
}

/* Queue @msg on @nl. nl_lock held. */
static int nl_queue(struct netlink_sock *nl, const uint8_t *msg, size_t len)
{
	struct nl_dgram *d;

	if (nl->queued + len > NETLINK_QUEUE_MAX)
		return -ENOBUFS;
	d = kmalloc(sizeof(*d) + len);
	if (!d)
		return -ENOBUFS;
	d->next = NULL;
	d->len = len;
	memcpy(d->data, msg, len);
	*nl->tail = d;
	nl->tail = &d->next;
	nl->queued += len;
	return 0;
}

int netlink_deliver(void *sink, const uint8_t *msg, size_t len)
{
	int ret;

	mutex_lock(&nl_lock);
	ret = nl_queue(sink, msg, len);
	mutex_unlock(&nl_lock);
	return ret;
}

void netlink_broadcast(int protocol, unsigned int group, const uint8_t *msg, size_t len)
{
	struct netlink_sock *n;
	bool queued = false;

	if (group == 0 || group > NETLINK_GROUPS)
		return;
	mutex_lock(&nl_lock);
	for (n = nl_bound; n; n = n->next_bound)
	{
		/* A full queue loses this one, as Linux's does (ENOBUFS). */
		if (n->kernel->protocol == protocol && (n->groups >> (group - 1) & 1) &&
		    nl_queue(n, msg, len) == 0)
			queued = true;
	}
	mutex_unlock(&nl_lock);
	if (queued)
		poll_wake_check();
}

static ssize_t netlink_sendmsg(struct socket *sock, struct sock_msg *msg)
{
	struct netlink_sock *nl = nl_sk(sock);
	const struct sockaddr_nl *dst = (const struct sockaddr_nl *)&msg->name;
	size_t len = iov_iter_count(&msg->iter);
	uint8_t *req;
	uint8_t *scratch;
	int ret;

	if (msg->namelen && (msg->namelen < sizeof(*dst) || dst->nl_family != AF_NETLINK))
		return -EINVAL;
	/* Only the kernel listens: no other port, no group. */
	if (msg->namelen && (dst->nl_pid || dst->nl_groups))
		return -ECONNREFUSED;
	if (len > NETLINK_REQ_MAX)
		return -EMSGSIZE;
	req = kmalloc(len ? len : 1);
	scratch = kmalloc(NETLINK_DUMP_SIZE);
	if (!req || !scratch)
	{
		kfree(req);
		kfree(scratch);
		return -ENOBUFS;
	}
	if (copy_from_iter(req, len, &msg->iter) != len)
	{
		kfree(req);
		kfree(scratch);
		return -EFAULT;
	}
	mutex_lock(&nl_lock);
	ret = nl_insert(nl, 0);
	mutex_unlock(&nl_lock);
	/*
	 * Without the lock: a change the request makes is broadcast to the
	 * groups (netlink_broadcast()), this socket's among them.
	 */
	if (!ret)
		nl->kernel->rcv(req, len, nl->portid, scratch, NETLINK_DUMP_SIZE, nl);
	kfree(req);
	kfree(scratch);
	return ret ? ret : (ssize_t)len;
}

static ssize_t netlink_recvmsg(struct socket *sock, struct sock_msg *msg)
{
	struct netlink_sock *nl = nl_sk(sock);
	struct nl_dgram *d;
	size_t copied;
	size_t len;

	mutex_lock(&nl_lock);
	d = nl->head;
	if (!d)
	{
		mutex_unlock(&nl_lock);
		return -EAGAIN;
	}
	if (!(msg->flags & MSG_PEEK))
	{
		nl->head = d->next;
		if (!nl->head)
			nl->tail = &nl->head;
		nl->queued -= d->len;
	}
	len = d->len;
	/* Under the lock: a peeked datagram stays in the queue another may take. */
	copied = copy_to_iter(d->data, len, &msg->iter);
	mutex_unlock(&nl_lock);
	if (copied < len)
		msg->out_flags |= MSG_TRUNC;
	msg->namelen = (socklen_t)netlink_getname(sock, &msg->name, 1);
	if (!(msg->flags & MSG_PEEK))
		kfree(d);
	/* MSG_TRUNC asks for the real length (Linux netlink_recvmsg()). */
	return (ssize_t)(msg->flags & MSG_TRUNC ? len : copied);
}

static unsigned int netlink_poll(struct socket *sock)
{
	return (nl_sk(sock)->head ? POLLIN | POLLRDNORM : 0) | POLLOUT | POLLWRNORM;
}

static int netlink_readable(struct socket *sock)
{
	const struct nl_dgram *d = nl_sk(sock)->head;

	return d ? (int)d->len : 0;
}

static int netlink_setsockopt(struct socket *sock, int level, int name, const void *val,
			      socklen_t len)
{
	struct netlink_sock *nl = nl_sk(sock);
	uint32_t group;
	int ret = 0;

	if (level != SOL_NETLINK)
		return -ENOPROTOOPT;
	if (len < sizeof(int))
		return -EINVAL;
	switch (name)
	{
	case NETLINK_ADD_MEMBERSHIP:
	case NETLINK_DROP_MEMBERSHIP:
		memcpy(&group, val, sizeof(group));
		if (group == 0 || group > NETLINK_GROUPS)
			return -EINVAL;
		/* Linux autobinds the socket that joins a group. */
		mutex_lock(&nl_lock);
		ret = nl_insert(nl, 0);
		if (!ret && name == NETLINK_ADD_MEMBERSHIP)
			nl->groups |= 1ull << (group - 1);
		else if (!ret)
			nl->groups &= ~(1ull << (group - 1));
		mutex_unlock(&nl_lock);
		return ret;
	/*
	 * Extended acks and strict checks change nothing IR0 answers; nor do
	 * the overflow reports, as a broadcast that finds a full queue is
	 * dropped either way.
	 */
	case NETLINK_EXT_ACK:
	case NETLINK_GET_STRICT_CHK:
	case NETLINK_BROADCAST_ERROR:
	case NETLINK_NO_ENOBUFS:
		return 0;
	default:
		return -ENOPROTOOPT;
	}
}

static void netlink_release(struct socket *sock)
{
	struct netlink_sock *nl = nl_sk(sock);
	struct netlink_sock **link;
	struct nl_dgram *d;

	mutex_lock(&nl_lock);
	for (link = &nl_bound; *link; link = &(*link)->next_bound)
	{
		if (*link == nl)
		{
			*link = nl->next_bound;
			break;
		}
	}
	mutex_unlock(&nl_lock);
	while ((d = nl->head))
	{
		nl->head = d->next;
		kfree(d);
	}
	kfree(nl);
}

static const struct proto_ops netlink_ops = {
	.family = AF_NETLINK,
	.release = netlink_release,
	.bind = netlink_bind,
	.getname = netlink_getname,
	.sendmsg = netlink_sendmsg,
	.recvmsg = netlink_recvmsg,
	.poll = netlink_poll,
	.readable = netlink_readable,
	.setsockopt = netlink_setsockopt,
};

static int netlink_create(int type, int protocol, struct socket **res)
{
	const struct netlink_kernel *kernel = NULL;
	struct netlink_sock *nl;
	size_t i;

	if (type != SOCK_RAW && type != SOCK_DGRAM)
		return -ESOCKTNOSUPPORT;
	for (i = 0; i < sizeof(netlink_kernels) / sizeof(netlink_kernels[0]); i++)
	{
		if (netlink_kernels[i].protocol == protocol)
			kernel = &netlink_kernels[i];
	}
	if (!kernel)
		return -EPROTONOSUPPORT;
	nl = kmalloc(sizeof(*nl));
	if (!nl)
		return -ENOMEM;
	memset(nl, 0, sizeof(*nl));
	nl->kernel = kernel;
	nl->tail = &nl->head;
	nl->sock.ops = &netlink_ops;
	nl->sock.type = type;
	nl->sock.protocol = protocol;
	*res = &nl->sock;
	return 0;
}

const struct net_proto_family netlink_family_ops = {
	.family = AF_NETLINK,
	.create = netlink_create,
};
