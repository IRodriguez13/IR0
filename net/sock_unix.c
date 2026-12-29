/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sock_unix.c
 * Description: AF_UNIX stream and datagram sockets
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "scm.h"
#include "sock.h"
#include "stream_buf.h"
#include <ir0/cred.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <ir0/net_namespace.h>
#include <ir0/mutex.h>
#include <ir0/path_user.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/sock_proc.h>
#include <ir0/stat.h>
#include <ir0/timekeeping.h>
#include <ir0/user_namespace.h>
#include <ir0/vfs.h>
#include <string.h>

/*
 * A datagram may not exceed the default send buffer less its overhead
 * (EMSGSIZE), and a receiver holds at most UNIX_DGRAM_QLEN of them, and
 * UNIX_DGRAM_BYTES, before its senders wait (EAGAIN).
 */
#define UNIX_DGRAM_MAX   (212992U - 32U)
#define UNIX_DGRAM_QLEN  64U
#define UNIX_DGRAM_BYTES (1024U * 1024U)
/* What a stream sends in one step; a fault inside of it sends none of it. */
#define UNIX_STREAM_STEP 32768U
/* Linux net.core.somaxconn. */
#define UNIX_SOMAXCONN   4096

/* Linux RCV_SHUTDOWN, SEND_SHUTDOWN. */
#define SHUT_RCV  1
#define SHUT_SEND 2
#define SHUT_BOTH (SHUT_RCV | SHUT_SEND)

#define UNIX_PATH_OFFSET offsetof(struct sockaddr_un, sun_path)
#define UNIX_PATH_LEN    sizeof(((struct sockaddr_un *)0)->sun_path)

enum unix_state
{
	UNIX_CLOSE = 0,
	UNIX_LISTEN,
	UNIX_CONNECTED,
};

/*
 * The name of a socket. An abstract one is its bytes. One in the file system
 * is the socket inode, as in Linux unix_find_bsd(): @path is only how it was
 * given, and @inode a reference.
 */
struct unix_name
{
	char path[UNIX_PATH_LEN];
	size_t path_len; /* with the NUL of a path; 0: no name */
	int is_abstract;
	struct inode *inode;
};

struct unix_dgram
{
	struct unix_dgram *next;
	struct unix_name from; /* without a reference to the inode */
	struct scm_rights *rights;
	struct ucred cred;     /* the sender's */
	uint64_t stamp_ns;     /* CLOCK_REALTIME when it was queued */
	size_t len;
	char data[];
};

struct unix_sock
{
	struct socket sock; /* first: every family starts with it */
	struct unix_sock *next;
	enum unix_state state;
	struct unix_name name;
	int bound; /* @name finds it; an accepted one only shows it */
	struct unix_sock *peer;
	int peer_gone; /* the datagram peer closed: the next send says so */
	int shutdown;
	int error;
	struct ucred cred; /* of the listener, when it called listen(2) */
	struct ucred peer_cred;
	struct stream_buf rx;
	struct unix_dgram *dg_head;
	struct unix_dgram *dg_tail;
	unsigned int dg_count;
	size_t dg_bytes;
	/* A listener's connections that were not accepted, in order. */
	struct unix_sock *accept_head;
	struct unix_sock *accept_tail;
	struct unix_sock *accept_next; /* in the queue of a listener */
	unsigned int accept_count;
	unsigned int backlog;
	/* References to its file queued in sockets (Linux unix_inflight()). */
	unsigned long inflight;
	/* unix_gc() scratch. */
	int gc_state;
	unsigned long gc_refs;
	struct unix_sock *gc_next;
};

/* What unix_gc() found a socket to be. */
enum unix_gc_state
{
	UNIX_GC_NONE,
	UNIX_GC_CANDIDATE, /* every reference to it in flight */
	UNIX_GC_ALIVE,     /* reached from outside the candidates */
};

/* Whom a connect or a datagram waits for. */
struct unix_wait
{
	struct unix_sock *u;
	const struct unix_name *name; /* NULL: the peer of @u */
};

static const struct proto_ops unix_stream_ops;
static const struct proto_ops unix_dgram_ops;
static const struct proto_ops unix_seqpacket_ops;

/* The types of AF_UNIX sockets: one line each. */
static const struct
{
	int type;
	const struct proto_ops *ops;
} unix_types[] = {
	{ SOCK_STREAM, &unix_stream_ops },
	{ SOCK_DGRAM, &unix_dgram_ops },
	{ SOCK_SEQPACKET, &unix_seqpacket_ops },
};

/*
 * Every AF_UNIX socket, and all that is in them. The name of a socket, its
 * peer and its queues change under this mutex, which is held while bytes are
 * copied to user space and never while a file is dropped: that may be another
 * socket. A socket out of unix_sockets belongs to the task that took it out.
 */
static DEFINE_MUTEX(unix_lock);
static struct unix_sock *unix_sockets;
/*
 * Who waits for room in another socket (Linux unix_sock peer_wait): a
 * connect for its listener's backlog, a send for its receiver's datagram
 * queue. That socket may go while they sleep, so they sleep here; it is
 * woken when a backlog or a full queue gets room, or a socket goes.
 */
static wait_queue_head_t unix_peer_wait = WAIT_QUEUE_HEAD_INIT;
static unsigned int unix_autobind_next;
static unsigned long unix_tot_inflight; /* sum of every inflight */
static int unix_gc_running;

static struct unix_sock *unix_sk(struct socket *sock)
{
	return (struct unix_sock *)sock;
}

static int unix_is_stream(const struct unix_sock *u)
{
	return u->sock.type == SOCK_STREAM;
}

