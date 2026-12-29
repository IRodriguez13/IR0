/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: socket_sys.c
 * Description: The socket system calls and the file of a socket
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "compat.h"
#include "scm.h"
#include "sock.h"
#include "socket_syscalls.h"
#include <ir0/capability.h>
#include <ir0/clock.h>
#include <ir0/compat.h>
#include <ir0/console.h>
#include <ir0/copy_user.h>
#include <ir0/err.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <ir0/ktm/fault.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/net_namespace.h>
#include <ir0/sock_inet_ioctl.h>
#include <ir0/time.h>
#include <ir0/time_user.h>
#include <ir0/timekeeping.h>
#include <string.h>

/* Linux net.core.{w,r}mem_default and _max, and SOCK_MIN_{SND,RCV}BUF. */
#define SOCK_BUF_DEFAULT 212992
#define SOCK_BUF_MAX 212992
#define SOCK_MIN_SNDBUF 4608
#define SOCK_MIN_RCVBUF 2304
/* What a *FORCE request may ask before doubling (Linux INT_MAX / 2). */
#define SOCK_BUF_FORCE_MAX 0x3fffffff

/* What sock_wait() waits for, and on which socket's queue. */
struct sock_wait_for
{
	struct socket *sock;
	poll_ready_t ready;
	void *arg;
};

static const struct file_operations sock_fops;

static struct socket *sock_of(const struct file *f)
{
	return f->private_data;
}

/*
 * Linux sockfd_lookup(): a descriptor that is not open is EBADF, one that is
 * not of a socket ENOTSOCK. The caller drops the file, also then.
 */
static int sock_fdget(int fd, struct fd *f)
{
	*f = fdget(fd);
	if (!f->word)
		return -EBADF;
	return file_is(fd_file(*f), FILE_SOCKET) ? 0 : -ENOTSOCK;
}

uint64_t sock_deadline(uint64_t timeo_ms)
{
	return timeo_ms ? ktime_get_ns() + timeo_ms * NSEC_PER_MSEC : 0;
}

static int sock_wait_ready(void *arg, poll_table *pt)
{
	struct sock_wait_for *w = arg;

	if (w->sock)
		poll_wait(NULL, &w->sock->wq, pt);
	return w->ready(w->arg, pt);
}

int sock_wait(struct socket *sock, poll_ready_t ready, void *arg,
	      uint64_t deadline)
{
	struct sock_wait_for w = { sock, ready, arg };

	if (deadline && ktime_get_ns() >= deadline)
		return -EAGAIN;
	if (poll_wait_until(sock_wait_ready, &w,
			    deadline ? deadline : (uint64_t)-1) < 0)
		return deadline ? -EINTR : -ERESTARTSYS;
	return 0;
}

/* sock_wait() for an event of the socket itself. */
static int sock_wait_event(struct file *f, unsigned int events,
			   uint64_t deadline)
{
	int64_t err;

	if (deadline && ktime_get_ns() >= deadline)
		return -EAGAIN;
	err = file_wait_event(f, events, deadline);
	if (err == -ERESTARTSYS && deadline)
		return -EINTR;
	return (int)err;
}

/*
 * Linux move_addr_to_kernel(): a length past sockaddr_storage is EINVAL, an
 * unreadable address EFAULT. What follows the address reads as zero.
 */
static int move_addr_to_kernel(const struct sockaddr *uaddr, socklen_t len,
			       union sock_kaddr *k)
{
	memset(k, 0, sizeof(*k));
	if (len > sizeof(k->raw))
		return -EINVAL;
	if (len && copy_from_user(k->raw, uaddr, len) != 0)
		return -EFAULT;
	return 0;
}

/* Linux move_addr_to_user(): what fits, and the length it would take. */
static int move_addr_to_user(const union sock_kaddr *k, int klen,
			     struct sockaddr *uaddr, socklen_t *ulen)
{
	int len;

	if (copy_from_user(&len, ulen, sizeof(len)) != 0)
		return -EFAULT;
	if (len > klen)
		len = klen;
	if (len < 0)
		return -EINVAL;
	if (len && copy_to_user(uaddr, k, (size_t)len) != 0)
		return -EFAULT;
	return copy_to_user(ulen, &klen, sizeof(klen)) != 0 ? -EFAULT : 0;
}

/* The address families socket(2) creates (Linux sock_register()). */
static const struct net_proto_family *const net_families[] = {
	&unix_family_ops,
	&inet_family_ops,
	&inet6_family_ops,
	&hci_family_ops,
	&netlink_family_ops,
	&packet_family_ops,
};

/*
 * Linux __sys_socket() and __sock_create(), in their order: the flag bits,
 * the range of the type, the family, and then what the family says.
 */
