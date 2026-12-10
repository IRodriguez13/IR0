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
#include <ir0/fd_resource.h>
#include "syscalls_glue.h"
#include <ir0/kmem.h>
#include <ir0/poll.h>
#include <ir0/console.h>
#include <ir0/devfs.h>
#include <ir0/sched.h>
#include <ir0/fd_dispatch.h>
#include <ir0/io_async.h>
#include <ir0/clock.h>
#include <ir0/pseudo_fs.h>
#include <ir0/clock_wait.h>
#include <ir0/syscall.h>
#include <ir0/cpu.h>
#include <ir0/eventfd.h>
#include <ir0/timerfd.h>
#include <ir0/sock_stream.h>
#include <ir0/sock_icmp.h>
#include <ir0/sock_inet_ioctl.h>
#include <ir0/ktm/klog.h>
#include <ir0/fd_get.h>
#include <ir0/file_lock.h>
#include <ir0/pipe_fd.h>
#include <ir0/memfd.h>
#include <ir0/overflow.h>
#include <ir0/atomic.h>
#include <ir0/spinlock.h>

static int devfs_initialized;

static int64_t sys_pipe_install(int pipefd[2], int flags);

/* poll(2): esperar eventos en fd. Bloquea hasta que haya datos o timeout.      */

#define MAX_POLL_WAITERS  16
#define MAX_POLL_NFDS     32

/*
 * A waiter slot is in use while ->proc is set. The timer tick walks the table
 * (poll_wake_do() from poll_wake_check_nosched()) and may interrupt a
 * syscall that fills or empties a slot, since syscalls run with IRQs on
 * (PREEMPT_NONE, smp-scheduler-design.md D10). So ->proc is published after
 * every other field and cleared before kfds is freed: the tick never sees a
 * half-built waiter or a freed fd array. Slots are claimed only by the task
 * that runs, which is not preempted between the search and the publish.
 */
struct poll_waiter {
  process_t *proc;
  struct pollfd *user_fds;
  unsigned int nfds;
  struct pollfd *kfds;
  uint64_t timeout_expire;
  int woken;
  int ready_count;
};

static struct poll_waiter poll_waiters[MAX_POLL_WAITERS];

static int poll_wake_do(void);

static int poll_wait_kernel(struct pollfd *kfds, unsigned int nfds,
			    uint64_t expire)
{
	struct poll_waiter *w = NULL;
	unsigned int i;
	int ready;

	for (i = 0; i < MAX_POLL_WAITERS; i++)
	{
		if (!poll_waiters[i].proc)
		{
			w = &poll_waiters[i];
			break;
		}
	}
	if (!w)
		return -EAGAIN;

	w->user_fds = NULL;
	w->nfds = nfds;
	w->kfds = kfds;
	w->timeout_expire = expire;
	w->woken = 0;
	w->ready_count = 0;
	barrier();
	w->proc = process_get_current();
	process_get_current()->poll_waiter = w;
	set_current_state(PROCESS_BLOCKED);
	(void)poll_wake_do();

	while (process_get_current()->state == PROCESS_BLOCKED &&
	       !signal_pending(process_get_current()))
		schedule();
	__set_current_state(PROCESS_RUNNING);

	process_restore_user_task_segments(process_get_current());
	ready = w->ready_count;
	process_get_current()->poll_waiter = NULL;
	w->proc = NULL;
	barrier();
	w->user_fds = NULL;
	w->nfds = 0;
	w->kfds = NULL;
	w->timeout_expire = 0;
	w->woken = 0;
	w->ready_count = 0;

	if (ready == 0 && signal_pending(process_get_current()))
		return -EINTR;
	return ready;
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

	now = clock_get_uptime_milliseconds();
	ret = ir0_clock_wait_block_until(now + ms);
	if (ret == -EINTR)
		return -ERESTARTSYS;
	if (ret < 0)
		return ret;
	return 0;
}

/**
 * fd_can_read_for - Non-blocking read readiness for @proc's fd table.
 */
int fd_can_read_for(process_t *proc, int fd)
{
  ir0_fd_t h;
  fd_entry_t *e;
  pid_t pid;
  int ready = 0;

  if (!proc)
    proc = process_get_current();
  if (!proc)
    return 0;
  pid = proc->task.pid;

  if (ir0_fd_get(proc, fd, &h) != 0)
    return 0;
  e = h.entry;

  if (fd == STDIN_FILENO && !fd_entry_is_redirected(e))
  {
    ready = ir0_console_input_ready() ? 1 : 0;
    goto out;
  }
  if ((fd == STDOUT_FILENO || fd == STDERR_FILENO) && !fd_entry_is_redirected(e))
    goto out;

  if (e->is_devfs)
  {
    if (devfs_is_ptmx_device(e->dev_device_id) && e->vfs_file)
      ready = devfs_pty_master_can_read(e->vfs_file);
    else if (fd_entry_devfs_node(e) && fd_entry_devfs_node(e)->fops &&
	     fd_entry_devfs_node(e)->fops->poll)
      ready = fd_entry_devfs_node(e)->fops->poll(e->vfs_file) ? 1 : 0;
    else
      ready = devfs_fd_can_read(e->dev_device_id, pid) ? 1 : 0;
    goto out;
  }
  if (e->is_pipe && e->pipe_end == 0)
  {
    ready = fd_entry_pipe_can_read(e);
    goto out;
  }
  if (e->is_socket && e->vfs_file && sock_stream_is(e->vfs_file))
  {
    ready = sock_stream_poll_readable((struct sock_stream *)e->vfs_file);
    goto out;
  }
  if (e->is_socket && e->vfs_file && sock_icmp_is(e->vfs_file))
  {
    ready = sock_icmp_poll_readable((struct sock_icmp *)e->vfs_file);
    goto out;
  }
  if (e->is_eventfd && e->vfs_file)
  {
    ready = ir0_eventfd_poll_readable((struct ir0_eventfd *)e->vfs_file);
    goto out;
  }
  if (e->is_timerfd && e->vfs_file)
  {
    ready = ir0_timerfd_poll_readable((struct ir0_timerfd *)e->vfs_file);
    goto out;
  }
  /*
   * Regular VFS / redirected files: poll-readable unless write-only.
   * O_RDONLY is 0 — never use `flags & O_RDONLY` (always false).
   */
  if ((e->flags & O_ACCMODE) != O_WRONLY)
    ready = 1;

out:
  ir0_fd_put(&h);
  return ready;
}

