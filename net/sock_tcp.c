/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sock_tcp.c
 * Description: AF_INET stream sockets, over the wire and over loopback
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "sock_inet.h"
#include "stream_buf.h"
#include "tcp.h"
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/net.h>
#include <ir0/netdevice.h>
#include <ir0/poll.h>
#include <ir0/sock_proc.h>
#include <stdint.h>
#include <string.h>

#define SHUT_RCV  1
#define SHUT_SEND 2
#define SHUT_BOTH (SHUT_RCV | SHUT_SEND)

#define TCP_STREAM_STEP  32768U
#define TCP_WIRE_BOUNCE  512U
#define TCP_SOMAXCONN    4096

/* Linux TCP_* (include/net/tcp_states.h), as /proc/net/tcp shows them. */
enum tcp_sock_state
{
	TCP_ESTABLISHED = 1,
	TCP_SYN_SENT = 2,
	TCP_CLOSE = 7,
	TCP_CLOSE_WAIT = 8,
	TCP_LISTEN = 10,
};

/*
 * A connection within this host has the other socket in @peer and its bytes
 * in @rx; one over the wire is in net/tcp.c, which knows it by the addresses.
 * Those do not change once the socket is connected.
 */
struct tcp_sock
{
	struct socket sock; /* first: every family starts with it */
	struct tcp_sock *next;
	struct inet_opt ip;
	enum tcp_sock_state state;
	uint32_t local_ip;
	uint16_t local_port; /* 0: not bound */
	uint32_t rem_ip;
	uint16_t rem_port;
	int shutdown;
	int error;
	struct tcp_sock *peer;
	struct stream_buf rx;
	struct tcp_sock *accept_head;
	struct tcp_sock *accept_tail;
	struct tcp_sock *accept_next;
	unsigned int accept_count;
	unsigned int backlog;
	int wire;
	uint32_t wire_seq; /* the transmit lock of net/tcp.c */
	uint32_t wire_ack; /* the first one; later net/tcp.c has it */
};

static const struct proto_ops tcp_sock_ops;

/*
 * Every stream socket and what is in them. Not held while a segment is sent,
 * which may wait for the address of the next hop.
 */
static DEFINE_MUTEX(tcp_sock_lock);
static struct tcp_sock *tcp_socks;

/* One task at a time takes a connect(2) without blocking further. */
static DEFINE_MUTEX(tcp_progress_lock);

static struct tcp_sock *tcp_sk(struct socket *sock)
{
	return (struct tcp_sock *)sock;
}

static struct tcp_sock *tcp_sock_alloc(void)
{
	struct tcp_sock *t = kmalloc(sizeof(*t));

	if (!t)
		return NULL;
	memset(t, 0, sizeof(*t));
	t->sock.ops = &tcp_sock_ops;
	t->sock.type = SOCK_STREAM;
	t->sock.protocol = IPPROTO_TCP;
	t->state = TCP_CLOSE;
	return t;
}

static void tcp_list_add(struct tcp_sock *t)
{
	t->next = tcp_socks;
	tcp_socks = t;
}

static void tcp_list_del(struct tcp_sock *t)
{
	struct tcp_sock **link;

	for (link = &tcp_socks; *link; link = &(*link)->next)
	{
		if (*link == t)
		{
			*link = t->next;
			return;
		}
	}
}

int tcp_sock_create(struct socket **res)
{
	struct tcp_sock *t = tcp_sock_alloc();

	if (!t)
		return -ENOMEM;
	mutex_lock(&tcp_sock_lock);
	tcp_list_add(t);
	mutex_unlock(&tcp_sock_lock);
	*res = &t->sock;
	return 0;
}

static void tcp_orphan_peer(struct tcp_sock *t, int reset)
{
	struct tcp_sock *peer = t->peer;

	if (!peer)
		return;
	t->peer = NULL;
	peer->peer = NULL;
	peer->shutdown = SHUT_BOTH;
	if (reset)
		peer->error = ECONNRESET;
}

/* What to acknowledge of the wire connection @t. */
static uint32_t tcp_sock_ack(const struct tcp_sock *t)
{
	uint32_t ack = tcp_wire_peer_ack(t->rem_ip, t->rem_port, t->local_port);

	return ack ? ack : t->wire_ack;
}

