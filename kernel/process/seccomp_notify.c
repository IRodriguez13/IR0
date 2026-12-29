/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: seccomp_notify.c
 * Description: The listener of a seccomp filter: a file by which another
 *              process answers system calls (Linux kernel/seccomp.c,
 *              SECCOMP_RET_USER_NOTIF).
 */

#include "seccomp_internal.h"
#include <ir0/completion.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/pid_namespace.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/random.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <linux/ioctl.h>
#include <string.h>

/* The first seccomp_notif_addfd, and a size no later one will have. */
#define ADDFD_SIZE_VER0 24U
#define ADDFD_SIZE_MAX 4096U
/* The command of an ioctl(2) without the size of its argument (Linux). */
#define EA_IOCTL(cmd) ((cmd) & ~(IOC_INOUT | IOCSIZE_MASK))
/* SECCOMP_IOCTL_NOTIF_ID_VALID as Linux 5.0 had it, the direction wrong. */
#define NOTIF_ID_VALID_WRONG_DIR SECCOMP_IOR(2, __u64)

enum notify_state
{
	NOTIFY_INIT,	/* the listener does not know of it */
	NOTIFY_SENT,
	NOTIFY_REPLIED,
};

/* A file for the task of a call, on the stack of who sends it. */
struct seccomp_kaddfd
{
	struct seccomp_kaddfd *next;
	struct file *file;
	int newfd;
	unsigned int newfd_flags;
	uint32_t flags;			/* SECCOMP_ADDFD_FLAG_* */
	bool handled;
	int ret;
	struct completion done;
};

/* A call that waits for its answer, on the stack of the task that made it. */
struct seccomp_knotif
{
	struct seccomp_knotif *next;	/* oldest first */
	process_t *task;
	uint64_t id;
	const struct seccomp_data *data;
	enum notify_state state;
	int32_t error;
	int64_t val;
	uint32_t flags;			/* SECCOMP_USER_NOTIF_FLAG_* */
	struct seccomp_kaddfd *addfd;
	struct completion ready;	/* something of this changed */
};

struct seccomp_notify
{
	/*
	 * Calls that nobody received. One that ended before is counted too:
	 * then a receive that poll(2) announced fails, and does not wait.
	 */
	unsigned int requests;
	uint64_t next_id;
	struct seccomp_knotif *calls;
};

static struct seccomp_knotif *find_call(const struct seccomp_filter *filter,
					uint64_t id)
{
	struct seccomp_knotif *n = filter->notify->calls;

	while (n && n->id != id)
		n = n->next;
	return n;
}

static void add_call(struct seccomp_notify *notify, struct seccomp_knotif *n)
{
	struct seccomp_knotif **at = &notify->calls;

	while (*at)
		at = &(*at)->next;
	*at = n;
}

static void remove_call(struct seccomp_notify *notify, struct seccomp_knotif *n)
{
	struct seccomp_knotif **at = &notify->calls;

	while (*at && *at != n)
		at = &(*at)->next;
	if (*at)
		*at = n->next;
}

static void finish_addfd(struct seccomp_knotif *n, struct seccomp_kaddfd *a,
			 int ret)
{
	struct seccomp_kaddfd **at = &n->addfd;

	while (*at != a)
		at = &(*at)->next;
	*at = a->next;
	a->ret = ret;
	a->handled = true;
	complete(&a->done);
}

/*
 * Current, whose call is @n, takes the file that its listener gives it. What
 * that closes may be the listener here, but not its last reference: who gives
 * the file waits in an ioctl(2) of it.
 */
static void handle_addfd(struct seccomp_knotif *n, struct seccomp_kaddfd *a)
{
	int fd;

	if (a->flags & SECCOMP_ADDFD_FLAG_SETFD)
	{
		fd = replace_fd(a->newfd, a->file, (int)a->newfd_flags);
	}
	else
	{
		fd = fd_install_file(get_file(a->file), (int)a->newfd_flags);
		if (fd < 0)
			fput(a->file);
	}
	if (a->flags & SECCOMP_ADDFD_FLAG_SEND)
	{
		/* The descriptor is the answer; without it there is none yet. */
		if (fd < 0)
			n->state = NOTIFY_SENT;
		else
			n->val = fd;
	}
	finish_addfd(n, a, fd);
}

static bool sleeps_killable(const struct seccomp_filter *filter,
			    const struct seccomp_knotif *n)
{
	return filter->wait_killable_recv && n->state != NOTIFY_INIT;
}

