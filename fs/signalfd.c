/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: signalfd.c
 * Description: signalfd (Linux fs/signalfd.c): the caller's signals of a mask,
 *              read as records instead of delivered.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/signalfd.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/spinlock.h>
#include <string.h>

#define SIGNALFD_NEVER (SIGNAL_MASK(SIGKILL) | SIGNAL_MASK(SIGSTOP))

struct signalfd_ctx
{
	ir0_spinlock_t lock;	/* sigmask */
	uint64_t sigmask;
};

void signalfd_notify(struct process *t)
{
	if (t->sighand)
		wake_up(&t->sighand->signalfd_wqh);
}

static uint64_t signalfd_mask(struct signalfd_ctx *ctx)
{
	unsigned long flags = ir0_spin_lock_irqsave(&ctx->lock);
	uint64_t mask = ctx->sigmask;

	ir0_spin_unlock_irqrestore(&ctx->lock, flags);
	return mask;
}

/* Linux signalfd_copyinfo(): the fields the sender's si_code gives. */
static void signalfd_fill(struct signalfd_siginfo *ssi, const siginfo_t *info)
{
	int sig = info->si_signo;
	int code = info->si_code;

	memset(ssi, 0, sizeof(*ssi));
	ssi->ssi_signo = (uint32_t)sig;
	ssi->ssi_errno = info->si_errno;
	ssi->ssi_code = code;
	if (code == SI_TIMER)
	{
		ssi->ssi_tid = (uint32_t)info->_sifields._timer.si_tid;
		ssi->ssi_overrun = (uint32_t)info->_sifields._timer.si_overrun;
		ssi->ssi_ptr = info->_sifields._timer.si_value;
		ssi->ssi_int = (int32_t)info->_sifields._timer.si_value;
	}
	else if (code < 0 && code != SI_TKILL)
	{
		ssi->ssi_pid = (uint32_t)info->_sifields._rt.si_pid;
		ssi->ssi_uid = info->_sifields._rt.si_uid;
		ssi->ssi_ptr = info->_sifields._rt.si_value;
		ssi->ssi_int = (int32_t)info->_sifields._rt.si_value;
	}
	else if (code <= 0 || code == SI_KERNEL)
	{
		ssi->ssi_pid = (uint32_t)info->_sifields._kill.si_pid;
		ssi->ssi_uid = info->_sifields._kill.si_uid;
	}
	else if (sig == SIGCHLD)
	{
		ssi->ssi_pid = (uint32_t)info->_sifields._sigchld.si_pid;
		ssi->ssi_uid = info->_sifields._sigchld.si_uid;
		ssi->ssi_status = info->_sifields._sigchld.si_status;
		ssi->ssi_utime = (uint64_t)info->_sifields._sigchld.si_utime;
		ssi->ssi_stime = (uint64_t)info->_sifields._sigchld.si_stime;
	}
	else if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL ||
		 sig == SIGFPE || sig == SIGTRAP)
	{
		ssi->ssi_addr = (uint64_t)(uintptr_t)info->_sifields._sigfault.si_addr;
	}
	else if (sig == SIGIO)
	{
		ssi->ssi_band = (uint32_t)info->_sifields._sigpoll.si_band;
		ssi->ssi_fd = info->_sifields._sigpoll.si_fd;
	}
	else if (sig == SIGSYS && code == SYS_SECCOMP)
	{
		ssi->ssi_call_addr =
			(uint64_t)(uintptr_t)info->_sifields._sigsys.si_call_addr;
		ssi->ssi_syscall = info->_sifields._sigsys.si_syscall;
		ssi->ssi_arch = info->_sifields._sigsys.si_arch;
	}
	else
	{
		ssi->ssi_pid = (uint32_t)info->_sifields._kill.si_pid;
		ssi->ssi_uid = info->_sifields._kill.si_uid;
	}
}