/* A stream or a seqpacket: a peer that is joined until one side closes. */
static int unix_is_connection(const struct unix_sock *u)
{
	return u->sock.type != SOCK_DGRAM;
}

static const struct proto_ops *unix_type_ops(int type)
{
	size_t i;

	for (i = 0; i < sizeof(unix_types) / sizeof(unix_types[0]); i++)
	{
		if (unix_types[i].type == type)
			return unix_types[i].ops;
	}
	return NULL;
}

static struct unix_sock *unix_alloc(struct net *net, int type)
{
	struct unix_sock *u = kmalloc(sizeof(*u));

	if (!u)
		return NULL;
	memset(u, 0, sizeof(*u));
	sock_init(net, &u->sock, unix_type_ops(type), type, 0);
	return u;
}

static void unix_list_add(struct unix_sock *u)
{
	u->next = unix_sockets;
	unix_sockets = u;
}

static void unix_list_del(struct unix_sock *u)
{
	struct unix_sock **link;

	for (link = &unix_sockets; *link; link = &(*link)->next)
	{
		if (*link == u)
		{
			*link = u->next;
			return;
		}
	}
}

/* The AF_UNIX socket of @f, or NULL. */
static struct unix_sock *unix_of_file(const struct file *f)
{
	struct socket *sock;

	if (!file_is(f, FILE_SOCKET))
		return NULL;
	sock = f->private_data;
	return sock->ops->family == AF_UNIX ? unix_sk(sock) : NULL;
}

/* @r went into a queue (+1) or out of one (-1). unix_lock held. */
static void unix_rights_count(const struct scm_rights *r, int delta)
{
	size_t i;

	if (!r)
		return;
	for (i = 0; i < r->count; i++)
	{
		struct unix_sock *s = unix_of_file(r->fp[i]);

		if (!s)
			continue;
		s->inflight += (unsigned long)(long)delta;
		unix_tot_inflight += (unsigned long)(long)delta;
	}
}

static void unix_rights_out(const struct scm_rights *r, void *arg)
{
	(void)arg;
	unix_rights_count(r, -1);
}

/* @fn on each set of descriptors queued in @u. unix_lock held. */
static void unix_for_each_queued(const struct unix_sock *u,
				 void (*fn)(const struct scm_rights *r,
					    void *arg),
				 void *arg)
{
	const struct unix_dgram *dg;

	stream_buf_for_each_rights(&u->rx, fn, arg);
	for (dg = u->dg_head; dg; dg = dg->next)
	{
		if (dg->rights)
			fn(dg->rights, arg);
	}
}

static int unix_create(int type, int protocol, struct socket **res)
{
	struct unix_sock *u;

	if (protocol != 0 && protocol != AF_UNIX)
		return -EPROTONOSUPPORT;
	if (!unix_type_ops(type))
		return -ESOCKTNOSUPPORT;
	u = unix_alloc(current_net(), type);
	if (!u)
		return -ENOMEM;
	mutex_lock(&unix_lock);
	unix_list_add(u);
	mutex_unlock(&unix_lock);
	*res = &u->sock;
	return 0;
}

static struct ucred unix_current_cred(void)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	struct ucred uc = { 0, 0, 0 };

	uc.pid = process_get_current()->tgid;
	uc.uid = cred->euid;
	uc.gid = cred->egid;
	return uc;
}

/* The stream at the other end of @u is alone. unix_lock held. */
static void unix_orphan_peer(struct unix_sock *u, int reset)
{
	struct unix_sock *peer = u->peer;

	if (!peer)
		return;
	u->peer = NULL;
	peer->peer = NULL;
	peer->shutdown = SHUT_BOTH;
	if (reset)
		peer->error = ECONNRESET;
	wake_up(&peer->sock.wq);
}

static void unix_dgram_free(struct unix_dgram *dg)
{
	scm_rights_put(dg->rights);
	kfree(dg);
}

/* Free @u, which nothing reaches. unix_lock not held. */
static void unix_destroy(struct unix_sock *u)
{
	struct unix_dgram *dg = u->dg_head;

	stream_buf_purge(&u->rx);
	while (dg)
	{
		struct unix_dgram *next = dg->next;

		unix_dgram_free(dg);
		dg = next;
	}
	/* The name stays on disk; the inode goes with its last user. */
	iput(u->name.inode);
	sock_fini(&u->sock);
	kfree(u);
}

static void unix_gc_unref(const struct scm_rights *r, void *arg)
{
	size_t i;

	(void)arg;
	for (i = 0; i < r->count; i++)
	{
		struct unix_sock *s = unix_of_file(r->fp[i]);

		if (s && s->gc_state == UNIX_GC_CANDIDATE)
			s->gc_refs--;
	}
}

static void unix_gc_reach(const struct scm_rights *r, void *arg)
{
	struct unix_sock **work = arg;
	size_t i;

	for (i = 0; i < r->count; i++)
	{
		struct unix_sock *s = unix_of_file(r->fp[i]);

		if (!s || s->gc_state != UNIX_GC_CANDIDATE)
			continue;
		s->gc_state = UNIX_GC_ALIVE;
		s->gc_next = *work;
		*work = s;
	}
}

/* What @u holds in flight, its unaccepted connections' with it. */
static void unix_gc_scan(const struct unix_sock *u,
			 void (*fn)(const struct scm_rights *r, void *arg),
			 void *arg)
{
	const struct unix_sock *o;

	unix_for_each_queued(u, fn, arg);
	for (o = u->accept_head; o; o = o->accept_next)
		unix_for_each_queued(o, fn, arg);
}