static int sock_create(int family, int type, int protocol, struct socket **res)
{
	const struct net_proto_family *pf = NULL;
	int base = type & SOCK_TYPE_MASK;
	size_t i;

	if (type & ~(SOCK_TYPE_MASK | SOCK_CLOEXEC | SOCK_NONBLOCK))
		return -EINVAL;
	for (i = 0; i < sizeof(net_families) / sizeof(net_families[0]); i++)
	{
		if (net_families[i]->family == family)
			pf = net_families[i];
	}
	if (!pf)
		return -EAFNOSUPPORT;
	if (base >= SOCK_MAX)
		return -EINVAL;
	if (KTM_FAULT_HIT("sock.create"))
		return -ENOMEM;
	return pf->create(base, protocol, res);
}

void sock_init(struct net *net, struct socket *sock, const struct proto_ops *ops, int type,
	       int protocol)
{
	get_net(net);
	sock->net = net;
	sock->ops = ops;
	sock->type = type;
	sock->protocol = protocol;
	sock->rcvstamp = 0;
	sock->rcvstampns = 0;
	sock->tstamp_new = 0;
	init_waitqueue_head(&sock->wq);
}

void sock_fini(struct socket *sock)
{
	put_net(sock->net);
}

/* A file for @sock, which is released when this is an ERR_PTR(). */
static struct file *sock_alloc_file(struct socket *sock, int type_flags)
{
	int flags = O_RDWR | ((type_flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0);
	const struct ir0_task_cred *cred = ir0_current_cred();
	struct file *f;

	sock->ino = get_next_ino();
	sock->uid = cred ? cred->euid : 0;
	sock->gid = cred ? cred->egid : 0;
	f = file_alloc(&sock_fops, sock, flags, NULL);
	if (IS_ERR(f))
		sock->ops->release(sock);
	else
		sock->file = f;
	return f;
}

/* A descriptor for the new socket @sock, which is released on failure. */
static int sock_map_fd(struct socket *sock, int type_flags)
{
	int fd = get_unused_fd_flags(0, (type_flags & SOCK_CLOEXEC) ?
					O_CLOEXEC : 0);
	struct file *f;

	if (fd < 0)
	{
		sock->ops->release(sock);
		return fd;
	}
	f = sock_alloc_file(sock, type_flags);
	if (IS_ERR(f))
	{
		put_unused_fd(fd);
		return (int)PTR_ERR(f);
	}
	fd_install(fd, f);
	return fd;
}

int64_t sys_socket(int domain, int type, int protocol)
{
	struct socket *sock;
	int err = sock_create(domain, type, protocol, &sock);

	return err ? err : sock_map_fd(sock, type);
}

/* Linux __sys_socketpair(): the numbers are out before anything is open. */
int64_t sys_socketpair(int domain, int type, int protocol, int *sv)
{
	int fd_flags = (type & SOCK_CLOEXEC) ? O_CLOEXEC : 0;
	struct file *fa = NULL;
	struct file *fb = NULL;
	struct socket *a;
	struct socket *b;
	int fd[2];
	int err;

	fd[0] = get_unused_fd_flags(0, fd_flags);
	if (fd[0] < 0)
		return fd[0];
	fd[1] = get_unused_fd_flags(0, fd_flags);
	if (fd[1] < 0)
	{
		put_unused_fd(fd[0]);
		return fd[1];
	}
	err = copy_to_user(sv, fd, sizeof(fd)) != 0 ? -EFAULT : 0;
	if (err == 0)
		err = sock_create(domain, type, protocol, &a);
	if (err != 0)
		goto out_fds;
	err = sock_create(domain, type, protocol, &b);
	if (err != 0)
	{
		a->ops->release(a);
		goto out_fds;
	}
	err = a->ops->socketpair ? a->ops->socketpair(a, b) : -EOPNOTSUPP;
	fa = sock_alloc_file(a, type);
	fb = sock_alloc_file(b, type);
	if (err == 0 && !IS_ERR(fa) && !IS_ERR(fb))
	{
		fd_install(fd[0], fa);
		fd_install(fd[1], fb);
		return 0;
	}
	if (err == 0)
		err = (int)PTR_ERR(IS_ERR(fa) ? fa : fb);
	if (!IS_ERR(fa))
		fput(fa);
	if (!IS_ERR(fb))
		fput(fb);
out_fds:
	put_unused_fd(fd[0]);
	put_unused_fd(fd[1]);
	return err;
}

int64_t sys_bind(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
	struct fd f __free(fdput) = { 0 };
	union sock_kaddr k;
	struct socket *sock;
	int err = sock_fdget(fd, &f);

	if (err == 0)
		err = move_addr_to_kernel(addr, addrlen, &k);
	if (err != 0)
		return err;
	if (addrlen < sizeof(k.sa.sa_family))
		return -EINVAL;
	sock = sock_of(fd_file(f));
	return sock->ops->bind(sock, &k, addrlen);
}

int64_t sys_connect(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
	struct fd f __free(fdput) = { 0 };
	union sock_kaddr k;
	struct socket *sock;
	int err = sock_fdget(fd, &f);

	if (err == 0)
		err = move_addr_to_kernel(addr, addrlen, &k);
	if (err != 0)
		return err;
	if (addrlen < sizeof(k.sa.sa_family))
		return -EINVAL;
	sock = sock_of(fd_file(f));
	return sock->ops->connect(sock, &k, addrlen, file_nonblock(fd_file(f)));
}

int64_t sys_listen(int fd, int backlog)
{
	struct fd f __free(fdput) = { 0 };
	struct socket *sock;
	int err = sock_fdget(fd, &f);

	if (err != 0)
		return err;
	sock = sock_of(fd_file(f));
	if (!sock->ops->listen)
		return -EOPNOTSUPP;
	err = sock->ops->listen(sock, backlog);
	if (err == 0)
		sock->listening = 1;
	return err;
}

int64_t sys_accept(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
	return sys_accept4(fd, addr, addrlen, 0);
}

/* Linux __sys_accept4(): the name is the peer's, and NULL asks for none. */
int64_t sys_accept4(int fd, struct sockaddr *addr, socklen_t *addrlen, int flags)
{
	struct fd f __free(fdput) = { 0 };
	struct file *newfile;
	struct socket *newsock;
	struct socket *sock;
	union sock_kaddr k;
	uint64_t deadline;
	int newfd;
	int err;

	if (flags & ~(SOCK_CLOEXEC | SOCK_NONBLOCK))
		return -EINVAL;
	err = sock_fdget(fd, &f);
	if (err != 0)
		return err;
	sock = sock_of(fd_file(f));
	if (!sock->ops->accept)
		return -EOPNOTSUPP;
	newfd = get_unused_fd_flags(0, (flags & SOCK_CLOEXEC) ? O_CLOEXEC : 0);
	if (newfd < 0)
		return newfd;
	deadline = sock_deadline(sock->rcvtimeo_ms);
	for (;;)
	{
		err = sock->ops->accept(sock, &newsock);
		if (err != -EAGAIN || file_nonblock(fd_file(f)))
			break;
		err = sock_wait_event(fd_file(f), POLLIN, deadline);
		if (err != 0)
			break;
	}
	if (err != 0)
	{
		put_unused_fd(newfd);
		return err;
	}
	newfile = sock_alloc_file(newsock, flags);
	if (IS_ERR(newfile))
	{
		put_unused_fd(newfd);
		return PTR_ERR(newfile);
	}
	if (addr)
	{
		err = newsock->ops->getname(newsock, &k, 1);
		if (err < 0)
			err = -ECONNABORTED;
		else
			err = move_addr_to_user(&k, err, addr, addrlen);
	}
	if (err < 0)
	{
		put_unused_fd(newfd);
		fput(newfile);
		return err;
	}
	fd_install(newfd, newfile);
	return newfd;
}

static int64_t sock_getname(int fd, struct sockaddr *addr, socklen_t *addrlen,
			    int peer)
{
	struct fd f __free(fdput) = { 0 };
	union sock_kaddr k;
	struct socket *sock;
	int err = sock_fdget(fd, &f);

	if (err != 0)
		return err;
	sock = sock_of(fd_file(f));
	err = sock->ops->getname(sock, &k, peer);
	return err < 0 ? err : move_addr_to_user(&k, err, addr, addrlen);
}

int64_t sys_getsockname(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
	return sock_getname(fd, addr, addrlen, 0);
}

int64_t sys_getpeername(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
	return sock_getname(fd, addr, addrlen, 1);
}

int64_t sys_shutdown(int fd, int how)
{
	struct fd f __free(fdput) = { 0 };
	struct socket *sock;
	int err = sock_fdget(fd, &f);

	if (err != 0)
		return err;
	if (how < SHUT_RD || how > SHUT_RDWR)
		return -EINVAL;
	sock = sock_of(fd_file(f));
	return sock->ops->shutdown ? sock->ops->shutdown(sock, how) :
				     -EOPNOTSUPP;
}

/*
 * Send @msg. A stream sends all of it unless the socket does not block, and
 * says how much once some is gone; without a reader it also is SIGPIPE,
 * unless MSG_NOSIGNAL.
 */
/* The caller as Linux scm_send() sees it: tgid, real uid and gid. */
static void sock_current_cred(struct ucred *uc)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	process_t *p = process_get_current();

