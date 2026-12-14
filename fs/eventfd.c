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
#include <ir0/process.h>
#include <ir0/copy_user.h>
#include <ir0/fcntl.h>
#include <ir0/cpu.h>
#include <stdint.h>
#include <string.h>
#include <ir0/files_struct.h>
#include <ir0/poll.h>

#define EFD_MAGIC 0x45464421u /* EFD! */

/*
 * One counter per eventfd2() call, freed with its last reference (Linux
 * struct eventfd_ctx): the count is bounded by RLIMIT_NOFILE and memory,
 * not by a table.
 */
struct ir0_eventfd
{
	uint32_t magic;
	int refs;
	uint64_t count;
};

static int ir0_eventfd_is(const struct ir0_eventfd *e)
{
	return e && e->magic == EFD_MAGIC;
}

void ir0_eventfd_acquire(struct ir0_eventfd *e)
{
	unsigned long irq_flags;

	if (!e || !ir0_eventfd_is(e))
		return;

	irq_flags = irq_save();
	e->refs++;
	irq_restore(irq_flags);
}

void ir0_eventfd_release(struct ir0_eventfd *e)
{
	unsigned long irq_flags;
	int last;

	if (!e || !ir0_eventfd_is(e))
		return;

	irq_flags = irq_save();
	if (e->refs > 0)
		e->refs--;
	last = (e->refs == 0);
	irq_restore(irq_flags);

	if (!last)
		return;
	e->magic = 0;
	kfree(e);
}

int ir0_eventfd_poll_readable(const struct ir0_eventfd *e)
{
	return (e && ir0_eventfd_is(e) && e->count > 0) ? 1 : 0;
}

/*
 * The counter peaks at 0xfffffffffffffffe (eventfd(2)): writable while a
 * write of 1 would not block, as Linux eventfd_poll().
 */
int ir0_eventfd_poll_writable(const struct ir0_eventfd *e)
{
	return (e && ir0_eventfd_is(e) && e->count < UINT64_MAX - 1) ? 1 : 0;
}

int64_t ir0_eventfd_read(struct ir0_eventfd *e, void *buf, size_t count, int nonblock)
{
	uint64_t v;

	if (!e || !ir0_eventfd_is(e) || !buf)
		return -EINVAL;
	if (count < sizeof(uint64_t))
		return -EINVAL;
	if (e->count == 0)
		return nonblock ? -EAGAIN : -EAGAIN;
	v = e->count;
	e->count = 0;
	poll_wake_check();
	if (copy_to_user(buf, &v, sizeof(v)) != 0)
		return -EFAULT;
	return (ssize_t)sizeof(v);
}

int64_t ir0_eventfd_write(struct ir0_eventfd *e, const void *buf, size_t count,
			  int nonblock)
{
	uint64_t add = 0;

	(void)nonblock;
	if (!e || !ir0_eventfd_is(e) || !buf)
		return -EINVAL;
	if (count < sizeof(uint64_t))
		return -EINVAL;
	if (copy_from_user(&add, buf, sizeof(add)) != 0)
		return -EFAULT;
	if (add == UINT64_MAX)
		return -EINVAL;
	/* The sum must stay at or below 0xfffffffffffffffe. */
	if (UINT64_MAX - e->count <= add)
		return -EAGAIN;
	e->count += add;
	poll_wake_check();
	return (ssize_t)sizeof(add);
}

int64_t sys_eventfd2(unsigned int count, int flags)
{
	struct ir0_eventfd *e;
	fd_entry_t *tab;
	int fd;

	if (!process_get_current())
		return -ESRCH;
	if (flags & ~(IR0_EFD_CLOEXEC | IR0_EFD_NONBLOCK))
		return -EINVAL;
	e = kmalloc(sizeof(*e));
	if (!e)
		return -ENOMEM;
	e->magic = EFD_MAGIC;
	e->refs = 1;
	e->count = count;
	fd = fd_alloc_lowest(3);
	tab = fd >= 0 ? get_process_fd_table() : NULL;
	if (!tab)
	{
		ir0_eventfd_release(e);
		return fd < 0 ? fd : -ESRCH;
	}
	memset(&tab[fd], 0, sizeof(tab[fd]));
	tab[fd].in_use = true;
	tab[fd].is_eventfd = true;
	tab[fd].vfs_file = e;
	tab[fd].flags = O_RDWR;
	if (flags & IR0_EFD_NONBLOCK)
		tab[fd].flags |= O_NONBLOCK;
	if (flags & IR0_EFD_CLOEXEC)
		tab[fd].fd_flags = FD_CLOEXEC;
	fd_slot_note_created(&tab[fd]);
	return fd;
}