/*
 * Linux signalfd_read(): as many records as fit, at least one; it waits
 * for the first unless O_NONBLOCK.
 */
static int64_t signalfd_read(struct file *f, void *buf, size_t count)
{
	struct signalfd_ctx *ctx = f->private_data;
	process_t *p = process_get_current();
	struct signalfd_siginfo ssi;
	siginfo_t info;
	size_t done = 0;
	int64_t ret;

	if (count < sizeof(ssi))
		return -EINVAL;
	while (done + sizeof(ssi) <= count)
	{
		memset(&info, 0, sizeof(info));
		if (!signal_dequeue_set(p, signalfd_mask(ctx), &info))
		{
			if (done)
				break;
			if (file_nonblock(f))
				return -EAGAIN;
			ret = file_wait_event(f, POLLIN, 0);
			if (ret < 0)
				return ret;
			continue;
		}
		signalfd_fill(&ssi, &info);
		if (copy_to_user((char *)buf + done, &ssi, sizeof(ssi)) != 0)
			return done ? (int64_t)done : -EFAULT;
		done += sizeof(ssi);
	}
	return (int64_t)done;
}

/* Readable while the reader has a signal of the mask pending. */
static unsigned int signalfd_poll(struct file *f, poll_table *pt)
{
	struct signalfd_ctx *ctx = f->private_data;
	process_t *self = process_get_current();

	if (self->sighand)
		poll_wait(f, &self->sighand->signalfd_wqh, pt);
	return signal_pending_set(self) & signalfd_mask(ctx) ?
		       POLL_READABLE :
		       0;
}

static void signalfd_release(struct file *f)
{
	kfree(f->private_data);
}

static int signalfd_show_fdinfo(struct file *f, char *buf, size_t count)
{
	return snprintf(buf, count, "sigmask:\t%016llx\n",
			(unsigned long long)signalfd_mask(f->private_data));
}

static const struct file_operations signalfd_fops = {
	.type = FILE_SIGNALFD,
	.name = "[signalfd]",
	.read = signalfd_read,
	.poll = signalfd_poll,
	.llseek = noop_llseek,
	.show_fdinfo = signalfd_show_fdinfo,
	.release = signalfd_release,
};

int64_t sys_signalfd4(int ufd, const uint64_t *user_mask, size_t sizemask,
		      int flags)
{
	struct signalfd_ctx *ctx;
	struct file *f;
	unsigned long irq;
	uint64_t mask;
	int fd;

	if (flags & ~(O_CLOEXEC | O_NONBLOCK))
		return -EINVAL;
	if (sizemask != sizeof(mask))
		return -EINVAL;
	if (copy_from_user(&mask, user_mask, sizeof(mask)) != 0)
		return -EFAULT;
	mask &= ~SIGNALFD_NEVER;
	if (ufd != -1)
	{
		f = fget(ufd);
		if (!f)
			return -EBADF;
		if (!file_is(f, FILE_SIGNALFD))
		{
			fput(f);
			return -EINVAL;
		}
		ctx = f->private_data;
		irq = ir0_spin_lock_irqsave(&ctx->lock);
		ctx->sigmask = mask;
		ir0_spin_unlock_irqrestore(&ctx->lock, irq);
		fput(f);
		/* A signal pending already may now be in the mask. */
		if (process_get_current()->sighand)
			wake_up(&process_get_current()->sighand->signalfd_wqh);
		return ufd;
	}
	ctx = kmalloc(sizeof(*ctx));
	if (!ctx)
		return -ENOMEM;
	ctx->lock = (ir0_spinlock_t)IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
	ctx->sigmask = mask;
	fd = anon_file_getfd(&signalfd_fops, ctx, O_RDWR | flags);
	if (fd < 0)
		kfree(ctx);
	return fd;
}

int64_t sys_signalfd(int ufd, const uint64_t *mask, size_t sizemask)
{
	return sys_signalfd4(ufd, mask, sizemask, 0);
}
