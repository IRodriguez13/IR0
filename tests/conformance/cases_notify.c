/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: cases_notify.c
 * Description: Conformance cases for inotify(7): inotify_init1(2),
 *              inotify_add_watch(2), inotify_rm_watch(2) and the events
 *              of Linux fs/notify/inotify/ and include/linux/fsnotify.h.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <poll.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <time.h>

#define NOTIFY_BUF 4096
#define WAIT_MS 5000L

struct notify_log
{
	unsigned int n;
	uint32_t mask[32];
	uint32_t cookie[32];
	int wd[32];
	char name[32][16];
};

/* Read what is queued on @fd into @log; the bytes read, or -errno. */
static long notify_drain(long fd, struct notify_log *log)
{
	static char buf[NOTIFY_BUF] __attribute__((aligned(8)));
	long n = S3(SYS_read, fd, buf, sizeof(buf));
	long off = 0;

	log->n = 0;
	while (n > 0 && off < n && log->n < 32)
	{
		const struct inotify_event *ev = (const void *)(buf + off);

		log->mask[log->n] = ev->mask;
		log->cookie[log->n] = ev->cookie;
		log->wd[log->n] = ev->wd;
		log->name[log->n][0] = 0;
		if (ev->len)
		{
			if (ev->len % sizeof(struct inotify_event) != 0)
				return -1000;
			strncpy(log->name[log->n], ev->name, 15);
			log->name[log->n][15] = 0;
		}
		log->n++;
		off += (long)sizeof(*ev) + ev->len;
	}
	return n;
}

static int notify_is(const struct notify_log *log, unsigned int i,
		     uint32_t mask, const char *name)
{
	return i < log->n && log->mask[i] == mask &&
	       strcmp(log->name[i], name) == 0;
}

/* Events in a watched directory, in order: Linux fsnotify_*() hooks. */
int notify_dir_events(void)
{
	struct notify_log log;
	long fd;
	long wd;
	long f;
	long r;

	OK(r, S3(SYS_mkdirat, AT_FDCWD, "nd", 0755));
	OK(fd, S1(SYS_inotify_init1, IN_NONBLOCK | IN_CLOEXEC));
	EXPECT(S3(SYS_fcntl, fd, F_GETFD, 0), FD_CLOEXEC);
	OK(wd, S3(SYS_inotify_add_watch, fd, "nd",
		  IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE |
			  IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB));
	CHECK(wd >= 1);
	EXPECT_ERR(S3(SYS_read, fd, &log, 16), EAGAIN);
	OK(f, S4(SYS_openat, AT_FDCWD, "nd/a", O_CREAT | O_WRONLY, 0644));
	EXPECT(S3(SYS_write, f, "x", 1), 1);
	EXPECT(S1(SYS_close, f), 0);
	OK(r, S3(SYS_mkdirat, AT_FDCWD, "nd/s", 0755));
	OK(r, S4(SYS_fchmodat, AT_FDCWD, "nd/a", 0600, 0));
	OK(r, S4(SYS_renameat, AT_FDCWD, "nd/a", AT_FDCWD, "nd/b"));
	OK(r, S3(SYS_unlinkat, AT_FDCWD, "nd/b", 0));
	OK(r, S3(SYS_unlinkat, AT_FDCWD, "nd/s", AT_REMOVEDIR));
	OK(r, notify_drain(fd, &log));
	CHECK(log.n == 9);
	CHECK(log.wd[0] == wd);
	CHECK(notify_is(&log, 0, IN_CREATE, "a"));
	CHECK(notify_is(&log, 1, IN_MODIFY, "a"));
	CHECK(notify_is(&log, 2, IN_CLOSE_WRITE, "a"));
	CHECK(notify_is(&log, 3, IN_CREATE | IN_ISDIR, "s"));
	CHECK(notify_is(&log, 4, IN_ATTRIB, "a"));
	CHECK(notify_is(&log, 5, IN_MOVED_FROM, "a"));
	CHECK(notify_is(&log, 6, IN_MOVED_TO, "b"));
	CHECK(log.cookie[5] != 0 && log.cookie[5] == log.cookie[6]);
	CHECK(notify_is(&log, 7, IN_DELETE, "b"));
	CHECK(notify_is(&log, 8, IN_DELETE | IN_ISDIR, "s"));
	EXPECT(S1(SYS_close, fd), 0);
	OK(r, S3(SYS_unlinkat, AT_FDCWD, "nd", AT_REMOVEDIR));
	return CONF_PASS;
}

