/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: scm.c
 * Description: Descriptors in flight on a socket (SCM_RIGHTS)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "scm.h"
#include "sock.h"
#include <ir0/capability.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/pid_namespace.h>
#include <ir0/process.h>
#include <ir0/user_namespace.h>
#include <string.h>

/* The descriptors of one SCM_RIGHTS message, added to @rights. */
static int scm_fp_copy(const struct cmsghdr *cmsg, struct scm_rights *rights)
{
	const int *fds = (const int *)IR0_CMSG_DATA(cmsg);
	size_t count = (cmsg->cmsg_len - IR0_CMSG_LEN(0)) / sizeof(int);
	size_t i;

	if (count > SCM_MAX_FD - rights->count)
		return -EINVAL;
	for (i = 0; i < count; i++)
	{
		struct file *f = fget(fds[i]);

		if (!f)
			return -EBADF;
		rights->fp[rights->count++] = f;
	}
	return 0;
}

/*
 * Linux scm_check_creds(): the sender names itself, by any of its ids. For
 * another pid it takes CAP_SYS_ADMIN, for another uid CAP_SETUID and for
 * another gid CAP_SETGID.
 */
static int scm_creds_check(const struct cmsghdr *cmsg, struct ucred *out)
{
	const process_t *p = process_get_current();
	struct ucred uc;

	if (cmsg->cmsg_len != IR0_CMSG_LEN(sizeof(uc)))
		return -EINVAL;
	memcpy(&uc, IR0_CMSG_DATA(cmsg), sizeof(uc));
	uc.uid = make_kuid(p->user_ns, uc.uid);
	uc.gid = make_kgid(p->user_ns, uc.gid);
	if (uc.pid != p->tgid &&
	    !ns_capable(task_active_pid_ns(p)->ns.user_ns, CAP_SYS_ADMIN))
		return -EPERM;
	if (uc.uid != p->uid && uc.uid != p->euid && uc.uid != p->suid &&
	    !ns_capable(p->user_ns, CAP_SETUID))
		return -EPERM;
	if (uc.gid != p->gid && uc.gid != p->egid && uc.gid != p->sgid &&
	    !ns_capable(p->user_ns, CAP_SETGID))
		return -EPERM;
	if (uc.uid == (uint32_t)-1 || uc.gid == (uint32_t)-1)
		return -EINVAL;
	if (out)
		*out = uc;
	return 0;
}

int scm_creds_put(const struct ucred *cred, struct msghdr *msg)
{
	char *ctl = msg->msg_control;
	struct cmsghdr cmsg;
	struct ucred uc = *cred;
	size_t space = IR0_CMSG_SPACE(sizeof(*cred));

	if (!ctl || msg->msg_controllen < IR0_CMSG_LEN(sizeof(*cred)))
		return MSG_CTRUNC;
	uc.uid = from_kuid_munged(current_user_ns(), cred->uid);
	uc.gid = from_kgid_munged(current_user_ns(), cred->gid);
	cmsg.cmsg_len = IR0_CMSG_LEN(sizeof(*cred));
	cmsg.cmsg_level = SOL_SOCKET;
	cmsg.cmsg_type = SCM_CREDENTIALS;
	if (copy_to_user(ctl, &cmsg, sizeof(cmsg)) != 0 ||
	    copy_to_user(ctl + IR0_CMSG_LEN(0), &uc, sizeof(uc)) != 0)
		return MSG_CTRUNC;
	if (space > msg->msg_controllen)
		space = msg->msg_controllen;
	msg->msg_control = ctl + space;
	msg->msg_controllen -= space;
	return 0;
}

int put_cmsg(struct sock_msg *msg, int level, int type, size_t len,
	     const void *data)
{
	struct msghdr *m = msg->ctl;
	struct cmsghdr cmsg;
	char *ctl;
	size_t cmlen = IR0_CMSG_LEN(len);
	size_t space = IR0_CMSG_SPACE(len);

	if (!m || !m->msg_control || m->msg_controllen < sizeof(cmsg))
		return 0;
	ctl = m->msg_control;
	if (m->msg_controllen < cmlen)
	{
		msg->out_flags |= MSG_CTRUNC;
		cmlen = m->msg_controllen;
	}
	cmsg.cmsg_len = cmlen;
	cmsg.cmsg_level = level;
	cmsg.cmsg_type = type;
	if (copy_to_user(ctl, &cmsg, sizeof(cmsg)) != 0 ||
	    copy_to_user(ctl + IR0_CMSG_LEN(0), data,
			 cmlen - IR0_CMSG_LEN(0)) != 0)
		return -EFAULT;
	if (space > m->msg_controllen)
		space = m->msg_controllen;
	m->msg_control = ctl + space;
	m->msg_controllen -= space;
	return 0;
}

