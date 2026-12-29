/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: notify.c
 * Description: inotify(7) (Linux fs/notify/inotify/): watches on objects by
 *              (superblock, inode), events queued per instance, read as
 *              struct inotify_event records.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/fsnotify.h>
#include <ir0/atomic.h>
#include <ir0/console.h>
#include <ir0/copy_user.h>
#include <ir0/cred.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/inode.h>
#include <ir0/kmem.h>
#include <ir0/path_user.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/spinlock.h>
#include <ir0/stat.h>
#include <string.h>
#include "vfs.h"

/* Linux /proc/sys/fs/inotify defaults. */
#define INOTIFY_MAX_EVENTS 16384u
#define INOTIFY_EVENT_SIZE 16u
#define INOTIFY_NAME_MAX   255u

struct inotify_kevent
{
	struct inotify_kevent *next;
	int32_t wd;
	uint32_t mask;
	uint32_t cookie;
	uint32_t len;		/* name bytes in the record, NULs included */
	char name[];
};

struct inotify_group
{
	struct inotify_kevent *head;
	struct inotify_kevent **tail;
	struct inotify_kevent *last;
	unsigned int queued;
	size_t bytes;
	int next_wd;
	wait_queue_head_t wait;	/* readers and pollers */
};

struct inotify_watch
{
	struct inotify_watch *next;
	struct inotify_group *group;
	const void *sb;
	uint64_t ino;
	uint32_t mask;
	int wd;
};

/* inotify_watches and every group's queue. */
static ir0_spinlock_t inotify_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_INNER);
static struct inotify_watch *inotify_watches;
/* Watches anywhere: until there is one, every hook returns at once. */
static atomic_t inotify_nr_watches;
static uint32_t inotify_cookie;

/* The record size of @name: padded to whole events, as Linux does. */
static uint32_t inotify_name_len(const char *name)
{
	size_t n;

	if (!name || !*name)
		return 0;
	n = strlen(name) + 1;
	return (uint32_t)((n + INOTIFY_EVENT_SIZE - 1) & ~(INOTIFY_EVENT_SIZE - 1));
}

/* With inotify_lock: queue an event, merged into an identical last one. */
static void inotify_queue(struct inotify_group *g, int wd, uint32_t mask,
			  uint32_t cookie, const char *name)
{
	uint32_t len = inotify_name_len(name);
	struct inotify_kevent *e = g->last;

	if (e && e->wd == wd && e->mask == mask && e->cookie == cookie &&
	    e->len == len && (!len || strcmp(e->name, name) == 0))
		return;
	if (g->queued >= INOTIFY_MAX_EVENTS)
	{
		if (e && e->mask == IN_Q_OVERFLOW)
			return;
		wd = -1;
		mask = IN_Q_OVERFLOW;
		cookie = 0;
		len = 0;
		name = NULL;
	}
	e = kcalloc(1, sizeof(*e) + len);
	if (!e)
		return;
	e->wd = wd;
	e->mask = mask;
	e->cookie = cookie;
	e->len = len;
	if (len)
		strcpy(e->name, name);
	*g->tail = e;
	g->tail = &e->next;
	g->last = e;
	g->queued++;
	g->bytes += INOTIFY_EVENT_SIZE + len;
	wake_up(&g->wait);
}

/* With inotify_lock: drop @w, which queues IN_IGNORED. */
static void inotify_drop(struct inotify_watch **link)
{
	struct inotify_watch *w = *link;

	*link = w->next;
	inotify_queue(w->group, w->wd, IN_IGNORED, 0, NULL);
	atomic_add(-1, &inotify_nr_watches);
	kfree(w);
}

/*
 * @event on the object @sb/@ino, as itself (@name NULL) or as the entry
 * @name of that directory. @gone: the object is gone, its watches end.
 */
static void inotify_event(const void *sb, uint64_t ino, uint32_t event,
			  uint32_t cookie, const char *name, int gone)
{
	struct inotify_watch **link = &inotify_watches;
	unsigned long flags = ir0_spin_lock_irqsave(&inotify_lock);

	while (*link)
	{
		struct inotify_watch *w = *link;

		if (w->sb != sb || w->ino != ino)
		{
			link = &w->next;
			continue;
		}
		if (w->mask & event & IN_ALL_EVENTS)
		{
			inotify_queue(w->group, w->wd,
				      event & (IN_ALL_EVENTS | IN_ISDIR), cookie,
				      name);
			if (w->mask & IN_ONESHOT)
			{
				inotify_drop(link);
				continue;
			}
		}
		if (gone)
		{
			inotify_drop(link);
			continue;
		}
		link = &w->next;
	}
	ir0_spin_unlock_irqrestore(&inotify_lock, flags);
}

