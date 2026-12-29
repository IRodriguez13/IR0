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
 * at a time, MSG_PEEK and MSG_TRUNC as Linux has them, through its socket
 * filter (SO_ATTACH_FILTER) when it has one. A datagram to a port id goes
 * to the socket bound to it (Linux netlink_unicast()).
 */

#include "sock.h"

#include <ir0/capability.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/net_namespace.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/rtnetlink.h>
#include <ir0/wait.h>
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
	uint32_t portid;		/* the sender's: 0 is the kernel */
	uint32_t group;			/* the group it went to, 0: to this socket */
	struct ucred cred;		/* the sender's (Linux NETLINK_CB().creds) */
	size_t len;
	uint8_t data[];
};

/* Linux struct netlink_kernel_cfg: a protocol the kernel answers. */
struct netlink_kernel
{
	int protocol;
	netlink_rcv_t rcv;
};

/*
 * Linux uevent_net_rcv(): what userspace sends on NETLINK_KOBJECT_UEVENT is
 * for the listeners of a group (udevd's events to libudev); the kernel
 * takes none of it.
 */
static void uevent_net_rcv(struct net *net, const uint8_t *req, size_t len, uint32_t portid,
			   uint8_t *scratch, size_t cap, void *sink)
{
	(void)net;
	(void)req;
	(void)len;
	(void)portid;
	(void)scratch;
	(void)cap;
	(void)sink;
}

/* The protocols socket(AF_NETLINK) creates; a new one is a new entry. */
static const struct netlink_kernel netlink_kernels[] = {
	{ NETLINK_ROUTE, rtnetlink_rcv },
	{ NETLINK_KOBJECT_UEVENT, uevent_net_rcv },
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
	int filter;			/* sk_filter_attach()'s handle; 0: none */
	bool filter_locked;		/* SO_LOCK_FILTER */
	/* Its file's, and one per sender waiting for room (Linux sock_hold()). */
	unsigned int refs;
	bool dead;			/* released: no longer bound */
	/*
	 * Linux NETLINK_S_CONGESTED: a datagram was dropped; nothing more is
	 * queued until the queue is empty. @err (sk_err) reports the drop once,
	 * unless @no_enobufs (NETLINK_F_RECV_NO_ENOBUFS).
	 */
	bool congested;
	bool no_enobufs;
	int err;
};

static DEFINE_MUTEX(nl_lock);		/* port ids and every queue */
static struct netlink_sock *nl_bound;
static int32_t nl_rover = -4096;	/* Linux's autobind ids, downwards */

static struct netlink_sock *nl_sk(struct socket *sock)
{
	return (struct netlink_sock *)sock;
}

/* Whether a socket of @net has @portid. nl_lock held. */
static bool portid_used(const struct net *net, uint32_t portid)
{
	const struct netlink_sock *n;

	for (n = nl_bound; n; n = n->next_bound)
	{
		if (n->sock.net == net && n->portid == portid)
			return true;
	}
	return false;
}

/* The @protocol socket of @net bound to @portid, or NULL. nl_lock held. */
static struct netlink_sock *nl_lookup(const struct net *net, int protocol, uint32_t portid)
{
	struct netlink_sock *n;

	for (n = nl_bound; n; n = n->next_bound)
	{
		if (n->sock.net == net && n->portid == portid &&
		    n->kernel->protocol == protocol)
			return n;
	}
	return NULL;
}

static void nl_free(struct netlink_sock *nl)
{
	struct nl_dgram *d;

	sk_filter_release(nl->filter);
	while ((d = nl->head))
	{
		nl->head = d->next;
		kfree(d);
	}
	sock_fini(&nl->sock);
	kfree(nl);
}

/* Drop a reference of @nl; the last frees it. */
static void nl_put(struct netlink_sock *nl)
{
	bool last;

	mutex_lock(&nl_lock);
	last = --nl->refs == 0;
	mutex_unlock(&nl_lock);
	if (last)
		nl_free(nl);
}