	uc->pid = p ? p->tgid : 0;
	uc->uid = cred ? cred->uid : 0;
	uc->gid = cred ? cred->gid : 0;
}

static ssize_t sock_sendmsg(struct file *f, struct sock_msg *msg)
{
	struct socket *sock = sock_of(f);
	uint64_t deadline = sock_deadline(sock->sndtimeo_ms);
	ssize_t total = 0;
	ssize_t n;

	if (file_nonblock(f))
		msg->flags |= MSG_DONTWAIT;
	/* Linux scm_send(): the sender, unless SCM_CREDENTIALS named it. */
	if (!msg->has_cred)
		sock_current_cred(&msg->cred);
	msg->has_cred = 0;
	for (;;)
	{
		n = sock->ops->sendmsg(sock, msg);
		if (n == -EAGAIN && !(msg->flags & MSG_DONTWAIT))
		{
			n = sock_wait_event(f, POLLOUT, deadline);
			if (n == 0)
				continue;
		}
		if (n < 0)
			break;
		total += n;
		if (n == 0 || sock->type != SOCK_STREAM ||
		    iov_iter_count(&msg->iter) == 0)
			return total;
	}
	if (total)
		return total;
	if (n == -EPIPE && sock->type == SOCK_STREAM &&
	    !(msg->flags & MSG_NOSIGNAL))
		send_signal(process_get_current()->task.pid, SIGPIPE);
	return n;
}

