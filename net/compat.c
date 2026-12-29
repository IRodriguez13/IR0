/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: compat.c
 * Description: The structures of the socket calls of either ABI (Linux net/compat.c).
 */

#include "compat.h"
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/time.h>
#include <stdbool.h>
#include <string.h>

/* The most control data of one message (Linux net.core.optmem_max). */
#define SOCK_OPTMEM_MAX 131072
/* A struct cmsghdr without data grows from 12 bytes to 16, and no more. */
#define CMSG_GROWTH 2U
/* socketcall(2) passes six arguments at most. */
#define SOCKETCALL_ARGS 6

/* The calls of socketcall(2) (uapi/linux/net.h). */
enum
{
	SYS_SOCKET = 1,
	SYS_BIND,
	SYS_CONNECT,
	SYS_LISTEN,
	SYS_ACCEPT,
	SYS_GETSOCKNAME,
	SYS_GETPEERNAME,
	SYS_SOCKETPAIR,
	SYS_SEND,
	SYS_RECV,
	SYS_SENDTO,
	SYS_RECVFROM,
	SYS_SHUTDOWN,
	SYS_SETSOCKOPT,
	SYS_GETSOCKOPT,
	SYS_SENDMSG,
	SYS_RECVMSG,
	SYS_ACCEPT4,
	SYS_RECVMMSG,
	SYS_SENDMMSG,
};

struct compat_msghdr
{
	compat_uptr_t msg_name;
	uint32_t msg_namelen;
	compat_uptr_t msg_iov;
	uint32_t msg_iovlen;
	compat_uptr_t msg_control;
	uint32_t msg_controllen;
	int32_t msg_flags;
};

struct compat_mmsghdr
{
	struct compat_msghdr msg_hdr;
	uint32_t msg_len;
};

struct compat_cmsghdr
{
	uint32_t cmsg_len;
	int32_t cmsg_level;
	int32_t cmsg_type;
};

struct old_timeval32
{
	int32_t tv_sec;
	int32_t tv_usec;
};

/* struct sock_fprog of SO_ATTACH_FILTER. */
struct sock_fprog
{
	uint16_t len;
	void *filter;
};

struct compat_sock_fprog
{
	uint16_t len;
	compat_uptr_t filter;
};

int get_msghdr(struct msghdr *msg, const struct msghdr *umsg)
{
	struct compat_msghdr cmsg;

	if (!in_compat_syscall())
		return copy_from_user(msg, umsg, sizeof(*msg)) != 0 ? -EFAULT : 0;
	if (copy_from_user(&cmsg, umsg, sizeof(cmsg)) != 0)
		return -EFAULT;
	msg->msg_name = compat_ptr(cmsg.msg_name);
	msg->msg_namelen = cmsg.msg_namelen;
	msg->msg_iov = compat_ptr(cmsg.msg_iov);
	msg->msg_iovlen = cmsg.msg_iovlen;
	msg->msg_control = compat_ptr(cmsg.msg_control);
	msg->msg_controllen = cmsg.msg_controllen;
	msg->msg_flags = cmsg.msg_flags;
	return 0;
}

int put_msghdr(struct msghdr *umsg, int flags, size_t controllen)
{
	struct compat_msghdr *cmsg = (struct compat_msghdr *)umsg;
	const uint32_t compat_len = (uint32_t)controllen;
	int err;

	if (in_compat_syscall())
		err = copy_to_user(&cmsg->msg_flags, &flags, sizeof(flags)) != 0 ||
		      copy_to_user(&cmsg->msg_controllen, &compat_len,
				   sizeof(compat_len)) != 0;
	else
		err = copy_to_user(&umsg->msg_flags, &flags, sizeof(flags)) != 0 ||
		      copy_to_user(&umsg->msg_controllen, &controllen,
				   sizeof(controllen)) != 0;
	return err ? -EFAULT : 0;
}

socklen_t *msghdr_namelen(struct msghdr *umsg)
{
	if (in_compat_syscall())
		return &((struct compat_msghdr *)umsg)->msg_namelen;
	return &umsg->msg_namelen;
}

struct msghdr *mmsghdr_at(struct mmsghdr *vec, unsigned int i)
{
	if (in_compat_syscall())
		return (struct msghdr *)((struct compat_mmsghdr *)vec + i);
	return &vec[i].msg_hdr;
}