/* Give @nl @portid, or (0) the caller's tgid, else a free negative id. nl_lock held. */
static int nl_insert(struct netlink_sock *nl, uint32_t portid)
{
	if (nl->portid)
		return portid && portid != nl->portid ? -EINVAL : 0;
	if (!portid)
	{
		portid = (uint32_t)process_get_current()->tgid;
		while (portid_used(nl->sock.net, portid))
			portid = (uint32_t)nl_rover--;
	}
	else if (portid_used(nl->sock.net, portid))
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

/* Whether @nl takes no @len bytes more now (Linux netlink_attachskb()). nl_lock held. */
static bool nl_full(const struct netlink_sock *nl, size_t len)
{
	return nl->congested || (nl->head && nl->queued + len > NETLINK_QUEUE_MAX);
}

/*
 * Linux netlink_overrun(): what the kernel or a broadcast had for @nl is
 * dropped; the first drop of a congestion is reported. nl_lock held.
 */
static void nl_overrun(struct netlink_sock *nl)
{
	if (nl->no_enobufs || nl->congested)
		return;
	nl->congested = true;
	nl->err = ENOBUFS;
	/* Linux sk_error_report(): poll and a blocked recvmsg see it. */
	wake_up(&nl->sock.wq);
}

/* Queue @msg, from @from (NULL: the kernel) to @group, on @nl. nl_lock held. */
static int nl_queue(struct netlink_sock *nl, const struct nl_dgram *from, const uint8_t *msg,
		    size_t len)
{
	struct nl_dgram *d;

	/*
	 * Linux sk_filter(): what the filter returns is how much of the
	 * message is kept; a message it drops is not an error.
	 */
	if (nl->filter)
		len = sk_filter_run(nl->filter, msg, len);
	if (!len)
		return 0;
	if (nl_full(nl, len))
		return -ENOBUFS;
	d = kmalloc(sizeof(*d) + len);
	if (!d)
		return -ENOBUFS;
	memset(d, 0, sizeof(*d));
	if (from)
	{
		d->portid = from->portid;
		d->group = from->group;
		d->cred = from->cred;
	}
	d->len = len;
	memcpy(d->data, msg, len);
	*nl->tail = d;
	nl->tail = &d->next;
	nl->queued += len;
	return 0;
}

int netlink_deliver(void *sink, const uint8_t *msg, size_t len)
{
	struct netlink_sock *nl = sink;
	int ret;

	mutex_lock(&nl_lock);
	ret = nl_queue(nl, NULL, msg, len);
	if (!ret)
		wake_up(&nl->sock.wq);
	else
		nl_overrun(nl);
	mutex_unlock(&nl_lock);
	return ret;
}

/*
 * Queue @msg for every @protocol socket of @net (NULL: of every namespace)
 * in from->group but the sender's.
 */
static void nl_broadcast(const struct net *net, int protocol, const struct nl_dgram *from,
			 const uint8_t *msg, size_t len)
{
	struct netlink_sock *n;

	mutex_lock(&nl_lock);
	for (n = nl_bound; n; n = n->next_bound)
	{
		if (net && n->sock.net != net)
			continue;
		if (n->kernel->protocol != protocol || n->portid == from->portid ||
		    !(n->groups >> (from->group - 1) & 1))
			continue;
		/* A full queue loses this one and says so (Linux do_one_broadcast()). */
		if (nl_queue(n, from, msg, len) == 0)
			wake_up(&n->sock.wq);
		else
			nl_overrun(n);
	}
	mutex_unlock(&nl_lock);
}

void netlink_broadcast(const struct net *net, int protocol, unsigned int group,
		       const uint8_t *msg, size_t len)
{
	const struct nl_dgram from = { .group = group };

	if (group == 0 || group > NETLINK_GROUPS)
		return;
	nl_broadcast(net, protocol, &from, msg, len);
}

struct nl_room
{
	struct netlink_sock *nl;
	size_t len;
};

/* Whether a sender waiting on @arg's socket should try again. */
static int nl_room_ready(void *arg, poll_table *pt)
{
	struct nl_room *room = arg;
	struct netlink_sock *nl = room->nl;

	/*
	 * sock_wait() queued us on the receiver first, then this looks without
	 * the lock (as netlink_poll()): a datagram taken after it still wakes
	 * us, and the sender checks again under the lock.
	 */
	(void)pt;
	return nl->dead || !nl_full(nl, room->len);
}

/*
 * Linux netlink_unicast() from a socket: queue @msg on the @protocol socket of
 * @net bound to @portid; -ECONNREFUSED without one. A full queue is -EAGAIN for
 * a sender that does not wait, else the sender sleeps until the receiver
 * takes a datagram, @deadline passes (-EAGAIN) or a signal comes.
 */
static int nl_unicast(const struct net *net, int protocol, uint32_t portid,
		      const struct nl_dgram *from, const uint8_t *msg, size_t len, bool nonblock, uint64_t deadline)
{
	for (;;)
	{
		struct nl_room room = { .len = len };
		int ret;

		mutex_lock(&nl_lock);
		room.nl = nl_lookup(net, protocol, portid);
		if (!room.nl)
		{
			mutex_unlock(&nl_lock);
			return -ECONNREFUSED;
		}
		/*
		 * An empty queue takes any datagram (Linux netlink_attachskb());
		 * a socket's sender waits for room, and is no overrun.
		 */
		if (!nl_full(room.nl, len))
		{
			ret = nl_queue(room.nl, from, msg, len);
			if (!ret)
				wake_up(&room.nl->sock.wq);
			mutex_unlock(&nl_lock);
			return ret;
		}
		if (nonblock)
		{
			mutex_unlock(&nl_lock);
			return -EAGAIN;
		}
		room.nl->refs++;
		mutex_unlock(&nl_lock);
		ret = sock_wait(&room.nl->sock, nl_room_ready, &room, deadline);
		nl_put(room.nl);
		if (ret)
			return ret;
	}
}

/* The first group of @groups, 0 for none (Linux ffs(nl_groups)). */
static uint32_t nl_first_group(uint32_t groups)
{
	uint32_t group = 1;

	if (!groups)
		return 0;
	while (!(groups & 1))
	{
		groups >>= 1;
		group++;
	}
	return group;
}

static ssize_t netlink_sendmsg(struct socket *sock, struct sock_msg *msg)
{
	struct netlink_sock *nl = nl_sk(sock);
	const struct sockaddr_nl *dst = (const struct sockaddr_nl *)&msg->name;
	size_t len = iov_iter_count(&msg->iter);
	uint8_t *req;
	uint8_t *scratch;
	int ret;

	struct nl_dgram from = { .cred = msg->cred };
	uint32_t dst_portid = 0;

	if (msg->namelen && (msg->namelen < sizeof(*dst) || dst->nl_family != AF_NETLINK))
		return -EINVAL;
	/* A group, and a port: the kernel's (0) or a socket's (Linux netlink_sendmsg()). */
	if (msg->namelen)
	{
		dst_portid = dst->nl_pid;
		from.group = nl_first_group(dst->nl_groups);
	}
	/* No protocol here lets any user send to a group (NL_CFG_F_NONROOT_SEND). */
	if (from.group && !net_capable(sock->net, CAP_NET_ADMIN))
		return -EPERM;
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
	from.portid = nl->portid;
	if (!ret && from.group)
		nl_broadcast(sock->net, nl->kernel->protocol, &from, req, len);
	if (!ret && dst_portid)
		ret = nl_unicast(sock->net, nl->kernel->protocol, dst_portid, &from, req,
				 len, msg->flags & MSG_DONTWAIT, sock_deadline(sock->sndtimeo_ms));
	/*
	 * Without the lock: a change the request makes is broadcast to the
	 * groups (netlink_broadcast()), this socket's among them.
	 */
	else if (!ret)
		nl->kernel->rcv(sock->net, req, len, nl->portid, scratch, NETLINK_DUMP_SIZE, nl);
	kfree(req);
	kfree(scratch);
	return ret ? ret : (ssize_t)len;
}

static ssize_t netlink_recvmsg(struct socket *sock, struct sock_msg *msg)
{
	struct netlink_sock *nl = nl_sk(sock);
	struct sockaddr_nl *src = (struct sockaddr_nl *)&msg->name;
	struct nl_dgram *d;
	size_t copied;
	size_t len;

	mutex_lock(&nl_lock);
	/* Linux skb_recv_datagram(): a pending error first, and only once. */
	if (nl->err)
	{
		int err = nl->err;

		nl->err = 0;
		mutex_unlock(&nl_lock);
		return -err;
	}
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
		{
			nl->tail = &nl->head;
			nl->congested = false;
		}
		nl->queued -= d->len;
		/* A sender waits for room (Linux netlink_rcv_wake()). */
		wake_up(&sock->wq);
	}
	len = d->len;
	/* Under the lock: a peeked datagram stays in the queue another may take. */
	copied = copy_to_iter(d->data, len, &msg->iter);
	/* Who sent it and to which group; its credentials (Linux scm_recv()). */
	msg->namelen = (socklen_t)netlink_getname(sock, &msg->name, 1);
	src->nl_pid = d->portid;
	src->nl_groups = d->group && d->group <= 32 ? 1U << (d->group - 1) : 0;
	msg->cred = d->cred;
	msg->has_cred = 1;
	mutex_unlock(&nl_lock);
	if (copied < len)
		msg->out_flags |= MSG_TRUNC;
	if (!(msg->flags & MSG_PEEK))
		kfree(d);
	/* MSG_TRUNC asks for the real length (Linux netlink_recvmsg()). */
	return (ssize_t)(msg->flags & MSG_TRUNC ? len : copied);
}