static int inotify_active(void)
{
	return atomic_read(&inotify_nr_watches) != 0;
}

void fsnotify_prepare(struct inode *inode, struct fsnotify_obj *obj)
{
	stat_t st;

	memset(obj, 0, sizeof(*obj));
	if (!inotify_active() || !inode)
		return;
	obj->sb = inode->i_sb;
	obj->ino = inode->i_ino;
	obj->isdir = S_ISDIR(inode->i_mode);
	obj->nlink = inode_stat(inode, &st) == 0 ? (uint32_t)st.st_nlink : 1;
	obj->valid = 1;
}

/* fsnotify_prepare() of what @path names now, if anything. */
static void fsnotify_find(const char *path, struct fsnotify_obj *obj)
{
	struct inode *inode = NULL;

	if (inotify_active())
		(void)vfs_lookup_inode(path, &inode);
	fsnotify_prepare(inode, obj);
	iput(inode);
}

/* The event @event for the entry @path in its directory. */
static void fsnotify_parent(const char *path, uint32_t event, uint32_t cookie)
{
	const char *slash = strrchr(path, '/');
	struct fsnotify_obj dir;
	char *parent;
	size_t n;

	if (!slash || !slash[1])
		return;
	n = slash == path ? 1 : (size_t)(slash - path);
	parent = kmalloc(n + 1);
	if (!parent)
		return;
	memcpy(parent, path, n);
	parent[n] = 0;
	fsnotify_find(parent, &dir);
	kfree(parent);
	if (dir.valid)
		inotify_event(dir.sb, dir.ino, event, cookie, slash + 1, 0);
}

void fsnotify_create(const char *path)
{
	struct fsnotify_obj obj;

	if (!inotify_active())
		return;
	fsnotify_find(path, &obj);
	fsnotify_parent(path, IN_CREATE | (obj.isdir ? IN_ISDIR : 0), 0);
}

/* @obj lost a name: IN_ATTRIB while it has others, else IN_DELETE_SELF. */
static void fsnotify_unlinked(const struct fsnotify_obj *obj)
{
	if (!obj->isdir && obj->nlink > 1)
		inotify_event(obj->sb, obj->ino, IN_ATTRIB, 0, NULL, 0);
	else
		inotify_event(obj->sb, obj->ino, IN_DELETE_SELF, 0, NULL, 1);
}

void fsnotify_remove(const char *path, const struct fsnotify_obj *obj)
{
	if (!obj->valid)
		return;
	fsnotify_parent(path, IN_DELETE | (obj->isdir ? IN_ISDIR : 0), 0);
	fsnotify_unlinked(obj);
}

void fsnotify_move(const char *from, const char *to,
		   const struct fsnotify_obj *obj, const struct fsnotify_obj *old)
{
	uint32_t dir;
	uint32_t cookie;
	unsigned long flags;

	if (!obj->valid)
		return;
	flags = ir0_spin_lock_irqsave(&inotify_lock);
	cookie = ++inotify_cookie ? inotify_cookie : ++inotify_cookie;
	ir0_spin_unlock_irqrestore(&inotify_lock, flags);
	dir = obj->isdir ? IN_ISDIR : 0;
	fsnotify_parent(from, IN_MOVED_FROM | dir, cookie);
	fsnotify_parent(to, IN_MOVED_TO | dir, cookie);
	inotify_event(obj->sb, obj->ino, IN_MOVE_SELF, 0, NULL, 0);
	if (old && old->valid)
		fsnotify_unlinked(old);
}

void fsnotify_change(const char *path, struct inode *inode, uint32_t event)
{
	struct fsnotify_obj obj;

	if (!inotify_active() || !path)
		return;
	if (inode)
	{
		obj.sb = inode->i_sb;
		obj.ino = inode->i_ino;
		obj.isdir = S_ISDIR(inode->i_mode);
		obj.valid = 1;
	}
	else
	{
		fsnotify_find(path, &obj);
	}
	if (!obj.valid)
		return;
	if (obj.isdir)
		event |= IN_ISDIR;
	inotify_event(obj.sb, obj.ino, event, 0, NULL, 0);
	fsnotify_parent(path, event, 0);
}

void fsnotify_ino(const struct super_block *sb, ino_t dir, const char *name,
		  ino_t ino, uint32_t event)
{
	if (!inotify_active())
		return;
	inotify_event(sb, ino, event, 0, NULL, 0);
	inotify_event(sb, dir, event, 0, name, 0);
}

/* ------------------------------------------------------------------ */
/*  The inotify descriptor                                             */
/* ------------------------------------------------------------------ */