/* Take the descriptors queued in @u onto *@list. unix_lock held. */
static void unix_gc_take(struct unix_sock *u, struct scm_rights **list)
{
	struct unix_dgram *dg;

	unix_for_each_queued(u, unix_rights_out, NULL);
	stream_buf_take_rights(&u->rx, list);
	for (dg = u->dg_head; dg; dg = dg->next)
	{
		if (!dg->rights)
			continue;
		dg->rights->next = *list;
		*list = dg->rights;
		dg->rights = NULL;
	}
}

/*
 * unix_gc - Free the sockets that only descriptors in flight reach (Linux
 * net/unix/garbage.c): a socket all of whose references are queued in
 * sockets is a candidate; one also referenced from outside the candidates
 * lives, with all it reaches; the descriptors queued in the rest are
 * dropped, which closes them. A candidate's references cannot change under
 * unix_lock: no descriptor names it, and a queue changes only under the
 * lock.
 */
static void unix_gc(void)
{
	struct scm_rights *hit = NULL;
	struct unix_sock *work = NULL;
	struct unix_sock *u;

	mutex_lock(&unix_lock);
	if (unix_gc_running || unix_tot_inflight == 0)
	{
		mutex_unlock(&unix_lock);
		return;
	}
	unix_gc_running = 1;
	for (u = unix_sockets; u; u = u->next)
	{
		u->gc_state = UNIX_GC_NONE;
		if (u->inflight && u->sock.file &&
		    (unsigned long)refcount_read(&u->sock.file->refs) ==
			    u->inflight)
		{
			u->gc_state = UNIX_GC_CANDIDATE;
			u->gc_refs = u->inflight;
		}
	}
	for (u = unix_sockets; u; u = u->next)
	{
		if (u->gc_state == UNIX_GC_CANDIDATE)
			unix_gc_scan(u, unix_gc_unref, NULL);
	}
	for (u = unix_sockets; u; u = u->next)
	{
		if (u->gc_state != UNIX_GC_CANDIDATE || u->gc_refs == 0)
			continue;
		u->gc_state = UNIX_GC_ALIVE;
		u->gc_next = work;
		work = u;
	}
	while (work)
	{
		u = work;
		work = u->gc_next;
		unix_gc_scan(u, unix_gc_reach, &work);
	}
	for (u = unix_sockets; u; u = u->next)
	{
		struct unix_sock *o;

		if (u->gc_state != UNIX_GC_CANDIDATE)
			continue;
		unix_gc_take(u, &hit);
		for (o = u->accept_head; o; o = o->accept_next)
			unix_gc_take(o, &hit);
	}
	mutex_unlock(&unix_lock);
	while (hit)
	{
		struct scm_rights *next = hit->next;

		scm_rights_put(hit);
		hit = next;
	}
	mutex_lock(&unix_lock);
	unix_gc_running = 0;
	mutex_unlock(&unix_lock);
}

static void unix_release(struct socket *sock)
{
	struct unix_sock *u = unix_sk(sock);
	struct unix_sock *o;

	mutex_lock(&unix_lock);
	unix_list_del(u);
	unix_for_each_queued(u, unix_rights_out, NULL);
	if (unix_is_connection(u))
		unix_orphan_peer(u, u->rx.bytes != 0);
	else
	{
		for (o = unix_sockets; o; o = o->next)
		{
			if (o->peer == u)
			{
				o->peer = NULL;
				o->peer_gone = 1;
				wake_up(&o->sock.wq);
			}
		}
	}
	for (o = u->accept_head; o; o = o->accept_next)
	{
		unix_list_del(o);
		unix_for_each_queued(o, unix_rights_out, NULL);
		unix_orphan_peer(o, 1);
	}
	mutex_unlock(&unix_lock);
	o = u->accept_head;
	while (o)
	{
		struct unix_sock *next = o->accept_next;

		unix_destroy(o);
		o = next;
	}
	unix_destroy(u);
	unix_gc();
	wake_up(&unix_peer_wait);
}

/* Linux unix_validate_addr(), and the name in it without its inode. */
static int unix_name_parse(const union sock_kaddr *addr, socklen_t len,
			   struct unix_name *name)
{
	size_t n;

	memset(name, 0, sizeof(*name));
	if (len <= UNIX_PATH_OFFSET || len > sizeof(struct sockaddr_un) ||
	    addr->sun.sun_family != AF_UNIX)
		return -EINVAL;
	name->path_len = len - UNIX_PATH_OFFSET;
	memcpy(name->path, addr->sun.sun_path, name->path_len);
	name->is_abstract = name->path[0] == '\0';
	if (name->is_abstract)
		return 0;
	for (n = 0; n < name->path_len && name->path[n]; n++)
		;
	/* sun_path may be full, without a NUL. */
	name->path_len = n < UNIX_PATH_LEN ? n + 1 : n;
	memset(name->path + n, 0, UNIX_PATH_LEN - n);
	return 0;
}

/* @name against the cwd and the root of the caller. */
static int unix_name_resolve(const struct unix_name *name, char *resolved,
			     size_t size)
{
	char path[UNIX_PATH_LEN + 1] = { 0 };

	memcpy(path, name->path, name->path_len);
	return ir0_resolve_kpath_at(NULL, path, resolved, size);
}

/*
 * The first half of Linux unix_find_bsd(): a path must exist (ENOENT), be a
 * socket (ECONNREFUSED) and be writable (EACCES). Its inode stays referenced
 * in @name until unix_name_put().
 */
static int unix_name_lookup(struct unix_name *name)
{
	struct inode *inode = NULL;
	char path[256];
	stat_t st;
	int err;

	if (name->is_abstract)
		return 0;
	err = unix_name_resolve(name, path, sizeof(path));
	if (err == 0)
		err = vfs_follow_symlinks(path, sizeof(path));
	if (err == 0)
		err = vfs_lookup_inode(path, &inode);
	if (err != 0)
		return err;
	if (!inode)
		return -ECONNREFUSED;
	err = inode_stat(inode, &st);
	if (err == 0 && !S_ISSOCK(st.st_mode))
		err = -ECONNREFUSED;
	if (err == 0 && inode_permission(inode, ir0_current_cred(), &st, ACCESS_WRITE))
		err = -EACCES;
	if (err != 0)
	{
		iput(inode);
		return err;
	}
	name->inode = inode;
	return 0;
}

