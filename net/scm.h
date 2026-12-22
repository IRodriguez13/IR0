/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: scm.h
 * Description: Descriptors in flight on a socket (SCM_RIGHTS)
 */

/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <ir0/socket.h>
#include <ir0/types.h>
#include <stddef.h>

/* Linux SCM_MAX_FD: the most one message carries. */
#define SCM_MAX_FD 253

struct file;

/* Linux struct scm_fp_list: open files, with a reference to each. */
struct scm_rights
{
	struct scm_rights *next; /* scm_rights_put() */
	size_t count;
	struct file *fp[];
};

/*
 * The files that the control messages @ctl of sendmsg(2) name, in *@res, or
 * NULL without any. EINVAL for a malformed message, EBADF for a descriptor
 * that is not open.
 */
int scm_rights_get(const void *ctl, size_t len, struct scm_rights **res,
		   struct ucred *cred);
/*
 * Write an SCM_CREDENTIALS message of @cred at @msg's control buffer and
 * move past it (Linux put_cmsg()): 0, or MSG_CTRUNC when it did not fit.
 */
int scm_creds_put(const struct ucred *cred, struct msghdr *msg);
/* Another reference to every file, or NULL without memory. */
struct scm_rights *scm_rights_dup(const struct scm_rights *rights);
/* Drop the files. NULL is nothing. May sleep; hold no lock of a socket. */
void scm_rights_put(struct scm_rights *rights);
/*
 * Linux scm_detach_fds(): give the caller descriptors for @rights in the
 * control buffer of @msg, as many as fit, and advance it. Returns
 * MSG_CTRUNC when some did not, or 0. @rights stays the caller's.
 */
int scm_rights_install(const struct scm_rights *rights, struct msghdr *msg,
		       int fd_flags);