/* A watch on the object: its own events, then IN_IGNORED when it goes. */
int notify_self_events(void)
{
	struct notify_log log;
	unsigned int i;
	int seen_self = 0;
	int seen_ignored = 0;
	long fd;
	long wd;
	long f;
	long r;

	OK(f, conf_creat("ns", "abc"));
	EXPECT(S1(SYS_close, f), 0);
	OK(fd, S1(SYS_inotify_init1, IN_NONBLOCK));
	OK(wd, S3(SYS_inotify_add_watch, fd, "ns",
		  IN_MODIFY | IN_DELETE_SELF | IN_MOVE_SELF));
	OK(f, S4(SYS_openat, AT_FDCWD, "ns", O_WRONLY | O_APPEND, 0));
	EXPECT(S3(SYS_write, f, "d", 1), 1);
	EXPECT(S1(SYS_close, f), 0);
	OK(r, S4(SYS_renameat, AT_FDCWD, "ns", AT_FDCWD, "ns2"));
	OK(r, S3(SYS_unlinkat, AT_FDCWD, "ns2", 0));
	OK(r, notify_drain(fd, &log));
	CHECK(notify_is(&log, 0, IN_MODIFY, ""));
	CHECK(notify_is(&log, 1, IN_MOVE_SELF, ""));
	for (i = 2; i < log.n; i++)
	{
		CHECK(log.wd[i] == wd);
		seen_self |= log.mask[i] == IN_DELETE_SELF;
		seen_ignored |= log.mask[i] == IN_IGNORED;
	}
	CHECK(seen_self && seen_ignored);
	EXPECT_ERR(S2(SYS_inotify_rm_watch, fd, wd), EINVAL);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * Files the kernel generates are files each of its own: a watch on one is
 * not a watch on another. They have no pages to map, and nobody makes one.
 */
int notify_generated_files(void)
{
	long version;
	long uptime;
	long file;
	long fd;

	OK(fd, S1(SYS_inotify_init1, IN_NONBLOCK));
	OK(version, S3(SYS_inotify_add_watch, fd, "/proc/version", IN_MODIFY));
	OK(uptime, S3(SYS_inotify_add_watch, fd, "/proc/uptime", IN_MODIFY));
	CHECK(version != uptime);
	EXPECT(S3(SYS_inotify_add_watch, fd, "/proc/version", IN_MODIFY),
	       version);
	EXPECT(S1(SYS_close, fd), 0);
	OK(file, S4(SYS_openat, AT_FDCWD, "/proc/version", O_RDONLY, 0));
	EXPECT_ERR(S6(SYS_mmap, 0, 4096, PROT_READ, MAP_PRIVATE, file, 0),
		   ENODEV);
	EXPECT(S1(SYS_close, file), 0);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "/sys/kernel/conf-none",
		      O_CREAT | O_WRONLY, 0644), EACCES);
	return CONF_PASS;
}

/* inotify_add_watch(2) and inotify_rm_watch(2) rules and errors. */
int notify_watch_rules(void)
{
	struct notify_log log;
	char small[8];
	int avail = 0;
	long fd;
	long wd;
	long f;
	long r;

	EXPECT_ERR(S1(SYS_inotify_init1, 0x1), EINVAL);
	OK(fd, S1(SYS_inotify_init1, IN_NONBLOCK));
	OK(r, S3(SYS_mkdirat, AT_FDCWD, "nr", 0755));
	OK(f, conf_creat("nr/f", 0));
	EXPECT(S1(SYS_close, f), 0);
	EXPECT_ERR(S3(SYS_inotify_add_watch, fd, "nr", 0), EINVAL);
	EXPECT_ERR(S3(SYS_inotify_add_watch, fd, "nr/none", IN_CREATE), ENOENT);
	EXPECT_ERR(S3(SYS_inotify_add_watch, fd, "nr/f", IN_ATTRIB | IN_ONLYDIR),
		   ENOTDIR);
	EXPECT_ERR(S3(SYS_inotify_add_watch, 999, "nr", IN_CREATE), EBADF);
	OK(wd, S3(SYS_inotify_add_watch, fd, "nr", IN_CREATE));
	/* The same object again: the same watch, its mask replaced or added. */
	EXPECT(S3(SYS_inotify_add_watch, fd, "nr", IN_DELETE), wd);
	EXPECT(S3(SYS_inotify_add_watch, fd, "nr", IN_CREATE | IN_MASK_ADD), wd);
	EXPECT_ERR(S3(SYS_inotify_add_watch, fd, "nr", IN_CREATE | IN_MASK_CREATE),
		   EEXIST);
	OK(r, S3(SYS_unlinkat, AT_FDCWD, "nr/f", 0));
	OK(f, conf_creat("nr/g", 0));
	EXPECT(S1(SYS_close, f), 0);
	OK(r, S3(SYS_ioctl, fd, FIONREAD, &avail));
	CHECK(avail == 2 * (int)(sizeof(struct inotify_event) + 16));
	EXPECT_ERR(S3(SYS_read, fd, small, sizeof(small)), EINVAL);
	OK(r, notify_drain(fd, &log));
	CHECK(notify_is(&log, 0, IN_DELETE, "f"));
	CHECK(notify_is(&log, 1, IN_CREATE, "g"));
	EXPECT_ERR(S2(SYS_inotify_rm_watch, fd, wd + 100), EINVAL);
	EXPECT(S2(SYS_inotify_rm_watch, fd, wd), 0);
	OK(r, notify_drain(fd, &log));
	CHECK(log.n == 1 && log.wd[0] == wd && log.mask[0] == IN_IGNORED);
	/* IN_ONESHOT: one event, then the watch is gone. */
	OK(wd, S3(SYS_inotify_add_watch, fd, "nr", IN_DELETE | IN_ONESHOT));
	OK(r, S3(SYS_unlinkat, AT_FDCWD, "nr/g", 0));
	OK(r, notify_drain(fd, &log));
	CHECK(log.n == 2 && notify_is(&log, 0, IN_DELETE, "g"));
	CHECK(log.mask[1] == IN_IGNORED);
	EXPECT_ERR(S2(SYS_inotify_rm_watch, fd, wd), EINVAL);
	EXPECT(S1(SYS_close, fd), 0);
	OK(r, S3(SYS_unlinkat, AT_FDCWD, "nr", AT_REMOVEDIR));
	return CONF_PASS;
}