/* Receive into @msg: what there is, or with MSG_WAITALL a stream's all. */
static ssize_t sock_recvmsg(struct file *f, struct sock_msg *msg)
{
	struct socket *sock = sock_of(f);
	uint64_t deadline = sock_deadline(sock->rcvtimeo_ms);
	int all = sock->type == SOCK_STREAM && (msg->flags & MSG_WAITALL) &&
		  !(msg->flags & MSG_PEEK);
	ssize_t total = 0;
	ssize_t n;

	if (file_nonblock(f))
		msg->flags |= MSG_DONTWAIT;
	for (;;)
	{
		n = sock->ops->recvmsg(sock, msg);
		if (n == -EAGAIN && !(msg->flags & MSG_DONTWAIT))
		{
			n = sock_wait_event(f, POLLIN, deadline);
			if (n == 0)
				continue;
		}
		if (n < 0)
			return total ? total : n;
		total += n;
		if (n == 0 || !all || msg->rights ||
		    iov_iter_count(&msg->iter) == 0)
			return total;
	}
}

ssize_t sys_sendto(int fd, const void *buf, size_t len, int flags,
		   const struct sockaddr *dest_addr, socklen_t addrlen)
{
	struct fd f __free(fdput) = { 0 };
	struct sock_msg msg = { .flags = flags };
	struct iovec iov;
	int err;

	/* Linux import_ubuf(): a zero length needs no buffer, NULL included. */
	if (len && !access_ok(buf, len))
		return -EFAULT;
	err = sock_fdget(fd, &f);
	if (err == 0 && dest_addr)
	{
		err = move_addr_to_kernel(dest_addr, addrlen, &msg.name);
		msg.namelen = addrlen;
	}
	if (err != 0)
		return err;
	iov_iter_init_one(&msg.iter, &iov, (void *)buf, len);
	return sock_sendmsg(fd_file(f), &msg);
}

ssize_t sys_recvfrom(int fd, void *buf, size_t len, int flags,
		     struct sockaddr *src_addr, socklen_t *addrlen)
{
	struct fd f __free(fdput) = { 0 };
	struct sock_msg msg = { .flags = flags };
	struct iovec iov;
	ssize_t n;
	int err;

	if (len && !access_ok(buf, len))
		return -EFAULT;
	err = sock_fdget(fd, &f);
	if (err != 0)
		return err;
	iov_iter_init_one(&msg.iter, &iov, buf, len);
	n = sock_recvmsg(fd_file(f), &msg);
	/* Descriptors that nobody asked for are closed. */
	scm_rights_put(msg.rights);
	if (n >= 0 && src_addr)
	{
		err = move_addr_to_user(&msg.name, (int)msg.namelen, src_addr,
					addrlen);
		if (err != 0)
			return err;
	}
	return n;
}

/*
 * The control data of @umsg: the descriptors and credentials it names, and
 * a copy of all its messages for the protocol, which the caller frees.
 */
static int sock_msg_control(const struct msghdr *umsg, struct sock_msg *msg)
{
	struct scm_rights **res = &msg->rights;
	size_t len;
	void *ctl;
	int err;

	*res = NULL;
	sock_current_cred(&msg->cred);
	msg->has_cred = 1;
	if (umsg->msg_controllen == 0)
		return 0;
	err = get_cmsgs(umsg, &ctl, &len);
	if (err != 0)
		return err;
	err = scm_rights_get(ctl, len, res, &msg->cred);
	if (err != 0)
	{
		kfree(ctl);
		return err;
	}
	msg->control = ctl;
	msg->controllen = len;
	return 0;
}