static void tcp_sock_destroy(struct tcp_sock *t)
{
	if (t->wire)
		tcp_wire_close(t->rem_ip, t->rem_port, t->local_port,
			       t->wire_seq, tcp_sock_ack(t));
	stream_buf_purge(&t->rx);
	kfree(t);
}

static void tcp_sock_release(struct socket *sock)
{
	struct tcp_sock *t = tcp_sk(sock);
	struct tcp_sock *o;

	mutex_lock(&tcp_sock_lock);
	tcp_list_del(t);
	tcp_orphan_peer(t, t->rx.bytes != 0);
	for (o = t->accept_head; o; o = o->accept_next)
	{
		tcp_list_del(o);
		tcp_orphan_peer(o, 1);
	}
	mutex_unlock(&tcp_sock_lock);
	if (t->state == TCP_LISTEN)
		tcp_wire_listen_unregister(t->local_port);
	o = t->accept_head;
	while (o)
	{
		struct tcp_sock *next = o->accept_next;

		tcp_sock_destroy(o);
		o = next;
	}
	tcp_sock_destroy(t);
	poll_wake_check();
}

/*
 * May @t have @port? Linux inet_csk_bind_conflict(): two sockets share one
 * when both set SO_REUSEADDR and the other does not listen.
 */
static int tcp_port_conflict(const struct tcp_sock *t, uint16_t port)
{
	const struct tcp_sock *o;

	for (o = tcp_socks; o; o = o->next)
	{
		if (o != t && o->local_port == port &&
		    !(t->sock.reuseaddr && o->sock.reuseaddr &&
		      o->state != TCP_LISTEN))
			return 1;
	}
	return 0;
}

/* A port nobody has, or 0. tcp_sock_lock held. */
static uint16_t tcp_port_pick(const struct tcp_sock *t)
{
	int tries;

	for (tries = INET_EPHEMERAL_FIRST; tries <= INET_EPHEMERAL_LAST; tries++)
	{
		uint16_t port = tcp_pick_ephemeral();

		if (!tcp_port_conflict(t, port))
			return port;
	}
	return 0;
}

static int tcp_sock_bind(struct socket *sock, const union sock_kaddr *addr,
			 socklen_t len)
{
	struct tcp_sock *t = tcp_sk(sock);
	uint16_t port;
	int err = inet_bind_check(addr, len);

	if (err != 0)
		return err;
	port = ntohs(addr->sin.sin_port);
	mutex_lock(&tcp_sock_lock);
	if (t->state != TCP_CLOSE || t->local_port)
		err = -EINVAL;
	else if (port && tcp_port_conflict(t, port))
		err = -EADDRINUSE;
	else
	{
		if (!port)
			port = tcp_port_pick(t);
		if (!port)
			err = -EADDRINUSE;
		t->local_port = port;
		t->local_ip = addr->sin.sin_addr;
	}
	mutex_unlock(&tcp_sock_lock);
	return err;
}

static int tcp_sock_listen(struct socket *sock, int backlog)
{
	struct tcp_sock *t = tcp_sk(sock);
	int err = 0;

	mutex_lock(&tcp_sock_lock);
	if (t->state != TCP_CLOSE && t->state != TCP_LISTEN)
		err = -EINVAL;
	/* Linux inet_csk_listen_start(): without a name, any port. */
	if (err == 0 && !t->local_port)
		t->local_port = tcp_port_pick(t);
	if (err == 0 && t->state == TCP_CLOSE)
		err = tcp_wire_listen_register(t->local_port);
	if (err == 0)
	{
		t->backlog = (unsigned int)backlog > TCP_SOMAXCONN ?
			TCP_SOMAXCONN : (unsigned int)backlog;
		t->state = TCP_LISTEN;
	}
	mutex_unlock(&tcp_sock_lock);
	return err;
}

static struct tcp_sock *tcp_find_listener(uint16_t port)
{
	struct tcp_sock *t;

	for (t = tcp_socks; t; t = t->next)
	{
		if (t->state == TCP_LISTEN && t->local_port == port)
			return t;
	}
	return NULL;
}

static int tcp_backlog_full(const struct tcp_sock *lst)
{
	return lst->accept_count > lst->backlog;
}

/* The listener on the port @arg has room, or is none any more. */
static int tcp_connect_ready(void *arg, int *busy)
{
	const uint16_t *port = arg;
	struct tcp_sock *lst;
	int ready;

	(void)busy;
	mutex_lock(&tcp_sock_lock);
	lst = tcp_find_listener(*port);
	ready = !lst || !tcp_backlog_full(lst);
	mutex_unlock(&tcp_sock_lock);
	return ready;
}

