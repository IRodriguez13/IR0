/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: net_compat.c
 * Description: IR0 kernel source/header file
 */

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Networking compatibility stubs
 *
 * Fallbacks linked instead of net/dev.c when networking is disabled.
 */

#include "socket_syscalls.h"
#include <ir0/errno.h>
#include <ir0/net.h>
#include <ir0/net_namespace.h>
#include <ir0/netdevice.h>
#include <ir0/rtnetlink.h>
#include <ir0/sock_proc.h>
#include <ir0/user_namespace.h>

void net_stack_poll(void)
{
}

bool net_stack_needs_poll(void)
{
    return false;
}

int net_stack_get_irq_line(void)
{
    return -1;
}

void net_stack_handle_irq(uint8_t irq)
{
    (void)irq;
}

struct net_device *first_net_device(const struct net *net)
{
    (void)net;
    return (struct net_device *)0;
}

/* The one network namespace there is, with nothing in it. */
struct net init_net = {
	.count = { ATOMIC_INIT(1) },
	.ns = { .inum = PROC_NET_INIT_INO, .ops = &netns_operations,
	        .user_ns = &init_user_ns },
};

void get_net(struct net *net)
{
	(void)net;
}

void put_net(struct net *net)
{
	(void)net;
}

struct net *current_net(void)
{
	return &init_net;
}

struct net *task_get_net(struct process *task)
{
	(void)task;
	return &init_net;
}

/* Linux without CONFIG_NET_NS. */
int copy_net_ns(unsigned long flags, struct user_namespace *user_ns,
		struct net *old, struct net **out)
{
	(void)user_ns;
	*out = old;
	return flags & CLONE_NEWNET ? -EINVAL : 0;
}

static struct ns_common *netns_get(struct process *task)
{
	(void)task;
	return &init_net.ns;
}

static void netns_put(struct ns_common *ns)
{
	(void)ns;
}

static int netns_install(struct nsproxy *nsproxy, struct ns_common *new)
{
	(void)nsproxy;
	(void)new;
	return 0;
}

const struct proc_ns_operations netns_operations = {
	.name = "net",
	.type = CLONE_NEWNET,
	.get = netns_get,
	.put = netns_put,
	.install = netns_install,
};

/* Linux without CONFIG_NET: the socket calls are sys_ni_syscall. */
int64_t compat_sys_socketcall(int call, const uint32_t *uargs)
{
	(void)call;
	(void)uargs;
	return -ENOSYS;
}

int64_t sys_socket(int domain, int type, int protocol)
{
	(void)domain;
	(void)type;
	(void)protocol;
	return -ENOSYS;
}

int64_t sys_socketpair(int domain, int type, int protocol, int *sv)
{
	(void)domain;
	(void)type;
	(void)protocol;
	(void)sv;
	return -ENOSYS;
}

int64_t sys_bind(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
	(void)fd;
	(void)addr;
	(void)addrlen;
	return -ENOSYS;
}

int64_t sys_connect(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
	(void)fd;
	(void)addr;
	(void)addrlen;
	return -ENOSYS;
}

int64_t sys_listen(int fd, int backlog)
{
	(void)fd;
	(void)backlog;
	return -ENOSYS;
}

int64_t sys_accept(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
	return sys_accept4(fd, addr, addrlen, 0);
}

int64_t sys_accept4(int fd, struct sockaddr *addr, socklen_t *addrlen, int flags)
{
	(void)fd;
	(void)addr;
	(void)addrlen;
	(void)flags;
	return -ENOSYS;
}

int64_t sys_getsockname(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
	(void)fd;
	(void)addr;
	(void)addrlen;
	return -ENOSYS;
}

int64_t sys_getpeername(int fd, struct sockaddr *addr, socklen_t *addrlen)
{
	(void)fd;
	(void)addr;
	(void)addrlen;
	return -ENOSYS;
}

int64_t sys_shutdown(int fd, int how)
{
	(void)fd;
	(void)how;
	return -ENOSYS;
}

ssize_t sys_sendto(int fd, const void *buf, size_t len, int flags,
		   const struct sockaddr *dest_addr, socklen_t addrlen)
{
	(void)fd;
	(void)buf;
	(void)len;
	(void)flags;
	(void)dest_addr;
	(void)addrlen;
	return -ENOSYS;
}

ssize_t sys_recvfrom(int fd, void *buf, size_t len, int flags,
		     struct sockaddr *src_addr, socklen_t *addrlen)
{
	(void)fd;
	(void)buf;
	(void)len;
	(void)flags;
	(void)src_addr;
	(void)addrlen;
	return -ENOSYS;
}

ssize_t sys_sendmsg(int fd, const struct msghdr *msg, int flags)
{
	(void)fd;
	(void)msg;
	(void)flags;
	return -ENOSYS;
}

ssize_t sys_recvmsg(int fd, struct msghdr *msg, int flags)
{
	(void)fd;
	(void)msg;
	(void)flags;
	return -ENOSYS;
}

int64_t sys_setsockopt(int fd, int level, int optname, const void *optval,
		       socklen_t optlen)
{
	(void)fd;
	(void)level;
	(void)optname;
	(void)optval;
	(void)optlen;
	return -ENOSYS;
}

int64_t sys_getsockopt(int fd, int level, int optname, void *optval,
		       socklen_t *optlen)
{
	(void)fd;
	(void)level;
	(void)optname;
	(void)optval;
	(void)optlen;
	return -ENOSYS;
}

int sock_unix_walk(const struct net *net, int (*cb)(const struct sock_unix_snap *s, void *ctx),
		   void *ctx)
{
	(void)net;
	(void)cb;
	(void)ctx;
	return 0;
}

int sock_tcp_walk(const struct net *net, int family, int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx)
{
	(void)net;
	(void)family;
	(void)cb;
	(void)ctx;
	return 0;
}

int sock_udp_walk(const struct net *net, int family, int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx)
{
	(void)net;
	(void)family;
	(void)cb;
	(void)ctx;
	return 0;
}

int sock_raw_walk(const struct net *net, int family, int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx)
{
	(void)net;
	(void)family;
	(void)cb;
	(void)ctx;
	return 0;
}

/* No network core: no lo. */
int net_dev_init(void)
{
	return 0;
}

