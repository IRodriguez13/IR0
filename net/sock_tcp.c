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
#define TCP_WIRE_BOUNCE  16384U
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
 * in @rx; one over the wire is the connection @conn of net/tcp.rs.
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
	int conn; /* the net/tcp.rs connection, or -1 */
};

static const struct proto_ops tcp_sock_ops;

/*
 * Every stream socket and what is in them. Not held while a segment is sent,
 * which may wait for the address of the next hop.
 */
static DEFINE_MUTEX(tcp_sock_lock);
static struct tcp_sock *tcp_socks;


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
	t->conn = -1;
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

static void tcp_sock_destroy(struct tcp_sock *t)
{
	if (t->conn >= 0)
		tcp_conn_close(t->conn);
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
		tcp_conn_unlisten(t->local_port);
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
	if (err == 0)
	{
		t->backlog = (unsigned int)backlog > TCP_SOMAXCONN ?
			TCP_SOMAXCONN : (unsigned int)backlog;
		/* Connections over the wire wait in net/tcp.rs. */
		err = tcp_conn_listen(t->local_port, t->backlog);
	}
	if (err == 0)
		t->state = TCP_LISTEN;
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

/* Has the connect(2) of @t over the wire ended? tcp_sock_lock held. */
static void tcp_sock_progress_locked(struct tcp_sock *t)
{
	unsigned int m;

	if (t->state != TCP_SYN_SENT || t->conn < 0)
		return;
	m = tcp_conn_poll(t->conn);
	if (m & TCP_CONN_CONNECTING)
		return;
	if (m & TCP_CONN_ESTABLISHED)
		t->state = TCP_ESTABLISHED;
	else
	{
		t->error = tcp_conn_take_error(t->conn);
		if (!t->error)
			t->error = ECONNREFUSED;
		tcp_conn_close(t->conn);
		t->conn = -1;
		t->state = TCP_CLOSE;
	}
}

static void tcp_sock_progress(struct tcp_sock *t)
{
	mutex_lock(&tcp_sock_lock);
	tcp_sock_progress_locked(t);
	mutex_unlock(&tcp_sock_lock);
}

/* The connect(2) of the socket @arg has ended. */
static int tcp_wire_connected(void *arg, int *busy)
{
	struct tcp_sock *t = arg;
	int done;

	*busy = 1;	/* a card without an interrupt line is polled */
	net_stack_poll();
	mutex_lock(&tcp_sock_lock);
	tcp_sock_progress_locked(t);
	done = t->state != TCP_SYN_SENT;
	mutex_unlock(&tcp_sock_lock);
	return done;
}

static int tcp_sock_connect_wire(struct tcp_sock *t, uint32_t ip, uint16_t port,
				 int nonblock)
{
	uint64_t deadline = sock_deadline(t->sock.sndtimeo_ms);
	int err = 0;
	int id;

	mutex_lock(&tcp_sock_lock);
	if (t->state != TCP_CLOSE)
		err = t->state == TCP_SYN_SENT ? -EALREADY : -EISCONN;
	else if (!t->local_port && !(t->local_port = tcp_port_pick(t)))
		err = -EADDRNOTAVAIL;
	if (err == 0)
	{
		id = tcp_conn_connect(ip, port, t->local_port);
		if (id < 0)
			err = id;
		else
		{
			struct ip_config cfg;

			ip_get_config(&cfg);
			t->local_ip = cfg.addr;
			t->rem_ip = ip;
			t->rem_port = port;
			t->conn = id;
			t->error = 0;
			t->state = TCP_SYN_SENT;
		}
	}
	mutex_unlock(&tcp_sock_lock);
	if (err != 0)
		return err;
	poll_wake_check();
	if (nonblock)
		return -EINPROGRESS;
	err = sock_wait(tcp_wire_connected, t, deadline);
	mutex_lock(&tcp_sock_lock);
	if (err == 0 && t->state != TCP_ESTABLISHED)
	{
		err = t->error ? -t->error : -ECONNREFUSED;
		t->error = 0;
	}
	mutex_unlock(&tcp_sock_lock);
	return err;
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

	if (!child)
		return NULL;
	child->conn = tcp_conn_accept(lst->local_port, &child->rem_ip,
				      &child->rem_port, &child->local_ip);
	if (child->conn < 0)
	{
		kfree(child);
		return NULL;
	}
	child->local_port = lst->local_port;
	child->sock.reuseaddr = lst->sock.reuseaddr;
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
		if (t->conn >= 0 && (mask & SHUT_SEND))
			err = tcp_conn_shutdown(t->conn);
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
	    (t->conn < 0 && !t->peer))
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
	int conn;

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
	conn = t->conn;
	if (n == 0 && len && conn < 0)
	{
		n = stream_buf_write(&t->peer->rx, kbuf, len, NULL, NULL);
		if (n == 0)
			n = -EAGAIN;
	}
	mutex_unlock(&tcp_sock_lock);
	if (n == 0 && len && conn >= 0)
		n = tcp_conn_send(conn, kbuf, len);
	kfree(kbuf);
	if (n > 0)
	{
		iov_iter_advance(&msg->iter, (size_t)n);
		poll_wake_check();
	}
	return n;
}