/* Join @t and @child, in the queue of the listener. tcp_sock_lock held. */
static int tcp_connect_local(struct tcp_sock *t, struct tcp_sock *child,
			     uint32_t ip, uint16_t port)
{
	struct tcp_sock *lst;

	if (t->state != TCP_CLOSE)
		return -EISCONN;
	lst = tcp_find_listener(port);
	if (!lst)
		return -ECONNREFUSED;
	if (tcp_backlog_full(lst))
		return -EAGAIN;
	if (!t->local_port)
		t->local_port = tcp_port_pick(t);
	if (!t->local_port)
		return -EADDRNOTAVAIL;
	t->local_ip = t->local_ip ? t->local_ip : ip;
	t->rem_ip = ip;
	t->rem_port = port;
	t->state = TCP_ESTABLISHED;
	t->peer = child;
	child->local_ip = ip;
	child->local_port = port;
	child->sock.reuseaddr = lst->sock.reuseaddr;
	child->rem_ip = t->local_ip;
	child->rem_port = t->local_port;
	child->state = TCP_ESTABLISHED;
	child->peer = t;
	if (lst->accept_tail)
		lst->accept_tail->accept_next = child;
	else
		lst->accept_head = child;
	lst->accept_tail = child;
	lst->accept_count++;
	tcp_list_add(child);
	return 0;
}

static int tcp_sock_connect_local(struct tcp_sock *t, uint32_t ip, uint16_t port,
				  int nonblock)
{
	uint64_t deadline = sock_deadline(t->sock.sndtimeo_ms);
	struct tcp_sock *child = tcp_sock_alloc();
	int err;

	if (!child)
		return -ENOMEM;
	if (ip == 0)
		ip = htonl(0x7F000001U);
	for (;;)
	{
		mutex_lock(&tcp_sock_lock);
		err = tcp_connect_local(t, child, ip, port);
		mutex_unlock(&tcp_sock_lock);
		if (err != -EAGAIN)
			break;
		/* Linux drops the SYN; there is no one to send it again here. */
		err = nonblock ? -ECONNREFUSED :
			sock_wait(tcp_connect_ready, &port, deadline);
		if (err != 0)
			break;
	}
	if (err != 0)
		kfree(child);
	else
		poll_wake_check();
	return err;
}

/* Find out whether the connect(2) that did not wait has ended. */
static void tcp_sock_progress(struct tcp_sock *t)
{
	uint32_t seq;
	uint32_t ack;
	int pending;
	int err;

	mutex_lock(&tcp_progress_lock);
	mutex_lock(&tcp_sock_lock);
	pending = t->state == TCP_SYN_SENT && t->wire;
	mutex_unlock(&tcp_sock_lock);
	err = pending ? tcp_wire_connect_poll(t->rem_ip, t->rem_port,
					      t->local_port, &seq, &ack) :
			-EAGAIN;
	if (err != -EAGAIN)
	{
		mutex_lock(&tcp_sock_lock);
		if (err == 0)
		{
			t->wire_seq = seq;
			t->wire_ack = ack;
			t->state = TCP_ESTABLISHED;
		}
		else
		{
			t->error = -err;
			t->wire = 0;
			t->state = TCP_CLOSE;
		}
		mutex_unlock(&tcp_sock_lock);
		poll_wake_check();
	}
	mutex_unlock(&tcp_progress_lock);
}

static int tcp_sock_connect_wire(struct tcp_sock *t, uint32_t ip, uint16_t port,
				 int nonblock)
{
	uint16_t lport = 0;
	uint32_t seq = 0;
	uint32_t ack = 0;
	int err = 0;

	/* TCP_SYN_SENT without wire: another call is at it (EALREADY). */
	mutex_lock(&tcp_sock_lock);
	if (t->state != TCP_CLOSE)
		err = t->state == TCP_SYN_SENT ? -EALREADY : -EISCONN;
	else
	{
		t->state = TCP_SYN_SENT;
		t->error = 0;
	}
	mutex_unlock(&tcp_sock_lock);
	if (err != 0)
		return err;

	if (nonblock)
		err = tcp_wire_connect_start(ip, port, &lport);
	else
		err = tcp_wire_connect(ip, port, &lport, &seq, &ack);

	mutex_lock(&tcp_sock_lock);
	if (err != 0)
		t->state = TCP_CLOSE;
	else
	{
		struct ip_config cfg;

		ip_get_config(&cfg);
		t->local_ip = cfg.addr;
		t->local_port = lport;
		t->rem_ip = ip;
		t->rem_port = port;
		t->wire_seq = seq;
		t->wire_ack = ack;
		t->wire = 1;
		if (!nonblock)
			t->state = TCP_ESTABLISHED;
	}
	mutex_unlock(&tcp_sock_lock);
	poll_wake_check();
	return err == 0 && nonblock ? -EINPROGRESS : err;
}