/**
 * fd_can_write - Comprueba si se puede escribir en el fd.
 */
static int fd_can_write_entry(const fd_entry_t *e, int fd)
{
  if (!e)
    return 0;
  if (fd == STDIN_FILENO && !fd_entry_is_redirected(e))
    return 0;
  if ((fd == STDOUT_FILENO || fd == STDERR_FILENO) && !fd_entry_is_redirected(e))
    return 1;
  if (e->is_devfs)
  {
    if (devfs_is_ptmx_device(e->dev_device_id) && e->vfs_file)
      return devfs_pty_master_can_write(e->vfs_file);
  }
  if (e->is_pipe && (e->pipe_end == 1 || fd_entry_pipe_is_rdwr(e)))
    return fd_entry_pipe_can_write(e);
  if (e->is_socket && e->vfs_file && sock_stream_is(e->vfs_file))
    return sock_stream_poll_writable((struct sock_stream *)e->vfs_file);
  if (e->is_eventfd && e->vfs_file)
    return ir0_eventfd_poll_writable((struct ir0_eventfd *)e->vfs_file);
  if (e->is_timerfd && e->vfs_file)
    return 1;
  if (e->flags & (O_WRONLY | O_RDWR))
    return 1;
  return 0;
}

int fd_can_write_for(process_t *proc, int fd)
{
  ir0_fd_t h;
  int ready;

  if (!proc)
    proc = process_get_current();
  if (ir0_fd_get(proc, fd, &h) != 0)
    return 0;
  ready = fd_can_write_entry(h.entry, fd);
  ir0_fd_put(&h);
  return ready;
}

/**
 * poll_check_ready_for - poll(2) readiness scan for @proc's fd table.
 */
static int poll_check_ready_for(process_t *proc, struct pollfd *fds, unsigned int nfds)
{
  int count = 0;
  unsigned int i;

  for (i = 0; i < nfds; i++) {
    fds[i].revents = 0;
    if (fds[i].fd < 0)
      continue;
    if ((fds[i].events & POLLIN) && fd_can_read_for(proc, fds[i].fd))
      fds[i].revents |= POLLIN;
    if ((fds[i].events & POLLOUT) && fd_can_write_for(proc, fds[i].fd))
      fds[i].revents |= POLLOUT;
    if (fds[i].revents)
      count++;
  }
  return count;
}

/**
 * poll_check_ready - Rellena revents y devuelve cuántos fd tienen eventos.
 */
static int poll_check_ready(struct pollfd *fds, unsigned int nfds)
{
  return poll_check_ready_for(process_get_current(), fds, nfds);
}

int64_t sys_poll(struct pollfd *user_fds, unsigned int nfds, int timeout_ms)
{
  if (!process_get_current())
    return -ESRCH;
  if (nfds > MAX_POLL_NFDS)
    return -EINVAL;

  /*
   * Linux: poll(NULL, 0, timeout) is a millisecond sleep (poll(2)).
   */
  if (nfds == 0)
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

      return slept == -ERESTARTSYS ? -EINTR : slept;
    }
  }

  if (!user_fds)
    return -EFAULT;

  struct pollfd *kfds = (struct pollfd *)kcalloc(nfds, sizeof(struct pollfd));
  if (!kfds)
    return -ENOMEM;
  if (copy_from_user(kfds, user_fds, nfds * sizeof(struct pollfd)) != 0) {
    kfree(kfds);
    return -EFAULT;
  }

  int ready = poll_check_ready(kfds, nfds);
  if (ready > 0 || timeout_ms == 0) {
    if (copy_to_user(user_fds, kfds, nfds * sizeof(struct pollfd)) != 0) {
      kfree(kfds);
      return -EFAULT;
    }
    kfree(kfds);
    return ready;
  }

  uint64_t now = clock_get_uptime_milliseconds();
  uint64_t expire = (timeout_ms < 0) ? (uint64_t)-1 : (now + (uint64_t)timeout_ms);

  struct poll_waiter *w = NULL;
  unsigned int i;
  for (i = 0; i < MAX_POLL_WAITERS; i++)
  {
    if (!poll_waiters[i].proc)
    {
      w = &poll_waiters[i];
      break;
    }
  }
  if (!w)
  {
    kfree(kfds);
    return -EAGAIN;
  }
  w->user_fds = user_fds;
  w->nfds = nfds;
  w->kfds = kfds;
  w->timeout_expire = expire;
  w->woken = 0;
  w->ready_count = 0;
  barrier();
  w->proc = process_get_current();
  process_get_current()->poll_waiter = w;
  set_current_state(PROCESS_BLOCKED);

  /*
   * Close the check-to-sleep race.  Data may become ready after the first
   * poll_check_ready() but before PROCESS_BLOCKED is visible to the producer;
   * that producer then observes a running task and has nothing to enqueue.
   * Rechecking after the waiter and blocked state are both published gives
   * poll the same no-lost-wakeup contract as Linux wait queues.
   */
  (void)poll_wake_do();

  while (process_get_current()->state == PROCESS_BLOCKED &&
         !signal_pending(process_get_current()))
    schedule();
  __set_current_state(PROCESS_RUNNING);

  process_restore_user_task_segments(process_get_current());

  if (signal_pending(process_get_current()) && w && w->ready_count <= 0)
  {
    if (w)
    {
      w->proc = NULL;
      barrier();
      kfree(w->kfds);
      w->kfds = NULL;
    }
    process_get_current()->poll_waiter = NULL;
    return -EINTR;
  }

  w = (struct poll_waiter *)process_get_current()->poll_waiter;
  process_get_current()->poll_waiter = NULL;
  if (w)
  {
    ready = w->ready_count;
    w->proc = NULL;
    barrier();
    w->kfds = NULL;
    w->user_fds = NULL;
    w->nfds = 0;
    w->woken = 0;
    w->ready_count = 0;
    /* The slot is free; the fd array stays this caller's until freed. */
    if (ready >= 0 &&
        copy_to_user(user_fds, kfds, nfds * sizeof(struct pollfd)) != 0)
      ready = -EFAULT;
    kfree(kfds);
  }
  return (int64_t)ready;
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

