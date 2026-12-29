/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: io_sys.c
 * Description: I/O wait syscalls (poll/select/pause/nanosleep)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "io_syscalls.h"
#include "syscalls_glue.h"
#include <ir0/kmem.h>
#include <ir0/vmalloc.h>
#include <ir0/poll.h>
#include <ir0/wait.h>
#include <ir0/console.h>
#include <ir0/devfs.h>
#include <ir0/sched.h>
#include <ir0/io_async.h>
#include <ir0/clock.h>
#include <ir0/clock_wait.h>
#include <ir0/syscall.h>
#include <ir0/cpu.h>
#include <ir0/ktm/klog.h>
#include <ir0/file.h>
#include <ir0/file_lock.h>
#include <ir0/fs_compat.h>
#include <ir0/vfs_file.h>
#include <ir0/overflow.h>
#include <ir0/spinlock.h>
#include <ir0/shmem.h>
#include <ir0/timekeeping.h>
#include <ir0/time_user.h>
#include <limits.h>

/* Linux SEEK_MAX: whence values lseek(2) knows (SEEK_SET .. SEEK_HOLE). */
#define LSEEK_WHENCE_MAX 4
/* asm-generic/ioctls.h, the same on x86-64 and arm64. */
#define IOCTL_FIONBIO 0x5421
#define IOCTL_FIONCLEX 0x5450
#define IOCTL_FIOCLEX 0x5451
#define IOCTL_FIOASYNC 0x5452
/* Queues a poller sleeps on without allocating, then a page at a time. */
#define POLL_INLINE_ENTRIES	8
#define POLL_PAGE_ENTRIES	48


/* poll(2): wait for events on fds; blocks until one is ready or the timeout. */

/*
 * A task blocked in poll, select, epoll_wait or a blocking fd operation
 * sleeps on the queue of each file it looks at, the ones their ->poll()
 * names through poll_wait() (Linux poll_wqueues), and on this queue for
 * the producers that still call poll_wake_check(). The no-lost-wakeup
 * contract is Linux's: queue, BLOCKED, test, sleep. A timed wait arms its
 * deadline on the task's timer.
 */
static wait_queue_head_t poll_wq = WAIT_QUEUE_HEAD_INIT;

/* One queue a poller sleeps on (Linux struct poll_table_entry). */
struct poll_table_entry
{
  struct file *f;		/* held while queued; NULL for a non-file source */
  wait_queue_head_t *wq;
  struct wait_queue_entry we;
};

struct poll_table_page
{
  struct poll_table_page *next;
  unsigned int n;
  struct poll_table_entry entries[POLL_PAGE_ENTRIES];
};

/* The queues of one wait (Linux struct poll_wqueues); pt comes first. */
struct poll_wqueues
{
  poll_table pt;
  struct process *task;
  int error;			/* a queue was missed: look every tick */
  unsigned int n;
  struct poll_table_entry inline_entries[POLL_INLINE_ENTRIES];
  struct poll_table_page *pages;
};

static struct poll_table_entry *poll_get_entry(struct poll_wqueues *p)
{
  struct poll_table_page *page = p->pages;

  if (p->n < POLL_INLINE_ENTRIES)
    return &p->inline_entries[p->n++];
  if (!page || page->n == POLL_PAGE_ENTRIES)
  {
    page = kmalloc(sizeof(*page));
    if (!page)
      return NULL;
    page->n = 0;
    page->next = p->pages;
    p->pages = page;
  }
  return &page->entries[page->n++];
}

/* Linux __pollwait(): sleep on @wq too. */
static void poll_queue_add(struct file *f, wait_queue_head_t *wq, poll_table *pt)
{
  struct poll_wqueues *p = (struct poll_wqueues *)pt;
  struct poll_table_entry *e = poll_get_entry(p);

  if (!e)
  {
    p->error = 1;
    return;
  }
  e->f = f ? get_file(f) : NULL;
  e->wq = wq;
  init_waitqueue_entry(&e->we, p->task);
  if (pt->exclusive)
    add_wait_queue_exclusive(wq, &e->we);
  else
    add_wait_queue(wq, &e->we);
}

