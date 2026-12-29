/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: socket.h
 * Description: POSIX socket types facade (Linux uapi subset)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <ir0/uio.h>

#define AF_UNSPEC   0
#define AF_UNIX     1
#define AF_INET     2
#define AF_INET6    10
#define AF_NETLINK  16
#define AF_BLUETOOTH 31

#define SOCK_STREAM 1
#define SOCK_DGRAM  2
#define SOCK_RAW    3
#define SOCK_SEQPACKET 5
#define SOCK_CLOEXEC   0x80000
#define SOCK_NONBLOCK  0x800
#define SOCK_TYPE_MASK 0xf
#define SOCK_MAX       11 /* first type number past SOCK_PACKET */

#define SOL_SOCKET  1
#define SO_ERROR    4
#define SO_TYPE     3
#define SO_SNDBUF   7
#define SO_RCVBUF   8
#define SO_KEEPALIVE 9
#define SO_OOBINLINE 10
#define SO_LINGER   13
#define SO_SNDBUFFORCE 32
#define SO_RCVBUFFORCE 33
#define SO_REUSEADDR 2
#define SO_RCVTIMEO 20
#define SO_SNDTIMEO 21
#define SO_BINDTODEVICE 25
#define SO_ATTACH_FILTER 26
#define SO_DETACH_FILTER 27
#define SO_LOCK_FILTER 44
#define SO_PASSCRED 16
#define SO_PEERCRED 17
#define SO_TIMESTAMP 29
#define SO_TIMESTAMPNS 35
#define SO_ACCEPTCONN 30
#define SO_PROTOCOL 38
#define SO_DOMAIN   39
#define SO_TIMESTAMP_NEW 63
#define SO_TIMESTAMPNS_NEW 64
#define SO_RCVTIMEO_NEW 66
#define SO_SNDTIMEO_NEW 67
#define SCM_RIGHTS  1
#define SCM_CREDENTIALS 2
#define SCM_TIMESTAMP SO_TIMESTAMP
#define SCM_TIMESTAMPNS SO_TIMESTAMPNS

#define IPPROTO_IP  0
#define IP_TOS      1
#define IP_TTL      2
#define IP_HDRINCL  3
#define IP_PKTINFO  8
#define IP_MTU_DISCOVER 10
#define IP_RECVERR  11
#define IP_RECVTTL  12
#define IP_RECVTOS  13
#define IP_MULTICAST_IF 32
#define IP_MULTICAST_TTL 33
#define IP_MULTICAST_LOOP 34
#define IP_ADD_MEMBERSHIP 35
#define IP_DROP_MEMBERSHIP 36
#define IP_MULTICAST_ALL 49

/* ipv6(7) options, level IPPROTO_IPV6 (Linux in6.h). */
#define IPPROTO_IPV6 41
#define IPV6_UNICAST_HOPS 16
#define IPV6_MULTICAST_IF 17
#define IPV6_MULTICAST_HOPS 18
#define IPV6_MULTICAST_LOOP 19
#define IPV6_JOIN_GROUP 20
#define IPV6_LEAVE_GROUP 21
#define IPV6_MTU_DISCOVER 23
#define IPV6_MTU 24
#define IPV6_RECVERR 25
#define IPV6_V6ONLY 26
#define IPV6_MULTICAST_ALL 29
#define IPV6_RECVPKTINFO 49
#define IPV6_PKTINFO 50
#define IPV6_RECVHOPLIMIT 51
#define IPV6_HOPLIMIT 52
#define IPV6_DONTFRAG 62
#define IPV6_RECVTCLASS 66
#define IPV6_TCLASS 67

/* IP_MTU_DISCOVER values (Linux in.h). */
#define IP_PMTUDISC_DONT  0
#define IP_PMTUDISC_WANT  1
#define IP_PMTUDISC_DO    2
#define IP_PMTUDISC_PROBE 3
#define IP_PMTUDISC_OMIT  5

#define MSG_PEEK     0x2
#define MSG_CTRUNC   0x8
#define MSG_TRUNC    0x20
#define MSG_DONTWAIT 0x40
#define MSG_WAITALL  0x100
#define MSG_NOSIGNAL 0x4000
#define MSG_WAITFORONE 0x10000
#define MSG_CMSG_CLOEXEC 0x40000000

#define SHUT_RD   0
#define SHUT_WR   1
#define SHUT_RDWR 2

struct sockaddr
{
	uint16_t sa_family;
	char sa_data[14];
};

struct sockaddr_in
{
	uint16_t sin_family;
	uint16_t sin_port;
	uint32_t sin_addr;
	uint8_t sin_zero[8];
};

struct sockaddr_un
{
	uint16_t sun_family;
	char sun_path[108];
};

/* SO_LINGER (Linux uapi struct linger). */
struct linger
{
	int l_onoff;
	int l_linger;	/* seconds */
};

/* SO_PEERCRED and SCM_CREDENTIALS. */
struct ucred
{
	int32_t pid;
	uint32_t uid;
	uint32_t gid;
};

struct msghdr
{
	void *msg_name;
	uint32_t msg_namelen;
	struct iovec *msg_iov;
	size_t msg_iovlen;
	void *msg_control;
	size_t msg_controllen;
	int msg_flags;
};

/* sendmmsg(2)/recvmmsg(2): one message and the bytes it moved. */
struct mmsghdr
{
	struct msghdr msg_hdr;
	unsigned int msg_len;
};

struct cmsghdr
{
	size_t cmsg_len;
	int cmsg_level;
	int cmsg_type;
};

#define IR0_CMSG_ALIGN(len) (((len) + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1))
#define IR0_CMSG_DATA(cmsg) ((unsigned char *)(cmsg) + IR0_CMSG_ALIGN(sizeof(struct cmsghdr)))
#define IR0_CMSG_SPACE(len) (IR0_CMSG_ALIGN(sizeof(struct cmsghdr)) + IR0_CMSG_ALIGN(len))
#define IR0_CMSG_LEN(len) (IR0_CMSG_ALIGN(sizeof(struct cmsghdr)) + (len))

typedef uint32_t socklen_t;
