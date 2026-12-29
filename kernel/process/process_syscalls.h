/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: process_syscalls.h
 * Description: process/credential/signal syscall helpers (split from syscalls.c)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/time.h>
#include <ir0/types.h>
#include <ir0/signals.h>
#include <ir0/process.h>
#include <ir0/capability.h>
#include <ir0/errno.h>
#include <stddef.h>
#include <stdint.h>

struct sched_attr;
struct sched_param;
struct sigaction;
struct robust_list_head;

int64_t sys_rt_sigaction(int signum, const struct sigaction *act,
			 struct sigaction *oldact, size_t sigsetsize);
int64_t sys_rt_sigprocmask(int how, const sigset_t *set, sigset_t *oldset,
			   size_t sigsetsize);
int64_t sys_rt_sigpending(sigset_t *set, size_t sigsetsize);
int64_t sys_rt_sigsuspend(const sigset_t *mask, size_t sigsetsize);
int64_t sys_rt_sigtimedwait(const sigset_t *uthese, siginfo_t *uinfo,
			    const struct timespec *uts, size_t sigsetsize);
int64_t sys_sigaltstack(const struct sigaltstack *ss,
			struct sigaltstack *old_ss);
int64_t sys_capget(cap_user_header_t header, cap_user_data_t dataptr);
int64_t sys_capset(cap_user_header_t header, const cap_user_data_t data);
int64_t sys_getgroups(int size, gid_t *list);
int64_t sys_setgroups(size_t size, const gid_t *list);
int64_t sys_setreuid(uid_t ruid, uid_t euid);
int64_t sys_setregid(gid_t rgid, gid_t egid);
int64_t sys_setresuid(uid_t ruid, uid_t euid, uid_t suid);
int64_t sys_getresuid(uid_t *ruid, uid_t *euid, uid_t *suid);
int64_t sys_setresgid(gid_t rgid, gid_t egid, gid_t sgid);
int64_t sys_getresgid(gid_t *rgid, gid_t *egid, gid_t *sgid);
int64_t sys_tkill(pid_t tid, int sig);
int64_t sys_rt_sigqueueinfo(pid_t pid, int sig, const siginfo_t *uinfo);
int64_t sys_rt_tgsigqueueinfo(pid_t tgid, pid_t tid, int sig,
			      const siginfo_t *uinfo);
int64_t sys_tgkill(pid_t tgid, pid_t tid, int sig);
int64_t sys_set_robust_list(struct robust_list_head *head, size_t len);
int64_t sys_get_robust_list(int pid, struct robust_list_head **head_ptr,
			    size_t *len_ptr);
int64_t sys_setsid(void);
int64_t sys_getsid(pid_t pid);
int64_t sys_getpgid(pid_t pid);
int64_t sys_getpgrp(void);
int64_t sys_vfork(void);
int64_t sys_personality(unsigned long persona);
int64_t sys_setpriority(int which, int who, int prio);
int64_t sys_getpriority(int which, int who);
int64_t sys_sched_yield(void);
int64_t sys_sched_getaffinity(pid_t pid, unsigned int len, void *mask);
int64_t sys_getcpu(unsigned int *cpup, unsigned int *nodep, void *unused);
int64_t sys_sched_setaffinity(pid_t pid, unsigned int len, const void *mask);
int64_t sys_sched_setscheduler(pid_t pid, int policy, const struct sched_param *param);
int64_t sys_sched_getscheduler(pid_t pid);
int64_t sys_sched_setparam(pid_t pid, const struct sched_param *param);
int64_t sys_sched_getparam(pid_t pid, struct sched_param *param);
int64_t sys_sched_setattr(pid_t pid, struct sched_attr *uattr, unsigned int flags);
int64_t sys_sched_getattr(pid_t pid, struct sched_attr *uattr, unsigned int usize,
			  unsigned int flags);
int64_t sys_sched_get_priority_max(int policy);
int64_t sys_sched_get_priority_min(int policy);
int64_t sys_sched_rr_get_interval(pid_t pid, struct timespec *interval);
int64_t sys_setpgid(pid_t pid, pid_t pgid);

int64_t sys_exit(int exit_code);
int64_t sys_exit_group(int exit_code);
int64_t sys_reboot(int magic1, int magic2, unsigned int cmd, void *arg);
int64_t sys_getpid(void);
int64_t sys_gettid(void);
int64_t sys_getppid(void);
int64_t sys_getuid(void);
int64_t sys_geteuid(void);
int64_t sys_getgid(void);
int64_t sys_getegid(void);
int64_t sys_setuid(uid_t uid);
int64_t sys_setgid(gid_t gid);
int64_t sys_umask(mode_t mask);
int64_t sys_fork(void);
int64_t sys_clone(unsigned long flags, void *stack, int *parent_tid,
		  int *child_tid, unsigned long tls);
int64_t sys_clone3(void *uargs, size_t size);
int64_t sys_wait4(pid_t pid, int *status, int options, void *rusage);
int64_t sys_waitid(int idtype, pid_t id, siginfo_t *infop, int options,
		   void *ru);
int64_t sys_kill(pid_t pid, int signal);
int64_t sys_pidfd_open(pid_t pid, unsigned int flags);
int64_t sys_pidfd_getfd(int pidfd, int fd, unsigned int flags);
int64_t sys_pidfd_send_signal(int pidfd, int sig, siginfo_t *info,
			      unsigned int flags);
int64_t sys_prctl(int option, unsigned long arg2, unsigned long arg3,
		  unsigned long arg4, unsigned long arg5);
int64_t sys_arch_prctl(int code, unsigned long addr);
int64_t sys_set_tid_address(int *tidptr);
int64_t sys_futex(int *uaddr, int op, int val, const struct timespec *timeout,
		  int *uaddr2, int val3);
int64_t do_prlimit(pid_t pid, unsigned int resource, const uint64_t lim[2],
		   uint64_t old[2]);
int64_t sys_prlimit64(pid_t pid, unsigned int resource, const void *new_limit,
		      void *old_limit);
int64_t sys_setrlimit(unsigned int resource, const void *rlim);
int64_t sys_getrlimit(unsigned int resource, void *rlim);
int64_t sys_sigreturn(void);
int64_t sys_pause(void);
int64_t sys_restart_syscall(void);