static void poll_remove_entry(struct poll_table_entry *e)
{
  remove_wait_queue(e->wq, &e->we);
  if (e->f)
    fput(e->f);
}

/* Linux poll_freewait(). */
static void poll_freewait(struct poll_wqueues *p)
{
  unsigned int i;

  for (i = 0; i < p->n; i++)
    poll_remove_entry(&p->inline_entries[i]);
  while (p->pages)
  {
    struct poll_table_page *page = p->pages;

    for (i = 0; i < page->n; i++)
      poll_remove_entry(&page->entries[i]);
    p->pages = page->next;
    kfree(page);
  }
}

/*
 * syscall_sleep_ms_locked - Block the current task for @ms between polls of
 * a blocking syscall's condition. A signal ends the sleep with -ERESTARTSYS
 * (Linux wait_event_interruptible()): the syscall exit restarts the call
 * under SA_RESTART or fails it with EINTR. Callers whose Linux counterpart
 * never restarts (poll, select, epoll_wait) report -EINTR themselves.
 */
int64_t syscall_sleep_ms_locked(uint64_t ms)
{
	uint64_t now;
	int ret;

	if (!process_get_current())
		return -ESRCH;
	if (ms == 0)
		return 0;

	now = ktime_get_ns();
	ret = ir0_clock_wait_block_until(now + ms * NSEC_PER_MSEC);
	if (ret == -EINTR)
		return -ERESTARTSYS;
	if (ret < 0)
		return ret;
	return 0;
}

unsigned int fd_poll_mask(int fd, poll_table *pt)
{
  struct fd f_fd __free(fdput) = fdget(fd);
  struct file *f = fd_file(f_fd);

  return f ? file_poll(f, pt) : POLLNVAL;
}

/*
 * Linux do_pollfd(): revents are the requested events that hold plus
 * POLLERR and POLLHUP, which are always reported; a closed fd is POLLNVAL
 * (dropped for epoll, whose closed watches Linux removes) and a negative
 * one is skipped. Sets *@busy when an fd asked to be polled again
 * (POLL_BUSY_LOOP). Returns how many entries have revents.
 */
static int poll_check_ready(struct pollfd *fds, unsigned int nfds, int epoll,
                            poll_table *pt)
{
  int count = 0;
  unsigned int i;

  for (i = 0; i < nfds; i++)
  {
    unsigned int mask;

    fds[i].revents = 0;
    if (fds[i].fd < 0)
      continue;
    mask = fd_poll_mask(fds[i].fd, pt);
    if (mask & POLL_BUSY_LOOP)
    {
      if (pt)
        pt->busy = 1;
      mask &= ~POLL_BUSY_LOOP;
    }
    if (mask & POLLNVAL)
      mask = epoll ? 0 : POLLNVAL;
    else
      mask &= (unsigned int)(unsigned short)fds[i].events | POLLERR | POLLHUP;
    fds[i].revents = (short)mask;
    if (mask)
      count++;
  }
  return count;
}

/* Linux do_poll(): the ready count, 0 at @expire, or -EINTR. */
int poll_wait_until(poll_ready_t ready, void *arg, uint64_t expire)
{
  process_t *self = process_get_current();
  struct poll_wqueues pw = { .pt = { ._qproc = poll_queue_add }, .task = self };
  struct wait_queue_entry we;
  int count;

  init_waitqueue_entry(&we, self);
  add_wait_queue(&poll_wq, &we);
  for (;;)
  {
    uint64_t now;

    set_current_state(PROCESS_BLOCKED);
    pw.pt.busy = 0;
    count = ready(arg, &pw.pt);
    /* Queued on every source by the first pass (Linux do_poll()). */
    pw.pt._qproc = NULL;
    if (count > 0 || signal_pending(self))
      break;
    now = ktime_get_ns();
    if (expire != (uint64_t)-1 && now >= expire)
      break;
    /* A busy source, or one not queued on, is looked at again a tick later. */
    if (pw.pt.busy || pw.error)
      ir0_clock_wait_arm(self, expire - now < NSEC_PER_MSEC ? expire
                                                             : now + NSEC_PER_MSEC);
    else if (expire != (uint64_t)-1)
      ir0_clock_wait_arm(self, expire);
    schedule();
    ir0_clock_wait_disarm(self);
  }
  __set_current_state(PROCESS_RUNNING);
  remove_wait_queue(&poll_wq, &we);
  poll_freewait(&pw);
  process_restore_user_task_segments(self);
  if (count == 0 && signal_pending(self))
    return -EINTR;
  return count;
}