/* Linux datagram_poll(): a pending error is POLLERR. */
static unsigned int netlink_poll(struct socket *sock)
{
	const struct netlink_sock *nl = nl_sk(sock);

	return (nl->head ? POLLIN | POLLRDNORM : 0) | (nl->err ? POLLERR : 0) |
	       POLLOUT | POLLWRNORM;
}

/* SO_ERROR: the pending error, cleared (Linux sock_error()). */
static int netlink_take_error(struct socket *sock)
{
	struct netlink_sock *nl = nl_sk(sock);
	int err;

	mutex_lock(&nl_lock);
	err = nl->err;
	nl->err = 0;
	mutex_unlock(&nl_lock);
	return err;
}

static int netlink_readable(struct socket *sock)
{
	const struct nl_dgram *d = nl_sk(sock)->head;

	return d ? (int)d->len : 0;
}

/*
 * Linux sock_setsockopt() SO_ATTACH_FILTER, SO_DETACH_FILTER and
 * SO_LOCK_FILTER: a locked filter neither changes nor goes.
 */
static int netlink_set_filter(struct netlink_sock *nl, int name, const void *val, socklen_t len)
{
	int filter = 0;
	int ret = 0;
	int on;

	if (name == SO_ATTACH_FILTER)
	{
		filter = sk_filter_attach(val, len);
		if (filter < 0)
			return filter;
	}
	else if (name == SO_LOCK_FILTER)
	{
		if (len < sizeof(int))
			return -EINVAL;
		memcpy(&on, val, sizeof(on));
	}
	else if (name != SO_DETACH_FILTER)
		return -ENOPROTOOPT;
	mutex_lock(&nl_lock);
	if (name == SO_LOCK_FILTER)
	{
		if (nl->filter_locked && !on)
			ret = -EPERM;
		else
			nl->filter_locked = on != 0;
	}
	else if (nl->filter_locked)
		ret = -EPERM;
	else if (name == SO_DETACH_FILTER && !nl->filter)
		ret = -ENOENT;
	else
	{
		/* The one it replaces or detaches goes below. */
		int old = nl->filter;

		nl->filter = filter;
		filter = old;
	}
	mutex_unlock(&nl_lock);
	sk_filter_release(filter);
	return ret;
}