static int tcp_sock_connect(struct socket *sock, const union sock_kaddr *addr,
			    socklen_t len, int nonblock)
{
	struct tcp_sock *t = tcp_sk(sock);
	uint32_t ip = addr->sin.sin_addr;
	uint16_t port = ntohs(addr->sin.sin_port);
	enum tcp_sock_state state;
	int err = inet_addr_check(addr, len);

	if (err != 0)
		return err;
	tcp_sock_progress(t);
	mutex_lock(&tcp_sock_lock);
	state = t->state;
	err = t->error;
	t->error = 0;
	mutex_unlock(&tcp_sock_lock);
	if (err)
		return -err;
	if (state == TCP_SYN_SENT)
		return -EALREADY;
	if (state != TCP_CLOSE)
		return -EISCONN;
	if (inet_addr_local(ip))
		return tcp_sock_connect_local(t, ip, port, nonblock);
	return tcp_sock_connect_wire(t, ip, port, nonblock);
}

/* A connection that came over the wire for the port of @lst. */
static struct tcp_sock *tcp_accept_wire(const struct tcp_sock *lst)
{
	struct tcp_sock *child = tcp_sock_alloc();
	struct ip_config cfg;

	if (!child)
		return NULL;
	if (tcp_wire_accept_take(lst->local_port, &child->rem_ip,
				 &child->rem_port, &child->local_port,
				 &child->wire_seq, &child->wire_ack) != 0)
	{
		kfree(child);
		return NULL;
	}
	ip_get_config(&cfg);
	child->local_ip = cfg.addr;
	child->wire = 1;
	child->state = TCP_ESTABLISHED;
	return child;
}

static int tcp_sock_accept(struct socket *sock, struct socket **newsock)
{
	struct tcp_sock *t = tcp_sk(sock);
	struct tcp_sock *child;
	int err = 0;

	net_stack_poll();
	mutex_lock(&tcp_sock_lock);
	child = t->accept_head;
	if (t->state != TCP_LISTEN)
		err = -EINVAL;
	else if (child)
	{
		t->accept_head = child->accept_next;
		if (!t->accept_head)
			t->accept_tail = NULL;
		child->accept_next = NULL;
		t->accept_count--;
	}
	else
	{
		child = tcp_accept_wire(t);
		if (child)
			tcp_list_add(child);
		else
			err = -EAGAIN;
	}
	mutex_unlock(&tcp_sock_lock);
	if (err != 0)
		return err;
	*newsock = &child->sock;
	poll_wake_check();
	return 0;
}

static int tcp_sock_getname(struct socket *sock, union sock_kaddr *addr, int peer)
{
	struct tcp_sock *t = tcp_sk(sock);
	int len = -ENOTCONN;

	mutex_lock(&tcp_sock_lock);
	if (!peer)
		len = inet_name_fill(addr, t->local_ip, t->local_port);
	else if (t->state == TCP_ESTABLISHED && t->shutdown != SHUT_BOTH)
		len = inet_name_fill(addr, t->rem_ip, t->rem_port);
	mutex_unlock(&tcp_sock_lock);
	return len;
}

static int tcp_sock_shutdown(struct socket *sock, int how)
{
	struct tcp_sock *t = tcp_sk(sock);
	int mask = how + 1; /* SHUT_RD, SHUT_WR, SHUT_RDWR */
	int err = 0;

	mutex_lock(&tcp_sock_lock);
	if (t->state != TCP_ESTABLISHED)
		err = -ENOTCONN;
	else
	{
		t->shutdown |= mask;
		if (t->peer && (mask & SHUT_SEND))
			t->peer->shutdown |= SHUT_RCV;
	}
	mutex_unlock(&tcp_sock_lock);
	poll_wake_check();
	return err;
}