struct poll_fds
{
  struct pollfd *fds;
  unsigned int nfds;
  int epoll;
};

static int poll_fds_ready(void *arg, poll_table *pt)
{
  struct poll_fds *p = arg;

  return poll_check_ready(p->fds, p->nfds, p->epoll, pt);
}

int poll_wait_fds(struct pollfd *fds, unsigned int nfds, uint64_t expire,
                  int epoll)
{
  struct poll_fds arg = { .fds = fds, .nfds = nfds, .epoll = epoll };

  return poll_wait_until(poll_fds_ready, &arg, expire);
}

struct poll_file
{
  struct file *f;
  unsigned int events;
};

static int poll_file_ready(void *arg, poll_table *pt)
{
  struct poll_file *p = arg;

  return (file_poll(p->f, pt) & (p->events | POLLERR | POLLHUP)) != 0;
}

int64_t file_wait_event(struct file *f, unsigned int events, uint64_t expire)
{
  struct poll_file arg = { .f = f, .events = events };

  if (!expire)
    expire = (uint64_t)-1;
  /*
   * A busy-polled file only changes when its operation polls the producer
   * (the NIC): give the caller one tick, then let it retry.
   */
  if (file_poll(f, NULL) & POLL_BUSY_LOOP)
  {
    uint64_t tick = ktime_get_ns() + NSEC_PER_MSEC;

    if (expire > tick)
      expire = tick;
  }
  return poll_wait_until(poll_file_ready, &arg, expire) < 0 ? -ERESTARTSYS : 0;
}

/*
 * Linux do_sys_poll(): wait until @expire, 0 to only look and UINT64_MAX for
 * ever. -EINTR for a signal.
 */
static int64_t do_poll(struct pollfd *user_fds, unsigned int nfds, uint64_t expire)
{
  const size_t size = (size_t)nfds * sizeof(struct pollfd);
  struct pollfd *kfds = NULL;
  int ready;

  if (!process_get_current())
    return -ESRCH;
  /* Linux do_sys_poll(): more entries than RLIMIT_NOFILE is EINVAL. */
  if (nfds > (unsigned int)process_nofile_limit(process_get_current()))
    return -EINVAL;
  if (nfds)
  {
    kfds = kvzalloc(size);
    if (!kfds)
      return -ENOMEM;
    if (copy_from_user(kfds, user_fds, size) != 0)
    {
      kvfree(kfds);
      return -EFAULT;
    }
  }
  ready = poll_check_ready(kfds, nfds, 0, NULL);
  if (ready == 0 && expire != 0)
    ready = poll_wait_fds(kfds, nfds, expire, 0);
  if (ready >= 0 && nfds && copy_to_user(user_fds, kfds, size) != 0)
    ready = -EFAULT;
  kvfree(kfds);
  return ready;
}

/* The end of a wait of @timeout_ms that begins now, for do_poll(). */
static uint64_t poll_expire(int timeout_ms)
{
  if (timeout_ms <= 0)
    return timeout_ms < 0 ? (uint64_t)-1 : 0;
  return ktime_get_ns() + (uint64_t)timeout_ms * NSEC_PER_MSEC;
}

/* do_poll() that goes on from here after a signal without a handler. */
static int64_t poll_until(const struct restart_block *wait)
{
  int64_t ret = do_poll(wait->poll.fds, wait->poll.nfds, wait->deadline);

  return ret == -EINTR ? set_restart_block(wait) : ret;
}

