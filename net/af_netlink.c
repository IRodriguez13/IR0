/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: af_netlink.c
 * Description: AF_NETLINK sockets (Linux net/netlink/af_netlink.c) for
 * NETLINK_ROUTE: a port id per socket, requests to the kernel answered at
 * once by rtnetlink (net/rtnetlink.rs), and the answers queued as
 * datagrams that recvmsg(2) takes one at a time, MSG_PEEK and MSG_TRUNC
 * as Linux has them. No multicast groups yet: bind() takes none.
 */

#include "sock.h"

#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/process.h>
#include <ir0/rtnetlink.h>
#include <string.h>

#define NETLINK_ROUTE		0
#define SOL_NETLINK		270
#define NETLINK_EXT_ACK		11
#define NETLINK_GET_STRICT_CHK	12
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

struct netlink_sock
{
	struct socket sock;
	uint32_t portid;		/* 0 until bound */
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
	if (nla->nl_groups)
		return -EPERM;		/* no multicast groups yet */
	mutex_lock(&nl_lock);
	ret = nl_insert(nl_sk(sock), nla->nl_pid);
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
	return sizeof(*nla);
}

int netlink_deliver(void *sink, const uint8_t *msg, size_t len)
{
	struct netlink_sock *nl = sink;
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
	if (!ret)
		rtnetlink_rcv(req, len, nl->portid, scratch, NETLINK_DUMP_SIZE, nl);
	mutex_unlock(&nl_lock);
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
	(void)sock;
	(void)val;
	if (level != SOL_NETLINK)
		return -ENOPROTOOPT;
	if (len < sizeof(int))
		return -EINVAL;
	/* Extended acks and strict checks change nothing IR0 answers. */
	return name == NETLINK_EXT_ACK || name == NETLINK_GET_STRICT_CHK ? 0 : -ENOPROTOOPT;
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
	struct netlink_sock *nl;

	if (type != SOCK_RAW && type != SOCK_DGRAM)
		return -ESOCKTNOSUPPORT;
	if (protocol != NETLINK_ROUTE)
		return -EPROTONOSUPPORT;
	nl = kmalloc(sizeof(*nl));
	if (!nl)
		return -ENOMEM;
	memset(nl, 0, sizeof(*nl));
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