static void unix_name_put(struct unix_name *name)
{
	iput(name->inode);
	name->inode = NULL;
}

/*
 * The socket bound to @name, or NULL. An abstract name is one of the network
 * namespace @net; a path is of the file system. unix_lock held.
 */
static struct unix_sock *unix_find(const struct net *net, const struct unix_name *name)
{
	struct unix_sock *u;

	for (u = unix_sockets; u; u = u->next)
	{
		if (!u->bound || u->name.is_abstract != name->is_abstract)
			continue;
		if (!name->is_abstract ? u->name.inode == name->inode :
		    u->sock.net == net && u->name.path_len == name->path_len &&
		    memcmp(u->name.path, name->path, name->path_len) == 0)
			return u;
	}
	return NULL;
}

/* Take @name, with its inode. unix_lock held. */
static int unix_bind_locked(struct unix_sock *u, const struct unix_name *name)
{
	if (u->bound)
		return -EINVAL;
	if (unix_find(u->sock.net, name))
		return -EADDRINUSE;
	u->name = *name;
	u->bound = 1;
	return 0;
}

/* Linux unix_autobind(): a free abstract name of five digits. */
static int unix_autobind(struct unix_sock *u)
{
	struct unix_name name;
	int err = 0;
	int i;

	mutex_lock(&unix_lock);
	if (!u->bound)
	{
		do
		{
			unsigned int n = unix_autobind_next++ & 0xFFFFF;

			memset(&name, 0, sizeof(name));
			name.is_abstract = 1;
			name.path_len = 6;
			for (i = 5; i > 0; i--, n >>= 4)
				name.path[i] = "0123456789abcdef"[n & 0xF];
			err = unix_bind_locked(u, &name);
		} while (err == -EADDRINUSE);
	}
	mutex_unlock(&unix_lock);
	return err;
}

/* Linux unix_bind_bsd(): make the socket inode, 0777 less the umask. */
static int unix_bind_path(struct unix_sock *u, struct unix_name *name)
{
	char path[256];
	int bound;
	int err = unix_name_resolve(name, path, sizeof(path));

	if (err != 0)
		return err;
	mutex_lock(&unix_lock);
	bound = u->bound;
	mutex_unlock(&unix_lock);
	if (bound)
		return -EINVAL;
	err = vfs_mknod(path, S_IFSOCK | (0777 & ~ir0_current_cred()->umask), 0);
	if (err != 0)
		return err == -EEXIST ? -EADDRINUSE : err;
	err = vfs_lookup_inode(path, &name->inode);
	if (err == 0 && !name->inode)
		err = -ENOENT;
	if (err == 0)
	{
		mutex_lock(&unix_lock);
		err = unix_bind_locked(u, name);
		mutex_unlock(&unix_lock);
	}
	if (err != 0)
	{
		unix_name_put(name);
		(void)vfs_unlink(path);
	}
	return err;
}

static int unix_bind(struct socket *sock, const union sock_kaddr *addr,
		     socklen_t len)
{
	struct unix_sock *u = unix_sk(sock);
	struct unix_name name;
	int err;

	if (len == UNIX_PATH_OFFSET && addr->sun.sun_family == AF_UNIX)
		return unix_autobind(u);
	err = unix_name_parse(addr, len, &name);
	if (err != 0)
		return err;
	if (!name.is_abstract)
		return unix_bind_path(u, &name);
	mutex_lock(&unix_lock);
	err = unix_bind_locked(u, &name);
	mutex_unlock(&unix_lock);
	return err;
}

static int unix_listen(struct socket *sock, int backlog)
{
	struct unix_sock *u = unix_sk(sock);
	int err = 0;

	mutex_lock(&unix_lock);
	if (!u->bound || u->state == UNIX_CONNECTED)
		err = -EINVAL;
	else
	{
		/* As unsigned: a negative one is the most. */
		u->backlog = (unsigned int)backlog > UNIX_SOMAXCONN ?
			UNIX_SOMAXCONN : (unsigned int)backlog;
		u->state = UNIX_LISTEN;
		u->cred = unix_current_cred();
	}
	mutex_unlock(&unix_lock);
	/* A larger backlog lets those that wait in. */
	wake_up(&unix_peer_wait);
	return err;
}

static int unix_backlog_full(const struct unix_sock *lst)
{
	return lst->accept_count > lst->backlog;
}

/* The listener of @arg has room, or is none any more. */
static int unix_connect_ready(void *arg, poll_table *pt)
{
	const struct unix_wait *w = arg;
	struct unix_sock *lst;
	int ready;

	poll_wait(NULL, &unix_peer_wait, pt);
	mutex_lock(&unix_lock);
	lst = unix_find(w->u->sock.net, w->name);
	ready = !lst || lst->state != UNIX_LISTEN || !unix_backlog_full(lst);
	mutex_unlock(&unix_lock);
	return ready;
}