int64_t sys_poll(struct pollfd *user_fds, unsigned int nfds, int timeout_ms)
{
  const struct restart_block wait = {
      .fn = poll_until,
      .deadline = poll_expire(timeout_ms),
      .poll = { .fds = user_fds, .nfds = nfds },
  };

  return poll_until(&wait);
}

int io_temp_sigmask_begin(const void *user_sigmask, size_t sigsetsize,
			  int *applied, uint64_t *saved_mask)
{
  sigset_t kset;
  uint64_t legacy64;
  uint64_t new_mask;

  if (!applied || !saved_mask)
    return -EINVAL;
  *applied = 0;
  *saved_mask = 0;
  if (!user_sigmask)
    return 0;
  if (!process_get_current())
    return -ESRCH;

  if (sigsetsize == sizeof(uint64_t))
  {
    if (copy_from_user(&legacy64, user_sigmask, sizeof(legacy64)) != 0)
      return -EFAULT;
    new_mask = legacy64;
  }
  else if (sigsetsize == sizeof(sigset_t))
  {
    if (copy_from_user(&kset, user_sigmask, sizeof(kset)) != 0)
      return -EFAULT;
    new_mask = ir0_sigset_word(&kset);
  }
  else
    return -EINVAL;

  *saved_mask = process_get_current()->signal_mask;
  set_current_blocked(new_mask);
  *applied = 1;
  return 0;
}

/*
 * Linux restore_saved_sigmask_unless(): a call a signal interrupted keeps
 * the temporary mask, so the handler runs with it (its frame saves the
 * caller's) and the syscall exit restores the caller's when none runs.
 * Otherwise the caller's mask is back at once.
 */
void io_temp_sigmask_end(int applied, uint64_t saved_mask, int64_t ret)
{
  process_t *self = process_get_current();

  if (!applied || !self)
    return;
  if (ret == -EINTR || ret == -ERESTARTNOHAND)
  {
    self->saved_sigmask = saved_mask;
    self->restore_sigmask = 1;
    return;
  }
  set_current_blocked(saved_mask);
}

int io_timeout_ms(const struct timespec *ts)
{
  if (ts->tv_sec >= INT_MAX / 1000)
    return INT_MAX;
  return (int)(ts->tv_sec * 1000 + (ts->tv_nsec + 999999L) / 1000000L);
}

int64_t sys_ppoll(struct pollfd *user_fds, unsigned int nfds,
		  const struct timespec *timeout, const sigset_t *sigmask,
		  size_t sigsetsize)
{
  struct timespec ts;
  uint64_t saved_mask = 0;
  int timeout_ms = -1;
  int mask_applied = 0;
  int64_t ret;
  int rc;

  if (!process_get_current())
    return -ESRCH;
  if (timeout)
  {
    if (get_timespec64(&ts, timeout) != 0)
      return -EFAULT;
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L)
      return -EINVAL;
    timeout_ms = io_timeout_ms(&ts);
  }

  rc = io_temp_sigmask_begin(sigmask, sigsetsize, &mask_applied, &saved_mask);
  if (rc < 0)
    return rc;

  ret = do_poll(user_fds, nfds, poll_expire(timeout_ms));
  io_temp_sigmask_end(mask_applied, saved_mask, ret);
  return ret;
}


/*
 * The bytes of a set of @nfds descriptors, whole longs (Linux FDS_BYTES()):
 * the program may have no more than that.
 */
static size_t fd_set_bytes(int nfds)
{
  size_t size = in_compat_syscall() ? sizeof(int32_t) : sizeof(ir0_fd_mask);

  return ((size_t)nfds + size * 8 - 1) / (size * 8) * size;
}

/**
 * io_select_timeout_ms - select(2) core with kernel timeout_ms.
 * @has_timeout: 0 = infinite wait; 1 = use @timeout_ms (may be 0).
 */