/*
 * The bytes are looked at, copied to the caller and only then taken, so a
 * fault in user memory leaves them for the next read.
 */
static ssize_t tcp_wire_recvmsg(int conn, struct sock_msg *msg)
{
	int peek = msg->flags & MSG_PEEK;
	size_t done = 0;
	char *bounce;

	net_stack_poll();
	bounce = kmalloc(TCP_WIRE_BOUNCE);
	if (!bounce)
		return -ENOBUFS;
	while (iov_iter_count(&msg->iter))
	{
		size_t len = iov_iter_count(&msg->iter);
		ssize_t n;

		if (len > TCP_WIRE_BOUNCE)
			len = TCP_WIRE_BOUNCE;
		n = tcp_conn_recv(conn, bounce, len, 1);
		if (n <= 0)
		{
			if (!done)
				done = n;
			break;
		}
		if (copy_to_iter(bounce, (size_t)n, &msg->iter) != (size_t)n)
		{
			if (!done)
				done = -EFAULT;
			break;
		}
		done += (size_t)n;
		if (peek)
			break;
		tcp_conn_recv(conn, NULL, (size_t)n, 0);
	}
	kfree(bounce);
	return (ssize_t)done;
}

static ssize_t tcp_sock_recvmsg(struct socket *sock, struct sock_msg *msg)
{
	struct tcp_sock *t = tcp_sk(sock);
	struct scm_rights *none;
	int conn = -1;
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
	else if (t->conn >= 0)
	{
		n = 0;
		if (!(t->shutdown & SHUT_RCV))
			conn = t->conn;
	}
	else
	{
		n = stream_buf_read(&t->rx, &msg->iter, msg->flags & MSG_PEEK,
				    &none, NULL);
		if (n == 0 && t->rx.bytes == 0 && !(t->shutdown & SHUT_RCV))
			n = -EAGAIN;
	}
	mutex_unlock(&tcp_sock_lock);
	if (conn >= 0)
		n = tcp_wire_recvmsg(conn, msg);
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
			   tcp_conn_accept_pending(t->local_port);
	else if (t->state == TCP_CLOSE)
		mask |= POLLHUP | POLL_WRITABLE;
	else if (t->state == TCP_ESTABLISHED && t->conn >= 0)
	{
		unsigned int m = tcp_conn_poll(t->conn);

		readable = !!(m & TCP_CONN_READABLE);
		writable = !!(m & TCP_CONN_WRITABLE);
		if (m & TCP_CONN_PEER_FIN)
			shut |= SHUT_RCV;
		/* Reset or timed out: recv says why, then end of stream. */
		if (m & TCP_CONN_CLOSED)
		{
			shut = SHUT_BOTH;
			readable = 1;
		}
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
	if (!err && t->conn >= 0)
		err = tcp_conn_take_error(t->conn);
	mutex_unlock(&tcp_sock_lock);
	return err;
}

static int tcp_sock_readable(struct socket *sock)
{
	struct tcp_sock *t = tcp_sk(sock);
	int n;

	mutex_lock(&tcp_sock_lock);
	n = t->conn >= 0 ? tcp_conn_readable(t->conn) : (int)t->rx.bytes;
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
		if (t->conn >= 0 && t->state == TCP_ESTABLISHED)
			snap.st = tcp_conn_state(t->conn);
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