/* Join @u and @child, which its listener has not accepted. unix_lock held. */
static int unix_connect_locked(struct unix_sock *u, struct unix_sock *child,
			       const struct unix_name *name)
{
	struct unix_sock *lst;

	if (u->state != UNIX_CLOSE)
		return u->state == UNIX_CONNECTED ? -EISCONN : -EINVAL;
	lst = unix_find(u->sock.net, name);
	if (!lst)
		return -ECONNREFUSED;
	if (lst->sock.type != u->sock.type)
		return -EPROTOTYPE;
	if (lst->state != UNIX_LISTEN || (lst->shutdown & SHUT_RCV))
		return -ECONNREFUSED;
	if (unix_backlog_full(lst))
		return -EAGAIN;
	/* It shows the name of the listener, but only that one answers to it. */
	child->name = lst->name;
	child->name.inode = NULL;
	child->state = UNIX_CONNECTED;
	child->peer = u;
	child->peer_cred = unix_current_cred();
	u->state = UNIX_CONNECTED;
	u->peer = child;
	u->peer_cred = lst->cred;
	if (lst->accept_tail)
		lst->accept_tail->accept_next = child;
	else
		lst->accept_head = child;
	lst->accept_tail = child;
	lst->accept_count++;
	unix_list_add(child);
	wake_up(&lst->sock.wq);
	wake_up(&u->sock.wq);
	return 0;
}

static int unix_stream_connect(struct socket *sock, const union sock_kaddr *addr,
			       socklen_t len, int nonblock)
{
	uint64_t deadline = sock_deadline(sock->sndtimeo_ms);
	struct unix_sock *u = unix_sk(sock);
	struct unix_sock *child;
	struct unix_name name;
	struct unix_wait w = { u, &name };
	int err;

	err = unix_name_parse(addr, len, &name);
	if (err != 0)
		return err;
	err = unix_name_lookup(&name);
	if (err != 0)
		return err;
	child = unix_alloc(sock->net, u->sock.type);
	if (!child)
	{
		unix_name_put(&name);
		return -ENOMEM;
	}
	for (;;)
	{
		mutex_lock(&unix_lock);
		err = unix_connect_locked(u, child, &name);
		mutex_unlock(&unix_lock);
		if (err != -EAGAIN || nonblock)
			break;
		err = sock_wait(NULL, unix_connect_ready, &w, deadline);
		if (err != 0)
			break;
	}
	unix_name_put(&name);
	if (err != 0)
		unix_destroy(child);
	return err;
}

/* Linux unix_dgram_connect(): only this side records the peer. */
static int unix_dgram_connect(struct socket *sock, const union sock_kaddr *addr,
			      socklen_t len, int nonblock)
{
	struct unix_sock *u = unix_sk(sock);
	struct unix_sock *other = NULL;
	struct unix_name name;
	int err = 0;

	(void)nonblock;
	memset(&name, 0, sizeof(name));
	if (addr->sa.sa_family != AF_UNSPEC)
	{
		err = unix_name_parse(addr, len, &name);
		if (err == 0)
			err = unix_name_lookup(&name);
		if (err != 0)
			return err;
	}
	mutex_lock(&unix_lock);
	if (addr->sa.sa_family != AF_UNSPEC)
	{
		other = unix_find(u->sock.net, &name);
		if (!other)
			err = -ECONNREFUSED;
		else if (other->sock.type != u->sock.type)
			err = -EPROTOTYPE;
		else if (other->peer && other->peer != u)
			err = -EPERM;
	}
	if (err == 0)
	{
		u->peer = other;
		u->peer_gone = 0;
		u->state = other ? UNIX_CONNECTED : UNIX_CLOSE;
	}
	mutex_unlock(&unix_lock);
	unix_name_put(&name);
	return err;
}

static int unix_socketpair(struct socket *a, struct socket *b)
{
	struct unix_sock *ua = unix_sk(a);
	struct unix_sock *ub = unix_sk(b);

	mutex_lock(&unix_lock);
	ua->peer = ub;
	ub->peer = ua;
	ua->peer_cred = ub->peer_cred = unix_current_cred();
	ua->state = ub->state = UNIX_CONNECTED;
	mutex_unlock(&unix_lock);
	return 0;
}

static int unix_accept(struct socket *sock, struct socket **newsock)
{
	struct unix_sock *u = unix_sk(sock);
	struct unix_sock *child;
	int err = 0;

	mutex_lock(&unix_lock);
	child = u->accept_head;
	if (u->state != UNIX_LISTEN)
		err = -EINVAL;
	else if (!child)
		err = (u->shutdown & SHUT_RCV) ? -EINVAL : -EAGAIN;
	else
	{
		u->accept_head = child->accept_next;
		if (!u->accept_head)
			u->accept_tail = NULL;
		child->accept_next = NULL;
		u->accept_count--;
	}
	mutex_unlock(&unix_lock);
	if (err != 0)
		return err;
	*newsock = &child->sock;
	/* Room in the backlog. */
	wake_up(&unix_peer_wait);
	return 0;
}

/* Linux unix_copy_addr(): the family alone without a name. */
static int unix_name_fill(const struct unix_name *name, union sock_kaddr *addr)
{
	memset(addr, 0, sizeof(*addr));
	addr->sun.sun_family = AF_UNIX;
	memcpy(addr->sun.sun_path, name->path, name->path_len);
	return (int)(UNIX_PATH_OFFSET + name->path_len);
}

static int unix_getname(struct socket *sock, union sock_kaddr *addr, int peer)
{
	struct unix_sock *u = unix_sk(sock);
	int len = -ENOTCONN;

	mutex_lock(&unix_lock);
	if (peer)
		u = u->peer;
	if (u)
		len = unix_name_fill(&u->name, addr);
	mutex_unlock(&unix_lock);
	return len;
}