/* Why @t cannot send, or 0. tcp_sock_lock held. */
static int tcp_send_check(struct tcp_sock *t)
{
	int err;

	if (t->error)
	{
		err = -t->error;
		t->error = 0;
		return err;
	}
	if (t->state == TCP_SYN_SENT)
		return -EAGAIN;
	if (t->state != TCP_ESTABLISHED || (t->shutdown & SHUT_SEND) ||
	    (!t->wire && !t->peer))
		return -EPIPE;
	return 0;
}

static ssize_t tcp_sock_sendmsg(struct socket *sock, struct sock_msg *msg)
{
	struct tcp_sock *t = tcp_sk(sock);
	struct iov_iter next = msg->iter;
	size_t len = iov_iter_count(&next);
	char *kbuf;
	ssize_t n;
	int wire;

	tcp_sock_progress(t);
	if (len > TCP_STREAM_STEP)
		len = TCP_STREAM_STEP;
	kbuf = kmalloc(len ? len : 1);
	if (!kbuf)
		return -ENOBUFS;
	if (copy_from_iter(kbuf, len, &next) != len)
	{
		kfree(kbuf);
		return -EFAULT;
	}
	mutex_lock(&tcp_sock_lock);
	n = tcp_send_check(t);
	wire = t->wire;
	if (n == 0 && len && !wire)
	{
		n = stream_buf_write(&t->peer->rx, kbuf, len, NULL, NULL);
		if (n == 0)
			n = -EAGAIN;
	}
	mutex_unlock(&tcp_sock_lock);
	if (n == 0 && len && wire)
		n = tcp_wire_send(t->rem_ip, t->rem_port, t->local_port,
				  &t->wire_seq, tcp_sock_ack(t), kbuf, len);
	kfree(kbuf);
	if (n > 0)
	{
		iov_iter_advance(&msg->iter, (size_t)n);
		poll_wake_check();
	}
	return n;
}

/*
 * net/tcp.c takes the bytes as it copies them and cannot leave them: they go
 * through a buffer here, and a fault in user memory loses the last part.
 */
static ssize_t tcp_wire_recvmsg(struct tcp_sock *t, struct sock_msg *msg)
{
	char bounce[TCP_WIRE_BOUNCE];
	size_t done = 0;

	net_stack_poll();
	while (iov_iter_count(&msg->iter))
	{
		size_t len = iov_iter_count(&msg->iter);
		int n;

		if (len > sizeof(bounce))
			len = sizeof(bounce);
		n = tcp_wire_recv(t->rem_ip, t->rem_port, t->local_port, bounce,
				  len);
		if (n <= 0)
			return done ? (ssize_t)done : n;
		if (copy_to_iter(bounce, (size_t)n, &msg->iter) != (size_t)n)
			return done ? (ssize_t)done : -EFAULT;
		done += (size_t)n;
	}
	return (ssize_t)done;
}

static ssize_t tcp_sock_recvmsg(struct socket *sock, struct sock_msg *msg)
{
	struct tcp_sock *t = tcp_sk(sock);
	struct scm_rights *none;
	int wire = 0;
	ssize_t n;

	tcp_sock_progress(t);
	mutex_lock(&tcp_sock_lock);
	if (t->error)
	{
		n = -t->error;
		t->error = 0;
	}
	else if (t->state == TCP_SYN_SENT)
		n = -EAGAIN;
	else if (t->state != TCP_ESTABLISHED)
		n = -ENOTCONN;
	else if (t->wire)
	{
		n = 0;
		wire = !(t->shutdown & SHUT_RCV);
	}
	else
	{
		n = stream_buf_read(&t->rx, &msg->iter, msg->flags & MSG_PEEK,
				    &none, NULL);
		if (n == 0 && t->rx.bytes == 0 && !(t->shutdown & SHUT_RCV))
			n = -EAGAIN;
	}
	mutex_unlock(&tcp_sock_lock);
	if (wire)
		n = tcp_wire_recvmsg(t, msg);
	if (n > 0 && !(msg->flags & MSG_PEEK))
		poll_wake_check();
	return n;
}

