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
#include <ir0/netdevice.h>
#include <ir0/rtnetlink.h>
#include <ir0/sock_proc.h>

void net_stack_poll(void)
{
}

int net_stack_get_irq_line(void)
{
    return -1;
}

void net_stack_handle_irq(uint8_t irq)
{
    (void)irq;
}

struct net_device *first_net_device(void)
{
    return (struct net_device *)0;
}

/* Socket ioctls look interfaces up by name; without a stack there are none. */
struct net_device *dev_get_by_name(const char *name)
{
    (void)name;
    return (struct net_device *)0;
}

int dev_change_flags(struct net_device *dev, unsigned int flags)
{
    (void)dev;
    (void)flags;
    return -ENODEV;
}

int dev_set_mtu(struct net_device *dev, int new_mtu)
{
    (void)dev;
    (void)new_mtu;
    return -ENODEV;
}

int dev_set_mac_address(struct net_device *dev, const uint8_t *addr)
{
    (void)dev;
    (void)addr;
    return -ENODEV;
}

/* Linux without CONFIG_NET: the socket calls are sys_ni_syscall. */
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

int sock_unix_walk(int (*cb)(const struct sock_unix_snap *s, void *ctx),
		   void *ctx)
{
	(void)cb;
	(void)ctx;
	return 0;
}

int sock_tcp_walk(int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx)
{
	(void)cb;
	(void)ctx;
	return 0;
}

int sock_udp_walk(int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx)
{
	(void)cb;
	(void)ctx;
	return 0;
}

int sock_raw_walk(int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx)
{
	(void)cb;
	(void)ctx;
	return 0;
}

/* No network core: no lo, no interfaces for rtnetlink to describe. */
int net_dev_init(void)
{
	return 0;
}

int rtnl_link_at(unsigned int index, struct rtnl_link_info *out)
{
	(void)index;
	(void)out;
	return -1;
}

int rtnl_addr_at(unsigned int index, struct rtnl_addr_info *out)
{
	(void)index;
	(void)out;
	return -1;
}

int netlink_deliver(void *sink, const uint8_t *msg, size_t len)
{
	(void)sink;
	(void)msg;
	(void)len;
	return -ENOSYS;
}
