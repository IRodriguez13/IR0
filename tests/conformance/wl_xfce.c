// SPDX-License-Identifier: GPL-3.0-only
/*
 * IR0 Kernel — Core system software
 * Copyright (C) 2025-2026 Iván Rodriguez
 *
 * File: wl_xfce.c
 * Description: Workload profile "xfce": the descriptor and socket life of a
 *              desktop session. A server (epoll on an AF_UNIX listener)
 *              takes messages from clients of four threads each; every
 *              message carries a memfd, a pipe or a socket by SCM_RIGHTS
 *              whose content the server checks, and some replies carry one
 *              back. Meanwhile each client dups and closes descriptors,
 *              forks and execs from a threaded process, shuts down sockets
 *              under a blocked reader, closes sockets with descriptors
 *              still queued (cycles too), renames files under inotify,
 *              maps files shared and private (moved by mremap(2), kept
 *              after the file is unlinked, inherited by fork(2)), and
 *              takes real-time signals on an alternate stack. The parent
 *              SIGKILLs a client every two seconds and starts another.
 *
 *              It fails on any content read wrong, a client killed by
 *              anything but its SIGKILL, a failed exec, or the server
 *              holding more descriptors at the end than at the start.
 */

#include "workload.h"

#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>

#define MAX_CLIENTS 8
#define SENDERS 2
#define MAX_FDS 3
#define KIND_MEMFD 0
#define KIND_PIPE 1
#define KIND_SOCK 2
#define KINDS 3
#define SIG_RT 34
#define ALT_STACK 16384
#define THREAD_STACK 65536
#define DUP_BASE 200
#define EXEC_EVERY 64
#define KILL_EVERY_MS 2000
#define SERVER_FD_EXIT 5
#define THREADS (SENDERS + 2) /* senders, the churner, the mapper */
#define MAP_PAGES 32
#define MAPS 6

struct xmsg
{
	unsigned long seq;
	unsigned long tag[MAX_FDS];
	unsigned int kind[MAX_FDS];
	unsigned int nfds;
};

struct xrep
{
	unsigned long sum;
	unsigned long tag;
	unsigned int has_fd;
};

/* Counters of every process of the session: one shared page. */
struct xstats
{
	volatile int stop;
	volatile int server_stop;
	volatile long msgs;
	volatile long fds_sent;
	volatile long fds_back;
	volatile long verify_errors;
	volatile long io_errors;
	volatile long execs;
	volatile long exec_fail;
	volatile long kills;
	volatile long signals;
	volatile long handled;
	volatile long inotify;
	volatile long renames;
	volatile long blocked_shutdowns;
	volatile long queued_closes;
	volatile long file_maps;
	volatile long unlinked_maps;
	volatile long map_forks;
	volatile long server_fds_start;
	volatile long server_fds_end;
};

struct thread
{
	int index;
	volatile int tid;
	unsigned long rng;
	unsigned char alt[ALT_STACK] __attribute__((aligned(16)));
	unsigned char stack[THREAD_STACK] __attribute__((aligned(16)));
};

static struct xstats *st;
static char g_sock[200];
static char g_dir[200];
static const char *g_exe;
static int g_client;
static long g_pid;
static int g_inotify = -1;
static volatile int g_running;
static struct thread g_th[THREADS];
static unsigned char g_helper_stack[THREAD_STACK] __attribute__((aligned(16)));

static unsigned long tag_of(unsigned long seq, unsigned int i)
{
	return (seq * 0x9e3779b97f4a7c15UL + i + 1) ^ WL_SEED ^
	       ((unsigned long)g_client << 56);
}

static void bump(volatile long *c)
{
	__atomic_add_fetch(c, 1, __ATOMIC_RELAXED);
}

static void wrong(const char *what, unsigned long got, unsigned long want)
{
	bump(&st->verify_errors);
	rt_puts("# verify ");
	rt_puts(what);
	rt_puts(" got=");
	rt_putx(got);
	rt_puts(" want=");
	rt_putx(want);
	rt_puts("\n");
}

static int stopping(void)
{
	return __atomic_load_n(&st->stop, __ATOMIC_ACQUIRE);
}