int64_t io_select_timeout_ms(int nfds, fd_set *user_r, fd_set *user_w,
			     fd_set *user_e, int timeout_ms, int has_timeout)
{
  fd_set kr;
  fd_set kw;
  fd_set ke;
  struct pollfd *pfds __free(kfree) = NULL;
  unsigned int npoll = 0;
  size_t bytes;
  uint64_t expire;
  int ready;
  unsigned int i;
  int fd;

  if (!process_get_current())
    return -ESRCH;
  if (signal_pending(process_get_current()))
    return -EINTR;
  /*
   * nfds is max_fd+1 (Linux/X11 often MaxClients=256), not the count of
   * interesting fds. Cap to IR0_FD_SETSIZE; compact interest into pfds[].
   */
  if (nfds < 0 || nfds > IR0_FD_SETSIZE)
    return -EINVAL;
  if (!has_timeout)
    timeout_ms = -1;
  bytes = fd_set_bytes(nfds);

  IR0_FD_ZERO(&kr);
  IR0_FD_ZERO(&kw);
  IR0_FD_ZERO(&ke);
  if ((user_r && copy_from_user(&kr, user_r, bytes) != 0) ||
      (user_w && copy_from_user(&kw, user_w, bytes) != 0) ||
      (user_e && copy_from_user(&ke, user_e, bytes) != 0))
    return -EFAULT;

  for (fd = 0; fd < nfds; fd++)
  {
    short ev = 0;

    if (user_r && IR0_FD_ISSET(fd, &kr))
      ev |= POLLIN;
    if (user_w && IR0_FD_ISSET(fd, &kw))
      ev |= POLLOUT;
    if (user_e && IR0_FD_ISSET(fd, &ke))
      ev |= POLLPRI;
    if (!ev)
      continue;
    /* Linux max_select_fd(): a closed descriptor in any set is EBADF. */
    if (fd_poll_mask(fd, NULL) == POLLNVAL)
      return -EBADF;
    if (!pfds)
    {
      /* At most one entry per descriptor below nfds. */
      pfds = kcalloc((size_t)nfds, sizeof(*pfds));
      if (!pfds)
        return -ENOMEM;
    }
    pfds[npoll].fd = fd;
    pfds[npoll].events = ev;
    pfds[npoll].revents = 0;
    npoll++;
  }

  if (npoll == 0)
  {
    if (timeout_ms == 0)
      return 0;
    if (timeout_ms < 0)
    {
      for (;;)
      {
        int64_t ret = syscall_sleep_ms_locked(1000);

        if (ret < 0)
          return ret == -ERESTARTSYS ? -EINTR : ret;
        if (signal_pending(process_get_current()))
          return -EINTR;
      }
    }
    {
      int64_t slept = syscall_sleep_ms_locked((uint64_t)timeout_ms);

      if (slept < 0)
        return slept == -ERESTARTSYS ? -EINTR : slept;
      if (signal_pending(process_get_current()))
        return -EINTR;
      return 0;
    }
  }

  expire = (timeout_ms < 0) ? (uint64_t)-1
                            : ktime_get_ns() + (uint64_t)timeout_ms * NSEC_PER_MSEC;
  ready = 0;
  for (;;)
  {
    ready = poll_check_ready(pfds, npoll, 0, NULL);
    if (ready > 0 || timeout_ms == 0)
      break;
    if (timeout_ms >= 0 && expire != (uint64_t)-1 &&
        ktime_get_ns() >= expire)
      break;
    if (signal_pending(process_get_current()))
      return -EINTR;

	ready = poll_wait_fds(pfds, npoll, expire, 0);
	if (ready < 0)
		return ready;
	if (ready > 0)
		break;
  }

  /*
   * Linux do_select(): readable is POLLIN_SET (hang-up and error count, so
   * a read returns at once), writable POLLOUT_SET, exceptional POLLEX_SET
   * (POLLPRI). The result counts set bits, so one fd ready for reading and
   * writing counts twice.
   */
  IR0_FD_ZERO(&kr);
  IR0_FD_ZERO(&kw);
  IR0_FD_ZERO(&ke);
  ready = 0;
  for (i = 0; i < npoll; i++)
  {
    fd = pfds[i].fd;
    if ((pfds[i].events & POLLIN) &&
        (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)))
    {
      IR0_FD_SET(fd, &kr);
      ready++;
    }
    if ((pfds[i].events & POLLOUT) &&
        (pfds[i].revents & (POLLOUT | POLLERR)))
    {
      IR0_FD_SET(fd, &kw);
      ready++;
    }
    if ((pfds[i].events & POLLPRI) && (pfds[i].revents & POLLPRI))
    {
      IR0_FD_SET(fd, &ke);
      ready++;
    }
  }

  if (user_r && copy_to_user(user_r, &kr, bytes) != 0)
    return -EFAULT;
  if (user_w && copy_to_user(user_w, &kw, bytes) != 0)
    return -EFAULT;
  if (user_e && copy_to_user(user_e, &ke, bytes) != 0)
    return -EFAULT;

  return (int64_t)ready;
}