int put_msg_len(struct mmsghdr *vec, unsigned int i, unsigned int len)
{
	void *to = &vec[i].msg_len;

	if (in_compat_syscall())
		to = &((struct compat_mmsghdr *)vec)[i].msg_len;
	return copy_to_user(to, &len, sizeof(len)) != 0 ? -EFAULT : 0;
}

/* The bytes of @msg's control buffer as they are, in one to kfree(). */
static int dup_control(const struct msghdr *msg, void **ctl)
{
	void *buf;

	if (msg->msg_controllen > SOCK_OPTMEM_MAX)
		return -ENOBUFS;
	buf = kmalloc(msg->msg_controllen);
	if (!buf)
		return -ENOBUFS;
	if (copy_from_user(buf, msg->msg_control, msg->msg_controllen) != 0)
	{
		kfree(buf);
		return -EFAULT;
	}
	*ctl = buf;
	return 0;
}

int get_cmsgs(const struct msghdr *msg, void **ctl, size_t *len)
{
	size_t room;
	void *compat;
	void *buf;
	int ret = dup_control(msg, &compat);

	if (ret != 0)
		return ret;
	if (!in_compat_syscall())
	{
		*ctl = compat;
		*len = msg->msg_controllen;
		return 0;
	}
	room = msg->msg_controllen * CMSG_GROWTH;
	buf = kmalloc(room);
	ret = buf ? cmsgs_from_compat(compat, msg->msg_controllen, buf, room)
		  : -ENOBUFS;
	kfree(compat);
	if (ret < 0)
	{
		kfree(buf);
		return ret;
	}
	*ctl = buf;
	*len = (size_t)ret;
	return 0;
}

size_t cmsg_header_bytes(void)
{
	return in_compat_syscall() ? sizeof(struct compat_cmsghdr)
				   : IR0_CMSG_LEN(0);
}

size_t cmsg_space_bytes(size_t len)
{
	size_t align = in_compat_syscall() ? sizeof(uint32_t) : sizeof(size_t);

	return (cmsg_header_bytes() + len + align - 1) & ~(align - 1);
}

int put_cmsghdr(void *uctl, int level, int type, size_t len)
{
	const struct cmsghdr cmsg = {
		.cmsg_len = IR0_CMSG_LEN(len),
		.cmsg_level = level,
		.cmsg_type = type,
	};
	const struct compat_cmsghdr compat = {
		.cmsg_len = (uint32_t)(sizeof(compat) + len),
		.cmsg_level = level,
		.cmsg_type = type,
	};

	if (in_compat_syscall())
		return copy_to_user(uctl, &compat, sizeof(compat)) != 0 ? -EFAULT : 0;
	return copy_to_user(uctl, &cmsg, sizeof(cmsg)) != 0 ? -EFAULT : 0;
}

/* The old names of the times: those of SO_RCVTIMEO_NEW are the same. */
static bool sockopt_has_timeval32(int level, int optname)
{
	return in_compat_syscall() && level == SOL_SOCKET &&
	       (optname == SO_RCVTIMEO || optname == SO_SNDTIMEO);
}

int sockopt_from_compat(int level, int optname, uint8_t *val, size_t size,
			socklen_t *len)
{
	struct compat_sock_fprog cprog;
	struct old_timeval32 tv32;
	struct sock_fprog prog;
	struct timeval tv;

	if (sockopt_has_timeval32(level, optname))
	{
		if (*len < sizeof(tv32) || size < sizeof(tv))
			return -EINVAL;
		memcpy(&tv32, val, sizeof(tv32));
		tv.tv_sec = tv32.tv_sec;
		tv.tv_usec = tv32.tv_usec;
		memcpy(val, &tv, sizeof(tv));
		*len = sizeof(tv);
	}
	else if (in_compat_syscall() && level == SOL_SOCKET &&
		 optname == SO_ATTACH_FILTER)
	{
		if (*len != sizeof(cprog) || size < sizeof(prog))
			return -EINVAL;
		memcpy(&cprog, val, sizeof(cprog));
		memset(&prog, 0, sizeof(prog));
		prog.len = cprog.len;
		prog.filter = compat_ptr(cprog.filter);
		memcpy(val, &prog, sizeof(prog));
		*len = sizeof(prog);
	}
	return 0;
}