/* Linux tcp_poll(). */
static unsigned int tcp_sock_poll(struct socket *sock)
{
	struct tcp_sock *t = tcp_sk(sock);
	/* A card without an interrupt line delivers only when it is polled. */
	unsigned int mask = POLL_BUSY_LOOP;
	int readable = 0;
	int writable = 0;
	int shut;

	net_stack_poll();
	tcp_sock_progress(t);
	mutex_lock(&tcp_sock_lock);
	shut = t->shutdown;
	if (t->state == TCP_LISTEN)
		readable = t->accept_head ||
			   tcp_wire_accept_ready(t->local_port);
	else if (t->state == TCP_CLOSE)
		mask |= POLLHUP | POLL_WRITABLE;
	else if (t->state == TCP_ESTABLISHED && t->wire)
	{
		readable = tcp_wire_poll_readable(t->rem_ip, t->rem_port,
						  t->local_port);
		writable = tcp_wire_poll_writable(t->rem_ip, t->rem_port,
						  t->local_port);
		if (tcp_wire_peer_fin(t->rem_ip, t->rem_port, t->local_port))
			shut |= SHUT_RCV;
	}
	else if (t->state == TCP_ESTABLISHED)
	{
		readable = t->rx.bytes != 0;
		writable = !t->peer || stream_buf_writable(&t->peer->rx);
	}
	if (t->error)
		mask |= POLLERR | POLL_READABLE | POLL_WRITABLE;
	if (shut == SHUT_BOTH)
		mask |= POLLHUP;
	if (shut & SHUT_RCV)
		mask |= POLLRDHUP | POLL_READABLE;
	if (shut & SHUT_SEND)
		writable = 1;
	mutex_unlock(&tcp_sock_lock);
	return mask | (readable ? POLL_READABLE : 0) |
	       (writable ? POLL_WRITABLE : 0);
}

static int tcp_sock_take_error(struct socket *sock)
{
	struct tcp_sock *t = tcp_sk(sock);
	int err;

	tcp_sock_progress(t);
	mutex_lock(&tcp_sock_lock);
	err = t->error;
	t->error = 0;
	mutex_unlock(&tcp_sock_lock);
	return err;
}

static int tcp_sock_readable(struct socket *sock)
{
	struct tcp_sock *t = tcp_sk(sock);
	int n;

	mutex_lock(&tcp_sock_lock);
	n = t->wire ? tcp_wire_readable_bytes(t->rem_ip, t->rem_port,
					      t->local_port) :
		      (int)t->rx.bytes;
	mutex_unlock(&tcp_sock_lock);
	return n;
}

int sock_tcp_walk(int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx)
{
	struct sock_inet_snap snap;
	const struct tcp_sock *t;
	int err = 0;

	mutex_lock(&tcp_sock_lock);
	for (t = tcp_socks; t && !err; t = t->next)
	{
		/* Linux shows the sockets with a port. */
		if (!t->local_port)
			continue;
		memset(&snap, 0, sizeof(snap));
		snap.local_ip = t->local_ip;
		snap.local_port = t->local_port;
		snap.rem_ip = t->rem_ip;
		snap.rem_port = t->rem_port;
		snap.st = (uint8_t)t->state;
		if (t->wire && t->state == TCP_ESTABLISHED &&
		    tcp_wire_peer_fin(t->rem_ip, t->rem_port, t->local_port))
			snap.st = TCP_CLOSE_WAIT;
		snap.inode = (unsigned long)(uintptr_t)t;
		err = cb(&snap, ctx);
	}
	mutex_unlock(&tcp_sock_lock);
	return err;
}

static int tcp_sock_setsockopt(struct socket *sock, int level, int name,
			      const void *val, socklen_t len)
{
	return inet_setsockopt(&tcp_sk(sock)->ip, level, name, val, len);
}

static int tcp_sock_getsockopt(struct socket *sock, int level, int name,
			      void *val, socklen_t *len)
{
	return inet_getsockopt(&tcp_sk(sock)->ip, level, name, val, len);
}

static const struct proto_ops tcp_sock_ops = {
	.family = AF_INET,
	.release = tcp_sock_release,
	.bind = tcp_sock_bind,
	.connect = tcp_sock_connect,
	.listen = tcp_sock_listen,
	.accept = tcp_sock_accept,
	.getname = tcp_sock_getname,
	.shutdown = tcp_sock_shutdown,
	.sendmsg = tcp_sock_sendmsg,
	.recvmsg = tcp_sock_recvmsg,
	.poll = tcp_sock_poll,
	.take_error = tcp_sock_take_error,
	.readable = tcp_sock_readable,
	.setsockopt = tcp_sock_setsockopt,
	.getsockopt = tcp_sock_getsockopt,
};