/* A blocking read and a poll wait for an event from another process. */
int notify_wait(void)
{
	struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000L };
	struct inotify_event *ev;
	static char buf[256] __attribute__((aligned(8)));
	struct pollfd p;
	int status = 0;
	long fd;
	long pid;
	long r;

	OK(r, S3(SYS_mkdirat, AT_FDCWD, "nw", 0755));
	OK(fd, S1(SYS_inotify_init1, 0));
	OK(r, S3(SYS_inotify_add_watch, fd, "nw", IN_CREATE));
	pid = rt_fork();
	if (pid == 0)
	{
		(void)S2(SYS_nanosleep, &ts, 0);
		r = conf_creat("nw/c1", 0);
		(void)S2(SYS_nanosleep, &ts, 0);
		rt_exit(r >= 0 && conf_creat("nw/c2", 0) >= 0 ? 0 : 1);
	}
	CHECK(pid > 0);
	OK(r, S3(SYS_read, fd, buf, sizeof(buf)));
	ev = (struct inotify_event *)buf;
	CHECK(ev->mask == IN_CREATE && strcmp(ev->name, "c1") == 0);
	p.fd = (int)fd;
	p.events = POLLIN;
	p.revents = 0;
	EXPECT(S5(SYS_ppoll, &p, 1, 0, 0, 8), 1);
	OK(r, S3(SYS_read, fd, buf, sizeof(buf)));
	CHECK(strcmp(ev->name, "c2") == 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(status == 0);
	EXPECT(S1(SYS_close, fd), 0);
	(void)S3(SYS_unlinkat, AT_FDCWD, "nw/c1", 0);
	(void)S3(SYS_unlinkat, AT_FDCWD, "nw/c2", 0);
	OK(r, S3(SYS_unlinkat, AT_FDCWD, "nw", AT_REMOVEDIR));
	return CONF_PASS;
}

/* A directory is opened and closed too; a name for O_PATH is not an open. */
int notify_dir_open_close(void)
{
	struct notify_log log;
	long root;
	long fd;
	long d;
	long r;

	OK(r, S3(SYS_mkdirat, AT_FDCWD, "no", 0755));
	OK(r, S3(SYS_mkdirat, AT_FDCWD, "no/s", 0755));
	OK(fd, S1(SYS_inotify_init1, IN_NONBLOCK));
	OK(root, S3(SYS_inotify_add_watch, fd, "no",
		    IN_OPEN | IN_CLOSE_NOWRITE | IN_CLOSE_WRITE));
	OK(d, S4(SYS_openat, AT_FDCWD, "no/s", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(S1(SYS_close, d), 0);
	OK(d, S4(SYS_openat, AT_FDCWD, "no", O_RDONLY | O_DIRECTORY, 0));
	EXPECT(S1(SYS_close, d), 0);
	OK(d, S4(SYS_openat, AT_FDCWD, "no/s", O_PATH, 0));
	EXPECT(S1(SYS_close, d), 0);
	OK(r, notify_drain(fd, &log));
	rt_diag("events", log.n);
	CHECK(log.n == 4);
	CHECK(notify_is(&log, 0, IN_OPEN | IN_ISDIR, "s"));
	CHECK(notify_is(&log, 1, IN_CLOSE_NOWRITE | IN_ISDIR, "s"));
	CHECK(notify_is(&log, 2, IN_OPEN | IN_ISDIR, ""));
	CHECK(notify_is(&log, 3, IN_CLOSE_NOWRITE | IN_ISDIR, ""));
	EXPECT(S1(SYS_close, fd), 0);
	OK(r, S3(SYS_unlinkat, AT_FDCWD, "no/s", AT_REMOVEDIR));
	OK(r, S3(SYS_unlinkat, AT_FDCWD, "no", AT_REMOVEDIR));
	return CONF_PASS;
}