static int unix_shutdown(struct socket *sock, int how)
{
	struct unix_sock *u = unix_sk(sock);
	int mask = how + 1; /* SHUT_RD, SHUT_WR, SHUT_RDWR */

	mutex_lock(&unix_lock);
	u->shutdown |= mask;
	if (unix_is_connection(u) && u->peer)
	{
		if (mask & SHUT_RCV)
			u->peer->shutdown |= SHUT_SEND;
		if (mask & SHUT_SEND)
			u->peer->shutdown |= SHUT_RCV;
		wake_up(&u->peer->sock.wq);
	}
	wake_up(&u->sock.wq);
	mutex_unlock(&unix_lock);
	return 0;
}

/* Why @u cannot send, or 0. unix_lock held. */
static int unix_stream_send_check(const struct unix_sock *u)
{
	if (u->state != UNIX_CONNECTED)
		return -ENOTCONN;
	if (!u->peer || (u->shutdown & SHUT_SEND) ||
	    (u->peer->shutdown & SHUT_RCV))
		return -EPIPE;
	return 0;
}

static ssize_t unix_stream_sendmsg(struct socket *sock, struct sock_msg *msg)
{
	struct unix_sock *u = unix_sk(sock);
	struct iov_iter next = msg->iter;
	size_t len = iov_iter_count(&next);
	char *kbuf;
	ssize_t n;

	mutex_lock(&unix_lock);
	n = unix_stream_send_check(u);
	if (msg->namelen && n != -ENOTCONN)
		n = -EISCONN;
	mutex_unlock(&unix_lock);
	if (msg->namelen && n == -ENOTCONN)
		return -EOPNOTSUPP;
	if (n < 0 || len == 0)
		return n;
	if (len > UNIX_STREAM_STEP)
		len = UNIX_STREAM_STEP;
	kbuf = kmalloc(len);
	if (!kbuf)
		return -ENOBUFS;
	if (copy_from_iter(kbuf, len, &next) != len)
	{
		kfree(kbuf);
		return -EFAULT;
	}
	mutex_lock(&unix_lock);
	n = unix_stream_send_check(u);
	if (n == 0)
	{
		struct scm_rights *rights = msg->rights;

		n = stream_buf_write(&u->peer->rx, kbuf, len, &msg->rights,
				     &msg->cred);
		if (rights && !msg->rights)
			unix_rights_count(rights, 1);
		if (n == 0)
			n = -EAGAIN;
		else
			wake_up(&u->peer->sock.wq);	/* the reader; locked, it stays */
	}
	mutex_unlock(&unix_lock);
	kfree(kbuf);
	if (n > 0)
		iov_iter_advance(&msg->iter, (size_t)n);
	return n;
}

static ssize_t unix_stream_recvmsg(struct socket *sock, struct sock_msg *msg)
{
	struct unix_sock *u = unix_sk(sock);
	ssize_t n;

	mutex_lock(&unix_lock);
	if (u->state != UNIX_CONNECTED)
	{
		mutex_unlock(&unix_lock);
		return -EINVAL;
	}
	n = stream_buf_read(&u->rx, &msg->iter, msg->flags & MSG_PEEK,
			    &msg->rights, sock->passcred ? &msg->cred : NULL);
	if (!(msg->flags & MSG_PEEK))
		unix_rights_count(msg->rights, -1);
	if (n > 0 && sock->passcred)
		msg->has_cred = 1;
	if (n == 0 && u->rx.bytes == 0)
	{
		if (u->error)
		{
			n = -u->error;
			u->error = 0;
		}
		else if (!(u->shutdown & SHUT_RCV))
			n = -EAGAIN;
	}
	if (n > 0 && u->peer && u->peer->name.path_len)
		msg->namelen = (socklen_t)unix_name_fill(&u->peer->name,
							 &msg->name);
	/* Room for the writer, whose socket stays while the lock is held. */
	if (n > 0 && !(msg->flags & MSG_PEEK) && u->peer)
		wake_up(&u->peer->sock.wq);
	mutex_unlock(&unix_lock);
	return n;
}

static int unix_dgram_full(const struct unix_sock *u)
{
	return u->dg_count >= UNIX_DGRAM_QLEN || u->dg_bytes >= UNIX_DGRAM_BYTES;
}

static int unix_dgram_ready(void *arg, poll_table *pt)
{
	const struct unix_wait *w = arg;
	struct unix_sock *other;
	int ready;

	poll_wait(NULL, &unix_peer_wait, pt);
	mutex_lock(&unix_lock);
	other = w->name ? unix_find(w->u->sock.net, w->name) : w->u->peer;
	ready = !other || !unix_dgram_full(other);
	mutex_unlock(&unix_lock);
	return ready;
}

/*
 * The full queue of @u has room (Linux unix_dgram_recvmsg() wakes
 * peer_wait): the senders that wait, and the sockets connected to @u,
 * whose poll(2) says POLLOUT again. unix_lock held.
 */
static void unix_dgram_room(struct unix_sock *u)
{
	struct unix_sock *o;

	wake_up(&unix_peer_wait);
	for (o = unix_sockets; o; o = o->next)
	{
		if (o->peer == u)
			wake_up(&o->sock.wq);
	}
}

/* Queue @dg at @name, or at the peer without one. unix_lock held. */
static int unix_dgram_queue(struct unix_sock *u, const struct unix_name *name,
			    struct unix_dgram *dg)
{
	struct unix_sock *other = u->peer;

	if (u->shutdown & SHUT_SEND)
		return -EPIPE;
	if (name)
	{
		other = unix_find(u->sock.net, name);
		if (!other)
			return -ECONNREFUSED;
		if (other->sock.type != u->sock.type)
			return -EPROTOTYPE;
		/* unix_may_send(): connected to another, it refuses us. */
		if (other->peer && other->peer != u)
			return -EPERM;
	}
	if (!other)
	{
		if (!u->peer_gone)
			return -ENOTCONN;
		u->peer_gone = 0;
		return -ECONNREFUSED;
	}
	if (other->shutdown & SHUT_RCV)
		return -EPIPE;
	if (unix_dgram_full(other))
		return -EAGAIN;
	dg->from = u->name;
	dg->from.inode = NULL;
	if (other->dg_tail)
		other->dg_tail->next = dg;
	else
		other->dg_head = dg;
	other->dg_tail = dg;
	other->dg_count++;
	other->dg_bytes += dg->len;
	unix_rights_count(dg->rights, 1);
	wake_up(&other->sock.wq);
	return 0;
}