/* Until @n has an answer: 0, or -ERESTART* for a signal. notify_lock held. */
static int wait_for_answer(struct seccomp_filter *filter,
			   struct seccomp_knotif *n)
{
	while (n->state != NOTIFY_REPLIED)
	{
		const bool killable = sleeps_killable(filter, n);
		int err;

		mutex_unlock(&filter->notify_lock);
		err = killable ? wait_for_completion_killable(&n->ready) :
				 wait_for_completion_interruptible(&n->ready);
		mutex_lock(&filter->notify_lock);
		/* A signal that came with the receive waits, if that is asked. */
		if (err != 0 && (killable || !sleeps_killable(filter, n)))
			return filter->restart_before_recv &&
					       n->state == NOTIFY_INIT ?
				       -ERESTARTNOINTR : err;
		while (n->addfd)
			handle_addfd(n, n->addfd);
	}
	return 0;
}

int seccomp_user_notification(process_t *p, struct seccomp_filter *filter,
			      const struct seccomp_data *sd)
{
	struct seccomp_knotif n = { .task = p, .data = sd };
	int64_t ret = -ENOSYS;
	int err;

	mutex_lock(&filter->notify_lock);
	if (!filter->notify)
		goto out;
	init_completion(&n.ready);
	n.id = filter->notify->next_id++;
	add_call(filter->notify, &n);
	filter->notify->requests++;
	wake_up_poll(&filter->wqh, POLL_READABLE);

	err = wait_for_answer(filter, &n);
	ret = err ? err : n.error ? n.error : n.val;
	if (err)
		n.flags = 0;
	while (n.addfd)
		finish_addfd(&n, n.addfd, -ESRCH);
	/* The listener may have gone, and its list with it. */
	if (filter->notify)
		remove_call(filter->notify, &n);
out:
	mutex_unlock(&filter->notify_lock);
	if (n.flags & SECCOMP_USER_NOTIF_FLAG_CONTINUE)
		return 0;
	syscall_frame_set_return(&p->syscall_frame, (uint64_t)ret);
	return 1;
}

/* Until there is a call to receive, or none can come: 0 or -ERESTARTSYS. */
static int wait_for_call(struct seccomp_filter *filter)
{
	process_t *self = process_get_current();
	struct wait_queue_entry entry;
	int ret = 0;

	init_waitqueue_entry(&entry, self);
	add_wait_queue(&filter->wqh, &entry);
	for (;;)
	{
		/* Before the tests: a wake in between is not lost. */
		set_current_state(PROCESS_BLOCKED);
		if (READ_ONCE(filter->notify->requests) != 0 ||
		    refcount_read(&filter->users) == 0)
			break;
		if (signal_pending(self))
		{
			ret = -ERESTARTSYS;
			break;
		}
		schedule();
	}
	__set_current_state(PROCESS_RUNNING);
	remove_wait_queue(&filter->wqh, &entry);
	process_restore_user_task_segments(self);
	return ret;
}

static int64_t notify_recv(struct seccomp_filter *filter, void *ubuf)
{
	static const struct seccomp_notif zero;
	struct seccomp_notif msg;
	struct seccomp_knotif *n;
	int ret;

	/* Something there may mean something one day. */
	if (copy_from_user(&msg, ubuf, sizeof(msg)) != 0)
		return -EFAULT;
	if (memcmp(&msg, &zero, sizeof(zero)) != 0)
		return -EINVAL;
	mutex_lock(&filter->notify_lock);
	while (filter->notify->requests == 0 &&
	       refcount_read(&filter->users) != 0)
	{
		mutex_unlock(&filter->notify_lock);
		ret = wait_for_call(filter);
		if (ret != 0)
			return ret;
		mutex_lock(&filter->notify_lock);
	}
	if (filter->notify->requests != 0)
		filter->notify->requests--;
	n = filter->notify->calls;
	while (n && n->state != NOTIFY_INIT)
		n = n->next;
	if (!n)
	{
		mutex_unlock(&filter->notify_lock);
		return -ENOENT;
	}
	msg.id = n->id;
	msg.pid = (uint32_t)task_pid_vnr(n->task);
	msg.data = *n->data;
	n->state = NOTIFY_SENT;
	wake_up_poll(&filter->wqh, POLL_WRITABLE);
	mutex_unlock(&filter->notify_lock);
	if (copy_to_user(ubuf, &msg, sizeof(msg)) == 0)
		return 0;

	/* Nobody knows of it: it is there for the next one, if it still is. */
	mutex_lock(&filter->notify_lock);
	n = find_call(filter, msg.id);
	if (n && n->state == NOTIFY_SENT)
	{
		/* It may be in a sleep that signals do not end. */
		if (sleeps_killable(filter, n))
			complete(&n->ready);
		n->state = NOTIFY_INIT;
		filter->notify->requests++;
		wake_up_poll(&filter->wqh, POLL_READABLE);
	}
	mutex_unlock(&filter->notify_lock);
	return -EFAULT;
}