/**
 * sys_select - POSIX select(2) via poll readiness checks (tier-1 / libc compat).
 */
int64_t sys_select(int nfds, fd_set *user_r, fd_set *user_w, fd_set *user_e,
                   struct timeval *user_tv)
{
  struct timeval tv;
  struct timespec ts;
  int timeout_ms = -1;
  int has_timeout = 0;
  uint64_t start_ms = 0;
  int64_t ret;

  if (user_tv)
  {
    if (get_timeval(&tv, user_tv) != 0)
      return -EFAULT;
    /* Linux kern_select(): the microseconds may be more than a second. */
    if (tv.tv_sec < 0 || tv.tv_usec < 0)
      return -EINVAL;
    ts.tv_sec = tv.tv_sec + tv.tv_usec / 1000000;
    ts.tv_nsec = tv.tv_usec % 1000000 * 1000;
    if (ts.tv_sec < 0)
      return -EINVAL;
    timeout_ms = io_timeout_ms(&ts);
    has_timeout = 1;
    start_ms = clock_get_uptime_milliseconds();
  }

  ret = io_select_timeout_ms(nfds, user_r, user_w, user_e, timeout_ms,
			     has_timeout);
  if (has_timeout && user_tv)
  {
    uint64_t now = clock_get_uptime_milliseconds();
    uint64_t elapsed = (now > start_ms) ? now - start_ms : 0;
    uint64_t remain = 0;

    if (timeout_ms > 0 && elapsed < (uint64_t)timeout_ms)
      remain = (uint64_t)timeout_ms - elapsed;
    tv.tv_sec = (time_t)(remain / 1000);
    tv.tv_usec = (suseconds_t)((remain % 1000) * 1000);
    if (put_timeval(&tv, user_tv) != 0 && ret >= 0)
      return -EFAULT;
  }
  return ret;
}

void poll_wake_check(void)
{
  wake_up(&poll_wq);
}

/* Some descriptor has had O_ASYNC: until then no event looks for owners. */
static int io_async_used;

/*
 * Linux fasync facade for device IRQ producers.  Drivers identify only the
 * devfs endpoint; fd ownership, O_ASYNC policy, and signal delivery remain in
 * the generic I/O layer.
 */
void io_async_notify_device(uint32_t device_id)
{
  process_t *proc;
  uint64_t flags;
  int32_t owner;
  int32_t found;
  pid_t last = 0;
  pid_t pid;

  if (!io_async_used)
    return;
  /*
   * One signal per pass, in pid order of the holders: send_signal() takes the
   * registry lock itself, and the list may change while it is dropped.
   */
  do
  {
    owner = 0;
    pid = 0;
    flags = process_registry_lock();
    for (proc = process_list; proc; proc = proc->next)
    {
      if (proc->task.pid <= last || (owner && proc->task.pid > pid))
        continue;
      found = files_async_owner(proc, device_id);
      if (!found)
        continue;
      owner = found;
      pid = proc->task.pid;
    }
    process_registry_unlock(flags);
    last = pid;
    if (owner)
      (void)send_signal(owner, SIGIO);
  } while (owner);
}