ssize_t sys_sendmsg(int fd, const struct msghdr *umsg, int flags)
{
	struct fd f __free(fdput) = { 0 };
	struct sock_msg msg = { .flags = flags };
	struct iovec fast[UIO_FASTIOV];
	struct iovec *iov = fast;
	struct msghdr m;
	ssize_t n;
	int err = sock_fdget(fd, &f);

	if (err != 0)
		return err;
	if (get_msghdr(&m, umsg) != 0)
		return -EFAULT;
	if (m.msg_iovlen > IR0_UIO_MAXIOV)
		return -EMSGSIZE;
	if (m.msg_name && m.msg_namelen)
	{
		err = move_addr_to_kernel(m.msg_name, m.msg_namelen, &msg.name);
		msg.namelen = m.msg_namelen;
	}
	if (err == 0)
		err = import_iovec(m.msg_iov, m.msg_iovlen, &iov, &msg.iter);
	if (err != 0)
		return err;
	err = sock_msg_control(&m, &msg);
	n = err ? err : sock_sendmsg(fd_file(f), &msg);
	scm_rights_put(msg.rights);
	kfree((void *)msg.control);
	kfree(iov);
	return n;
}

/*
 * Linux __sock_recv_timestamp(): when @msg came, if @sock asked for it. The
 * options without _NEW give a 32-bit program seconds of 32 bits.
 */
static int sock_recv_timestamp(const struct socket *sock, struct sock_msg *msg)
{
	const uint64_t part = msg->stamp_ns % 1000000000ULL;
	const long stamp[2] = {
		(long)(msg->stamp_ns / 1000000000ULL),
		(long)(sock->rcvstampns ? part : part / 1000ULL),
	};
	const int32_t stamp32[2] = { (int32_t)stamp[0], (int32_t)stamp[1] };

	if (!sock->rcvstamp || !msg->has_stamp)
		return 0;
	if (sock->tstamp_new)
		return put_cmsg(msg, SOL_SOCKET,
				sock->rcvstampns ? SO_TIMESTAMPNS_NEW
						 : SO_TIMESTAMP_NEW,
				sizeof(stamp), stamp);
	return put_cmsg(msg, SOL_SOCKET,
			sock->rcvstampns ? SCM_TIMESTAMPNS : SCM_TIMESTAMP,
			in_compat_syscall() ? sizeof(stamp32) : sizeof(stamp),
			in_compat_syscall() ? (const void *)stamp32 : stamp);
}

ssize_t sys_recvmsg(int fd, struct msghdr *umsg, int flags)
{
	struct fd f __free(fdput) = { 0 };
	struct sock_msg msg = { .flags = flags };
	struct iovec fast[UIO_FASTIOV];
	struct iovec *iov = fast;
	struct msghdr m;
	size_t ctl_len;
	ssize_t n;
	int err = sock_fdget(fd, &f);

	if (err != 0)
		return err;
	if (get_msghdr(&m, umsg) != 0)
		return -EFAULT;
	if (m.msg_iovlen > IR0_UIO_MAXIOV)
		return -EMSGSIZE;
	err = import_iovec(m.msg_iov, m.msg_iovlen, &iov, &msg.iter);
	if (err != 0)
		return err;
	ctl_len = m.msg_controllen;
	msg.ctl = &m;
	n = sock_recvmsg(fd_file(f), &msg);
	kfree(iov);
	if (n < 0)
		return n;
	/*
	 * Linux scm_recv_unix(): the timestamp first, then credentials,
	 * then the descriptors. Only a datagram stamps.
	 */
	err = sock_recv_timestamp(sock_of(fd_file(f)), &msg);
	if (err != 0)
	{
		scm_rights_put(msg.rights);
		return err;
	}
	if (sock_of(fd_file(f))->passcred && msg.has_cred)
		msg.out_flags |= scm_creds_put(&msg.cred, &m);
	if (msg.rights)
	{
		msg.out_flags |= scm_rights_install(msg.rights, &m,
			(flags & MSG_CMSG_CLOEXEC) ? O_CLOEXEC : 0);
		scm_rights_put(msg.rights);
	}
	if (m.msg_name)
		err = move_addr_to_user(&msg.name, (int)msg.namelen, m.msg_name,
					msghdr_namelen(umsg));
	/* How much of the control buffer was used. */
	ctl_len -= m.msg_controllen;
	msg.out_flags |= flags & MSG_CMSG_CLOEXEC;
	if (err == 0)
		err = put_msghdr(umsg, msg.out_flags, ctl_len);
	return err ? err : n;
}

/*
 * Linux __sys_sendmmsg(): sendmsg(2) of each message in turn, its length in
 * msg_len. A failure after the first message ends the batch with the count
 * sent; the next call reports it.
 */