static int64_t notify_send(struct seccomp_filter *filter, const void *ubuf)
{
	struct seccomp_notif_resp resp;
	struct seccomp_knotif *n;
	int ret;

	if (copy_from_user(&resp, ubuf, sizeof(resp)) != 0)
		return -EFAULT;
	if (resp.flags & ~SECCOMP_USER_NOTIF_FLAG_CONTINUE)
		return -EINVAL;
	if (resp.flags && (resp.error || resp.val))
		return -EINVAL;
	ret = mutex_lock_interruptible(&filter->notify_lock);
	if (ret != 0)
		return ret;
	n = find_call(filter, resp.id);
	if (!n)
	{
		ret = -ENOENT;
	}
	else if (n->state != NOTIFY_SENT)
	{
		ret = -EINPROGRESS;
	}
	else
	{
		n->state = NOTIFY_REPLIED;
		n->error = resp.error;
		n->val = resp.val;
		n->flags = resp.flags;
		complete(&n->ready);
	}
	mutex_unlock(&filter->notify_lock);
	return ret;
}

static int64_t notify_id_valid(struct seccomp_filter *filter, const void *ubuf)
{
	const struct seccomp_knotif *n;
	uint64_t id;
	int ret;

	if (copy_from_user(&id, ubuf, sizeof(id)) != 0)
		return -EFAULT;
	ret = mutex_lock_interruptible(&filter->notify_lock);
	if (ret != 0)
		return ret;
	n = find_call(filter, id);
	ret = n && n->state == NOTIFY_SENT ? 0 : -ENOENT;
	mutex_unlock(&filter->notify_lock);
	return ret;
}

/* Give @a to the task of call @id. Its descriptor, or -errno. */
static int send_addfd(struct seccomp_filter *filter, uint64_t id,
		      struct seccomp_kaddfd *a)
{
	struct seccomp_kaddfd **at;
	struct seccomp_knotif *n;
	int ret = mutex_lock_interruptible(&filter->notify_lock);

	if (ret != 0)
		return ret;
	n = find_call(filter, id);
	if (!n)
		ret = -ENOENT;
	else if (n->state != NOTIFY_SENT)
		ret = -EINPROGRESS;
	else if ((a->flags & SECCOMP_ADDFD_FLAG_SEND) && n->addfd)
		ret = -EBUSY;
	if (ret != 0)
	{
		mutex_unlock(&filter->notify_lock);
		return ret;
	}
	if (a->flags & SECCOMP_ADDFD_FLAG_SEND)
		n->state = NOTIFY_REPLIED;
	a->next = n->addfd;
	n->addfd = a;
	complete(&n->ready);
	mutex_unlock(&filter->notify_lock);

	ret = wait_for_completion_interruptible(&a->done);
	/* Whoever completes it has the lock: @a is ours alone after this. */
	mutex_lock(&filter->notify_lock);
	if (a->handled)
	{
		ret = a->ret;
	}
	else
	{
		/* Not handled, so the call and the listener are still there. */
		n = find_call(filter, id);
		for (at = &n->addfd; *at != a; at = &(*at)->next)
			;
		*at = a->next;
		if (a->flags & SECCOMP_ADDFD_FLAG_SEND)
			n->state = NOTIFY_SENT;
	}
	mutex_unlock(&filter->notify_lock);
	return ret;
}

static int64_t notify_addfd(struct seccomp_filter *filter, const void *ubuf,
			    unsigned int size)
{
	struct seccomp_kaddfd a = { 0 };
	struct seccomp_notif_addfd arg;
	int ret;

	if (size < ADDFD_SIZE_VER0 || size >= ADDFD_SIZE_MAX)
		return -EINVAL;
	ret = copy_struct_from_user(&arg, sizeof(arg), ubuf, size);
	if (ret != 0)
		return ret;
	if (arg.newfd_flags & ~(uint32_t)O_CLOEXEC)
		return -EINVAL;
	if (arg.flags & ~(SECCOMP_ADDFD_FLAG_SETFD | SECCOMP_ADDFD_FLAG_SEND))
		return -EINVAL;
	if (arg.newfd && !(arg.flags & SECCOMP_ADDFD_FLAG_SETFD))
		return -EINVAL;
	a.file = fget((int)arg.srcfd);
	if (!a.file)
		return -EBADF;
	a.newfd = (int)arg.newfd;
	a.newfd_flags = arg.newfd_flags;
	a.flags = arg.flags;
	init_completion(&a.done);
	ret = send_addfd(filter, arg.id, &a);
	fput(a.file);
	return ret;
}