int64_t file_pos_read(struct file *f, void *buf, size_t count)
{
  int64_t ret;

  mutex_lock(&f->f_pos_lock);
  ret = f->op->pread(f, buf, count, f->offset);
  if (ret > 0)
    f->offset += (uint64_t)ret;
  mutex_unlock(&f->f_pos_lock);
  return ret;
}

int64_t file_pos_write(struct file *f, const void *buf, size_t count)
{
  int64_t ret;

  mutex_lock(&f->f_pos_lock);
  ret = f->op->pwrite(f, buf, count, f->offset);
  if (ret > 0)
    f->offset += (uint64_t)ret;
  mutex_unlock(&f->f_pos_lock);
  return ret;
}

int64_t file_seek(struct file *f, off_t size, off_t offset, int whence)
{
  off_t base;
  off_t pos;

  switch (whence)
  {
  case SEEK_SET:
    base = 0;
    break;
  case SEEK_CUR:
    base = (off_t)f->offset;
    break;
  case SEEK_END:
    base = size;
    break;
  default:
    return -EINVAL;
  }
  if (ir0_add_overflow(base, offset, &pos))
    return -EOVERFLOW;
  if (pos < 0)
    return -EINVAL;
  f->offset = (uint64_t)pos;
  return pos;
}

int64_t noop_llseek(struct file *f, off_t offset, int whence)
{
  (void)offset;
  (void)whence;
  return (int64_t)f->offset;
}

int64_t sys_lseek(int fd, off_t offset, int whence)
{
  struct fd f_fd __free(fdput) = fdget(fd);
  struct file *f = fd_file(f_fd);

  if (!f || (f->flags & IR0_O_PATH))
    return -EBADF;
  if (whence < 0 || whence > LSEEK_WHENCE_MAX)
    return -EINVAL;
  if (!f->op->llseek)
    return -ESPIPE;
  return f->op->llseek(f, offset, whence);
}

int64_t sys_llseek(int fd, off_t offset, int64_t *result, int whence)
{
  int64_t ret = sys_lseek(fd, offset, whence);

  if (ret < 0)
    return ret;
  return copy_to_user(result, &ret, sizeof(ret)) != 0 ? -EFAULT : 0;
}

/*
 * Linux setfl(): the access mode stays; only O_APPEND, O_NONBLOCK and O_ASYNC
 * change. @arg has the Linux encoding. A pipe2(O_DIRECT) pipe stays in packet
 * mode (pipe->packet), so its O_DIRECT stays too.
 */
static void fcntl_setfl(struct file *f, int arg)
{
  static ir0_spinlock_t setfl_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
  struct vfs_file *vf = file_vfs(f);
  int settable = linux_open_flags_to_ir0(arg) & (IR0_O_APPEND | IR0_O_NONBLOCK);
  unsigned long irqf = ir0_spin_lock_irqsave(&setfl_lock);

  f->flags = (f->flags & (O_ACCMODE | IR0_O_DIRECT | IR0_O_DIRECTORY |
                          IR0_O_PATH | IR0_O_LARGEFILE)) |
             settable | (arg & O_ASYNC);
  if (f->flags & O_ASYNC)
    io_async_used = 1;
  if (vf)
    vf->flags = (vf->flags & ~IR0_O_APPEND) | (settable & IR0_O_APPEND);
  ir0_spin_unlock_irqrestore(&setfl_lock, irqf);
}

static int64_t fcntl_setown(struct file *f, int owner)
{
  process_t *p __free(put_task) = owner > 0 ? find_get_task_by_vpid(owner) : NULL;

  if (!p)
    return -ESRCH;
  if (owner != process_get_current()->task.pid)
    return -EPERM;
  f->async_owner = owner;
  return 0;
}

/* Linux FIONBIO/FIOASYNC: *@arg nonzero sets @linux_flag on the file. */
static int64_t ioctl_setfl(struct file *f, int linux_flag, const void *arg)
{
  int flags = ir0_open_flags_to_linux(f->flags);
  int on;

  if (copy_from_user(&on, arg, sizeof(on)) != 0)
    return -EFAULT;
  fcntl_setfl(f, on ? flags | linux_flag : flags & ~linux_flag);
  return 0;
}

