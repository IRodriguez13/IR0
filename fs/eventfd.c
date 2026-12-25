/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: eventfd.c
 * Description: eventfd2 counter fd implementation.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/eventfd.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/spinlock.h>
#include <ir0/process.h>
#include <ir0/copy_user.h>
#include <ir0/fcntl.h>
#include <ir0/sched.h>
#include <ir0/wait.h>
#include <stdint.h>
#include <string.h>
#include <ir0/file.h>
#include <ir0/poll.h>

/*
 * One counter per eventfd2() call, freed with its open file (Linux struct
 * eventfd_ctx): the count is bounded by RLIMIT_NOFILE and memory, not by a
 * table.
 */
struct ir0_eventfd
{
	ir0_spinlock_t lock;	/* count */
	uint64_t count;
	int semaphore;		/* EFD_SEMAPHORE: a read takes 1 */
	wait_queue_head_t wait;	/* readers and writers that must wait */
};

/* Take the counter, or 1 of it for EFD_SEMAPHORE, into @v. 0 when empty. */
static int eventfd_try_read(struct ir0_eventfd *e, uint64_t *v)
{
	unsigned long flags = ir0_spin_lock_irqsave(&e->lock);

	*v = e->semaphore && e->count ? 1 : e->count;
	e->count -= *v;
	ir0_spin_unlock_irqrestore(&e->lock, flags);
	return *v != 0;
}

/* Add *@v when the counter stays at or below 0xfffffffffffffffe. */
static int eventfd_try_write(struct ir0_eventfd *e, uint64_t *v)
{
	unsigned long flags = ir0_spin_lock_irqsave(&e->lock);
	int fits = UINT64_MAX - e->count > *v;

	if (fits)
		e->count += *v;
	ir0_spin_unlock_irqrestore(&e->lock, flags);
	return fits;
}

/*
 * Run @try until it succeeds: 0, -EAGAIN at once for a nonblocking file, or
 * -ERESTARTSYS on a signal.
 */
static int eventfd_wait(struct file *f, uint64_t *v,
			int (*try)(struct ir0_eventfd *e, uint64_t *v))
{
	struct ir0_eventfd *e = f->private_data;
	struct wait_queue_entry entry;
	int ret = 0;

	if (try(e, v))
		return 0;
	if (file_nonblock(f))
		return -EAGAIN;
	init_waitqueue_entry(&entry, process_get_current());
	add_wait_queue(&e->wait, &entry);
	for (;;)
	{
		set_current_state(PROCESS_BLOCKED);
		if (try(e, v))
			break;
		if (signal_pending(process_get_current()))
		{
			ret = -ERESTARTSYS;
			break;
		}
		schedule();
	}
	__set_current_state(PROCESS_RUNNING);
	remove_wait_queue(&e->wait, &entry);
	process_restore_user_task_segments(process_get_current());
	return ret;
}

/* Linux eventfd_read(): waits while the counter is 0. */
static int64_t eventfd_read(struct file *f, void *buf, size_t count)
{
	struct ir0_eventfd *e = f->private_data;
	uint64_t v;
	int ret;

	if (count < sizeof(v))
		return -EINVAL;
	ret = eventfd_wait(f, &v, eventfd_try_read);
	if (ret != 0)
		return ret;
	wake_up(&e->wait);
	if (copy_to_user(buf, &v, sizeof(v)) != 0)
		return -EFAULT;
	return (int64_t)sizeof(v);
}

/* Linux eventfd_write(): waits while the value does not fit. */
static int64_t eventfd_write(struct file *f, const void *buf, size_t count)
{
	struct ir0_eventfd *e = f->private_data;
	uint64_t v;
	int ret;

	if (count < sizeof(v))
		return -EINVAL;
	if (copy_from_user(&v, buf, sizeof(v)) != 0)
		return -EFAULT;
	if (v == UINT64_MAX)
		return -EINVAL;
	ret = eventfd_wait(f, &v, eventfd_try_write);
	if (ret != 0)
		return ret;
	wake_up(&e->wait);
	return (int64_t)sizeof(v);
}

/*
 * Linux eventfd_poll(): the counter peaks at 0xfffffffffffffffe, so it is
 * writable while a write of 1 would not block.
 */
static unsigned int eventfd_poll(struct file *f, poll_table *pt)
{
	struct ir0_eventfd *e = f->private_data;
	unsigned long flags;
	uint64_t count;

	poll_wait(f, &e->wait, pt);
	flags = ir0_spin_lock_irqsave(&e->lock);
	count = e->count;
	ir0_spin_unlock_irqrestore(&e->lock, flags);
	return (count > 0 ? POLL_READABLE : 0) |
	       (count < UINT64_MAX - 1 ? POLL_WRITABLE : 0);
}

static int eventfd_show_fdinfo(struct file *f, char *buf, size_t count)
{
	struct ir0_eventfd *e = f->private_data;
	unsigned long flags;
	uint64_t value;

	flags = ir0_spin_lock_irqsave(&e->lock);
	value = e->count;
	ir0_spin_unlock_irqrestore(&e->lock, flags);
	return snprintf(buf, count, "eventfd-count: %16llx\neventfd-semaphore: %d\n",
			(unsigned long long)value, e->semaphore != 0);
}

static void eventfd_release(struct file *f)
{
	kfree(f->private_data);
}

static const struct file_operations eventfd_fops = {
	.type = FILE_EVENTFD,
	.name = "[eventfd]",
	.read = eventfd_read,
	.write = eventfd_write,
	.poll = eventfd_poll,
	.llseek = noop_llseek,
	.show_fdinfo = eventfd_show_fdinfo,
	.release = eventfd_release,
};

int64_t sys_eventfd2(unsigned int count, int flags)
{
	struct ir0_eventfd *e;
	int fd;

	if (flags & ~(IR0_EFD_CLOEXEC | IR0_EFD_NONBLOCK | IR0_EFD_SEMAPHORE))
		return -EINVAL;
	e = kmalloc(sizeof(*e));
	if (!e)
		return -ENOMEM;
	e->lock = (ir0_spinlock_t)IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
	e->count = count;
	init_waitqueue_head(&e->wait);
	e->semaphore = (flags & IR0_EFD_SEMAPHORE) != 0;
	fd = anon_file_getfd(&eventfd_fops, e,
			     O_RDWR | (flags & (O_CLOEXEC | O_NONBLOCK)));
	if (fd < 0)
		kfree(e);
	return fd;
}