/* Linux inotify_read(): whole records, at least one; EINVAL if none fits. */
static int64_t inotify_read(struct file *f, void *buf, size_t count)
{
	struct inotify_group *g = f->private_data;
	struct inotify_kevent *e;
	unsigned long flags;
	size_t done = 0;
	int64_t ret;

	for (;;)
	{
		flags = ir0_spin_lock_irqsave(&inotify_lock);
		while ((e = g->head) != NULL &&
		       done + INOTIFY_EVENT_SIZE + e->len <= count)
		{
			g->head = e->next;
			if (!g->head)
			{
				g->tail = &g->head;
				g->last = NULL;
			}
			g->queued--;
			g->bytes -= INOTIFY_EVENT_SIZE + e->len;
			ir0_spin_unlock_irqrestore(&inotify_lock, flags);
			ret = copy_to_user((char *)buf + done, &e->wd,
					   INOTIFY_EVENT_SIZE + e->len) ?
				      -EFAULT :
				      (int64_t)(INOTIFY_EVENT_SIZE + e->len);
			kfree(e);
			if (ret < 0)
				return done ? (int64_t)done : ret;
			done += (size_t)ret;
			flags = ir0_spin_lock_irqsave(&inotify_lock);
		}
		ir0_spin_unlock_irqrestore(&inotify_lock, flags);
		if (done)
			return (int64_t)done;
		if (e)
			return -EINVAL;
		if (file_nonblock(f))
			return -EAGAIN;
		ret = file_wait_event(f, POLLIN, 0);
		if (ret < 0)
			return ret;
	}
}

static unsigned int inotify_poll(struct file *f, poll_table *pt)
{
	struct inotify_group *g = f->private_data;
	unsigned long flags;
	int ready;

	poll_wait(f, &g->wait, pt);
	flags = ir0_spin_lock_irqsave(&inotify_lock);
	ready = g->head != NULL;
	ir0_spin_unlock_irqrestore(&inotify_lock, flags);
	return ready ? POLL_READABLE : 0;
}

/* FIONREAD: the bytes queued. */
static int64_t inotify_ioctl(struct file *f, uint32_t request, void *arg)
{
	struct inotify_group *g = f->private_data;
	unsigned long flags;
	int bytes;

	if (request != IR0_CONSOLE_FIONREAD)
		return -ENOTTY;
	flags = ir0_spin_lock_irqsave(&inotify_lock);
	bytes = (int)g->bytes;
	ir0_spin_unlock_irqrestore(&inotify_lock, flags);
	return copy_to_user(arg, &bytes, sizeof(bytes)) ? -EFAULT : 0;
}

static void inotify_release(struct file *f)
{
	struct inotify_group *g = f->private_data;
	struct inotify_watch **link = &inotify_watches;
	struct inotify_kevent *e;
	unsigned long flags = ir0_spin_lock_irqsave(&inotify_lock);

	while (*link)
	{
		struct inotify_watch *w = *link;

		if (w->group != g)
		{
			link = &w->next;
			continue;
		}
		*link = w->next;
		atomic_add(-1, &inotify_nr_watches);
		kfree(w);
	}
	e = g->head;
	ir0_spin_unlock_irqrestore(&inotify_lock, flags);
	while (e)
	{
		struct inotify_kevent *next = e->next;

		kfree(e);
		e = next;
	}
	kfree(g);
}

/*
 * Linux inotify_fdinfo(): one line per watch, sdev in the kernel's
 * dev_t encoding (major << 20 | minor). No file handle: IR0 file
 * systems do not export one, and Linux then prints none.
 */
static int inotify_show_fdinfo(struct file *f, char *buf, size_t count)
{
	struct inotify_group *g = f->private_data;
	unsigned long flags = ir0_spin_lock_irqsave(&inotify_lock);
	struct inotify_watch *w;
	size_t off = 0;

	for (w = inotify_watches; w; w = w->next)
	{
		const struct super_block *sb = w->sb;
		dev_t dev = sb ? sb->s_dev : 0;
		int n;

		if (w->group != g)
			continue;
		n = snprintf(buf + off, off < count ? count - off : 0,
			     "inotify wd:%x ino:%llx sdev:%x mask:%x ignored_mask:0\n",
			     w->wd, (unsigned long long)w->ino,
			     (unsigned int)((IR0_MAJOR(dev) << 20) | IR0_MINOR(dev)),
			     w->mask & (IN_ALL_EVENTS | IN_ONESHOT | IN_EXCL_UNLINK));
		if (n > 0)
			off += (size_t)n;
	}
	ir0_spin_unlock_irqrestore(&inotify_lock, flags);
	return (int)off;
}