int64_t sys_sendmmsg(int fd, struct mmsghdr *vec, unsigned int vlen, int flags)
{
	unsigned int i, len;
	ssize_t n;

	if (vlen > IR0_UIO_MAXIOV)
		vlen = IR0_UIO_MAXIOV;
	for (i = 0; i < vlen; i++)
	{
		n = sys_sendmsg(fd, mmsghdr_at(vec, i), flags);
		if (n < 0)
			return i ? (int64_t)i : n;
		len = (unsigned int)n;
		if (put_msg_len(vec, i, len) != 0)
			return i ? (int64_t)i : -EFAULT;
	}
	return i;
}

/*
 * Linux do_recvmmsg(): recvmsg(2) into each message in turn. MSG_WAITFORONE
 * waits for the first only; @timeout, checked between messages, ends the
 * batch and is updated to what is left of it.
 */
int64_t sys_recvmmsg(int fd, struct mmsghdr *vec, unsigned int vlen, int flags,
		     struct timespec *timeout)
{
	struct timespec ts;
	uint64_t end = 0, now;
	unsigned int i, len;
	ssize_t n = 0;

	if (timeout)
	{
		if (get_timespec64(&ts, timeout) != 0)
			return -EFAULT;
		if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L)
			return -EINVAL;
		end = ktime_get_ns() + (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
	}
	if (vlen > IR0_UIO_MAXIOV)
		vlen = IR0_UIO_MAXIOV;
	for (i = 0; i < vlen; i++)
	{
		n = sys_recvmsg(fd, mmsghdr_at(vec, i), flags);
		if (n < 0)
			break;
		len = (unsigned int)n;
		if (put_msg_len(vec, i, len) != 0)
		{
			n = -EFAULT;
			break;
		}
		if (flags & MSG_WAITFORONE)
			flags |= MSG_DONTWAIT;
		if (timeout && ktime_get_ns() >= end)
		{
			i++;
			break;
		}
	}
	if (timeout)
	{
		now = ktime_get_ns();
		now = now < end ? end - now : 0;
		ts.tv_sec = (long)(now / 1000000000ULL);
		ts.tv_nsec = (long)(now % 1000000000ULL);
		if (put_timespec64(&ts, timeout) != 0 && i == 0)
			return -EFAULT;
	}
	return i ? (int64_t)i : n;
}

/*
 * Linux sock_setsockopt() SO_SNDBUF and kin: the request, as unsigned, at
 * most net.core.*mem_max unless @force (CAP_NET_ADMIN), is kept doubled
 * for the bookkeeping overhead, and never below @min.
 */
static int sock_set_buf(int *buf, int force, int min, const void *val, socklen_t len)
{
	int req;

	if (len < sizeof(int))
		return -EINVAL;
	if (force && !capable(CAP_NET_ADMIN))
		return -EPERM;
	req = *(const int *)val;
	if (force)
		req = req < SOCK_BUF_FORCE_MAX ? req : SOCK_BUF_FORCE_MAX;
	else if ((unsigned int)req > SOCK_BUF_MAX)
		req = SOCK_BUF_MAX;
	*buf = req * 2 > min ? req * 2 : min;
	return 0;
}

static int sock_set_timeout(uint64_t *timeo_ms, const void *val, socklen_t len)
{
	struct timeval tv;

	if (len < sizeof(tv))
		return -EINVAL;
	memcpy(&tv, val, sizeof(tv));
	if (tv.tv_usec < 0 || tv.tv_usec >= 1000000)
		return -EDOM;
	/* Linux: a negative time is already over. */
	*timeo_ms = tv.tv_sec < 0 ? 1 :
		(uint64_t)tv.tv_sec * 1000U + ((uint64_t)tv.tv_usec + 999U) / 1000U;
	return 0;
}

/*
 * Linux sock_setsockopt() SO_LINGER: off keeps the time, as getsockopt(2)
 * shows; a time past what fits in seconds is the longest.
 */
static int sock_set_linger(struct socket *sock, const void *val, socklen_t len)
{
	struct linger l;

	if (len < sizeof(l))
		return -EINVAL;
	memcpy(&l, val, sizeof(l));
	sock->linger_on = l.l_onoff != 0;
	if (l.l_onoff)
		sock->linger_secs = l.l_linger < 0 ? INT32_MAX : l.l_linger;
	return 0;
}