static ssize_t unix_dgram_sendmsg(struct socket *sock, struct sock_msg *msg)
{
	uint64_t deadline = sock_deadline(sock->sndtimeo_ms);
	struct unix_sock *u = unix_sk(sock);
	size_t len = iov_iter_count(&msg->iter);
	struct unix_name name;
	struct unix_wait w = { u, msg->namelen ? &name : NULL };
	struct unix_dgram *dg;
	int err = 0;

	memset(&name, 0, sizeof(name));
	if (msg->namelen)
		err = unix_name_parse(&msg->name, msg->namelen, &name);
	if (err != 0)
		return err;
	if (len > UNIX_DGRAM_MAX)
		return -EMSGSIZE;
	dg = kmalloc(sizeof(*dg) + len);
	if (!dg)
		return -ENOBUFS;
	memset(dg, 0, sizeof(*dg));
	dg->len = len;
	if (copy_from_iter(dg->data, len, &msg->iter) != len)
		err = -EFAULT;
	if (err == 0 && msg->namelen)
		err = unix_name_lookup(&name);
	dg->rights = msg->rights;
	dg->cred = msg->cred;
	/* Linux unix_dgram_sendmsg(): software receive timestamp at enqueue. */
	dg->stamp_ns = ktime_get_real_ns();
	while (err == 0)
	{
		mutex_lock(&unix_lock);
		err = unix_dgram_queue(u, w.name, dg);
		mutex_unlock(&unix_lock);
		if (err != -EAGAIN || (msg->flags & MSG_DONTWAIT))
			break;
		err = sock_wait(NULL, unix_dgram_ready, &w, deadline);
	}
	unix_name_put(&name);
	if (err != 0)
	{
		kfree(dg); /* its descriptors are still of @msg */
		return err;
	}
	msg->rights = NULL;
	return (ssize_t)len;
}

/* Take the next datagram; a short buffer cuts it and the rest is lost. */
static ssize_t unix_dgram_recvmsg(struct socket *sock, struct sock_msg *msg)
{
	struct unix_sock *u = unix_sk(sock);
	int peek = msg->flags & MSG_PEEK;
	struct unix_dgram *dg;
	ssize_t n;
	size_t take;

	mutex_lock(&unix_lock);
	dg = u->dg_head;
	if (!dg)
	{
		/*
		 * Linux: the end only for a receiver that would wait, or for a
		 * seqpacket, which has one.
		 */
		n = (u->shutdown & SHUT_RCV) && (!(msg->flags & MSG_DONTWAIT) ||
						 unix_is_connection(u)) ?
			0 : -EAGAIN;
		mutex_unlock(&unix_lock);
		return n;
	}
	if (!peek)
	{
		int was_full = unix_dgram_full(u);

		u->dg_head = dg->next;
		if (!u->dg_head)
			u->dg_tail = NULL;
		u->dg_count--;
		u->dg_bytes -= dg->len;
		unix_rights_count(dg->rights, -1);
		if (was_full)
			unix_dgram_room(u);
	}
	take = dg->len < iov_iter_count(&msg->iter) ?
		dg->len : iov_iter_count(&msg->iter);
	n = (ssize_t)((msg->flags & MSG_TRUNC) ? dg->len : take);
	if (copy_to_iter(dg->data, take, &msg->iter) != take)
		n = -EFAULT;
	if (take < dg->len)
		msg->out_flags |= MSG_TRUNC;
	if (dg->from.path_len)
		msg->namelen = (socklen_t)unix_name_fill(&dg->from, &msg->name);
	msg->cred = dg->cred;
	msg->has_cred = 1;
	msg->stamp_ns = dg->stamp_ns ? dg->stamp_ns : ktime_get_real_ns();
	msg->has_stamp = 1;
	if (n >= 0 && dg->rights)
	{
		msg->rights = peek ? scm_rights_dup(dg->rights) : dg->rights;
		if (!peek)
			dg->rights = NULL;
	}
	mutex_unlock(&unix_lock);
	if (!peek)
		unix_dgram_free(dg);
	return n;
}

/*
 * A seqpacket sends its records as datagrams to its peer (Linux
 * unix_seqpacket_sendmsg()), only while connected; an address is ignored.
 */
static ssize_t unix_seqpacket_sendmsg(struct socket *sock, struct sock_msg *msg)
{
	struct unix_sock *u = unix_sk(sock);
	int err;

	mutex_lock(&unix_lock);
	err = unix_stream_send_check(u);
	mutex_unlock(&unix_lock);
	if (err != 0)
		return err;
	msg->namelen = 0;
	return unix_dgram_sendmsg(sock, msg);
}

static ssize_t unix_seqpacket_recvmsg(struct socket *sock, struct sock_msg *msg)
{
	struct unix_sock *u = unix_sk(sock);
	int connected;

	mutex_lock(&unix_lock);
	connected = u->state == UNIX_CONNECTED;
	mutex_unlock(&unix_lock);
	if (!connected)
		return -ENOTCONN;
	return unix_dgram_recvmsg(sock, msg);
}

