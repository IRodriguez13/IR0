/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sock.h
 * Description: Private interface between the socket calls and the families
 */

/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <ir0/poll.h>
#include <ir0/socket.h>
#include <ir0/types.h>
#include <ir0/uio.h>
#include <ir0/wait.h>
#include <stddef.h>
#include <stdint.h>

struct file;
struct scm_rights;
struct socket;

/* Linux struct sockaddr_storage: the largest address a call copies in. */
union sock_kaddr
{
	struct sockaddr sa;
	struct sockaddr_in sin;
	struct sockaddr_un sun;
	uint8_t raw[128];
};

/* Linux struct msghdr: what sendmsg(2) and recvmsg(2) move. */
struct sock_msg
{
	union sock_kaddr name; /* destination, or where it came from */
	socklen_t namelen;     /* 0: no name */
	struct iov_iter iter;
	int flags;             /* MSG_*; MSG_DONTWAIT on a nonblocking file */
	int out_flags;         /* recvmsg: MSG_TRUNC */
	/*
	 * The descriptors that go with the data. sendmsg() takes them, and
	 * clears this, once the data they go with is queued.
	 */
	struct scm_rights *rights;
	/*
	 * Who sent the data (Linux scm_cookie creds): the sender's own, or
	 * the SCM_CREDENTIALS it gave; a receive fills it when it can.
	 */
	struct ucred cred;
	int has_cred;
	/* Receive time of a datagram, CLOCK_REALTIME ns; has_stamp says it is set. */
	uint64_t stamp_ns;
	int has_stamp;
	/* recvmsg(2): the caller's header, whose control buffer put_cmsg() fills. */
	struct msghdr *ctl;
	/*
	 * sendmsg(2): a kernel copy of the control messages, whose lengths
	 * scm_rights_get() checked, for the protocol to read those of its
	 * level (Linux msg_control); NULL without any.
	 */
	const void *control;
	size_t controllen;
};

/*
 * Linux struct proto_ops: what a family does. The addresses are in kernel
 * memory and at least two bytes long. -EAGAIN says that the call would wait:
 * net/socket_sys.c then waits for POLLIN or POLLOUT and calls again. Only
 * connect(), and a send whose receiver is not this socket's peer, wait in
 * here, since no event of this socket tells the end. A NULL function is
 * -EOPNOTSUPP.
 */
struct proto_ops
{
	int family;
	void (*release)(struct socket *sock);
	int (*bind)(struct socket *sock, const union sock_kaddr *addr,
		    socklen_t len);
	int (*connect)(struct socket *sock, const union sock_kaddr *addr,
		       socklen_t len, int nonblock);
	int (*listen)(struct socket *sock, int backlog);
	int (*accept)(struct socket *sock, struct socket **newsock);
	int (*socketpair)(struct socket *a, struct socket *b);
	/* The length of this end's name, or of the peer's, in *@addr. */
	int (*getname)(struct socket *sock, union sock_kaddr *addr, int peer);
	int (*shutdown)(struct socket *sock, int how);
	/*
	 * A stream moves what it can, a datagram all or nothing. What was
	 * moved is off @msg->iter, and nothing is after an error.
	 */
	ssize_t (*sendmsg)(struct socket *sock, struct sock_msg *msg);
	ssize_t (*recvmsg)(struct socket *sock, struct sock_msg *msg);
	unsigned int (*poll)(struct socket *sock);
	/* Take the pending error: 0 or a positive errno. */
	int (*take_error)(struct socket *sock);
	/* The bytes a read would get. */
	int (*readable)(struct socket *sock);
	/* Options of the family. @val is in kernel memory, *@len its size. */
	int (*setsockopt)(struct socket *sock, int level, int name,
			  const void *val, socklen_t len);
	int (*getsockopt)(struct socket *sock, int level, int name, void *val,
			  socklen_t *len);
	/* SO_KEEPALIVE went on or off (Linux sk_prot->keepalive); NULL: only kept. */
	void (*keepalive)(struct socket *sock, int on);
	/* The family's own ioctls; NULL: FIONREAD and the netdevice(7) ones. */
	int64_t (*ioctl)(struct socket *sock, uint32_t request, void *arg);
};