int64_t sys_setsockopt(int fd, int level, int optname, const void *optval,
		       socklen_t optlen)
{
	struct fd f __free(fdput) = { 0 };
	uint8_t val[SOCK_OPTVAL_MAX] = { 0 };
	struct socket *sock;
	int err = sock_fdget(fd, &f);

	if (err != 0)
		return err;
	if ((int)optlen < 0)
		return -EINVAL;
	if (optlen > sizeof(val))
		optlen = sizeof(val);
	if (optlen && copy_from_user(val, optval, optlen) != 0)
		return -EFAULT;
	err = sockopt_from_compat(level, optname, val, sizeof(val), &optlen);
	if (err != 0)
		return err;
	sock = sock_of(fd_file(f));
	if (level == SOL_SOCKET)
	{
		switch (optname)
		{
		case SO_REUSEADDR:
			if (optlen < sizeof(int))
				return -EINVAL;
			sock->reuseaddr = *(int *)val != 0;
			return 0;
		case SO_PASSCRED:
			if (optlen < sizeof(int))
				return -EINVAL;
			sock->passcred = *(int *)val != 0;
			return 0;
		case SO_TIMESTAMP:
		case SO_TIMESTAMP_NEW:
		case SO_TIMESTAMPNS:
		case SO_TIMESTAMPNS_NEW:
			/* Linux sock_set_timestamp(): one of the four names turns it on. */
			if (optlen < sizeof(int))
				return -EINVAL;
			sock->rcvstamp = *(int *)val != 0;
			sock->rcvstampns = sock->rcvstamp &&
				(optname == SO_TIMESTAMPNS ||
				 optname == SO_TIMESTAMPNS_NEW);
			sock->tstamp_new = sock->rcvstamp &&
				(optname == SO_TIMESTAMP_NEW ||
				 optname == SO_TIMESTAMPNS_NEW);
			return 0;
		case SO_KEEPALIVE:
		case SO_OOBINLINE:
			if (optlen < sizeof(int))
				return -EINVAL;
			*(optname == SO_KEEPALIVE ? &sock->keepalive : &sock->oobinline) =
				*(int *)val != 0;
			if (optname == SO_KEEPALIVE && sock->ops->keepalive)
				sock->ops->keepalive(sock, sock->keepalive);
			return 0;
		case SO_LINGER:
			return sock_set_linger(sock, val, optlen);
		case SO_SNDBUF:
		case SO_SNDBUFFORCE:
			return sock_set_buf(&sock->sndbuf, optname == SO_SNDBUFFORCE,
					    SOCK_MIN_SNDBUF, val, optlen);
		case SO_RCVBUF:
		case SO_RCVBUFFORCE:
			return sock_set_buf(&sock->rcvbuf, optname == SO_RCVBUFFORCE,
					    SOCK_MIN_RCVBUF, val, optlen);
		case SO_RCVTIMEO:
		case SO_RCVTIMEO_NEW:
			return sock_set_timeout(&sock->rcvtimeo_ms, val, optlen);
		case SO_SNDTIMEO:
		case SO_SNDTIMEO_NEW:
			return sock_set_timeout(&sock->sndtimeo_ms, val, optlen);
		default:
			break;
		}
	}
	return sock->ops->setsockopt ?
		sock->ops->setsockopt(sock, level, optname, val, optlen) :
		-ENOPROTOOPT;
}

/* The options every socket has. -ENOPROTOOPT: ask the family. */
static int sock_common_getsockopt(struct socket *sock, int name, void *val,
				  socklen_t *len)
{
	struct linger l;
	struct timeval tv;
	uint64_t ms;
	int v;

	switch (name)
	{
	case SO_TYPE:
		v = sock->type;
		break;
	case SO_DOMAIN:
		v = sock->ops->family;
		break;
	case SO_PROTOCOL:
		v = sock->protocol;
		break;
	case SO_REUSEADDR:
		v = sock->reuseaddr;
		break;
	case SO_ACCEPTCONN:
		v = sock->listening;
		break;
	case SO_PASSCRED:
		v = sock->passcred;
		break;
	case SO_TIMESTAMP:
		v = sock->rcvstamp && !sock->tstamp_new && !sock->rcvstampns;
		break;
	case SO_TIMESTAMPNS:
		v = sock->rcvstampns && !sock->tstamp_new;
		break;
	case SO_TIMESTAMP_NEW:
		v = sock->rcvstamp && sock->tstamp_new && !sock->rcvstampns;
		break;
	case SO_TIMESTAMPNS_NEW:
		v = sock->rcvstampns && sock->tstamp_new;
		break;
	case SO_KEEPALIVE:
		v = sock->keepalive;
		break;
	case SO_OOBINLINE:
		v = sock->oobinline;
		break;
	case SO_LINGER:
		l.l_onoff = sock->linger_on;
		l.l_linger = sock->linger_secs;
		if (*len > sizeof(l))
			*len = sizeof(l);
		memcpy(val, &l, *len);
		return 0;
	case SO_SNDBUF:
		v = sock->sndbuf ? sock->sndbuf : SOCK_BUF_DEFAULT;
		break;
	case SO_RCVBUF:
		v = sock->rcvbuf ? sock->rcvbuf : SOCK_BUF_DEFAULT;
		break;
	case SO_ERROR:
		v = sock->ops->take_error ? sock->ops->take_error(sock) : 0;
		break;
	case SO_RCVTIMEO:
	case SO_RCVTIMEO_NEW:
	case SO_SNDTIMEO:
	case SO_SNDTIMEO_NEW:
		ms = name == SO_RCVTIMEO || name == SO_RCVTIMEO_NEW ?
			sock->rcvtimeo_ms : sock->sndtimeo_ms;
		tv.tv_sec = (time_t)(ms / 1000U);
		tv.tv_usec = (suseconds_t)(ms % 1000U) * 1000;
		if (*len > sizeof(tv))
			*len = sizeof(tv);
		memcpy(val, &tv, *len);
		return 0;
	default:
		return -ENOPROTOOPT;
	}
	if (*len > sizeof(v))
		*len = sizeof(v);
	memcpy(val, &v, *len);
	return 0;
}