int64_t sys_ioctl(int fd, uint64_t request, void *arg)
{
  struct fd f_fd __free(fdput) = fdget(fd);
  struct file *f = fd_file(f_fd);
  /* Linux ioctl cmd is 32-bit; the register may arrive sign-extended. */
  uint32_t cmd = (uint32_t)request;

  /* Linux: an O_PATH file has no file operations; ioctl(2) is EBADF. */
  if (!f || (f->flags & IR0_O_PATH))
    return -EBADF;
  /* Linux do_vfs_ioctl(): these mean the same on every file. */
  switch (cmd)
  {
  case IOCTL_FIOCLEX:
    return fd_set_cloexec(fd, 1);
  case IOCTL_FIONCLEX:
    return fd_set_cloexec(fd, 0);
  case IOCTL_FIONBIO:
    return ioctl_setfl(f, O_NONBLOCK, arg);
  case IOCTL_FIOASYNC:
    return ioctl_setfl(f, O_ASYNC, arg);
  default:
    break;
  }
  if (!f->op->ioctl)
    return -ENOTTY;
  return f->op->ioctl(f, cmd, arg);
}

/* The lock command @cmd of the program, which is @native for fcntl_lock(). */
static int64_t fcntl_lock_user(struct file *f, int cmd, int native, void *uarg)
{
  struct linux_flock l;
  int ret = get_flock(&l, uarg, cmd);

  if (ret == 0)
    ret = fcntl_lock(file_vfs(f), process_get_current()->files,
                     (unsigned int)native, &l);
  if (ret == 0 && (native == F_GETLK || native == F_OFD_GETLK))
    ret = put_flock(&l, uarg, cmd);
  return ret;
}

int64_t sys_fcntl(int fd, int cmd, unsigned long arg)
{
  struct fd f_fd __free(fdput) = fdget(fd);
  struct file *f = fd_file(f_fd);

  if (!f)
    return -EBADF;

  switch (cmd)
  {
  case F_GETFD:
    return fd_get_cloexec(fd) > 0 ? FD_CLOEXEC : 0;
  case F_SETFD:
    return fd_set_cloexec(fd, (arg & FD_CLOEXEC) != 0);
  case F_GETFL:
    return ir0_open_flags_to_linux(f->flags);
  case F_SETFL:
    fcntl_setfl(f, (int)arg);
    return 0;
  case F_GETLK:
  case F_SETLK:
  case F_SETLKW:
  case F_OFD_GETLK:
  case F_OFD_SETLK:
  case F_OFD_SETLKW:
    return fcntl_lock_user(f, cmd, cmd, (void *)arg);
  case F_GETLK64:
  case F_SETLK64:
  case F_SETLKW64:
    if (!in_compat_syscall())
      return -EINVAL;
    return fcntl_lock_user(f, cmd, cmd - F_GETLK64 + F_GETLK, (void *)arg);
  case F_GETOWN:
    return f->async_owner;
  case F_SETOWN:
    return fcntl_setown(f, (int)arg);
  case F_DUPFD:
  case F_DUPFD_CLOEXEC:
    if ((int)arg < 0 ||
        (int)arg >= process_nofile_limit(process_get_current()))
      return -EINVAL;
    return fd_dup_from(fd, (int)arg, cmd == F_DUPFD_CLOEXEC ? O_CLOEXEC : 0);
  case F_GETPIPE_SZ:
    return file_is(f, FILE_PIPE) ? (int64_t)((pipe_t *)f->private_data)->size
                                 : -EINVAL;
  case F_SETPIPE_SZ:
    return file_is(f, FILE_PIPE) ? pipe_set_size(f->private_data, arg)
                                 : -EINVAL;
  case F_ADD_SEALS:
    return shmem_add_seals(f, (unsigned int)arg);
  case F_GET_SEALS:
    return shmem_get_seals(f);
  default:
    return -EINVAL;
  }
}