/* Linux struct net_proto_family: socket(2) of one address family. */
struct net_proto_family
{
	int family;
	int (*create)(int type, int protocol, struct socket **res);
};

/* The first member of the socket of every family. */
struct socket
{
	const struct proto_ops *ops;
	struct net *net;	/* the namespace it was made in, held */
	int type;     /* SOCK_* */
	int protocol;
	int reuseaddr;
	int listening;        /* SO_ACCEPTCONN: listen(2) succeeded */
	int passcred;         /* SO_PASSCRED: receives bring SCM_CREDENTIALS */
	int rcvstamp;         /* SO_TIMESTAMP*: receives bring a timestamp */
	int rcvstampns;       /* SO_TIMESTAMPNS*: timespec, else timeval */
	int tstamp_new;       /* the option was a *_NEW name */
	/*
	 * SO_KEEPALIVE, SO_OOBINLINE and SO_LINGER as getsockopt(2) reports
	 * them (Linux SOCK_KEEPOPEN, SOCK_URGINLINE, SOCK_LINGER). IR0's TCP
	 * reads urgent data inline; close() does not linger.
	 */
	int keepalive;
	int oobinline;
	int linger_on;
	int linger_secs;
	ino_t ino;            /* its inode number in Linux sockfs */
	uint32_t uid;         /* its creator's euid and egid (Linux fsuid) */
	uint32_t gid;
	/* SO_SNDBUF / SO_RCVBUF as getsockopt(2) reports them; 0: the default.
	 * IR0's queues are not sized by them. */
	int sndbuf;
	int rcvbuf;
	uint64_t rcvtimeo_ms; /* 0: no limit */
	uint64_t sndtimeo_ms;
	/* Its file, without a reference (it holds the socket); none yet for a
	 * connection its listener did not accept. */
	struct file *file;
	/* Who polls or blocks on it (Linux socket_wq); its family wakes it. */
	wait_queue_head_t wq;
};

/* The families socket(2) knows; a new family is a new entry in socket_sys.c. */
extern const struct net_proto_family unix_family_ops;
extern const struct net_proto_family inet_family_ops;
extern const struct net_proto_family inet6_family_ops;
extern const struct net_proto_family hci_family_ops;
extern const struct net_proto_family netlink_family_ops;
extern const struct net_proto_family packet_family_ops;

/*
 * Wait until @ready, @deadline (of sock_deadline()) or a signal: 0, -EAGAIN,
 * or -EINTR, or -ERESTARTSYS when the wait had no limit. A wake of @sock's
 * queue makes @ready look again; with no @sock, @ready names the queues it
 * sleeps on through poll_wait(). The caller keeps @sock for the call.
 */
int sock_wait(struct socket *sock, poll_ready_t ready, void *arg,
	      uint64_t deadline);

/*
 * A family's new socket (Linux sock_init_data()): its ops, type and queue,
 * and a reference to its namespace, which sock_fini() drops as the family
 * frees it.
 */
void sock_init(struct net *net, struct socket *sock, const struct proto_ops *ops, int type,
	       int protocol);
void sock_fini(struct socket *sock);
/* Uptime in ms @timeo_ms from now; 0, for 0, is never. */
uint64_t sock_deadline(uint64_t timeo_ms);
/*
 * Linux put_cmsg(): a control message of @len bytes at @data in the control
 * buffer of a receive, which moves past it. One that does not fit is cut
 * and sets MSG_CTRUNC; without a buffer it is nothing. 0, or -EFAULT.
 */
int put_cmsg(struct sock_msg *msg, int level, int type, size_t len,
	     const void *data);

/*
 * Classic BPF socket filters (Linux sk_filter, net/filter.rs) for a family
 * of C that runs one on what it delivers: the handle (> 0) of the checked
 * program of struct sock_fprog @val (SO_ATTACH_FILTER), or -errno.
 */
int sk_filter_attach(const void *val, size_t len);
/* How many of the @len bytes at @data the socket of @filter keeps; 0: none. */
size_t sk_filter_run(int filter, const uint8_t *data, size_t len);
void sk_filter_release(int filter);

/* Largest option value a family takes or gives. */
#define SOCK_OPTVAL_MAX 64