int64_t sys_getsockopt(int fd, int level, int optname, void *optval,
		       socklen_t *optlen)
{
	struct fd f __free(fdput) = { 0 };
	uint8_t val[SOCK_OPTVAL_MAX] = { 0 };
	struct socket *sock;
	socklen_t want;
	socklen_t len;
	int err = sock_fdget(fd, &f);

	if (err != 0)
		return err;
	if (copy_from_user(&len, optlen, sizeof(len)) != 0)
		return -EFAULT;
	if ((int)len < 0)
		return -EINVAL;
	if (len > sizeof(val))
		len = sizeof(val);
	want = len;
	len = sockopt_native_len(level, optname, len);
	sock = sock_of(fd_file(f));
	err = level == SOL_SOCKET ?
		sock_common_getsockopt(sock, optname, val, &len) : -ENOPROTOOPT;
	if (err == -ENOPROTOOPT && sock->ops->getsockopt)
		err = sock->ops->getsockopt(sock, level, optname, val, &len);
	if (err != 0)
		return err;
	sockopt_to_compat(level, optname, val, &len);
	if (len > want)
		len = want;
	if (copy_to_user(optval, val, len) != 0 ||
	    copy_to_user(optlen, &len, sizeof(len)) != 0)
		return -EFAULT;
	return 0;
}

/*
 * Linux sock_read_iter() and sock_write_iter(): recvmsg(2) and sendmsg(2)
 * with no address and no flags. Reading nothing is 0; writing nothing sends
 * an empty datagram.
 */
static int64_t sock_file_read(struct file *f, struct iov_iter *to)
{
	struct sock_msg msg = { .iter = *to };
	ssize_t n;

	if (iov_iter_count(to) == 0)
		return 0;
	n = sock_recvmsg(f, &msg);
	scm_rights_put(msg.rights);
	return n;
}

static int64_t sock_file_write(struct file *f, struct iov_iter *from)
{
	struct sock_msg msg = { .iter = *from };

	return sock_sendmsg(f, &msg);
}

static unsigned int sock_file_poll(struct file *f, poll_table *pt)
{
	struct socket *sock = sock_of(f);

	poll_wait(f, &sock->wq, pt);
	return sock->ops->poll(sock);
}

/* FIONREAD, and the interface ioctls of netdevice(7), on any socket. */
static int64_t sock_file_ioctl(struct file *f, uint32_t request, void *arg)
{
	struct socket *sock = sock_of(f);
	int n;

	if (sock->ops->ioctl)
		return sock->ops->ioctl(sock, request, arg);
	if (request != IR0_CONSOLE_FIONREAD || !sock->ops->readable)
		return sock_inet_ioctl(sock->net, request, arg);
	n = sock->ops->readable(sock);
	return copy_to_user(arg, &n, sizeof(n)) != 0 ? -EFAULT : 0;
}

static void sock_file_release(struct file *f)
{
	struct socket *sock = sock_of(f);

	sock->ops->release(sock);
}

/* Linux sock_alloc(): an inode of sockfs, S_IFSOCK 0777, of its owner. */
static int sock_file_getattr(struct file *f, stat_t *st)
{
	struct socket *sock = sock_of(f);

	memset(st, 0, sizeof(*st));
	st->st_mode = S_IFSOCK | 0777;
	st->st_nlink = 1;
	st->st_ino = sock->ino;
	st->st_uid = sock->uid;
	st->st_gid = sock->gid;
	st->st_blksize = PAGE_SIZE_4KB;
	return 0;
}

static int sock_file_dname(struct file *f, char *buf, size_t count)
{
	return snprintf(buf, count, "socket:[%llu]",
			(unsigned long long)sock_of(f)->ino);
}

static const struct file_operations sock_fops = {
	.type = FILE_SOCKET,
	.name = "socket",
	.read_iter = sock_file_read,
	.write_iter = sock_file_write,
	.poll = sock_file_poll,
	.ioctl = sock_file_ioctl,
	.release = sock_file_release,
	.getattr = sock_file_getattr,
	.dname = sock_file_dname,
};