static const struct file_operations inotify_fops = {
	.type = FILE_INOTIFY,
	.name = "inotify",
	.read = inotify_read,
	.poll = inotify_poll,
	.ioctl = inotify_ioctl,
	.llseek = noop_llseek,
	.show_fdinfo = inotify_show_fdinfo,
	.release = inotify_release,
};

int64_t sys_inotify_init1(int flags)
{
	struct inotify_group *g;
	int fd;

	if (flags & ~(O_CLOEXEC | O_NONBLOCK))
		return -EINVAL;
	g = kcalloc(1, sizeof(*g));
	if (!g)
		return -ENOMEM;
	g->tail = &g->head;
	g->next_wd = 1;
	init_waitqueue_head(&g->wait);
	fd = anon_file_getfd(&inotify_fops, g, O_RDONLY | flags);
	if (fd < 0)
		kfree(g);
	return fd;
}

int64_t sys_inotify_init(void)
{
	return sys_inotify_init1(0);
}

/* The inotify instance behind @fd, held; or NULL with -errno in @err. */
static struct file *inotify_fget(int fd, int *err)
{
	struct file *f = fget(fd);

	*err = -EBADF;
	if (f && !file_is(f, FILE_INOTIFY))
	{
		fput(f);
		f = NULL;
		*err = -EINVAL;
	}
	return f;
}

int64_t sys_inotify_add_watch(int fd, const char *pathname, uint32_t mask)
{
	struct inotify_watch *w;
	struct inotify_watch *fresh;
	struct inotify_group *g;
	struct inode *inode;
	unsigned long flags;
	struct file *f;
	char *path;
	int64_t ret;
	int err;

	if (!(mask & IN_ALL_EVENTS))
		return -EINVAL;
	if ((mask & (IN_MASK_ADD | IN_MASK_CREATE)) ==
	    (IN_MASK_ADD | IN_MASK_CREATE))
		return -EINVAL;
	f = inotify_fget(fd, &err);
	if (!f)
		return err;
	g = f->private_data;
	/* Linux inotify_find_inode(): the lookup of stat(2), then read access. */
	path = kmalloc(VFS_PATH_MAX);
	ret = path ? ir0_resolve_user_path(pathname, path, VFS_PATH_MAX) : -ENOMEM;
	if (ret >= 0 && !(mask & IN_DONT_FOLLOW))
		ret = vfs_follow_symlinks(path, VFS_PATH_MAX);
	if (ret >= 0)
		ret = vfs_permission(path, ACCESS_READ, ir0_current_cred());
	if (ret >= 0)
		ret = vfs_lookup_inode(path, &inode);
	kfree(path);
	if (ret < 0)
	{
		fput(f);
		return ret;
	}
	if ((mask & IN_ONLYDIR) && !S_ISDIR(inode->i_mode))
	{
		iput(inode);
		fput(f);
		return -ENOTDIR;
	}
	fresh = kcalloc(1, sizeof(*fresh));
	flags = ir0_spin_lock_irqsave(&inotify_lock);
	for (w = inotify_watches; w; w = w->next)
	{
		if (w->group == g && w->sb == inode->i_sb && w->ino == inode->i_ino)
			break;
	}
	if (w)
	{
		ret = (mask & IN_MASK_CREATE) ? -EEXIST : w->wd;
		if (!(mask & IN_MASK_CREATE))
			w->mask = (mask & IN_MASK_ADD) ? w->mask | mask : mask;
	}
	else if (!fresh)
	{
		ret = -ENOMEM;
	}
	else
	{
		fresh->group = g;
		fresh->sb = inode->i_sb;
		fresh->ino = inode->i_ino;
		fresh->mask = mask;
		fresh->wd = g->next_wd++;
		fresh->next = inotify_watches;
		inotify_watches = fresh;
		atomic_add(1, &inotify_nr_watches);
		ret = fresh->wd;
		fresh = NULL;
	}
	ir0_spin_unlock_irqrestore(&inotify_lock, flags);
	kfree(fresh);
	iput(inode);
	fput(f);
	return ret;
}

int64_t sys_inotify_rm_watch(int fd, int wd)
{
	struct inotify_watch **link = &inotify_watches;
	struct inotify_group *g;
	unsigned long flags;
	struct file *f;
	int ret = -EINVAL;
	int err;

	f = inotify_fget(fd, &err);
	if (!f)
		return err;
	g = f->private_data;
	flags = ir0_spin_lock_irqsave(&inotify_lock);
	for (; *link; link = &(*link)->next)
	{
		if ((*link)->group == g && (*link)->wd == wd)
		{
			inotify_drop(link);
			ret = 0;
			break;
		}
	}
	ir0_spin_unlock_irqrestore(&inotify_lock, flags);
	fput(f);
	return ret;
}