int scm_rights_get(const void *ctl, size_t len, struct scm_rights **res,
		   struct ucred *cred)
{
	struct scm_rights *rights;
	size_t off = 0;
	int err = 0;

	*res = NULL;
	if (len < sizeof(struct cmsghdr))
		return 0;
	rights = kmalloc(sizeof(*rights) + SCM_MAX_FD * sizeof(rights->fp[0]));
	if (!rights)
		return -ENOMEM;
	rights->next = NULL;
	rights->count = 0;
	while (!err && off < len && len - off >= sizeof(struct cmsghdr))
	{
		const struct cmsghdr *cmsg =
			(const struct cmsghdr *)((const char *)ctl + off);

		/* Linux CMSG_OK(); the padding after the last may be missing. */
		if (cmsg->cmsg_len < IR0_CMSG_LEN(0) ||
		    cmsg->cmsg_len > len - off)
			err = -EINVAL;
		else if (cmsg->cmsg_level != SOL_SOCKET)
			err = 0;
		else if (cmsg->cmsg_type == SCM_RIGHTS)
			err = scm_fp_copy(cmsg, rights);
		else if (cmsg->cmsg_type == SCM_CREDENTIALS)
			err = scm_creds_check(cmsg, cred);
		else
			err = -EINVAL;
		off += IR0_CMSG_ALIGN(cmsg->cmsg_len);
	}
	if (err || rights->count == 0)
	{
		scm_rights_put(rights);
		return err;
	}
	*res = rights;
	return 0;
}

struct scm_rights *scm_rights_dup(const struct scm_rights *rights)
{
	size_t size = sizeof(*rights) + rights->count * sizeof(rights->fp[0]);
	struct scm_rights *copy = kmalloc(size);
	size_t i;

	if (!copy)
		return NULL;
	memcpy(copy, rights, size);
	copy->next = NULL;
	for (i = 0; i < copy->count; i++)
		(void)get_file(copy->fp[i]);
	return copy;
}

/*
 * The last reference to a socket in flight drops the descriptors in flight
 * on it, and so on: a chain as long as user space cared to make it. So the
 * calls that happen inside of fput() only leave their files for the first
 * one, whose loop closes them.
 */
void scm_rights_put(struct scm_rights *rights)
{
	process_t *self = process_get_current();
	struct scm_rights *dying = rights;

	if (!rights)
		return;
	if (self && self->scm_dying)
	{
		rights->next = *self->scm_dying;
		*self->scm_dying = rights;
		return;
	}
	rights->next = NULL;
	if (self)
		self->scm_dying = &dying;
	while (dying)
	{
		struct scm_rights *r = dying;

		dying = r->next;
		while (r->count)
			fput(r->fp[--r->count]);
		kfree(r);
	}
	if (self)
		self->scm_dying = NULL;
}

int scm_rights_install(const struct scm_rights *rights, struct msghdr *msg,
		       int fd_flags)
{
	char *ctl = msg->msg_control;
	int *fds = (int *)(ctl + IR0_CMSG_LEN(0));
	struct cmsghdr cmsg;
	size_t room = 0;
	size_t space;
	size_t i;

	if (!ctl)
		return MSG_CTRUNC;
	if (msg->msg_controllen > sizeof(cmsg))
		room = (msg->msg_controllen - sizeof(cmsg)) / sizeof(int);
	for (i = 0; i < rights->count && i < room; i++)
	{
		int fd = get_unused_fd_flags(0, fd_flags);

		if (fd < 0)
			break;
		if (copy_to_user(&fds[i], &fd, sizeof(fd)) != 0)
		{
			put_unused_fd(fd);
			break;
		}
		fd_install(fd, get_file(rights->fp[i]));
	}
	if (i > 0)
	{
		cmsg.cmsg_len = IR0_CMSG_LEN(i * sizeof(int));
		cmsg.cmsg_level = SOL_SOCKET;
		cmsg.cmsg_type = SCM_RIGHTS;
		if (copy_to_user(ctl, &cmsg, sizeof(cmsg)) == 0)
		{
			space = IR0_CMSG_SPACE(i * sizeof(int));
			if (space > msg->msg_controllen)
				space = msg->msg_controllen;
			msg->msg_control = ctl + space;
			msg->msg_controllen -= space;
		}
	}
	return i < rights->count ? MSG_CTRUNC : 0;
}