static void set_altstack(struct thread *t)
{
	stack_t ss;

	ss.ss_sp = t->alt;
	ss.ss_size = sizeof(t->alt);
	ss.ss_flags = 0;
	S2(SYS_sigaltstack, &ss, 0);
}

/* A handler that runs on the thread's alternate stack, between syscalls. */
static void on_rt(int sig)
{
	volatile unsigned long canary[16];
	int i;

	for (i = 0; i < 16; i++)
		canary[i] = (unsigned long)sig * (unsigned long)(i + 1);
	for (i = 0; i < 16; i++)
	{
		if (canary[i] != (unsigned long)sig * (unsigned long)(i + 1))
			wrong("signal stack", canary[i], 0);
	}
	bump(&st->handled);
}

/* --- descriptor passing -------------------------------------------------- */

static long send_fds(int sock, const void *buf, size_t len, const int *fds,
		     unsigned int n)
{
	char space[CMSG_SPACE(sizeof(int) * MAX_FDS)];
	struct iovec iov = { (void *)buf, len };
	struct msghdr mh;
	struct cmsghdr *cm;

	rt_fill(&mh, 0, sizeof(mh));
	rt_fill(space, 0, sizeof(space));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (n)
	{
		mh.msg_control = space;
		mh.msg_controllen = CMSG_SPACE(sizeof(int) * n);
		cm = CMSG_FIRSTHDR(&mh);
		cm->cmsg_level = SOL_SOCKET;
		cm->cmsg_type = SCM_RIGHTS;
		cm->cmsg_len = CMSG_LEN(sizeof(int) * n);
		rt_copy(CMSG_DATA(cm), fds, sizeof(int) * n);
	}
	return S3(SYS_sendmsg, sock, &mh, MSG_NOSIGNAL);
}

/* Reads one message of @len; the descriptors it carried land in @fds. */
static long recv_fds(int sock, void *buf, size_t len, int *fds, unsigned int *n)
{
	char space[CMSG_SPACE(sizeof(int) * MAX_FDS)];
	struct iovec iov = { buf, len };
	struct msghdr mh;
	struct cmsghdr *cm;
	long r;

	rt_fill(&mh, 0, sizeof(mh));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = space;
	mh.msg_controllen = sizeof(space);
	r = S3(SYS_recvmsg, sock, &mh, MSG_CMSG_CLOEXEC | MSG_WAITALL);
	*n = 0;
	for (cm = CMSG_FIRSTHDR(&mh); r > 0 && cm; cm = CMSG_NXTHDR(&mh, cm))
	{
		if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS)
			continue;
		*n = (unsigned int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
		if (*n > MAX_FDS)
			*n = MAX_FDS;
		rt_copy(fds, CMSG_DATA(cm), sizeof(int) * *n);
	}
	return r;
}

/* A descriptor of @kind whose content is @tag; for a pipe, its read end. */
static int make_fd(unsigned int kind, unsigned long tag)
{
	int pair[2];
	long fd;
	long p;

	if (kind == KIND_MEMFD)
	{
		fd = S2(SYS_memfd_create, "wl-shm", 1 /* MFD_CLOEXEC */);
		if (fd < 0 || S2(SYS_ftruncate, fd, PG) != 0)
			return -1;
		p = S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (is_err(p))
			return -1;
		*(volatile unsigned long *)p = tag;
		S2(SYS_munmap, p, PG);
		return (int)fd;
	}
	if (kind == KIND_PIPE)
	{
		if (S2(SYS_pipe2, pair, O_CLOEXEC) != 0)
			return -1;
	}
	else if (S4(SYS_socketpair, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0,
		    pair) != 0)
	{
		return -1;
	}
	S3(SYS_write, pair[1], &tag, sizeof(tag));
	S1(SYS_close, pair[1]);
	return pair[0];
}