/* Linux unix_poll() and unix_dgram_poll(). */
static unsigned int unix_poll(struct socket *sock)
{
	struct unix_sock *u = unix_sk(sock);
	unsigned int mask = 0;
	int writable = 1;

	mutex_lock(&unix_lock);
	if (u->error)
		mask |= POLLERR;
	if (u->shutdown == SHUT_BOTH)
		mask |= POLLHUP;
	if (u->shutdown & SHUT_RCV)
		mask |= POLLRDHUP | POLL_READABLE;
	if (u->rx.bytes || u->dg_head || u->accept_head)
		mask |= POLL_READABLE;
	if (unix_is_connection(u))
	{
		if (u->state == UNIX_CLOSE)
			mask |= POLLHUP;
		if (u->state == UNIX_LISTEN)
			writable = 0;
		else if (u->peer && !(u->shutdown & SHUT_SEND))
			writable = unix_is_stream(u) ?
				stream_buf_writable(&u->peer->rx) :
				!unix_dgram_full(u->peer);
	}
	else if (u->peer)
		writable = !unix_dgram_full(u->peer);
	mutex_unlock(&unix_lock);
	return mask | (writable ? POLL_WRITABLE : 0);
}

static int unix_take_error(struct socket *sock)
{
	struct unix_sock *u = unix_sk(sock);
	int err;

	mutex_lock(&unix_lock);
	err = u->error;
	u->error = 0;
	mutex_unlock(&unix_lock);
	return err;
}

static int unix_readable(struct socket *sock)
{
	struct unix_sock *u = unix_sk(sock);
	size_t n;

	mutex_lock(&unix_lock);
	if (unix_is_stream(u))
		n = u->rx.bytes;
	else
		n = u->dg_head ? u->dg_head->len : 0;
	mutex_unlock(&unix_lock);
	return (int)n;
}

static int unix_getsockopt(struct socket *sock, int level, int name, void *val,
			   socklen_t *len)
{
	struct unix_sock *u = unix_sk(sock);
	struct ucred uc;

	if (level != SOL_SOCKET)
		return -EOPNOTSUPP;
	if (name != SO_PEERCRED)
		return -ENOPROTOOPT;
	mutex_lock(&unix_lock);
	uc = u->peer_cred;
	mutex_unlock(&unix_lock);
	if (uc.pid == 0)
	{
		uc.uid = (uint32_t)-1;
		uc.gid = (uint32_t)-1;
	}
	else
	{
		uc.uid = from_kuid_munged(current_user_ns(), uc.uid);
		uc.gid = from_kgid_munged(current_user_ns(), uc.gid);
	}
	if (*len > sizeof(uc))
		*len = sizeof(uc);
	memcpy(val, &uc, *len);
	return 0;
}

int sock_unix_walk(const struct net *net, int (*cb)(const struct sock_unix_snap *s, void *ctx),
		   void *ctx)
{
	struct sock_unix_snap snap;
	const struct unix_sock *u;
	int err = 0;

	mutex_lock(&unix_lock);
	for (u = unix_sockets; u && !err; u = u->next)
	{
		if (u->sock.net != net)
			continue;
		memset(&snap, 0, sizeof(snap));
		snap.inode = (unsigned long)(uintptr_t)u;
		snap.refcnt = 2; /* its file, and this table */
		snap.type = (uint8_t)u->sock.type;
		snap.listening = u->state == UNIX_LISTEN;
		/* Linux socket_state: SS_UNCONNECTED, SS_CONNECTED. */
		snap.st = u->state == UNIX_CONNECTED ? 3 : 1;
		snap.path_len = u->name.path_len;
		if (snap.path_len && !u->name.is_abstract &&
		    u->name.path[snap.path_len - 1] == '\0')
			snap.path_len--;
		snap.is_abstract = u->name.is_abstract;
		memcpy(snap.path, u->name.path, snap.path_len);
		err = cb(&snap, ctx);
	}
	mutex_unlock(&unix_lock);
	return err;
}

static const struct proto_ops unix_stream_ops = {
	.family = AF_UNIX,
	.release = unix_release,
	.bind = unix_bind,
	.connect = unix_stream_connect,
	.listen = unix_listen,
	.accept = unix_accept,
	.socketpair = unix_socketpair,
	.getname = unix_getname,
	.shutdown = unix_shutdown,
	.sendmsg = unix_stream_sendmsg,
	.recvmsg = unix_stream_recvmsg,
	.poll = unix_poll,
	.take_error = unix_take_error,
	.readable = unix_readable,
	.getsockopt = unix_getsockopt,
};

static const struct proto_ops unix_dgram_ops = {
	.family = AF_UNIX,
	.release = unix_release,
	.bind = unix_bind,
	.connect = unix_dgram_connect,
	.socketpair = unix_socketpair,
	.getname = unix_getname,
	.shutdown = unix_shutdown,
	.sendmsg = unix_dgram_sendmsg,
	.recvmsg = unix_dgram_recvmsg,
	.poll = unix_poll,
	.take_error = unix_take_error,
	.readable = unix_readable,
	.getsockopt = unix_getsockopt,
};

static const struct proto_ops unix_seqpacket_ops = {
	.family = AF_UNIX,
	.release = unix_release,
	.bind = unix_bind,
	.connect = unix_stream_connect,
	.listen = unix_listen,
	.accept = unix_accept,
	.socketpair = unix_socketpair,
	.getname = unix_getname,
	.shutdown = unix_shutdown,
	.sendmsg = unix_seqpacket_sendmsg,
	.recvmsg = unix_seqpacket_recvmsg,
	.poll = unix_poll,
	.take_error = unix_take_error,
	.readable = unix_readable,
	.getsockopt = unix_getsockopt,
};

const struct net_proto_family unix_family_ops = {
	.family = AF_UNIX,
	.create = unix_create,
};
