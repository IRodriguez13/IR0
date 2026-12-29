/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The structures of the socket calls in user memory, of either ABI (Linux
 * net/compat.c). Where there is no 32-bit ABI they are plain copies.
 */

#pragma once

#include "socket_syscalls.h"
#include <ir0/socket.h>
#include <stddef.h>
#include <stdint.h>

/* The header @umsg of sendmsg(2) and recvmsg(2). 0 or -EFAULT. */
int get_msghdr(struct msghdr *msg, const struct msghdr *umsg);
/* The two fields recvmsg(2) gives back besides msg_namelen. */
int put_msghdr(struct msghdr *umsg, int flags, size_t controllen);
/* Where msg_namelen is in @umsg. */
socklen_t *msghdr_namelen(struct msghdr *umsg);

/* The message @i of an array of the program, and its msg_len. */
struct msghdr *mmsghdr_at(struct mmsghdr *vec, unsigned int i);
int put_msg_len(struct mmsghdr *vec, unsigned int i, unsigned int len);

/*
 * The control messages of @msg in a buffer to kfree(), with the layout of
 * struct cmsghdr, and their bytes in *@len. -EINVAL for a length that is no
 * message's, -ENOBUFS past SOCK_OPTMEM_MAX, -EFAULT.
 */
int get_cmsgs(const struct msghdr *msg, void **ctl, size_t *len);
/* The control buffer @out of @out_len for the @in_len of a 32-bit program. */
int cmsgs_from_compat(const uint8_t *in, size_t in_len, uint8_t *out,
		      size_t out_len);

/*
 * The header of a control message of @len bytes for the program, at @uctl;
 * its data is at @uctl + cmsg_header_bytes(). 0 or -EFAULT.
 */
int put_cmsghdr(void *uctl, int level, int type, size_t len);
size_t cmsg_header_bytes(void);
/* What the message takes with the padding that comes before the next one. */
size_t cmsg_space_bytes(size_t len);

/*
 * The value of a socket option of a 32-bit program in @val, of @size bytes,
 * as the native one, and back. @len is that of the program and changes with
 * the value. Most are the same and stay. 0 or -EINVAL.
 */
int sockopt_from_compat(int level, int optname, uint8_t *val, size_t size,
			socklen_t *len);
void sockopt_to_compat(int level, int optname, uint8_t *val, socklen_t *len);
/* What getsockopt(2) asks the native code for when the program wants @len. */
socklen_t sockopt_native_len(int level, int optname, socklen_t len);