socklen_t sockopt_native_len(int level, int optname, socklen_t len)
{
	return sockopt_has_timeval32(level, optname) ?
		(socklen_t)sizeof(struct timeval) : len;
}

void sockopt_to_compat(int level, int optname, uint8_t *val, socklen_t *len)
{
	struct old_timeval32 tv32;
	struct timeval tv;

	if (!sockopt_has_timeval32(level, optname))
		return;
	memcpy(&tv, val, sizeof(tv));
	tv32.tv_sec = (int32_t)tv.tv_sec;
	tv32.tv_usec = (int32_t)tv.tv_usec;
	memcpy(val, &tv32, sizeof(tv32));
	if (*len > sizeof(tv32))
		*len = sizeof(tv32);
}

/* A call of socketcall(2) with its arguments; the pointers are 32-bit ones. */
static int64_t socketcall_run(int call, const uint32_t *a)
{
	void *p1 = compat_ptr(a[1]);

	switch (call)
	{
	case SYS_SOCKET:
		return sys_socket((int)a[0], (int)a[1], (int)a[2]);
	case SYS_BIND:
		return sys_bind((int)a[0], p1, a[2]);
	case SYS_CONNECT:
		return sys_connect((int)a[0], p1, a[2]);
	case SYS_LISTEN:
		return sys_listen((int)a[0], (int)a[1]);
	case SYS_ACCEPT:
		return sys_accept((int)a[0], p1, compat_ptr(a[2]));
	case SYS_GETSOCKNAME:
		return sys_getsockname((int)a[0], p1, compat_ptr(a[2]));
	case SYS_GETPEERNAME:
		return sys_getpeername((int)a[0], p1, compat_ptr(a[2]));
	case SYS_SOCKETPAIR:
		return sys_socketpair((int)a[0], (int)a[1], (int)a[2],
				      compat_ptr(a[3]));
	case SYS_SEND:
		return sys_sendto((int)a[0], p1, a[2], (int)a[3], NULL, 0);
	case SYS_RECV:
		return sys_recvfrom((int)a[0], p1, a[2], (int)a[3], NULL, NULL);
	case SYS_SENDTO:
		return sys_sendto((int)a[0], p1, a[2], (int)a[3],
				  compat_ptr(a[4]), a[5]);
	case SYS_RECVFROM:
		return sys_recvfrom((int)a[0], p1, a[2], (int)a[3],
				    compat_ptr(a[4]), compat_ptr(a[5]));
	case SYS_SHUTDOWN:
		return sys_shutdown((int)a[0], (int)a[1]);
	case SYS_SETSOCKOPT:
		return sys_setsockopt((int)a[0], (int)a[1], (int)a[2],
				      compat_ptr(a[3]), a[4]);
	case SYS_GETSOCKOPT:
		return sys_getsockopt((int)a[0], (int)a[1], (int)a[2],
				      compat_ptr(a[3]), compat_ptr(a[4]));
	case SYS_SENDMSG:
		return sys_sendmsg((int)a[0], p1, (int)a[2]);
	case SYS_RECVMSG:
		return sys_recvmsg((int)a[0], p1, (int)a[2]);
	case SYS_ACCEPT4:
		return sys_accept4((int)a[0], p1, compat_ptr(a[2]), (int)a[3]);
	case SYS_RECVMMSG:
		return sys_recvmmsg((int)a[0], p1, a[2], (int)a[3],
				    compat_ptr(a[4]));
	case SYS_SENDMMSG:
		return sys_sendmmsg((int)a[0], p1, a[2], (int)a[3]);
	default:
		return -EINVAL;
	}
}

int64_t compat_sys_socketcall(int call, const uint32_t *uargs)
{
	/* By the number of the call, from SYS_SOCKET on. */
	static const uint8_t nargs[] = {
		0, 3, 3, 3, 2, 3, 3, 3, 4, 4, 4, 6, 6, 2, 5, 5, 3, 3, 4, 5, 4,
	};
	uint32_t args[SOCKETCALL_ARGS] = { 0 };

	if (call < SYS_SOCKET || call >= (int)sizeof(nargs))
		return -EINVAL;
	if (copy_from_user(args, uargs, nargs[call] * sizeof(args[0])) != 0)
		return -EFAULT;
	return socketcall_run(call, args);
}