static int64_t seccomp_notify_ioctl(struct file *f, uint32_t request, void *arg)
{
	struct seccomp_filter *filter = f->private_data;

	switch (request)
	{
	case SECCOMP_IOCTL_NOTIF_RECV:
		return notify_recv(filter, arg);
	case SECCOMP_IOCTL_NOTIF_SEND:
		return notify_send(filter, arg);
	case NOTIF_ID_VALID_WRONG_DIR:
	case SECCOMP_IOCTL_NOTIF_ID_VALID:
		return notify_id_valid(filter, arg);
	case SECCOMP_IOCTL_NOTIF_SET_FLAGS:
		/* A hint for the scheduler, about where the other one wakes. */
		return (uintptr_t)arg & ~SECCOMP_USER_NOTIF_FD_SYNC_WAKE_UP ?
			       -EINVAL : 0;
	default:
		break;
	}
	if (EA_IOCTL(request) == EA_IOCTL(SECCOMP_IOCTL_NOTIF_ADDFD))
		return notify_addfd(filter, arg, _IOC_SIZE(request));
	return -EINVAL;
}

/* Readable: a call to receive; writable: one to answer. */
static unsigned int seccomp_notify_poll(struct file *f, poll_table *pt)
{
	struct seccomp_filter *filter = f->private_data;
	const struct seccomp_knotif *n;
	unsigned int events = 0;

	poll_wait(f, &filter->wqh, pt);
	mutex_lock(&filter->notify_lock);
	for (n = filter->notify->calls; n; n = n->next)
	{
		if (n->state == NOTIFY_INIT)
			events |= POLL_READABLE;
		else if (n->state == NOTIFY_SENT)
			events |= POLL_WRITABLE;
	}
	mutex_unlock(&filter->notify_lock);
	if (refcount_read(&filter->users) == 0)
		events |= POLLHUP;
	return events;
}

/* Without a listener the calls that wait fail with ENOSYS, and later ones. */
static void seccomp_notify_release(struct file *f)
{
	struct seccomp_filter *filter = f->private_data;
	struct seccomp_notify *notify;
	struct seccomp_knotif *n;

	if (!filter)
		return;
	mutex_lock(&filter->notify_lock);
	notify = filter->notify;
	filter->notify = NULL;
	for (n = notify->calls; n; n = n->next)
	{
		if (n->state == NOTIFY_REPLIED)
			continue;
		n->state = NOTIFY_REPLIED;
		n->error = -ENOSYS;
		n->val = 0;
		complete(&n->ready);
	}
	mutex_unlock(&filter->notify_lock);
	kfree(notify);
	put_seccomp_filter(filter);
}

static const struct file_operations seccomp_notify_fops = {
	.type = FILE_SECCOMP,
	.name = "seccomp notify",
	.poll = seccomp_notify_poll,
	.ioctl = seccomp_notify_ioctl,
	.release = seccomp_notify_release,
};

struct file *seccomp_init_listener(struct seccomp_filter *filter)
{
	struct seccomp_notify *notify = kcalloc(1, sizeof(*notify));
	struct file *f;

	if (!notify)
		return NULL;
	get_random_bytes(&notify->next_id, sizeof(notify->next_id));
	f = file_alloc(&seccomp_notify_fops, filter, O_RDWR, NULL);
	if (!f)
	{
		kfree(notify);
		return NULL;
	}
	refcount_inc(&filter->refs);
	filter->notify = notify;
	return f;
}

void seccomp_drop_listener(struct file *f)
{
	struct seccomp_filter *filter = f->private_data;

	f->private_data = NULL;
	fput(f);
	kfree(filter->notify);
	filter->notify = NULL;
	put_seccomp_filter(filter);
}

int seccomp_get_notif_sizes(void *usizes)
{
	const struct seccomp_notif_sizes sizes = {
		.seccomp_notif = sizeof(struct seccomp_notif),
		.seccomp_notif_resp = sizeof(struct seccomp_notif_resp),
		.seccomp_data = sizeof(struct seccomp_data),
	};

	return copy_to_user(usizes, &sizes, sizeof(sizes)) != 0 ? -EFAULT : 0;
}