/* The tag a received descriptor holds, read as its kind asks. */
static unsigned long read_tag(int fd, unsigned int kind)
{
	unsigned long tag = 0;
	long p;

	if (kind == KIND_MEMFD)
	{
		p = S6(SYS_mmap, 0, PG, PROT_READ, MAP_SHARED, fd, 0);
		if (is_err(p))
			return ~0UL;
		tag = *(volatile unsigned long *)p;
		S2(SYS_munmap, p, PG);
		return tag;
	}
	if (S3(SYS_read, fd, &tag, sizeof(tag)) != sizeof(tag))
		return ~0UL;
	return tag;
}

/* --- the server ---------------------------------------------------------- */

static long count_fds(void)
{
	char buf[2048];
	long dir = S4(SYS_openat, AT_FDCWD, "/proc/self/fd",
		      O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	long n = 0;
	long r;
	long off;

	if (dir < 0)
		return -1;
	while ((r = S3(SYS_getdents64, dir, buf, sizeof(buf))) > 0)
	{
		for (off = 0; off < r;)
		{
			unsigned short reclen = *(unsigned short *)(buf + off + 16);
			const char *name = buf + off + 19;

			if (name[0] != '.')
				n++;
			off += reclen;
		}
	}
	S1(SYS_close, dir);
	return n - 1;
}

static void serve(int conn, unsigned long *seq)
{
	struct xmsg m;
	struct xrep rep;
	int fds[MAX_FDS];
	unsigned int n;
	unsigned int i;
	int back = -1;
	long r = recv_fds(conn, &m, sizeof(m), fds, &n);

	if (r <= 0)
		return;
	if (r != sizeof(m) || n != m.nfds || m.nfds > MAX_FDS)
	{
		wrong("message", (unsigned long)n, m.nfds);
		for (i = 0; i < n; i++)
			S1(SYS_close, fds[i]);
		return;
	}
	rep.sum = 0;
	for (i = 0; i < n; i++)
	{
		unsigned long tag = read_tag(fds[i], m.kind[i]);

		if (tag != m.tag[i])
			wrong("passed fd", tag, m.tag[i]);
		rep.sum += tag;
		S1(SYS_close, fds[i]);
	}
	rep.has_fd = (++*seq & 3) == 0;
	rep.tag = *seq * 0xbf58476d1ce4e5b9UL;
	if (rep.has_fd)
		back = make_fd(KIND_MEMFD, rep.tag);
	if (rep.has_fd && back < 0)
		rep.has_fd = 0;
	send_fds(conn, &rep, sizeof(rep), &back, rep.has_fd ? 1 : 0);
	if (back >= 0)
		S1(SYS_close, back);
	bump(&st->msgs);
}

static void server(void)
{
	struct sockaddr_un sa;
	struct epoll_event ev;
	struct epoll_event evs[16];
	unsigned long seq = 0;
	long lfd = S3(SYS_socket, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	long ep = S1(SYS_epoll_create1, EPOLL_CLOEXEC);
	long conns = 0;
	long n;
	long i;

	rt_fill(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	rt_cat(sa.sun_path, sizeof(sa.sun_path), g_sock);
	if (lfd < 0 || ep < 0 || S3(SYS_bind, lfd, &sa, sizeof(sa)) != 0 ||
	    S2(SYS_listen, lfd, 64) != 0)
		rt_exit(2);
	ev.events = EPOLLIN;
	ev.data.fd = (int)lfd;
	S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, lfd, &ev);
	st->server_fds_start = count_fds();
	while (!__atomic_load_n(&st->server_stop, __ATOMIC_ACQUIRE) || conns)
	{
		n = S4(SYS_epoll_wait, ep, evs, 16, 100);
		for (i = 0; i < n; i++)
		{
			int fd = evs[i].data.fd;
			char peek;

			if (fd == lfd)
			{
				long c = S4(SYS_accept4, lfd, 0, 0, SOCK_CLOEXEC);

				if (c < 0)
					continue;
				ev.events = EPOLLIN | EPOLLRDHUP;
				ev.data.fd = (int)c;
				S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, c, &ev);
				conns++;
				continue;
			}
			if (S6(SYS_recvfrom, fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT,
			       0, 0) > 0)
			{
				serve(fd, &seq);
				continue;
			}
			S4(SYS_epoll_ctl, ep, EPOLL_CTL_DEL, fd, 0);
			S1(SYS_close, fd);
			conns--;
		}
	}
	st->server_fds_end = count_fds();
	S1(SYS_close, ep);
	S1(SYS_close, lfd);
	S3(SYS_unlinkat, AT_FDCWD, g_sock, 0);
	rt_exit(st->server_fds_end == st->server_fds_start ? 0 : SERVER_FD_EXIT);
}

/* --- a client ------------------------------------------------------------ */

static long connect_server(void)
{
	struct sockaddr_un sa;
	long fd;
	int i;

	rt_fill(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	rt_cat(sa.sun_path, sizeof(sa.sun_path), g_sock);
	for (i = 0; i < 200; i++)
	{
		fd = S3(SYS_socket, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (fd < 0)
			return fd;
		if (S3(SYS_connect, fd, &sa, sizeof(sa)) == 0)
			return fd;
		S1(SYS_close, fd);
		rt_sleep_ms(10);
	}
	return -1;
}

static int sender(void *arg)
{
	struct thread *t = arg;
	long sock;
	unsigned long seq = (unsigned long)t->index << 40;

	t->tid = (int)S0(SYS_gettid);
	set_altstack(t);
	sock = connect_server();
	if (sock < 0)
	{
		bump(&st->io_errors);
		goto out;
	}
	while (!stopping())
	{
		struct xmsg m;
		struct xrep rep;
		int fds[MAX_FDS];
		int back[1];
		unsigned int nback;
		unsigned long sum = 0;
		unsigned int i;

		m.seq = ++seq;
		m.nfds = 1 + (unsigned int)(next_rand(&t->rng) % MAX_FDS);
		for (i = 0; i < m.nfds; i++)
		{
			m.kind[i] = (unsigned int)(next_rand(&t->rng) % KINDS);
			m.tag[i] = tag_of(m.seq, i);
			fds[i] = make_fd(m.kind[i], m.tag[i]);
			if (fds[i] < 0)
			{
				bump(&st->io_errors);
				m.nfds = i;
				break;
			}
			sum += m.tag[i];
		}
		if (m.nfds == 0)
			continue;
		if (send_fds((int)sock, &m, sizeof(m), fds, m.nfds) != sizeof(m))
			bump(&st->io_errors);
		for (i = 0; i < m.nfds; i++)
			S1(SYS_close, fds[i]);
		__atomic_add_fetch(&st->fds_sent, m.nfds, __ATOMIC_RELAXED);
		if (recv_fds((int)sock, &rep, sizeof(rep), back, &nback) !=
		    sizeof(rep))
		{
			bump(&st->io_errors);
			break;
		}
		if (rep.sum != sum)
			wrong("reply sum", rep.sum, sum);
		if (rep.has_fd != nback)
			wrong("reply fds", nback, rep.has_fd);
		if (nback)
		{
			unsigned long tag = read_tag(back[0], KIND_MEMFD);

			if (tag != rep.tag)
				wrong("reply fd", tag, rep.tag);
			S1(SYS_close, back[0]);
			bump(&st->fds_back);
		}
	}
	S1(SYS_close, sock);
out:
	__atomic_sub_fetch(&g_running, 1, __ATOMIC_ACQ_REL);
	return 0;
}

static int blocked_reader(void *arg)
{
	char c;

	S3(SYS_read, *(int *)arg, &c, 1);
	__atomic_store_n((int *)arg, -1, __ATOMIC_RELEASE);
	return 0;
}

/* A reader blocked in read(2) when its socket is shut down wakes with 0. */
static void shutdown_under_reader(void)
{
	static volatile int fd;
	int pair[2];
	int i;

	if (S4(SYS_socketpair, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0,
	       pair) != 0)
		return;
	fd = pair[0];
	if (rt_clone_fn(THREAD_FLAGS, g_helper_stack + sizeof(g_helper_stack),
			blocked_reader, (void *)&fd) < 0)
		goto out;
	rt_sleep_ms(1);
	S2(SYS_shutdown, pair[0], SHUT_RDWR);
	for (i = 0; i < 2000 && __atomic_load_n(&fd, __ATOMIC_ACQUIRE) != -1;
	     i++)
		rt_sleep_ms(1);
	if (fd != -1)
		wrong("blocked reader", 0, 1);
	bump(&st->blocked_shutdowns);
out:
	S1(SYS_close, pair[0]);
	S1(SYS_close, pair[1]);
}

/*
 * Sockets closed with descriptors still queued in them, one queue holding
 * its own socket: the kernel frees what was in flight.
 */
static void close_with_queued(unsigned long tag)
{
	int pair[2];
	int fd = make_fd(KIND_MEMFD, tag);

	if (fd < 0 || S4(SYS_socketpair, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC,
			 0, pair) != 0)
	{
		if (fd >= 0)
			S1(SYS_close, fd);
		return;
	}
	send_fds(pair[1], &tag, sizeof(tag), &fd, 1);
	send_fds(pair[1], &tag, sizeof(tag), &pair[0], 1);
	S1(SYS_close, fd);
	S1(SYS_close, pair[0]);
	S1(SYS_close, pair[1]);
	bump(&st->queued_closes);
}

static void exec_child(void)
{
	char *argv[3];
	int status = 0;
	long pid = rt_fork();

	if (pid == 0)
	{
		argv[0] = (char *)g_exe;
		argv[1] = WL_EXIT_ARG;
		argv[2] = 0;
		S3(SYS_execve, g_exe, argv, 0);
		rt_exit(127);
	}
	if (pid < 0 || rt_wait(pid, &status, 0) != pid || !RT_EXITED(status) ||
	    RT_EXITCODE(status) != 0)
	{
		bump(&st->exec_fail);
		rt_puts("# exec failed status=");
		rt_putn(status);
		rt_puts("\n");
		return;
	}
	bump(&st->execs);
}

static void file_churn(struct thread *t, unsigned long n)
{
	char a[16] = "f";
	char b[16] = "g";
	long dir = S4(SYS_openat, AT_FDCWD, g_dir,
		      O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	long fd;

	if (dir < 0)
		return;
	rt_catn(a, sizeof(a), (long)(n & 63));
	rt_catn(b, sizeof(b), (long)(n & 63));
	fd = S4(SYS_openat, dir, a, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
		0644);
	if (fd >= 0)
	{
		S3(SYS_write, fd, &n, sizeof(n));
		S1(SYS_close, fd);
		if (S4(SYS_renameat, dir, a, dir, b) == 0)
			bump(&st->renames);
		S3(SYS_unlinkat, dir, b, 0);
	}
	S3(SYS_dup3, dir, DUP_BASE + (int)(next_rand(&t->rng) % 16), O_CLOEXEC);
	S1(SYS_close, DUP_BASE + (int)(next_rand(&t->rng) % 16));
	S1(SYS_close, dir);
}

static int churner(void *arg)
{
	struct thread *t = arg;
	unsigned long n = 0;
	int i;

	t->tid = (int)S0(SYS_gettid);
	set_altstack(t);
	while (!stopping())
	{
		n++;
		file_churn(t, n);
		if (n % EXEC_EVERY == 0)
			exec_child();
		if (n % 16 == 0)
			shutdown_under_reader();
		if (n % 8 == 0)
			close_with_queued(tag_of(n, 7));
	}
	for (i = 0; i < 16; i++)
		S1(SYS_close, DUP_BASE + i);
	__atomic_sub_fetch(&g_running, 1, __ATOMIC_ACQ_REL);
	return 0;
}


/* --- file mappings ------------------------------------------------------- */

struct fmap
{
	unsigned char *p;
	unsigned long pages;
	unsigned long gen;
	int shared;
};

static unsigned long map_tag(unsigned long gen, unsigned long page)
{
	return (gen * 0x9e3779b97f4a7c15UL) ^ (page + 1) ^ WL_SEED ^
	       ((unsigned long)g_client << 48);
}

/* A file of MAP_PAGES pages, each starting with its tag of @gen. */
static long map_file(unsigned long gen, const char *name)
{
	unsigned long page[PG / sizeof(unsigned long)];
	unsigned long i;
	long dir = S4(SYS_openat, AT_FDCWD, g_dir,
		      O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	long fd;

	if (dir < 0)
		return dir;
	fd = S4(SYS_openat, dir, name, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC,
		0644);
	S1(SYS_close, dir);
	if (fd < 0)
		return fd;
	rt_fill(page, 0, sizeof(page));
	for (i = 0; i < MAP_PAGES; i++)
	{
		page[0] = map_tag(gen, i);
		if (S3(SYS_write, fd, page, sizeof(page)) != sizeof(page))
		{
			S1(SYS_close, fd);
			return -1;
		}
	}
	return fd;
}

static void map_check(const struct fmap *m, unsigned long page)
{
	unsigned long got = *(volatile unsigned long *)(m->p + page * PG);

	if (got != map_tag(m->gen, page))
		wrong(m->shared ? "shared file map" : "private file map", got,
		      map_tag(m->gen, page));
}

/* A child that reads what it inherited and writes its private copies. */
static void map_fork(struct fmap *maps)
{
	int status = 0;
	long pid = rt_fork();
	int i;

	if (pid == 0)
	{
		for (i = 0; i < MAPS; i++)
		{
			if (!maps[i].p)
				continue;
			map_check(&maps[i], maps[i].pages - 1);
			if (!maps[i].shared)
				*(volatile unsigned long *)maps[i].p ^= 1;
		}
		rt_exit(0);
	}
	if (pid > 0 && rt_wait(pid, &status, 0) == pid && status == 0)
		bump(&st->map_forks);
	else
		wrong("map fork", (unsigned long)status, 0);
}

static void unlink_map(void)
{
	char path[220] = "";

	rt_cat(path, sizeof(path), g_dir);
	rt_cat(path, sizeof(path), "/map");
	S3(SYS_unlinkat, AT_FDCWD, path, 0);
}

static int mapper(void *arg)
{
	struct thread *t = arg;
	struct fmap maps[MAPS];
	unsigned long gen = 1;
	long fd;
	int i;

	t->tid = (int)S0(SYS_gettid);
	set_altstack(t);
	rt_fill(maps, 0, sizeof(maps));
	fd = map_file(gen, "map");
	while (!stopping() && fd >= 0)
	{
		struct fmap *m = &maps[next_rand(&t->rng) % MAPS];
		unsigned long pick = next_rand(&t->rng) % 8;
		long r;

		if (m->p && pick < 3)
		{
			map_check(m, next_rand(&t->rng) % m->pages);
			if (m->shared)
				*(volatile unsigned long *)m->p = map_tag(m->gen, 0);
		}
		else if (m->p && pick == 3)
		{
			/* Smaller, then back where it may land elsewhere. */
			r = S5(SYS_mremap, m->p, m->pages * PG, PG, 0, 0);
			if (!is_err(r))
				r = S5(SYS_mremap, m->p, PG, m->pages * PG,
				       MREMAP_MAYMOVE, 0);
			if (is_err(r))
			{
				wrong("mremap", (unsigned long)-r, 0);
				m->p = 0;
				continue;
			}
			m->p = (unsigned char *)r;
			map_check(m, m->pages - 1);
		}
		else if (m->p && pick == 4)
		{
			S2(SYS_munmap, m->p, m->pages * PG);
			m->p = 0;
		}
		else if (pick == 5)
		{
			/* The file goes; its mappings keep the old one. */
			S1(SYS_close, fd);
			unlink_map();
			fd = map_file(++gen, "map");
			bump(&st->unlinked_maps);
		}
		else if (pick == 6)
		{
			map_fork(maps);
		}
		else if (!m->p)
		{
			m->shared = next_rand(&t->rng) & 1;
			r = S6(SYS_mmap, 0, MAP_PAGES * PG, PROT_READ | PROT_WRITE,
			       m->shared ? MAP_SHARED : MAP_PRIVATE, fd, 0);
			if (is_err(r))
			{
				wrong("file mmap", (unsigned long)-r, 0);
				continue;
			}
			m->p = (unsigned char *)r;
			m->pages = MAP_PAGES;
			m->gen = gen;
			map_check(m, 0);
			bump(&st->file_maps);
		}
	}
	for (i = 0; i < MAPS; i++)
	{
		if (maps[i].p)
			S2(SYS_munmap, maps[i].p, maps[i].pages * PG);
	}
	if (fd >= 0)
		S1(SYS_close, fd);
	unlink_map();
	__atomic_sub_fetch(&g_running, 1, __ATOMIC_ACQ_REL);
	return 0;
}

static void client(int k)
{
	static char evbuf[4096];
	unsigned long rng = (unsigned long)S0(SYS_getpid) ^ WL_SEED;
	int i;

	g_client = k;
	g_pid = S0(SYS_getpid);
	g_dir[0] = '\0';
	rt_cat(g_dir, sizeof(g_dir), g_sock);
	rt_cat(g_dir, sizeof(g_dir), ".d");
	rt_catn(g_dir, sizeof(g_dir), g_pid);
	S3(SYS_mkdirat, AT_FDCWD, g_dir, 0755);
	g_inotify = (int)S1(SYS_inotify_init1, IN_NONBLOCK | IN_CLOEXEC);
	if (g_inotify >= 0)
		S3(SYS_inotify_add_watch, g_inotify, g_dir,
		   IN_CREATE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE);
	rt_sigaction(SIG_RT, on_rt, SA_ONSTACK | SA_RESTART, 0);
	g_running = THREADS;
	for (i = 0; i < THREADS; i++)
	{
		g_th[i].index = k * 8 + i;
		g_th[i].rng = WL_SEED * 0x2545f4914f6cdd1dUL +
			      (unsigned long)(g_pid * 16 + i);
		if (rt_clone_fn(THREAD_FLAGS, g_th[i].stack + sizeof(g_th[i].stack),
				i < SENDERS ? sender :
				i == SENDERS ? churner : mapper, &g_th[i]) < 0)
			rt_exit(3);
	}
	/* This thread signals the others and drains inotify. */
	while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE) > 0)
	{
		int tid = g_th[next_rand(&rng) % THREADS].tid;

		if (tid > 0 && S3(SYS_tgkill, g_pid, tid, SIG_RT) == 0)
			bump(&st->signals);
		if (g_inotify >= 0)
		{
			long r = S3(SYS_read, g_inotify, evbuf, sizeof(evbuf));
			long off = 0;

			while (r > 0 && off < r)
			{
				struct inotify_event *e =
					(struct inotify_event *)(evbuf + off);

				bump(&st->inotify);
				off += (long)sizeof(*e) + e->len;
			}
		}
		rt_sleep_ms(1);
	}
	S3(SYS_unlinkat, AT_FDCWD, g_dir, AT_REMOVEDIR);
	rt_exit(0);
}

/* --- the session --------------------------------------------------------- */

static long start_client(int k)
{
	long pid = rt_fork();

	if (pid == 0)
		client(k);
	return pid;
}

/* The directory of a client that could not remove it. */
static void remove_dir(long pid)
{
	char name[200] = "";

	rt_cat(name, sizeof(name), g_sock);
	rt_cat(name, sizeof(name), ".d");
	rt_catn(name, sizeof(name), pid);
	rt_rmtree(AT_FDCWD, name, 0);
}

/* A client that ended on its own died of something: why. */
static const char *client_end(long pid, int status, long killed)
{
	if (pid == killed && RT_SIGNALED(status) && RT_TERMSIG(status) == SIGKILL)
		return 0;
	rt_puts("# client ");
	rt_putn(pid);
	rt_puts(" ended status=");
	rt_putn(status);
	rt_puts("\n");
	return "client_crashed";
}

const char wl_profile[] = "xfce";

const char *wl_run(const struct wl_env *env)
{
	long pids[MAX_CLIENTS];
	unsigned long rng = WL_SEED;
	const char *reason = 0;
	long server_pid;
	long start = rt_now_ms();
	long last_kill = start;
	long second = 0;
	int clients = env->cpus * 2;
	int status;
	int k;

	if (clients > MAX_CLIENTS)
		clients = MAX_CLIENTS;
	g_exe = env->exe;
	g_sock[0] = '\0';
	rt_cat(g_sock, sizeof(g_sock), env->base);
	rt_cat(g_sock, sizeof(g_sock), "/wl.sock.");
	rt_catn(g_sock, sizeof(g_sock), env->self);
	st = (struct xstats *)S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE,
				 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (is_err((long)st) || g_exe[0] != '/')
		return "setup";
	rt_fill(st, 0, sizeof(*st));
	put_n("# setup clients=", clients);
	put_n(" threads_each=", THREADS + 1);
	rt_puts("\n");

	server_pid = rt_fork();
	if (server_pid == 0)
		server();
	for (k = 0; k < clients; k++)
		pids[k] = start_client(k);
	while (rt_now_ms() - start < WL_SEC * 1000 && !reason)
	{
		long now = rt_now_ms();
		long pid;

		/* Orphans of a killed client (exec children) come to init too. */
		while ((pid = S4(SYS_wait4, -1, &status, WNOHANG, 0)) > 0)
		{
			if (pid == server_pid)
				reason = "server_died";
			for (k = 0; k < clients; k++)
			{
				if (pids[k] == pid && !reason)
					reason = client_end(pid, status, 0);
			}
		}
		if (now - last_kill >= KILL_EVERY_MS)
		{
			k = (int)(next_rand(&rng) % (unsigned long)clients);
			S2(SYS_kill, pids[k], SIGKILL);
			if (rt_wait(pids[k], &status, 0) == pids[k] && !reason)
				reason = client_end(pids[k], status, pids[k]);
			bump(&st->kills);
			remove_dir(pids[k]);
			pids[k] = start_client(k);
			last_kill = now;
		}
		if ((now - start) / 1000 > second)
		{
			second = (now - start) / 1000;
			put_n("# second ", second);
			put_n(" msgs=", st->msgs);
			put_n(" fds=", st->fds_sent);
			put_n(" execs=", st->execs);
			put_n(" kills=", st->kills);
			put_n(" signals=", st->handled);
			rt_puts("\n");
		}
		rt_sleep_ms(20);
	}
	__atomic_store_n(&st->stop, 1, __ATOMIC_RELEASE);
	for (k = 0; k < clients; k++)
	{
		if (rt_wait(pids[k], &status, 0) == pids[k] &&
		    (!RT_EXITED(status) || RT_EXITCODE(status) != 0) && !reason)
			reason = client_end(pids[k], status, 0);
	}
	__atomic_store_n(&st->server_stop, 1, __ATOMIC_RELEASE);
	if (rt_wait(server_pid, &status, 0) != server_pid ||
	    !RT_EXITED(status) || RT_EXITCODE(status) != 0)
	{
		if (!reason)
			reason = RT_EXITED(status) &&
					 RT_EXITCODE(status) == SERVER_FD_EXIT ?
				 "server_fd_leak" : "server_died";
	}
	for (k = 0; k < 100 && S4(SYS_wait4, -1, &status, WNOHANG, 0) != -ECHILD;
	     k++)
		rt_sleep_ms(10);

	put_n("# metrics msgs=", st->msgs);
	put_n(" fds_sent=", st->fds_sent);
	put_n(" fds_back=", st->fds_back);
	put_n(" execs=", st->execs);
	put_n(" exec_fail=", st->exec_fail);
	put_n(" kills=", st->kills);
	put_n(" signals_sent=", st->signals);
	put_n(" signals_handled=", st->handled);
	put_n(" inotify=", st->inotify);
	put_n(" renames=", st->renames);
	put_n(" blocked_shutdowns=", st->blocked_shutdowns);
	put_n(" queued_closes=", st->queued_closes);
	put_n(" file_maps=", st->file_maps);
	put_n(" unlinked_maps=", st->unlinked_maps);
	put_n(" map_forks=", st->map_forks);
	put_n(" server_fds=", st->server_fds_start);
	put_n("/", st->server_fds_end);
	put_n(" io_errors=", st->io_errors);
	put_n(" verify_errors=", st->verify_errors);
	rt_puts("\n");
	if (!reason && st->verify_errors)
		reason = "verify";
	if (!reason && st->exec_fail)
		reason = "exec";
	if (!reason && st->io_errors)
		reason = "io";
	S2(SYS_munmap, st, PG);
	return reason;
}