static int netlink_setsockopt(struct socket *sock, int level, int name, const void *val,
			      socklen_t len)
{
	struct netlink_sock *nl = nl_sk(sock);
	uint32_t group;
	int ret = 0;

	if (level == SOL_SOCKET)
		return netlink_set_filter(nl, name, val, len);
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
	 * Linux NETLINK_F_RECV_NO_ENOBUFS: drops go unreported, and a
	 * congestion ends now.
	 */
	case NETLINK_NO_ENOBUFS:
		memcpy(&group, val, sizeof(group));
		mutex_lock(&nl_lock);
		nl->no_enobufs = group != 0;
		if (nl->no_enobufs)
		{
			nl->congested = false;
			wake_up(&sock->wq);
		}
		mutex_unlock(&nl_lock);
		return 0;
	/*
	 * Extended acks and strict checks change nothing IR0 answers; nor do
	 * broadcast errors, which only a sender to a group would see.
	 */
	case NETLINK_EXT_ACK:
	case NETLINK_GET_STRICT_CHK:
	case NETLINK_BROADCAST_ERROR:
		return 0;
	default:
		return -ENOPROTOOPT;
	}
}

static void netlink_release(struct socket *sock)
{
	struct netlink_sock *nl = nl_sk(sock);
	struct netlink_sock **link;
	bool last;

	mutex_lock(&nl_lock);
	for (link = &nl_bound; *link; link = &(*link)->next_bound)
	{
		if (*link == nl)
		{
			*link = nl->next_bound;
			break;
		}
	}
	nl->dead = true;
	last = --nl->refs == 0;
	/* Senders waiting for room find no socket now. */
	if (!last)
		wake_up(&sock->wq);
	mutex_unlock(&nl_lock);
	if (last)
		nl_free(nl);
}

static const struct proto_ops netlink_ops = {
	.family = AF_NETLINK,
	.release = netlink_release,
	.bind = netlink_bind,
	.getname = netlink_getname,
	.sendmsg = netlink_sendmsg,
	.recvmsg = netlink_recvmsg,
	.poll = netlink_poll,
	.take_error = netlink_take_error,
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
	nl->refs = 1;
	sock_init(current_net(), &nl->sock, &netlink_ops, type, protocol);
	*res = &nl->sock;
	return 0;
}

const struct net_proto_family netlink_family_ops = {
	.family = AF_NETLINK,
	.create = netlink_create,
};