void io_temp_sigmask_end(int applied, uint64_t saved_mask)
{
  if (applied && process_get_current())
    process_get_current()->signal_mask = saved_mask;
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
    if (copy_from_user(&ts, timeout, sizeof(ts)) != 0)
      return -EFAULT;
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L)
      return -EINVAL;
    if (ts.tv_sec > 2147483)
      timeout_ms = 2147483647;
    else
      timeout_ms = (int)(ts.tv_sec * 1000 +
			 (ts.tv_nsec + 999999L) / 1000000L);
  }

  rc = io_temp_sigmask_begin(sigmask, sigsetsize, &mask_applied, &saved_mask);
  if (rc < 0)
    return rc;

  ret = sys_poll(user_fds, nfds, timeout_ms);
  io_temp_sigmask_end(mask_applied, saved_mask);
  return ret;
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
  struct pollfd pfds[MAX_POLL_NFDS];
  unsigned int npoll = 0;
  ir0_fd_t h;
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
  if (!user_r && !user_w && !user_e && !has_timeout)
    return -EINVAL;
  if (!has_timeout)
    timeout_ms = -1;

  IR0_FD_ZERO(&kr);
  IR0_FD_ZERO(&kw);
  IR0_FD_ZERO(&ke);

  if (user_r)
  {
    if (copy_from_user(&kr, user_r, sizeof(fd_set)) != 0)
      return -EFAULT;
  }
  if (user_w)
  {
    if (copy_from_user(&kw, user_w, sizeof(fd_set)) != 0)
      return -EFAULT;
  }
  if (user_e)
  {
    if (copy_from_user(&ke, user_e, sizeof(fd_set)) != 0)
      return -EFAULT;
  }

  if (nfds == 0)
  {
    if (!has_timeout)
      return -EINVAL;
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

  for (fd = 0; fd < nfds; fd++)
  {
    short ev = 0;

    if (user_r && IR0_FD_ISSET(fd, &kr))
      ev |= POLLIN;
    if (user_w && IR0_FD_ISSET(fd, &kw))
      ev |= POLLOUT;
    if (user_e && IR0_FD_ISSET(fd, &ke))
      ev |= POLLERR | POLLHUP;
    if (!ev)
      continue;
    /* Linux max_select_fd(): a closed descriptor in any set is EBADF. */
    if (ir0_fd_get(process_get_current(), fd, &h) != 0)
      return -EBADF;
    ir0_fd_put(&h);
    if (npoll >= MAX_POLL_NFDS)
      return -EINVAL;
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
                            : (clock_get_uptime_milliseconds() + (uint64_t)timeout_ms);
  ready = 0;
  for (;;)
  {
    ready = poll_check_ready(pfds, npoll);
    if (ready > 0 || timeout_ms == 0)
      break;
    if (timeout_ms >= 0 && expire != (uint64_t)-1 &&
        clock_get_uptime_milliseconds() >= expire)
      break;
    if (signal_pending(process_get_current()))
      return -EINTR;

	ready = poll_wait_kernel(pfds, npoll, expire);
	if (ready < 0)
		return ready;
	if (ready > 0)
		break;
  }

  /*
   * Linux do_select(): the result counts set bits, so one fd ready for
   * reading and writing counts twice.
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
    if ((pfds[i].events & POLLHUP) &&
        (pfds[i].revents & (POLLERR | POLLHUP)))
    {
      IR0_FD_SET(fd, &ke);
      ready++;
    }
  }

  if (user_r && copy_to_user(user_r, &kr, sizeof(fd_set)) != 0)
    return -EFAULT;
  if (user_w && copy_to_user(user_w, &kw, sizeof(fd_set)) != 0)
    return -EFAULT;
  if (user_e && copy_to_user(user_e, &ke, sizeof(fd_set)) != 0)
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
  int timeout_ms = -1;
  int has_timeout = 0;
  uint64_t start_ms = 0;
  int64_t ret;

  if (user_tv)
  {
    if (copy_from_user(&tv, user_tv, sizeof(tv)) != 0)
      return -EFAULT;
    if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000)
      return -EINVAL;
    timeout_ms = (int)(tv.tv_sec * 1000 + tv.tv_usec / 1000);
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
    if (copy_to_user(user_tv, &tv, sizeof(tv)) != 0 && ret >= 0)
      return -EFAULT;
  }
  return ret;
}

static int poll_wake_do(void)
{
  uint64_t now = clock_get_uptime_milliseconds();
  unsigned int i;
  int woke = 0;

  for (i = 0; i < MAX_POLL_WAITERS; i++) {
    struct poll_waiter *w = &poll_waiters[i];

    if (!w->proc)
      continue;
    int ready = poll_check_ready_for(w->proc, w->kfds, w->nfds);
    int timeout = (w->timeout_expire != (uint64_t)-1 && now >= w->timeout_expire);
    if (ready > 0 || timeout) {
      w->ready_count = ready;
      w->woken = 1;
      wake_up_process(w->proc);
      woke = 1;
    }
  }
  return woke;
}

int poll_wake_check_nosched(void)
{
	return poll_wake_do();
}

void poll_wake_check(void)
{
  /*
   * Do not call schedule() here. A switch inside connect never resumed the
   * producer for its setup write. poll_wake_do() promotes a blocked waiter
   * and sets the resched flag; syscall exit and IRQ return call schedule().
   */
	(void)poll_wake_do();
}

/*
 * Linux fasync facade for device IRQ producers.  Drivers identify only the
 * devfs endpoint; fd ownership, O_ASYNC policy, and signal delivery remain in
 * the generic I/O layer.
 */
void io_async_notify_device(uint32_t device_id)
{
  process_t *proc;

  for (proc = process_list; proc; proc = proc->next)
  {
    fd_entry_t *table = process_fd_table(proc);
    int fd;

    if (!table || proc->state == PROCESS_ZOMBIE)
      continue;
    for (fd = 0; fd < process_fd_span(proc); fd++)
    {
      fd_entry_t *entry = fd_table_slot(table, fd);

      if (!fd_entry_live(entry) || !entry->is_devfs ||
          entry->dev_device_id != device_id ||
          !(entry->flags & O_ASYNC) || entry->async_owner <= 0)
        continue;
      (void)send_signal(entry->async_owner, SIGIO);
      break;
    }
  }
}

/*
 * A task blocked on a pipe (Linux wait_queue_entry on pipe->rd_wait or
 * wr_wait): the entry lives on the sleeper's kernel stack for the length
 * of pipe_wait(), so any number of tasks can sleep. @proc is NULL once
 * the entry is off the list. pipe_waiters_lock (Linux wq_head->lock)
 * guards the list and is held across the wake, so a sleeper never leaves
 * pipe_wait() while a waker still holds its entry.
 */
struct pipe_waiter
{
	struct pipe_waiter *next;
	process_t *proc;
	pipe_t *pipe;
	int waiting_read;
	/* Writer: wake only when free space >= write_need (PIPE_BUF atomic). */
	size_t write_need;
};

static int pipe_writer_ready(const pipe_t *pipe, size_t need)
{
	size_t space;

	if (!pipe || pipe->readers <= 0)
		return 1;
	if (need == 0)
		need = 1;
	if (need > pipe->size)
		need = pipe->size;
	space = pipe_room(pipe);
	return space >= need;
}

static struct pipe_waiter *pipe_waiters;
static ir0_spinlock_t pipe_waiters_lock = IR0_SPINLOCK_INIT(IR0_LOCK_WAITQUEUE);
static uint64_t fd_slot_created;
static uint64_t fd_slot_destroyed;
static uint64_t fd_slot_blocked_readers;
static uint64_t fd_slot_blocked_writers;

void fd_slot_note_created(fd_entry_t *entry)
{
	/* A native provider keeps its explicit lifecycle; legacy descriptors bind
	 * once here while their owners are being migrated. */
	if (entry && !entry->resource_ops)
		(void)fd_resource_bind_legacy(entry);
	fd_slot_created++;
}

static void fd_slot_note_destroyed(void)
{
	fd_slot_destroyed++;
}

/* Take @w off the list if a wake has not done it already. */
static void pipe_waiter_unlink(struct pipe_waiter *w)
{
	struct pipe_waiter **link;
	uint64_t irq_flags;

	irq_flags = ir0_spin_lock_irqsave(&pipe_waiters_lock);
	if (w->proc)
	{
		for (link = &pipe_waiters; *link; link = &(*link)->next)
		{
			if (*link != w)
				continue;
			*link = w->next;
			break;
		}
		w->next = NULL;
		w->proc = NULL;
		w->pipe = NULL;
	}
	ir0_spin_unlock_irqrestore(&pipe_waiters_lock, irq_flags);
}

int pipe_wait(process_t *proc, pipe_t *pipe, int waiting_read, size_t write_need)
{
	struct pipe_waiter wait;
	uint64_t irq_flags;
	int ret = 0;

	if (!proc || !pipe)
		return -EINVAL;

	pipe_wait_enter(pipe);

	if (!waiting_read)
	{
		if (write_need == 0)
			write_need = 1;
		if (write_need > pipe->size)
			write_need = pipe->size;
	}

	wait.proc = proc;
	wait.pipe = pipe;
	wait.waiting_read = waiting_read;
	wait.write_need = waiting_read ? 0 : write_need;
	irq_flags = ir0_spin_lock_irqsave(&pipe_waiters_lock);
	wait.next = pipe_waiters;
	pipe_waiters = &wait;
	if (waiting_read)
		fd_slot_blocked_readers++;
	else
		fd_slot_blocked_writers++;
	ir0_spin_unlock_irqrestore(&pipe_waiters_lock, irq_flags);
	if (waiting_read)
		pipe_ktm_note_read_sleep(pipe);

	/*
	 * The task sleeps in schedule() on its own kernel stack.
	 *
	 * Lost-wakeup (Linux wait_event / prepare_to_wait): set BLOCKED
	 * (TASK_INTERRUPTIBLE) *before* re-checking the pipe condition, then
	 * schedule. A wake that races after the first emptiness check but
	 * before sleep either (a) satisfies the re-check and we clear BLOCKED,
	 * or (b) sets READY so schedule returns without sleeping forever.
	 * Refs: LWN prepare_to_wait; Linux pipe_wait_readable + wait_event;
	 * commit 472e5b0 (pipe: remove pipe_wait and fix wakeup race).
	 *
	 * Writer wait uses write_need so PIPE_BUF-atomic EAGAIN does not
	 * busy-spin when 0 < space < n (wake on any free byte was wrong).
	 */
	for (;;)
	{
		/* prepare_to_wait: TASK_INTERRUPTIBLE before condition check */
		set_current_state(PROCESS_BLOCKED);

		if (signal_pending(proc))
		{
			__set_current_state(PROCESS_RUNNING);
			ret = -ERESTARTSYS;
			goto out;
		}

		if (waiting_read)
		{
			if (pipe->count > 0 || pipe->writers <= 0)
			{
				__set_current_state(PROCESS_RUNNING);
				break;
			}
		}
		else
		{
			if (pipe_writer_ready(pipe, write_need))
			{
				__set_current_state(PROCESS_RUNNING);
				break;
			}
		}

		enable_interrupts();
		schedule();

		if (signal_pending(proc))
		{
			__set_current_state(PROCESS_RUNNING);
			ret = -ERESTARTSYS;
			goto out;
		}

		if (proc->state != PROCESS_BLOCKED)
			break;
	}

	if (waiting_read)
		pipe_ktm_note_read_wake(pipe);

out:
	pipe_waiter_unlink(&wait);
	pipe_wait_leave(pipe);
	return ret;
}

void pipe_wake_all(pipe_t *pipe)
{
	struct pipe_waiter **link;
	struct pipe_waiter *w;
	process_t *sleeper;
	uint64_t irq_flags;
	int ready;

	if (!pipe)
		return;

	irq_flags = ir0_spin_lock_irqsave(&pipe_waiters_lock);
	link = &pipe_waiters;
	while ((w = *link) != NULL)
	{
		if (w->pipe != pipe)
		{
			link = &w->next;
			continue;
		}
		if (w->waiting_read)
			ready = pipe->count > 0 || pipe->writers <= 0;
		else
			ready = pipe_writer_ready(pipe, w->write_need);
		if (!ready)
		{
			link = &w->next;
			continue;
		}
		if (w->waiting_read)
			pipe_ktm_note_read_wake(pipe);
		else
			pipe_ktm_note_write_wake(pipe);
		/*
		 * Off the list before the wake; pipe_wait rechecks the pipe
		 * condition after setting BLOCKED so a close that raced the
		 * emptiness check still completes (EOF).
		 */
		*link = w->next;
		sleeper = w->proc;
		w->next = NULL;
		w->pipe = NULL;
		w->proc = NULL;
		wake_up_process(sleeper);
	}
	ir0_spin_unlock_irqrestore(&pipe_waiters_lock, irq_flags);
}

void pipe_purge_waiters_for_process(process_t *proc)
{
	struct pipe_waiter **link;
	struct pipe_waiter *w;
	uint64_t irq_flags;

	if (!proc)
		return;

	/*
	 * A task killed off-CPU inside pipe_wait() never unlinks its entry;
	 * it is on that task's kernel stack, which outlives this teardown.
	 */
	irq_flags = ir0_spin_lock_irqsave(&pipe_waiters_lock);
	link = &pipe_waiters;
	while ((w = *link) != NULL)
	{
		if (w->proc != proc)
		{
			link = &w->next;
			continue;
		}
		if (w->waiting_read)
		{
			if (fd_slot_blocked_readers > 0)
				fd_slot_blocked_readers--;
		}
		else if (fd_slot_blocked_writers > 0)
			fd_slot_blocked_writers--;
		*link = w->next;
		w->next = NULL;
		w->proc = NULL;
		w->pipe = NULL;
	}
	ir0_spin_unlock_irqrestore(&pipe_waiters_lock, irq_flags);
}

void ensure_devfs_init(void)
{
  if (!devfs_initialized)
  {
    devfs_init();
    devfs_initialized = 1;
  }
}

int stdio_is_redirected(fd_entry_t *fd_table, int fd)
{
  fd_entry_t *e;

  if (!fd_table || fd < STDIN_FILENO || fd > STDERR_FILENO)
    return 0;
  e = fd_table_slot(fd_table, fd);
  return e && fd_entry_is_redirected(e);
}
int64_t sys_dup(int oldfd)
{
  if (!process_get_current())
    return -ESRCH;

  if (oldfd < 0 || oldfd >= ir0_fd_span())
    return -EBADF;

  fd_entry_t *fd_table = get_process_fd_table();
  int neu;

  if (!fd_table || !fd_table[oldfd].in_use)
    return -EBADF;

  neu = fd_alloc_lowest(0);
  if (neu < 0)
    return neu;
  return sys_dup2(oldfd, neu);
}

fd_entry_t *get_process_fd_table(void)
{
  if (!process_get_current())
    return NULL;
  /*
   * La tabla se inicializa en spawn() / process create; no usar un
   * flag estático global (rompía si el primer syscall no era del proceso init).
   */
  if (process_get_current()->files && !files_struct_live(process_get_current()->files))
  {
    klog_info_fmt("FD",
		  "FILES_STRUCT_BAD ptr=%llx pid=%x",
		  (unsigned long long)(uintptr_t)process_get_current()->files,
		  (unsigned)((uint32_t)process_get_current()->task.pid));
    return NULL;
  }
  return process_fd_table(process_get_current());
}
int64_t sys_ioctl(int fd, uint64_t request, void *arg)
{
  ir0_fd_t h;
  fd_entry_t *e;
  int64_t ret;

  /* Linux ioctl cmd is 32-bit; the register may arrive sign-extended. */
  request = (uint32_t)request;

  if (!process_get_current())
    return -ESRCH;

  ret = ir0_fd_get(process_get_current(), fd, &h);
  if (ret != 0)
    return ret;
  e = h.entry;

  /* Linux: an O_PATH file has no file operations; ioctl(2) is EBADF. */
  if (e->flags & IR0_O_PATH)
  {
    ret = -EBADF;
    goto out;
  }

  if (e->is_devfs)
  {
    ensure_devfs_init();
    {
      devfs_node_t *node = fd_entry_devfs_node(e);

      if (devfs_is_ptmx_device(e->dev_device_id))
	ret = devfs_pty_master_ioctl(e->vfs_file, request, arg);
      else if (node && node->fops)
	ret = node->fops->ioctl ? node->fops->ioctl(e->vfs_file, request, arg)
				: -ENOTTY;
      else if (!node || !node->ops || !node->ops->ioctl)
	ret = -ENOTTY;
      else
	/* Handlers perform sized copy_to/from_user; do not require 256B here
	 * (stack ioctl args near page end would false-fail). */
	ret = node->ops->ioctl(&node->entry, request, arg);
    }
    goto out;
  }

  /* Linux pipe_ioctl(): FIONREAD is the bytes queued, on either end. */
  if (e->is_pipe && request == IR0_CONSOLE_FIONREAD)
  {
    int queued = (int)((pipe_t *)e->vfs_file)->count;

    ret = copy_to_user(arg, &queued, sizeof(queued)) != 0 ? -EFAULT : 0;
    goto out;
  }

  /* AF_INET socket: Linux SIOCGIF* (netdevice(7), read-only). */
  if (e->is_socket)
  {
    ret = sock_inet_ioctl(request, arg);
    if (ret != -ENOTTY)
      goto out;
  }

  /* Unredirected stdio: console tty ioctls (TIOCGWINSZ / termios). */
  if (fd >= STDIN_FILENO && fd <= STDERR_FILENO && !fd_entry_is_redirected(e))
  {
    if (request == IR0_CONSOLE_TIOCGWINSZ)
    {
      ret = ir0_console_ioctl_winsize(arg);
      goto out;
    }
    if (request == IR0_CONSOLE_TIOCSWINSZ)
    {
      ret = ir0_console_ioctl_winsize_set(arg);
      goto out;
    }
    if (request == IR0_TIOCSCTTY)
    {
      ret = ir0_console_ioctl_set_ctty();
      goto out;
    }
    if (request == IR0_TIOCSTI)
    {
      ret = ir0_console_ioctl_sti(arg);
      goto out;
    }
    if (request == IR0_TIOCSPGRP)
    {
      pid_t pg;

      if (!arg)
      {
	ret = -EINVAL;
	goto out;
      }
      if (copy_from_user(&pg, arg, sizeof(pg)) != 0)
      {
	ret = -EFAULT;
	goto out;
      }
      ret = ir0_console_set_fg_pgid((int32_t)pg);
      goto out;
    }
    if (request == IR0_TIOCGPGRP)
    {
      pid_t pg;

      if (!arg)
      {
	ret = -EINVAL;
	goto out;
      }
      pg = (pid_t)ir0_console_get_fg_pgid();
      if (copy_to_user(arg, &pg, sizeof(pg)) != 0)
      {
	ret = -EFAULT;
	goto out;
      }
      ret = 0;
      goto out;
    }
    if (request == IR0_CONSOLE_TCFLSH)
    {
      ir0_console_flush_input_session();
      ret = 0;
      goto out;
    }
    if (request == IR0_CONSOLE_FIONREAD)
    {
      int avail;

      if (!arg)
      {
	ret = -EINVAL;
	goto out;
      }
      avail = tty_input_bytes_available();
      if (copy_to_user(arg, &avail, sizeof(avail)) != 0)
      {
	ret = -EFAULT;
	goto out;
      }
      ret = 0;
      goto out;
    }
    if (request == IR0_CONSOLE_TCGETS || request == IR0_CONSOLE_TCSETS ||
	request == IR0_CONSOLE_TCSETSW || request == IR0_CONSOLE_TCSETSF)
    {
      struct ir0_termios termios;

      if (request == IR0_CONSOLE_TCGETS)
      {
	if (!arg)
	{
	  ret = -EINVAL;
	  goto out;
	}
	ret = tty_ioctl_termios_kernel(IR0_CONSOLE_TCGETS, &termios);
	if (ret != 0)
	  goto out;
	if (copy_to_user(arg, &termios, sizeof(termios)) != 0)
	{
	  ret = -EFAULT;
	  goto out;
	}
	ret = 0;
	goto out;
      }
      if (!arg)
      {
	ret = -EINVAL;
	goto out;
      }
      if (copy_from_user(&termios, arg, sizeof(termios)) != 0)
      {
	ret = -EFAULT;
	goto out;
      }
      ret = tty_ioctl_termios_kernel(request, &termios);
      goto out;
    }
  }

  ret = -ENOTTY;
out:
  ir0_fd_put(&h);
  return ret;
}

int64_t sys_close(int fd)
{
  int ret;

  if (!process_get_current())
    return -ESRCH;

  ret = (int)process_close_fd(process_get_current(), fd);
  if (ret == 0)
    fd_slot_note_destroyed();
  return ret;
}

/* Linux SEEK_MAX: whence values lseek(2) knows (SEEK_SET .. SEEK_HOLE). */
#define LSEEK_WHENCE_MAX 4

/*
 * Linux generic_file_llseek_size() for an fd whose position lives in the
 * fd entry: move it relative to the start, the position or @size.
 */
static int64_t fd_entry_seek(fd_entry_t *e, off_t size, off_t offset, int whence)
{
  off_t base;
  off_t pos;

  switch (whence)
  {
  case SEEK_SET:
    base = 0;
    break;
  case SEEK_CUR:
    base = (off_t)e->offset;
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
  e->offset = (uint64_t)pos;
  return pos;
}

int64_t sys_lseek(int fd, off_t offset, int whence)
{
  ir0_fd_t h;
  fd_entry_t *e;
  int64_t ret;
  off_t new_offset;

  if (!process_get_current())
    return -ESRCH;

  ret = ir0_fd_get(process_get_current(), fd, &h);
  if (ret != 0)
    return ret;
  e = h.entry;

  /* Linux no_llseek: pipes, FIFOs, sockets and the ptmx have no offset. */
  if (e->is_pipe || e->is_socket ||
      (e->is_devfs && devfs_is_ptmx_device(e->dev_device_id)))
  {
    ret = -ESPIPE;
    goto out;
  }

  /*
   * eventfd, timerfd and epoll use Linux noop_llseek: the position stays 0.
   * Their vfs_file is the object itself, not a struct vfs_file.
   */
  if (e->is_eventfd || e->is_timerfd || e->is_epoll)
  {
    ret = (whence < 0 || whence > LSEEK_WHENCE_MAX) ? -EINVAL : 0;
    goto out;
  }

  /* A memfd seeks like a regular file over its current size. */
  if (e->is_memfd)
  {
    ret = fd_entry_seek(e, (off_t)ir0_memfd_size(e->vfs_file), offset, whence);
    goto out;
  }

  if (fd <= 2 && !fd_entry_is_redirected(e))
  {
    if (whence == SEEK_SET)
      new_offset = offset;
    else if (whence == SEEK_CUR)
      new_offset = (off_t)e->offset + offset;
    else
    {
      ret = -ESPIPE;
      goto out;
    }
    if (new_offset < 0)
    {
      ret = -EINVAL;
      goto out;
    }
    e->offset = (uint64_t)new_offset;
    ret = new_offset;
    goto out;
  }

  if (e->vfs_file)
  {
    struct vfs_file *vfs_file = (struct vfs_file *)e->vfs_file;

    ret = vfs_lseek(vfs_file, offset, whence);
    if (ret < 0)
      goto out;
    e->offset = (uint64_t)ret;
    goto out;
  }

  /* No VFS handle: stat-based fallback */
  {
    stat_t st;

    if (vfs_stat(fd_entry_path(e), &st) != 0)
    {
      ret = -EBADF;
      goto out;
    }
    ret = fd_entry_seek(e, st.st_size, offset, whence);
  }

out:
  ir0_fd_put(&h);
  return ret;
}

int64_t sys_dup2(int oldfd, int newfd)
{
  if (!process_get_current())
    return -ESRCH;

  if (oldfd < 0 || oldfd >= ir0_fd_span())
    return -EBADF;
  if (newfd < 0)
    return -EBADF;
  {
    int ensured = files_ensure_fd(process_get_current(), newfd);

    if (ensured < 0)
      return ensured == -ENOMEM ? (int64_t)ensured : (int64_t)-EBADF;
  }

  if (oldfd == newfd)
    return newfd;

  fd_entry_t *fd_table = get_process_fd_table();
  if (!fd_table || !fd_table[oldfd].in_use)
    return -EBADF;

  if (fd_table[newfd].in_use)
  {
    /* Closing newfd drops this process's record locks on its file. */
    if (fd_entry_file(&fd_table[newfd]))
      locks_remove_posix((struct vfs_file *)fd_table[newfd].vfs_file,
                         process_get_current()->files);
    if (fd_resource_release(&fd_table[newfd]) != 0)
      return -EINVAL;
    memset(&fd_table[newfd], 0, sizeof(fd_table[newfd]));
    fd_table[newfd].pipe_end = -1;
    fd_slot_note_destroyed();
  }

  /* Copy the open-file-description metadata first, then let its provider
   * acquire the corresponding reference.  This is the sole duplication
   * protocol for pipes, devices, sockets and regular files. */
  memcpy(&fd_table[newfd], &fd_table[oldfd], sizeof(fd_table[newfd]));
  /*
   * Linux dup(2)/dup2(2): the close-on-exec flag for the duplicate is always
   * cleared (man 2 dup). dup3() is the path that can set O_CLOEXEC atomically.
   */
  fd_table[newfd].fd_flags = 0;
  if (fd_resource_acquire(&fd_table[newfd]) != 0)
  {
    memset(&fd_table[newfd], 0, sizeof(fd_table[newfd]));
    fd_table[newfd].pipe_end = -1;
    return -EINVAL;
  }
  fd_slot_note_created(&fd_table[newfd]);
  return newfd;
}

int64_t sys_dup3(int oldfd, int newfd, int flags)
{
  fd_entry_t *fd_table;
  int64_t ret;

  if (oldfd == newfd)
    return -EINVAL;
  if (flags & ~O_CLOEXEC)
    return -EINVAL;

  ret = sys_dup2(oldfd, newfd);
  if (ret < 0)
    return ret;
  fd_table = get_process_fd_table();
  if (!fd_table)
    return -ESRCH;
  fd_table[newfd].fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
  return ret;
}

int64_t sys_fcntl(int fd, int cmd, unsigned long arg)
{
  ir0_fd_t h;
  fd_entry_t *e;
  fd_entry_t *fd_table;
  int64_t ret;

  if (!process_get_current())
    return -ESRCH;

  ret = ir0_fd_get(process_get_current(), fd, &h);
  if (ret != 0)
    return ret;
  e = h.entry;
  fd_table = h.files->fd_table;

  switch (cmd)
  {
  case F_GETFD:
    ret = (e->fd_flags & FD_CLOEXEC) ? FD_CLOEXEC : 0;
    break;
  case F_SETFD:
    e->fd_flags = (uint8_t)(arg & FD_CLOEXEC);
    ret = 0;
    break;
  case F_GETFL:
    ret = ir0_open_flags_to_linux(e->flags);
    break;
  case F_SETFL:
    /*
     * Linux fcntl(2) F_SETFL: preserve O_ACCMODE; only the status flags
     * change (setting O_NONBLOCK must not turn a read fd into O_RDONLY|
     * O_NONBLOCK of nothing). O_ASYNC is implemented for device fasync
     * delivery.
     * @arg uses the Linux encoding; fd_table->flags the IR0 one.
     */
    {
      /*
       * A pipe2(O_DIRECT) pipe stays packet-mode (pipe->packet), so its
       * O_DIRECT bit stays reported as well.
       */
      int keep = e->flags & (O_ACCMODE | IR0_O_DIRECT);
      int settable = linux_open_flags_to_ir0((int)arg) &
                     (IR0_O_APPEND | IR0_O_NONBLOCK);

      e->flags = keep | settable | ((int)arg & O_ASYNC);
      /* O_APPEND lives in the open file, shared by every dup of it. */
      if (fd_entry_file(e))
      {
        struct vfs_file *f = (struct vfs_file *)e->vfs_file;

        f->flags = (f->flags & ~IR0_O_APPEND) | (settable & IR0_O_APPEND);
      }
    }
    ret = 0;
    break;
  case F_GETLK:
  case F_SETLK:
  case F_SETLKW:
  case F_OFD_GETLK:
  case F_OFD_SETLK:
  case F_OFD_SETLKW:
    ret = fcntl_lock(fd_entry_file(e) ? (struct vfs_file *)e->vfs_file : NULL,
                     h.files, (unsigned int)cmd, (void *)arg);
    break;
  case F_GETOWN:
    ret = e->async_owner;
    break;
  case F_SETOWN:
    if ((int)arg <= 0 || !process_find_by_pid((int)arg))
      ret = -ESRCH;
    else if ((int)arg != process_get_current()->task.pid)
      ret = -EPERM;
    else
    {
      e->async_owner = (int32_t)arg;
      ret = 0;
    }
    break;
  case F_DUPFD:
  case F_DUPFD_CLOEXEC:
  {
    int start = (int)arg;
    int i;

    if (start < 0 || start >= process_nofile_limit(process_get_current()))
    {
      ret = -EINVAL;
      break;
    }
    /* Drop pin before dup2 (re-enters fd table). */
    ir0_fd_put(&h);
    i = fd_alloc_lowest(start);
    if (i < 0)
    {
      ret = i;
      return ret;
    }
    ret = sys_dup2(fd, i);
    if (ret < 0)
      return ret;
    if (cmd == F_DUPFD_CLOEXEC)
    {
      fd_table = get_process_fd_table();
      if (!fd_table)
        return -ESRCH;
      fd_table[i].fd_flags |= FD_CLOEXEC;
    }
    return ret;
  }
  case F_GETPIPE_SZ:
    if (!e->is_pipe)
    {
      ret = -EINVAL;
      break;
    }
    ret = (int64_t)((pipe_t *)e->vfs_file)->size;
    break;
  case F_SETPIPE_SZ:
    if (!e->is_pipe)
    {
      ret = -EINVAL;
      break;
    }
    ret = pipe_set_size((pipe_t *)e->vfs_file, arg);
    break;
  default:
    ret = -EINVAL;
    break;
  }

  ir0_fd_put(&h);
  return ret;
}
int64_t sys_pipe(int pipefd[2])
{
  return sys_pipe2(pipefd, 0);
}

static int64_t sys_pipe_install(int pipefd[2], int flags)
{
  pipe_t *pipe;
  fd_entry_t *fd_table;
  int read_fd = -1;
  int write_fd = -1;
  uint8_t cloexec = 0;
  int read_fl = O_RDONLY;
  int write_fl = O_WRONLY;

  if (!process_get_current())
    return -ESRCH;

  /*
   * Linux do_pipe2(): flags first; @pipefd is checked by the copy-out
   * below, which releases both new descriptors when it faults.
   */
  if (flags & ~(O_NONBLOCK | O_CLOEXEC | (int)LINUX_O_DIRECT))
    return -EINVAL;
  if (!pipefd)
    return -EFAULT;

  if (flags & O_NONBLOCK)
  {
    read_fl |= O_NONBLOCK;
    write_fl |= O_NONBLOCK;
  }
  if (flags & O_CLOEXEC)
    cloexec = FD_CLOEXEC;
  if (flags & (int)LINUX_O_DIRECT)
  {
    read_fl |= IR0_O_DIRECT;
    write_fl |= IR0_O_DIRECT;
  }

  /* Linux create_pipe_files(): no pipe is ENFILE (pipe-user-pages-hard). */
  pipe = pipe_create();
  if (!pipe)
    return -ENFILE;
  if ((flags & (int)LINUX_O_DIRECT) && pipe_set_packet(pipe) != 0)
  {
    pipe_abort_unopened(pipe);
    return -ENOMEM;
  }

  read_fd = fd_alloc_lowest(3);
  if (read_fd >= 0)
  {
    /* Reserve the read end before scanning so both ends differ. */
    fd_table = get_process_fd_table();
    fd_table[read_fd].in_use = 1;
    write_fd = fd_alloc_lowest(read_fd + 1);
    fd_table = get_process_fd_table();
    fd_table[read_fd].in_use = 0;
  }

  if (read_fd < 0 || write_fd < 0)
  {
    pipe_abort_unopened(pipe);
    return read_fd < 0 ? read_fd : write_fd;
  }

  fd_table[read_fd].in_use = true;
  strncpy(fd_table[read_fd].path, "/dev/pipe", sizeof(fd_table[read_fd].path) - 1);
  fd_table[read_fd].path[sizeof(fd_table[read_fd].path) - 1] = '\0';
  fd_table[read_fd].offset = 0;
  fd_table[read_fd].flags = read_fl;
  fd_table[read_fd].fd_flags = cloexec;
  fd_table[read_fd].vfs_file = (void *)pipe;
  fd_table[read_fd].is_pipe = true;
  fd_table[read_fd].pipe_end = 0;

  fd_table[write_fd].in_use = true;
  strncpy(fd_table[write_fd].path, "/dev/pipe", sizeof(fd_table[write_fd].path) - 1);
  fd_table[write_fd].path[sizeof(fd_table[write_fd].path) - 1] = '\0';
  fd_table[write_fd].offset = 0;
  fd_table[write_fd].flags = write_fl;
  fd_table[write_fd].fd_flags = cloexec;
  fd_table[write_fd].vfs_file = (void *)pipe;
  fd_table[write_fd].is_pipe = true;
  fd_table[write_fd].pipe_end = 1;

  pipe_acquire_end(pipe, 0);
  pipe_acquire_end(pipe, 1);

  fd_slot_note_created(&fd_table[read_fd]);
  fd_slot_note_created(&fd_table[write_fd]);

  {
    int kfd[2];

    kfd[0] = read_fd;
    kfd[1] = write_fd;
    if (copy_to_user(pipefd, kfd, sizeof(kfd)) != 0)
    {
      pipe_t *pip = pipe;

      fd_table[read_fd].in_use = false;
      fd_table[read_fd].vfs_file = NULL;
      fd_table[read_fd].is_pipe = false;
      fd_table[read_fd].pipe_end = -1;
      fd_table[write_fd].in_use = false;
      fd_table[write_fd].vfs_file = NULL;
      fd_table[write_fd].is_pipe = false;
      fd_table[write_fd].pipe_end = -1;
      pipe_close_end(pip, 0);
      pipe_close_end(pip, 1);
      fd_slot_note_destroyed();
      fd_slot_note_destroyed();
      return -EFAULT;
    }
  }

  return 0;
}

int64_t sys_pipe2(int pipefd[2], int flags)
{
  return sys_pipe_install(pipefd, flags);
}
