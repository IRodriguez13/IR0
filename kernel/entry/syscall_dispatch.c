/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: syscall_dispatch.c
 * Description: syscall table + dispatcher (ARCH-1 split)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "syscall_dispatch.h"
#include <ir0/ktm/user_canary.h>
#include <kernel/process/process_syscalls.h>
#include <fs/fs_syscalls.h>
#include <fs/fs_path_syscalls.h>
#include <mm/mm_syscalls.h>
#include <net/socket_syscalls.h>
#include <fs/io_syscalls.h>
#include <kernel/time/time_syscalls.h>
#include <kernel/sys/sys_syscalls.h>
#include <kernel/nsproxy/nsproxy_syscalls.h>
#include <kernel/printk/printk_syscalls.h>
#include <fs/epoll_syscalls.h>
#include <ir0/syscall_table.h>
#include <ir0/compat.h>
#include <ir0/elf_loader.h>
#include <ir0/kexec.h>
#include <ir0/random.h>
#include <ir0/sched.h>
#include <ir0/cpu.h>
#include <ir0/mqueue.h>
#include <ir0/sysv_msg.h>
#include <ir0/sysv_sem.h>
#include <ir0/ptrace.h>
#include <ir0/mempolicy.h>
#include <ir0/sysv_shm.h>
#include <ir0/memfd.h>
#include <ir0/eventfd.h>
#include <ir0/timerfd.h>
#include <ir0/signalfd.h>
#include <ir0/fsnotify.h>
#include <ir0/ktm/klog.h>
#include <ktm.h>
#include <config.h>

/* Wrappers to adapt IR0 handlers to uniform 6-arg signature */
#define WRAP0(h) \
  static int64_t wrap_##h(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) { \
    (void)a1;(void)a2;(void)a3;(void)a4;(void)a5;(void)a6; return h(); }
#define WRAP1(h, cast1) \
  static int64_t wrap_##h(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) { \
    (void)a2;(void)a3;(void)a4;(void)a5;(void)a6; return h((cast1)a1); }
#define WRAP2(h, c1, c2) \
  static int64_t wrap_##h(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) { \
    (void)a3;(void)a4;(void)a5;(void)a6; return h((c1)a1, (c2)a2); }
#define WRAP3(h, c1, c2, c3) \
  static int64_t wrap_##h(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) { \
    (void)a4;(void)a5;(void)a6; return h((c1)a1, (c2)a2, (c3)a3); }
#define WRAP4(h, c1, c2, c3, c4) \
  static int64_t wrap_##h(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) { \
    (void)a5;(void)a6; return h((c1)a1, (c2)a2, (c3)a3, (c4)a4); }
#define WRAP5(h, c1, c2, c3, c4, c5) \
  static int64_t wrap_##h(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) { \
    (void)a6; return h((c1)a1, (c2)a2, (c3)a3, (c4)a4, (c5)a5); }
#define WRAP6(h, c1, c2, c3, c4, c5, c6) \
  static int64_t wrap_##h(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) { \
    return (int64_t)h((c1)a1, (c2)a2, (c3)a3, (c4)a4, (c5)a5, (c6)a6); }

static int64_t wrap_sys_mmap(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
			     uint64_t a5, uint64_t a6)
{
	return (int64_t)(uintptr_t)sys_mmap((void *)a1, (size_t)a2, (int)a3,
					    (int)a4, (int)a5, (off_t)a6);
}

#if CONFIG_ENABLE_NETWORKING
WRAP3(sys_socket, int, int, int)
WRAP3(sys_bind, int, const struct sockaddr *, socklen_t)
WRAP3(sys_connect, int, const struct sockaddr *, socklen_t)
WRAP2(sys_listen, int, int)
WRAP3(sys_accept, int, struct sockaddr *, socklen_t *)
WRAP4(sys_accept4, int, struct sockaddr *, socklen_t *, int)
WRAP4(sys_socketpair, int, int, int, int *)
WRAP3(sys_sendmsg, int, const struct msghdr *, int)
WRAP3(sys_recvmsg, int, struct msghdr *, int)
WRAP4(sys_sendmmsg, int, struct mmsghdr *, unsigned int, int)
WRAP5(sys_recvmmsg, int, struct mmsghdr *, unsigned int, int, struct timespec *)
WRAP2(sys_shutdown, int, int)
WRAP3(sys_getsockname, int, struct sockaddr *, socklen_t *)
WRAP3(sys_getpeername, int, struct sockaddr *, socklen_t *)
WRAP5(sys_setsockopt, int, int, int, const void *, socklen_t)
WRAP5(sys_getsockopt, int, int, int, void *, socklen_t *)
#endif
WRAP3(sys_shmget, int, size_t, int)
WRAP3(sys_shmat, int, const void *, int)
WRAP1(sys_shmdt, const void *)
WRAP3(sys_shmctl, int, int, void *)
WRAP3(sys_semget, int, int, int)
WRAP3(sys_semop, int, struct sembuf *, size_t)
WRAP4(sys_semtimedop, int, struct sembuf *, size_t, const struct timespec *)
WRAP4(sys_semctl, int, int, int, unsigned long)
WRAP2(sys_msgget, int, int)
WRAP4(sys_msgsnd, int, const void *, size_t, int)
WRAP4(sys_mq_open, const char *, int, unsigned int, const void *)
WRAP1(sys_mq_unlink, const char *)
WRAP5(sys_mq_timedsend, int, const char *, size_t, unsigned int,
      const struct timespec *)
WRAP5(sys_mq_timedreceive, int, char *, size_t, unsigned int *,
      const struct timespec *)
WRAP2(sys_mq_notify, int, const void *)
WRAP3(sys_mq_getsetattr, int, const void *, void *)
WRAP5(sys_msgrcv, int, void *, size_t, long, int)
WRAP3(sys_msgctl, int, int, void *)
WRAP4(sys_ptrace, long, pid_t, uint64_t, uint64_t)
WRAP3(sys_seccomp, unsigned int, unsigned int, void *)
WRAP6(sys_mbind, unsigned long, unsigned long, unsigned long,
      const unsigned long *, unsigned long, unsigned int)
WRAP3(sys_set_mempolicy, int, const unsigned long *, unsigned long)
WRAP5(sys_get_mempolicy, int *, unsigned long *, unsigned long, unsigned long,
      unsigned long)
WRAP4(sys_migrate_pages, pid_t, unsigned long, const unsigned long *,
      const unsigned long *)
WRAP6(sys_move_pages, pid_t, unsigned long, const void **, const int *, int *,
      int)
WRAP2(sys_memfd_create, const char *, unsigned int)
WRAP2(sys_eventfd2, unsigned int, int)
WRAP2(sys_timerfd_create, int, int)
WRAP3(sys_signalfd, int, const uint64_t *, size_t)
WRAP4(sys_signalfd4, int, const uint64_t *, size_t, int)
WRAP0(sys_inotify_init)
WRAP1(sys_inotify_init1, int)
WRAP3(sys_inotify_add_watch, int, const char *, uint32_t)
WRAP2(sys_inotify_rm_watch, int, int)
WRAP3(sys_timer_create, int, const void *, int *)
WRAP4(sys_timer_settime, int, int, const struct itimerspec *,
      struct itimerspec *)
WRAP2(sys_timer_gettime, int, struct itimerspec *)
WRAP1(sys_timer_getoverrun, int)
WRAP1(sys_timer_delete, int)
WRAP4(sys_timerfd_settime, int, int, const struct itimerspec *, struct itimerspec *)
WRAP2(sys_timerfd_gettime, int, struct itimerspec *)
#if CONFIG_ENABLE_NETWORKING
WRAP6(sys_sendto, int, const void *, size_t, int, const struct sockaddr *, socklen_t)
WRAP6(sys_recvfrom, int, void *, size_t, int, struct sockaddr *, socklen_t *)
#endif

WRAP1(sys_exit, int)
WRAP1(sys_exit_group, int)
WRAP3(sys_read, int, void *, size_t)
WRAP3(sys_write, int, const void *, size_t)
WRAP3(sys_readv, int, const struct iovec *, int)
WRAP3(sys_writev, int, const struct iovec *, int)
WRAP4(sys_pread64, int, void *, size_t, off_t)
WRAP5(sys_preadv, int, const struct iovec *, int, unsigned long, unsigned long)
WRAP5(sys_pwritev, int, const struct iovec *, int, unsigned long, unsigned long)
WRAP6(sys_preadv2, int, const struct iovec *, int, unsigned long, unsigned long, int)
WRAP6(sys_pwritev2, int, const struct iovec *, int, unsigned long, unsigned long, int)
WRAP4(sys_sendfile, int, int, off_t *, size_t)
WRAP6(sys_copy_file_range, int, off_t *, int, off_t *, size_t, unsigned int)
WRAP6(sys_splice, int, off_t *, int, off_t *, size_t, unsigned int)
WRAP4(sys_tee, int, int, size_t, unsigned int)
WRAP4(sys_vmsplice, int, const struct iovec *, unsigned long, unsigned int)
WRAP4(sys_pwrite64, int, const void *, size_t, off_t)
WRAP3(sys_open, const char *, int, mode_t)
WRAP2(sys_creat, const char *, mode_t)
WRAP1(sys_close, int)
WRAP4(sys_wait4, pid_t, int *, int, void *)
WRAP5(sys_waitid, int, pid_t, siginfo_t *, int, void *)
WRAP2(sys_link, const char *, const char *)
WRAP5(sys_linkat, int, const char *, int, const char *, int)
WRAP3(sys_readlink, const char *, char *, size_t)
WRAP4(sys_readlinkat, int, const char *, char *, size_t)
WRAP2(sys_symlink, const char *, const char *)
WRAP3(sys_symlinkat, const char *, int, const char *)
WRAP2(sys_rename, const char *, const char *)
WRAP2(sys_truncate, const char *, off_t)
WRAP2(sys_ftruncate, int, off_t)
WRAP4(sys_fallocate, int, int, off_t, off_t)
WRAP4(sys_fadvise64, int, off_t, off_t, int)
WRAP3(sys_readahead, int, off_t, size_t)
WRAP1(sys_unlink, const char *)
WRAP3(sys_unlinkat, int, const char *, int)
WRAP4(sys_renameat, int, const char *, int, const char *)
WRAP1(sys_uname, struct utsname *)
WRAP2(sys_sethostname, const char *, int)
WRAP1(sys_unshare, unsigned long)
WRAP2(sys_setns, int, int)
WRAP2(sys_setdomainname, const char *, int)
WRAP1(sys_sysinfo, void *)
WRAP2(sys_swapon, const char *, int)
WRAP1(sys_swapoff, const char *)
WRAP2(sys_access, const char *, int)
WRAP3(sys_faccessat, int, const char *, int)
WRAP4(sys_faccessat2, int, const char *, int, int)
WRAP1(sys_dup, int)
WRAP3(sys_dup3, int, int, int)
WRAP3(sys_close_range, unsigned int, unsigned int, unsigned int)
WRAP3(sys_exec, const char *, char *const *, char *const *)
WRAP5(sys_execveat, int, const char *, char *const *, char *const *, int)
WRAP1(sys_chdir, const char *)
WRAP1(sys_chroot, const char *)
WRAP2(sys_pivot_root, const char *, const char *)
WRAP1(sys_fchdir, int)
WRAP5(sys_mount, const char *, const char *, const char *, unsigned long,
      const void *)
WRAP2(sys_umount, const char *, int)
WRAP2(sys_mkdir, const char *, mode_t)
WRAP3(sys_mkdirat, int, const char *, mode_t)
WRAP1(sys_rmdir, const char *)
WRAP2(sys_chmod, const char *, mode_t)
WRAP5(sys_setxattr, const char *, const char *, const void *, size_t, int)
WRAP5(sys_lsetxattr, const char *, const char *, const void *, size_t, int)
WRAP5(sys_fsetxattr, int, const char *, const void *, size_t, int)
WRAP4(sys_getxattr, const char *, const char *, void *, size_t)
WRAP4(sys_lgetxattr, const char *, const char *, void *, size_t)
WRAP4(sys_fgetxattr, int, const char *, void *, size_t)
WRAP3(sys_listxattr, const char *, char *, size_t)
WRAP3(sys_llistxattr, const char *, char *, size_t)
WRAP3(sys_flistxattr, int, char *, size_t)
WRAP2(sys_removexattr, const char *, const char *)
WRAP2(sys_lremovexattr, const char *, const char *)
WRAP2(sys_fremovexattr, int, const char *)
WRAP3(sys_chown, const char *, uid_t, gid_t)
WRAP3(sys_lchown, const char *, uid_t, gid_t)
WRAP3(sys_lseek, int, off_t, int)
WRAP2(sys_getcwd, char *, size_t)
WRAP4(sys_utimensat, int, const char *, const struct timespec *, int)
WRAP2(sys_stat, const char *, stat_t *)
WRAP2(sys_lstat, const char *, stat_t *)
WRAP2(sys_fstat, int, stat_t *)
WRAP2(sys_statfs, const char *, void *)
WRAP2(sys_fstatfs, int, void *)
WRAP2(sys_dup2, int, int)
WRAP2(sys_flock, int, int)
WRAP2(sys_fchmod, int, mode_t)
WRAP3(sys_fchown, int, uid_t, gid_t)
WRAP3(sys_fchmodat, int, const char *, mode_t)
WRAP4(sys_fchmodat2, int, const char *, mode_t, int)
WRAP5(sys_fchownat, int, const char *, uid_t, gid_t, int)
WRAP4(sys_mknodat, int, const char *, unsigned int, unsigned int)
WRAP3(sys_mknod, const char *, unsigned int, unsigned int)
WRAP1(sys_brk, void *)
WRAP2(sys_munmap, void *, size_t)
WRAP3(sys_msync, void *, size_t, int)
WRAP5(sys_mremap, void *, size_t, size_t, int, void *)
WRAP3(sys_madvise, void *, size_t, int)
WRAP2(sys_mlock, const void *, size_t)
WRAP3(sys_mlock2, const void *, size_t, int)
WRAP2(sys_munlock, const void *, size_t)
WRAP1(sys_mlockall, int)
WRAP0(sys_munlockall)
WRAP3(sys_mincore, void *, size_t, unsigned char *)
WRAP3(sys_mprotect, void *, size_t, int)
WRAP2(sys_kill, pid_t, int)
WRAP2(sys_pidfd_open, pid_t, unsigned int)
WRAP4(sys_pidfd_send_signal, int, int, siginfo_t *, unsigned int)
WRAP3(sys_pidfd_getfd, int, int, unsigned int)
WRAP4(sys_rt_sigaction, int, const struct sigaction *, struct sigaction *, size_t)
WRAP4(sys_rt_sigprocmask, int, const sigset_t *, sigset_t *, size_t)
WRAP2(sys_rt_sigpending, sigset_t *, size_t)
WRAP2(sys_rt_sigsuspend, const sigset_t *, size_t)
WRAP4(sys_rt_sigtimedwait, const sigset_t *, siginfo_t *, const struct timespec *, size_t)
WRAP2(sys_sigaltstack, const struct sigaltstack *, struct sigaltstack *)
WRAP2(sys_capget, cap_user_header_t, cap_user_data_t)
WRAP2(sys_capset, cap_user_header_t, cap_user_data_t)
WRAP2(sys_getgroups, int, gid_t *)
WRAP2(sys_setgroups, size_t, const gid_t *)
WRAP2(sys_setreuid, uid_t, uid_t)
WRAP2(sys_setregid, gid_t, gid_t)
WRAP3(sys_setresuid, uid_t, uid_t, uid_t)
WRAP3(sys_getresuid, uid_t *, uid_t *, uid_t *)
WRAP3(sys_setresgid, gid_t, gid_t, gid_t)
WRAP3(sys_getresgid, gid_t *, gid_t *, gid_t *)
WRAP2(sys_tkill, pid_t, int)
WRAP3(sys_tgkill, pid_t, pid_t, int)
WRAP3(sys_rt_sigqueueinfo, pid_t, int, const siginfo_t *)
WRAP4(sys_rt_tgsigqueueinfo, pid_t, pid_t, int, const siginfo_t *)
WRAP2(sys_arch_prctl, int, unsigned long)
WRAP3(sys_modify_ldt, int, void *, unsigned long)
WRAP1(sys_set_tid_address, int *)
WRAP3(sys_fcntl, int, int, unsigned long)
WRAP4(sys_openat, int, const char *, int, mode_t)
WRAP4(sys_openat2, int, const char *, const struct open_how *, size_t)
WRAP4(sys_newfstatat, int, const char *, stat_t *, int)
WRAP5(sys_statx, int, const char *, int, unsigned int, void *)
WRAP2(sys_clock_gettime, int, struct timespec *)
WRAP2(sys_clock_getres, int, struct timespec *)
WRAP2(sys_clock_settime, int, const struct timespec *)
WRAP1(sys_times, struct tms *)
WRAP2(sys_getrusage, int, struct rusage *)
WRAP4(sys_clock_nanosleep, int, int, const struct timespec *, struct timespec *)
WRAP6(sys_futex, int *, int, int, const struct timespec *, int *, int)
WRAP3(sys_getrandom, void *, size_t, unsigned int)
WRAP2(sys_set_robust_list, struct robust_list_head *, size_t)
WRAP3(sys_get_robust_list, int, struct robust_list_head **, size_t *)
WRAP4(sys_prlimit64, pid_t, unsigned int, const void *, void *)
WRAP2(sys_getrlimit, unsigned int, void *)
WRAP2(sys_setrlimit, unsigned int, const void *)
WRAP4(sys_reboot, int, int, unsigned int, void *)
WRAP4(sys_kexec_load, unsigned long, unsigned long, struct kexec_segment *, unsigned long)
WRAP2(sys_pipe2, int *, int)
WRAP1(sys_pipe, int *)
WRAP0(sys_sigreturn)
WRAP3(sys_ioctl, int, uint64_t, void *)
WRAP3(sys_syslog, int, char *, int)
WRAP3(sys_getdents, int, void *, size_t)
WRAP3(sys_getdents64, int, void *, size_t)
WRAP3(sys_poll, struct pollfd *, unsigned int, int)
WRAP5(sys_ppoll, struct pollfd *, unsigned int, const struct timespec *,
      const sigset_t *, size_t)
WRAP5(sys_select, int, fd_set *, fd_set *, fd_set *, struct timeval *)
WRAP1(sys_epoll_create, int)
WRAP1(sys_epoll_create1, int)
WRAP4(sys_epoll_ctl, int, int, int, struct epoll_event *)
WRAP4(sys_epoll_wait, int, struct epoll_event *, int, int)
WRAP6(sys_epoll_pwait, int, struct epoll_event *, int, int, const void *, size_t)
WRAP6(sys_pselect6, int, fd_set *, fd_set *, fd_set *, const struct timespec *, const void *)
WRAP2(sys_nanosleep, const struct timespec *, struct timespec *)
WRAP0(sys_pause)
WRAP0(sys_restart_syscall)
WRAP0(sys_vfork)
WRAP1(sys_personality, unsigned long)
WRAP2(sys_getpriority, int, int)
WRAP3(sys_setpriority, int, int, int)
WRAP0(sys_sched_yield)
WRAP3(sys_sched_getaffinity, pid_t, unsigned int, void *)
WRAP3(sys_getcpu, unsigned int *, unsigned int *, void *)
WRAP3(sys_sched_setaffinity, pid_t, unsigned int, const void *)
WRAP3(sys_sched_setscheduler, pid_t, int, const struct sched_param *)
WRAP1(sys_sched_getscheduler, pid_t)
WRAP2(sys_sched_setparam, pid_t, const struct sched_param *)
WRAP2(sys_sched_getparam, pid_t, struct sched_param *)
WRAP3(sys_sched_setattr, pid_t, struct sched_attr *, unsigned int)
WRAP4(sys_sched_getattr, pid_t, struct sched_attr *, unsigned int, unsigned int)
WRAP1(sys_sched_get_priority_max, int)
WRAP1(sys_sched_get_priority_min, int)
WRAP2(sys_sched_rr_get_interval, pid_t, struct timespec *)
WRAP0(sys_sync)
WRAP1(sys_fsync, int)
WRAP1(sys_syncfs, int)
WRAP1(sys_fdatasync, int)
WRAP2(sys_gettimeofday, struct timeval *, void *)
WRAP1(sys_time, int64_t *)
WRAP0(sys_getpgrp)
WRAP2(sys_settimeofday, const struct timeval *, const void *)
WRAP2(sys_getitimer, int, struct itimerval *)
WRAP3(sys_setitimer, int, const struct itimerval *, struct itimerval *)
WRAP1(sys_alarm, unsigned int)
WRAP5(sys_prctl, int, unsigned long, unsigned long, unsigned long, unsigned long)
WRAP1(sys_setuid, uid_t)
WRAP1(sys_setgid, gid_t)
WRAP1(sys_umask, mode_t)
WRAP5(sys_clone, unsigned long, void *, int *, int *, unsigned long)
WRAP2(sys_clone3, void *, size_t)

#undef WRAP1
#undef WRAP2
#undef WRAP3
#undef WRAP4
#undef WRAP5
#undef WRAP6

/* WRAP0 for no-arg handlers */
static int64_t wrap_sys_fork(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a1;(void)a2;(void)a3;(void)a4;(void)a5;(void)a6; return sys_fork(); }
static int64_t wrap_sys_getpid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a1;(void)a2;(void)a3;(void)a4;(void)a5;(void)a6; return sys_getpid(); }
static int64_t wrap_sys_gettid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a1;(void)a2;(void)a3;(void)a4;(void)a5;(void)a6; return sys_gettid(); }
static int64_t wrap_sys_getppid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a1;(void)a2;(void)a3;(void)a4;(void)a5;(void)a6; return sys_getppid(); }
static int64_t wrap_sys_setsid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a1;(void)a2;(void)a3;(void)a4;(void)a5;(void)a6; return sys_setsid(); }
static int64_t wrap_sys_setpgid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a3;(void)a4;(void)a5;(void)a6; return sys_setpgid((pid_t)a1, (pid_t)a2); }
static int64_t wrap_sys_getsid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a2;(void)a3;(void)a4;(void)a5;(void)a6; return sys_getsid((pid_t)a1); }
static int64_t wrap_sys_getpgid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a2;(void)a3;(void)a4;(void)a5;(void)a6; return sys_getpgid((pid_t)a1); }
static int64_t wrap_sys_getuid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a1;(void)a2;(void)a3;(void)a4;(void)a5;(void)a6; return sys_getuid(); }
static int64_t wrap_sys_geteuid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a1;(void)a2;(void)a3;(void)a4;(void)a5;(void)a6; return sys_geteuid(); }
static int64_t wrap_sys_getgid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a1;(void)a2;(void)a3;(void)a4;(void)a5;(void)a6; return sys_getgid(); }
static int64_t wrap_sys_getegid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
  (void)a1;(void)a2;(void)a3;(void)a4;(void)a5;(void)a6; return sys_getegid(); }

/*
 * ABI numbers never index common kernel state. An identity left without a
 * handler is an honest ENOSYS. rseq(2) is one on purpose: registering an
 * area promises that a restartable sequence the task was preempted, migrated
 * or signalled in resumes at its abort_ip (Linux rseq_ip_fixup() from
 * resume_user_mode_work()), and that cpu_id is fresh on every return to
 * user mode. That work belongs in the interrupt and signal returns to
 * userspace, which do not do it yet; accepting the registration without it
 * would corrupt the per-CPU data of every program that trusts it. glibc and
 * the others take ENOSYS as "no rseq" (__rseq_size 0) and go on.
 */
static struct syscall_handler_table native_syscall_handlers;
#define syscall_semantic_table native_syscall_handlers.handlers

void syscall_table_init(void)
{
  syscall_handlers_init(&native_syscall_handlers);

  syscall_semantic_table[IR0_SYSCALL_ACCESS] = wrap_sys_access;
  syscall_semantic_table[IR0_SYSCALL_ALARM] = wrap_sys_alarm;
  syscall_semantic_table[IR0_SYSCALL_ARCH_PRCTL] = wrap_sys_arch_prctl;
  syscall_semantic_table[IR0_SYSCALL_MODIFY_LDT] = wrap_sys_modify_ldt;
  syscall_semantic_table[IR0_SYSCALL_BRK] = wrap_sys_brk;
  syscall_semantic_table[IR0_SYSCALL_CHDIR] = wrap_sys_chdir;
  syscall_semantic_table[IR0_SYSCALL_CHMOD] = wrap_sys_chmod;
  syscall_semantic_table[IR0_SYSCALL_SETXATTR] = wrap_sys_setxattr;
  syscall_semantic_table[IR0_SYSCALL_LSETXATTR] = wrap_sys_lsetxattr;
  syscall_semantic_table[IR0_SYSCALL_FSETXATTR] = wrap_sys_fsetxattr;
  syscall_semantic_table[IR0_SYSCALL_GETXATTR] = wrap_sys_getxattr;
  syscall_semantic_table[IR0_SYSCALL_LGETXATTR] = wrap_sys_lgetxattr;
  syscall_semantic_table[IR0_SYSCALL_FGETXATTR] = wrap_sys_fgetxattr;
  syscall_semantic_table[IR0_SYSCALL_LISTXATTR] = wrap_sys_listxattr;
  syscall_semantic_table[IR0_SYSCALL_LLISTXATTR] = wrap_sys_llistxattr;
  syscall_semantic_table[IR0_SYSCALL_FLISTXATTR] = wrap_sys_flistxattr;
  syscall_semantic_table[IR0_SYSCALL_REMOVEXATTR] = wrap_sys_removexattr;
  syscall_semantic_table[IR0_SYSCALL_LREMOVEXATTR] = wrap_sys_lremovexattr;
  syscall_semantic_table[IR0_SYSCALL_FREMOVEXATTR] = wrap_sys_fremovexattr;
  syscall_semantic_table[IR0_SYSCALL_CHOWN] = wrap_sys_chown;
  syscall_semantic_table[IR0_SYSCALL_LCHOWN] = wrap_sys_lchown;
  syscall_semantic_table[IR0_SYSCALL_CHROOT] = wrap_sys_chroot;
  syscall_semantic_table[IR0_SYSCALL_PIVOT_ROOT] = wrap_sys_pivot_root;
  syscall_semantic_table[IR0_SYSCALL_CLOCK_GETTIME] = wrap_sys_clock_gettime;
  syscall_semantic_table[IR0_SYSCALL_CLOCK_GETRES] = wrap_sys_clock_getres;
  syscall_semantic_table[IR0_SYSCALL_CLOCK_SETTIME] = wrap_sys_clock_settime;
  syscall_semantic_table[IR0_SYSCALL_TIMES] = wrap_sys_times;
  syscall_semantic_table[IR0_SYSCALL_GETRUSAGE] = wrap_sys_getrusage;
  syscall_semantic_table[IR0_SYSCALL_CLOCK_GETTIME64] = wrap_sys_clock_gettime;
  syscall_semantic_table[IR0_SYSCALL_CLOCK_NANOSLEEP] = wrap_sys_clock_nanosleep;
  syscall_semantic_table[IR0_SYSCALL_CLONE] = wrap_sys_clone;
  syscall_semantic_table[IR0_SYSCALL_CLONE3] = wrap_sys_clone3;
  syscall_semantic_table[IR0_SYSCALL_CLOSE] = wrap_sys_close;
  syscall_semantic_table[IR0_SYSCALL_DUP] = wrap_sys_dup;
  syscall_semantic_table[IR0_SYSCALL_DUP2] = wrap_sys_dup2;
  syscall_semantic_table[IR0_SYSCALL_DUP3] = wrap_sys_dup3;
  syscall_semantic_table[IR0_SYSCALL_CLOSE_RANGE] = wrap_sys_close_range;
  syscall_semantic_table[IR0_SYSCALL_EPOLL_CREATE] = wrap_sys_epoll_create;
  syscall_semantic_table[IR0_SYSCALL_EPOLL_CREATE1] = wrap_sys_epoll_create1;
  syscall_semantic_table[IR0_SYSCALL_EPOLL_CTL] = wrap_sys_epoll_ctl;
  syscall_semantic_table[IR0_SYSCALL_EPOLL_PWAIT] = wrap_sys_epoll_pwait;
  syscall_semantic_table[IR0_SYSCALL_EPOLL_WAIT] = wrap_sys_epoll_wait;
  syscall_semantic_table[IR0_SYSCALL_EVENTFD2] = wrap_sys_eventfd2;
  syscall_semantic_table[IR0_SYSCALL_EXECVE] = wrap_sys_exec;
  syscall_semantic_table[IR0_SYSCALL_EXECVEAT] = wrap_sys_execveat;
  syscall_semantic_table[IR0_SYSCALL_EXIT] = wrap_sys_exit;
  syscall_semantic_table[IR0_SYSCALL_EXIT_GROUP] = wrap_sys_exit_group;
  syscall_semantic_table[IR0_SYSCALL_FACCESSAT] = wrap_sys_faccessat;
  syscall_semantic_table[IR0_SYSCALL_FACCESSAT2] = wrap_sys_faccessat2;
  syscall_semantic_table[IR0_SYSCALL_FCHDIR] = wrap_sys_fchdir;
  syscall_semantic_table[IR0_SYSCALL_FCHMOD] = wrap_sys_fchmod;
  syscall_semantic_table[IR0_SYSCALL_FCHMODAT] = wrap_sys_fchmodat;
  syscall_semantic_table[IR0_SYSCALL_FCHMODAT2] = wrap_sys_fchmodat2;
  syscall_semantic_table[IR0_SYSCALL_FCHOWN] = wrap_sys_fchown;
  syscall_semantic_table[IR0_SYSCALL_FCHOWNAT] = wrap_sys_fchownat;
  syscall_semantic_table[IR0_SYSCALL_FCNTL] = wrap_sys_fcntl;
  syscall_semantic_table[IR0_SYSCALL_FDATASYNC] = wrap_sys_fdatasync;
  syscall_semantic_table[IR0_SYSCALL_FLOCK] = wrap_sys_flock;
  syscall_semantic_table[IR0_SYSCALL_FORK] = wrap_sys_fork;
  syscall_semantic_table[IR0_SYSCALL_FSTAT] = wrap_sys_fstat;
  syscall_semantic_table[IR0_SYSCALL_FSTATFS] = wrap_sys_fstatfs;
  syscall_semantic_table[IR0_SYSCALL_FSYNC] = wrap_sys_fsync;
  syscall_semantic_table[IR0_SYSCALL_FTRUNCATE] = wrap_sys_ftruncate;
  syscall_semantic_table[IR0_SYSCALL_FALLOCATE] = wrap_sys_fallocate;
  syscall_semantic_table[IR0_SYSCALL_FADVISE64] = wrap_sys_fadvise64;
  syscall_semantic_table[IR0_SYSCALL_READAHEAD] = wrap_sys_readahead;
  syscall_semantic_table[IR0_SYSCALL_FUTEX] = wrap_sys_futex;
  syscall_semantic_table[IR0_SYSCALL_GET_ROBUST_LIST] = wrap_sys_get_robust_list;
  syscall_semantic_table[IR0_SYSCALL_GETCWD] = wrap_sys_getcwd;
  syscall_semantic_table[IR0_SYSCALL_GETDENTS] = wrap_sys_getdents;
  syscall_semantic_table[IR0_SYSCALL_GETDENTS64] = wrap_sys_getdents64;
  syscall_semantic_table[IR0_SYSCALL_GETEGID] = wrap_sys_getegid;
  syscall_semantic_table[IR0_SYSCALL_GETEUID] = wrap_sys_geteuid;
  syscall_semantic_table[IR0_SYSCALL_GETGID] = wrap_sys_getgid;
  syscall_semantic_table[IR0_SYSCALL_CAPGET] = wrap_sys_capget;
  syscall_semantic_table[IR0_SYSCALL_CAPSET] = wrap_sys_capset;
  syscall_semantic_table[IR0_SYSCALL_GETGROUPS] = wrap_sys_getgroups;
  syscall_semantic_table[IR0_SYSCALL_GETITIMER] = wrap_sys_getitimer;
  syscall_semantic_table[IR0_SYSCALL_GETPGID] = wrap_sys_getpgid;
  syscall_semantic_table[IR0_SYSCALL_GETPGRP] = wrap_sys_getpgrp;
  syscall_semantic_table[IR0_SYSCALL_GETPID] = wrap_sys_getpid;
  syscall_semantic_table[IR0_SYSCALL_GETPPID] = wrap_sys_getppid;
  syscall_semantic_table[IR0_SYSCALL_GETPRIORITY] = wrap_sys_getpriority;
  syscall_semantic_table[IR0_SYSCALL_GETRANDOM] = wrap_sys_getrandom;
  syscall_semantic_table[IR0_SYSCALL_GETRESGID] = wrap_sys_getresgid;
  syscall_semantic_table[IR0_SYSCALL_GETRESUID] = wrap_sys_getresuid;
  syscall_semantic_table[IR0_SYSCALL_GETRLIMIT] = wrap_sys_getrlimit;
  syscall_semantic_table[IR0_SYSCALL_SETRLIMIT] = wrap_sys_setrlimit;
  syscall_semantic_table[IR0_SYSCALL_GETSID] = wrap_sys_getsid;
  syscall_semantic_table[IR0_SYSCALL_GETTID] = wrap_sys_gettid;
  syscall_semantic_table[IR0_SYSCALL_GETTIMEOFDAY] = wrap_sys_gettimeofday;
  syscall_semantic_table[IR0_SYSCALL_TIME] = wrap_sys_time;
  syscall_semantic_table[IR0_SYSCALL_SETTIMEOFDAY] = wrap_sys_settimeofday;
  syscall_semantic_table[IR0_SYSCALL_GETUID] = wrap_sys_getuid;
  syscall_semantic_table[IR0_SYSCALL_IOCTL] = wrap_sys_ioctl;
  syscall_semantic_table[IR0_SYSCALL_KEXEC_LOAD] = wrap_sys_kexec_load;
  syscall_semantic_table[IR0_SYSCALL_KILL] = wrap_sys_kill;
  syscall_semantic_table[IR0_SYSCALL_PIDFD_OPEN] = wrap_sys_pidfd_open;
  syscall_semantic_table[IR0_SYSCALL_PIDFD_SEND_SIGNAL] =
	  wrap_sys_pidfd_send_signal;
  syscall_semantic_table[IR0_SYSCALL_PIDFD_GETFD] = wrap_sys_pidfd_getfd;
  syscall_semantic_table[IR0_SYSCALL_LINK] = wrap_sys_link;
  syscall_semantic_table[IR0_SYSCALL_LINKAT] = wrap_sys_linkat;
  syscall_semantic_table[IR0_SYSCALL_LSEEK] = wrap_sys_lseek;
  syscall_semantic_table[IR0_SYSCALL_LSTAT] = wrap_sys_lstat;
  syscall_semantic_table[IR0_SYSCALL_MEMFD_CREATE] = wrap_sys_memfd_create;
  syscall_semantic_table[IR0_SYSCALL_MADVISE] = wrap_sys_madvise;
  syscall_semantic_table[IR0_SYSCALL_MLOCK] = wrap_sys_mlock;
  syscall_semantic_table[IR0_SYSCALL_MLOCK2] = wrap_sys_mlock2;
  syscall_semantic_table[IR0_SYSCALL_MUNLOCK] = wrap_sys_munlock;
  syscall_semantic_table[IR0_SYSCALL_MLOCKALL] = wrap_sys_mlockall;
  syscall_semantic_table[IR0_SYSCALL_MUNLOCKALL] = wrap_sys_munlockall;
  syscall_semantic_table[IR0_SYSCALL_MINCORE] = wrap_sys_mincore;
  syscall_semantic_table[IR0_SYSCALL_MKDIR] = wrap_sys_mkdir;
  syscall_semantic_table[IR0_SYSCALL_MKDIRAT] = wrap_sys_mkdirat;
  syscall_semantic_table[IR0_SYSCALL_MKNOD] = wrap_sys_mknod;
  syscall_semantic_table[IR0_SYSCALL_MKNODAT] = wrap_sys_mknodat;
  syscall_semantic_table[IR0_SYSCALL_MMAP] = wrap_sys_mmap;
  syscall_semantic_table[IR0_SYSCALL_MOUNT] = wrap_sys_mount;
  syscall_semantic_table[IR0_SYSCALL_MPROTECT] = wrap_sys_mprotect;
  syscall_semantic_table[IR0_SYSCALL_MUNMAP] = wrap_sys_munmap;
  syscall_semantic_table[IR0_SYSCALL_MSYNC] = wrap_sys_msync;
  syscall_semantic_table[IR0_SYSCALL_MREMAP] = wrap_sys_mremap;
  syscall_semantic_table[IR0_SYSCALL_SIGNALFD] = wrap_sys_signalfd;
  syscall_semantic_table[IR0_SYSCALL_SIGNALFD4] = wrap_sys_signalfd4;
  syscall_semantic_table[IR0_SYSCALL_INOTIFY_INIT] = wrap_sys_inotify_init;
  syscall_semantic_table[IR0_SYSCALL_INOTIFY_INIT1] = wrap_sys_inotify_init1;
  syscall_semantic_table[IR0_SYSCALL_INOTIFY_ADD_WATCH] = wrap_sys_inotify_add_watch;
  syscall_semantic_table[IR0_SYSCALL_INOTIFY_RM_WATCH] = wrap_sys_inotify_rm_watch;
  syscall_semantic_table[IR0_SYSCALL_NANOSLEEP] = wrap_sys_nanosleep;
  syscall_semantic_table[IR0_SYSCALL_NEWFSTATAT] = wrap_sys_newfstatat;
  syscall_semantic_table[IR0_SYSCALL_OPEN] = wrap_sys_open;
  syscall_semantic_table[IR0_SYSCALL_CREAT] = wrap_sys_creat;
  syscall_semantic_table[IR0_SYSCALL_OPENAT] = wrap_sys_openat;
  syscall_semantic_table[IR0_SYSCALL_OPENAT2] = wrap_sys_openat2;
  syscall_semantic_table[IR0_SYSCALL_PAUSE] = wrap_sys_pause;
  syscall_semantic_table[IR0_SYSCALL_RESTART_SYSCALL] = wrap_sys_restart_syscall;
  syscall_semantic_table[IR0_SYSCALL_PERSONALITY] = wrap_sys_personality;
  syscall_semantic_table[IR0_SYSCALL_PIPE] = wrap_sys_pipe;
  syscall_semantic_table[IR0_SYSCALL_PIPE2] = wrap_sys_pipe2;
  syscall_semantic_table[IR0_SYSCALL_POLL] = wrap_sys_poll;
  syscall_semantic_table[IR0_SYSCALL_PPOLL] = wrap_sys_ppoll;
  syscall_semantic_table[IR0_SYSCALL_PRCTL] = wrap_sys_prctl;
  syscall_semantic_table[IR0_SYSCALL_PREAD64] = wrap_sys_pread64;
  syscall_semantic_table[IR0_SYSCALL_PREADV] = wrap_sys_preadv;
  syscall_semantic_table[IR0_SYSCALL_PWRITEV] = wrap_sys_pwritev;
  syscall_semantic_table[IR0_SYSCALL_PREADV2] = wrap_sys_preadv2;
  syscall_semantic_table[IR0_SYSCALL_PWRITEV2] = wrap_sys_pwritev2;
  syscall_semantic_table[IR0_SYSCALL_SENDFILE] = wrap_sys_sendfile;
  syscall_semantic_table[IR0_SYSCALL_COPY_FILE_RANGE] = wrap_sys_copy_file_range;
  syscall_semantic_table[IR0_SYSCALL_SPLICE] = wrap_sys_splice;
  syscall_semantic_table[IR0_SYSCALL_TEE] = wrap_sys_tee;
  syscall_semantic_table[IR0_SYSCALL_VMSPLICE] = wrap_sys_vmsplice;
  syscall_semantic_table[IR0_SYSCALL_PRLIMIT64] = wrap_sys_prlimit64;
  syscall_semantic_table[IR0_SYSCALL_PSELECT6] = wrap_sys_pselect6;
  syscall_semantic_table[IR0_SYSCALL_PWRITE64] = wrap_sys_pwrite64;
  syscall_semantic_table[IR0_SYSCALL_READ] = wrap_sys_read;
  syscall_semantic_table[IR0_SYSCALL_READLINK] = wrap_sys_readlink;
  syscall_semantic_table[IR0_SYSCALL_READLINKAT] = wrap_sys_readlinkat;
  syscall_semantic_table[IR0_SYSCALL_READV] = wrap_sys_readv;
  syscall_semantic_table[IR0_SYSCALL_REBOOT] = wrap_sys_reboot;
  syscall_semantic_table[IR0_SYSCALL_RENAME] = wrap_sys_rename;
  syscall_semantic_table[IR0_SYSCALL_RENAMEAT] = wrap_sys_renameat;
  syscall_semantic_table[IR0_SYSCALL_RMDIR] = wrap_sys_rmdir;
  syscall_semantic_table[IR0_SYSCALL_RT_SIGACTION] = wrap_sys_rt_sigaction;
  syscall_semantic_table[IR0_SYSCALL_RT_SIGPENDING] = wrap_sys_rt_sigpending;
  syscall_semantic_table[IR0_SYSCALL_RT_SIGPROCMASK] = wrap_sys_rt_sigprocmask;
  syscall_semantic_table[IR0_SYSCALL_RT_SIGRETURN] = wrap_sys_sigreturn;
  syscall_semantic_table[IR0_SYSCALL_RT_SIGSUSPEND] = wrap_sys_rt_sigsuspend;
  syscall_semantic_table[IR0_SYSCALL_RT_SIGTIMEDWAIT] = wrap_sys_rt_sigtimedwait;
  syscall_semantic_table[IR0_SYSCALL_SELECT] = wrap_sys_select;
  syscall_semantic_table[IR0_SYSCALL_SET_ROBUST_LIST] = wrap_sys_set_robust_list;
  syscall_semantic_table[IR0_SYSCALL_SET_TID_ADDRESS] = wrap_sys_set_tid_address;
  syscall_semantic_table[IR0_SYSCALL_SETGID] = wrap_sys_setgid;
  syscall_semantic_table[IR0_SYSCALL_SETGROUPS] = wrap_sys_setgroups;
  syscall_semantic_table[IR0_SYSCALL_SETITIMER] = wrap_sys_setitimer;
  syscall_semantic_table[IR0_SYSCALL_SETPGID] = wrap_sys_setpgid;
  syscall_semantic_table[IR0_SYSCALL_SETPRIORITY] = wrap_sys_setpriority;
  syscall_semantic_table[IR0_SYSCALL_SCHED_YIELD] = wrap_sys_sched_yield;
  syscall_semantic_table[IR0_SYSCALL_SCHED_GETAFFINITY] = wrap_sys_sched_getaffinity;
  syscall_semantic_table[IR0_SYSCALL_GETCPU] = wrap_sys_getcpu;
  syscall_semantic_table[IR0_SYSCALL_SCHED_SETAFFINITY] = wrap_sys_sched_setaffinity;
  syscall_semantic_table[IR0_SYSCALL_SCHED_SETSCHEDULER] = wrap_sys_sched_setscheduler;
  syscall_semantic_table[IR0_SYSCALL_SCHED_GETSCHEDULER] = wrap_sys_sched_getscheduler;
  syscall_semantic_table[IR0_SYSCALL_SCHED_SETPARAM] = wrap_sys_sched_setparam;
  syscall_semantic_table[IR0_SYSCALL_SCHED_GETPARAM] = wrap_sys_sched_getparam;
  syscall_semantic_table[IR0_SYSCALL_SCHED_SETATTR] = wrap_sys_sched_setattr;
  syscall_semantic_table[IR0_SYSCALL_SCHED_GETATTR] = wrap_sys_sched_getattr;
  syscall_semantic_table[IR0_SYSCALL_SCHED_GET_PRIORITY_MAX] = wrap_sys_sched_get_priority_max;
  syscall_semantic_table[IR0_SYSCALL_SCHED_GET_PRIORITY_MIN] = wrap_sys_sched_get_priority_min;
  syscall_semantic_table[IR0_SYSCALL_SCHED_RR_GET_INTERVAL] = wrap_sys_sched_rr_get_interval;
  syscall_semantic_table[IR0_SYSCALL_SETREGID] = wrap_sys_setregid;
  syscall_semantic_table[IR0_SYSCALL_SETRESGID] = wrap_sys_setresgid;
  syscall_semantic_table[IR0_SYSCALL_SETRESUID] = wrap_sys_setresuid;
  syscall_semantic_table[IR0_SYSCALL_SETREUID] = wrap_sys_setreuid;
  syscall_semantic_table[IR0_SYSCALL_SETSID] = wrap_sys_setsid;
  syscall_semantic_table[IR0_SYSCALL_SETUID] = wrap_sys_setuid;
  syscall_semantic_table[IR0_SYSCALL_SIGALTSTACK] = wrap_sys_sigaltstack;
  syscall_semantic_table[IR0_SYSCALL_STAT] = wrap_sys_stat;
  syscall_semantic_table[IR0_SYSCALL_STATX] = wrap_sys_statx;
  syscall_semantic_table[IR0_SYSCALL_STATFS] = wrap_sys_statfs;
  syscall_semantic_table[IR0_SYSCALL_SYMLINK] = wrap_sys_symlink;
  syscall_semantic_table[IR0_SYSCALL_SYMLINKAT] = wrap_sys_symlinkat;
  syscall_semantic_table[IR0_SYSCALL_SYNC] = wrap_sys_sync;
  syscall_semantic_table[IR0_SYSCALL_SYNCFS] = wrap_sys_syncfs;
  syscall_semantic_table[IR0_SYSCALL_SWAPON] = wrap_sys_swapon;
  syscall_semantic_table[IR0_SYSCALL_SWAPOFF] = wrap_sys_swapoff;
  syscall_semantic_table[IR0_SYSCALL_SYSINFO] = wrap_sys_sysinfo;
  syscall_semantic_table[IR0_SYSCALL_SYSLOG] = wrap_sys_syslog;
  syscall_semantic_table[IR0_SYSCALL_TGKILL] = wrap_sys_tgkill;
  syscall_semantic_table[IR0_SYSCALL_RT_SIGQUEUEINFO] = wrap_sys_rt_sigqueueinfo;
  syscall_semantic_table[IR0_SYSCALL_RT_TGSIGQUEUEINFO] = wrap_sys_rt_tgsigqueueinfo;
  syscall_semantic_table[IR0_SYSCALL_TIMERFD_CREATE] = wrap_sys_timerfd_create;
  syscall_semantic_table[IR0_SYSCALL_TIMER_CREATE] = wrap_sys_timer_create;
  syscall_semantic_table[IR0_SYSCALL_TIMER_SETTIME] = wrap_sys_timer_settime;
  syscall_semantic_table[IR0_SYSCALL_TIMER_GETTIME] = wrap_sys_timer_gettime;
  syscall_semantic_table[IR0_SYSCALL_TIMER_GETOVERRUN] = wrap_sys_timer_getoverrun;
  syscall_semantic_table[IR0_SYSCALL_TIMER_DELETE] = wrap_sys_timer_delete;
  syscall_semantic_table[IR0_SYSCALL_TIMERFD_GETTIME] = wrap_sys_timerfd_gettime;
  syscall_semantic_table[IR0_SYSCALL_TIMERFD_SETTIME] = wrap_sys_timerfd_settime;
  syscall_semantic_table[IR0_SYSCALL_TKILL] = wrap_sys_tkill;
  syscall_semantic_table[IR0_SYSCALL_TRUNCATE] = wrap_sys_truncate;
  syscall_semantic_table[IR0_SYSCALL_UMASK] = wrap_sys_umask;
  syscall_semantic_table[IR0_SYSCALL_UMOUNT2] = wrap_sys_umount;
  syscall_semantic_table[IR0_SYSCALL_UNAME] = wrap_sys_uname;
  syscall_semantic_table[IR0_SYSCALL_SETHOSTNAME] = wrap_sys_sethostname;
  syscall_semantic_table[IR0_SYSCALL_UNSHARE] = wrap_sys_unshare;
  syscall_semantic_table[IR0_SYSCALL_SETNS] = wrap_sys_setns;
  syscall_semantic_table[IR0_SYSCALL_SETDOMAINNAME] = wrap_sys_setdomainname;
  syscall_semantic_table[IR0_SYSCALL_UNLINK] = wrap_sys_unlink;
  syscall_semantic_table[IR0_SYSCALL_UNLINKAT] = wrap_sys_unlinkat;
  syscall_semantic_table[IR0_SYSCALL_UTIMENSAT] = wrap_sys_utimensat;
  syscall_semantic_table[IR0_SYSCALL_VFORK] = wrap_sys_vfork;
  syscall_semantic_table[IR0_SYSCALL_WAIT4] = wrap_sys_wait4;
  syscall_semantic_table[IR0_SYSCALL_WAITID] = wrap_sys_waitid;
  syscall_semantic_table[IR0_SYSCALL_WRITE] = wrap_sys_write;
  syscall_semantic_table[IR0_SYSCALL_WRITEV] = wrap_sys_writev;

#if CONFIG_ENABLE_NETWORKING
  syscall_semantic_table[IR0_SYSCALL_ACCEPT] = wrap_sys_accept;
  syscall_semantic_table[IR0_SYSCALL_ACCEPT4] = wrap_sys_accept4;
  syscall_semantic_table[IR0_SYSCALL_BIND] = wrap_sys_bind;
  syscall_semantic_table[IR0_SYSCALL_CONNECT] = wrap_sys_connect;
  syscall_semantic_table[IR0_SYSCALL_GETPEERNAME] = wrap_sys_getpeername;
  syscall_semantic_table[IR0_SYSCALL_GETSOCKNAME] = wrap_sys_getsockname;
  syscall_semantic_table[IR0_SYSCALL_GETSOCKOPT] = wrap_sys_getsockopt;
  syscall_semantic_table[IR0_SYSCALL_LISTEN] = wrap_sys_listen;
  syscall_semantic_table[IR0_SYSCALL_RECVFROM] = wrap_sys_recvfrom;
  syscall_semantic_table[IR0_SYSCALL_RECVMSG] = wrap_sys_recvmsg;
  syscall_semantic_table[IR0_SYSCALL_RECVMMSG] = wrap_sys_recvmmsg;
  syscall_semantic_table[IR0_SYSCALL_SENDMMSG] = wrap_sys_sendmmsg;
  syscall_semantic_table[IR0_SYSCALL_SENDMSG] = wrap_sys_sendmsg;
  syscall_semantic_table[IR0_SYSCALL_SENDTO] = wrap_sys_sendto;
  syscall_semantic_table[IR0_SYSCALL_SETSOCKOPT] = wrap_sys_setsockopt;
  syscall_semantic_table[IR0_SYSCALL_SHUTDOWN] = wrap_sys_shutdown;
  syscall_semantic_table[IR0_SYSCALL_SOCKET] = wrap_sys_socket;
  syscall_semantic_table[IR0_SYSCALL_SOCKETPAIR] = wrap_sys_socketpair;
#endif
  syscall_semantic_table[IR0_SYSCALL_SHMAT] = wrap_sys_shmat;
  syscall_semantic_table[IR0_SYSCALL_SHMCTL] = wrap_sys_shmctl;
  syscall_semantic_table[IR0_SYSCALL_SHMDT] = wrap_sys_shmdt;
  syscall_semantic_table[IR0_SYSCALL_SHMGET] = wrap_sys_shmget;
  syscall_semantic_table[IR0_SYSCALL_SEMGET] = wrap_sys_semget;
  syscall_semantic_table[IR0_SYSCALL_SEMOP] = wrap_sys_semop;
  syscall_semantic_table[IR0_SYSCALL_SEMTIMEDOP] = wrap_sys_semtimedop;
  syscall_semantic_table[IR0_SYSCALL_SEMCTL] = wrap_sys_semctl;
  syscall_semantic_table[IR0_SYSCALL_MSGGET] = wrap_sys_msgget;
  syscall_semantic_table[IR0_SYSCALL_MSGSND] = wrap_sys_msgsnd;
  syscall_semantic_table[IR0_SYSCALL_MQ_OPEN] = wrap_sys_mq_open;
  syscall_semantic_table[IR0_SYSCALL_MQ_UNLINK] = wrap_sys_mq_unlink;
  syscall_semantic_table[IR0_SYSCALL_MQ_TIMEDSEND] = wrap_sys_mq_timedsend;
  syscall_semantic_table[IR0_SYSCALL_MQ_TIMEDRECEIVE] =
	  wrap_sys_mq_timedreceive;
  syscall_semantic_table[IR0_SYSCALL_MQ_NOTIFY] = wrap_sys_mq_notify;
  syscall_semantic_table[IR0_SYSCALL_MQ_GETSETATTR] = wrap_sys_mq_getsetattr;
  syscall_semantic_table[IR0_SYSCALL_MSGRCV] = wrap_sys_msgrcv;
  syscall_semantic_table[IR0_SYSCALL_MSGCTL] = wrap_sys_msgctl;
  syscall_semantic_table[IR0_SYSCALL_PTRACE] = wrap_sys_ptrace;
  syscall_semantic_table[IR0_SYSCALL_SECCOMP] = wrap_sys_seccomp;
  syscall_semantic_table[IR0_SYSCALL_MBIND] = wrap_sys_mbind;
  syscall_semantic_table[IR0_SYSCALL_SET_MEMPOLICY] = wrap_sys_set_mempolicy;
  syscall_semantic_table[IR0_SYSCALL_GET_MEMPOLICY] = wrap_sys_get_mempolicy;
  syscall_semantic_table[IR0_SYSCALL_MIGRATE_PAGES] = wrap_sys_migrate_pages;
  syscall_semantic_table[IR0_SYSCALL_MOVE_PAGES] = wrap_sys_move_pages;
}

void syscalls_init(void)
{
	syscall_table_init();
}

/* fork(2), clone(2) and clone3(2): a child may wait for this exit. */
static int syscall_id_forks(enum ir0_syscall_id id)
{
  return id == IR0_SYSCALL_FORK || id == IR0_SYSCALL_CLONE ||
         id == IR0_SYSCALL_CLONE3;
}

/*
 * exit_to_user_mode - Last work before a syscall returns to userspace
 * (Linux syscall_exit_to_user_mode()). The result goes into the task's
 * syscall frame, a pending reschedule sleeps in schedule() on this stack,
 * and pending signals may turn the frame into a restart or a handler entry.
 * The syscall exit then returns through that frame; the value returned
 * here is the frame's return register.
 */
static int64_t exit_to_user_mode(process_t *p, enum ir0_syscall_id id,
				 int64_t r)
{
  p->in_syscall = 0;
  syscall_frame_set_return(&p->syscall_frame, (uint64_t)r);
  /* vfork reports its child in vfork_process(), before waiting for it. */
  if (p->ptrace && r > 0 && syscall_id_forks(id))
    ptrace_report_clone(p, (pid_t)r);
  if (p->ptrace)
    ptrace_report_syscall_exit(p);
  if (sched_take_resched())
    schedule();
  do_signal(p, NULL);

  /*
   * Linux-style fork exit: wake the child once the parent's result is in
   * its frame, with interrupts off through the return so the timer cannot
   * run the child first (UP). vfork does not come here: its child already
   * ran while the parent was blocked inside vfork_process().
   */
  if (syscall_id_forks(id) && p->fork_pending_child)
  {
    disable_interrupts();
    process_fork_wake_pending(p);
  }

  /* The ISA exit restores any required segment state. */
  process_restore_user_task_segments(p);
  return (int64_t)syscall_frame_return(&p->syscall_frame);
}

/* What runs system call @nr: of the native ABI, or of @compat unless NULL. */
static inline struct compat_syscall
syscall_lookup(const struct compat_syscall_table *compat, uint64_t nr)
{
  struct compat_syscall call = { .id = IR0_SYSCALL_UNKNOWN };

  if (!compat)
    call.id = syscall_decode_number(nr);
  else if (nr < compat->count)
    call = compat->calls[nr];
  return call;
}

static inline int syscall_is_known(const struct compat_syscall *call)
{
  return call->id != IR0_SYSCALL_UNKNOWN || call->handler;
}

static inline int64_t syscall_invoke(const struct compat_syscall *call,
				     uint64_t args[6])
{
  if (call->adapt)
  {
    int err = call->adapt(args);

    if (err != 0)
      return err;
  }
  if (call->handler)
    return call->handler(args[0], args[1], args[2], args[3], args[4], args[5]);
  return syscall_handler_invoke(&native_syscall_handlers, call->id, args[0],
				args[1], args[2], args[3], args[4], args[5]);
}

/*
 * What the syscall_work of current @p asks for, in the order of Linux: the
 * stop of a tracer, then seccomp on what it left. Nonzero: the call must not
 * run, and the frame has its result.
 */
static int syscall_trace_enter(process_t *p)
{
  if (p->ptrace && ptrace_report_syscall_entry(p))
    return 1;
  return (READ_ONCE(p->syscall_work) & SYSCALL_WORK_SECCOMP) &&
         seccomp_syscall_enter(p);
}

static inline int64_t do_syscall(const struct compat_syscall_table *compat,
				 uint64_t syscall_num, uint64_t args[6])
{
  struct compat_syscall call = syscall_lookup(compat, syscall_num);
  int64_t r;

  if (!syscall_is_known(&call) &&
      !(process_get_current() && process_get_current()->mode == USER_MODE))
    return -ENOSYS;

  /*
   * A tracer and a seccomp filter see every call at its entry, an unknown
   * number too (Linux reports it, then fails it with ENOSYS). A tracer may
   * change it: the number and arguments are read again from the frame.
   */
  if (process_get_current() && process_get_current()->mode == USER_MODE &&
      READ_ONCE(process_get_current()->syscall_work))
  {
    arch_syscall_frame_t *sf = &process_get_current()->syscall_frame;
    unsigned i;

    if (syscall_trace_enter(process_get_current()))
      return exit_to_user_mode(process_get_current(), call.id,
			       (int64_t)syscall_frame_return(sf));
    syscall_num = syscall_frame_nr(sf);
    call = syscall_lookup(compat, syscall_num);
    for (i = 0; i < 6; i++)
      args[i] = syscall_frame_arg(sf, i);
  }
  if (!syscall_is_known(&call))
    return exit_to_user_mode(process_get_current(), call.id, -ENOSYS);

  if (process_get_current() && process_get_current()->mode == USER_MODE)
    process_get_current()->in_syscall = 1;
  KTM_TRACE_SYSCALL_ENTER((uint32_t)syscall_num);
  r = syscall_invoke(&call, args);
  KTM_TRACE_SYSCALL_RET((uint32_t)syscall_num, (uint32_t)r);
  /*
   * Watchdog on the way out: rate-limited internally, so this bounds how
   * long a corrupted initial stack image can go unnoticed without putting a
   * user copy on every syscall.
   */
  if (process_get_current() && process_get_current()->mode == USER_MODE)
    ktm_user_canary_poll(process_pgd(process_get_current()),
			 (uint64_t)USER_STACK_TOP,
			 (uint32_t)process_get_current()->task.pid);

  if (process_get_current() && process_get_current()->mode == USER_MODE)
    r = exit_to_user_mode(process_get_current(), call.id, r);

  return r;
}

/**
 * syscall_dispatch - Dispatch system call via table (Linux syscall ABI)
 * @syscall_num: Native Linux ABI syscall number for the active ISA
 * @arg1-arg6: System call arguments captured by the ISA entry backend
 *
 * Returns: System call return value, or -ENOSYS for unknown/unimplemented
 */
int64_t syscall_dispatch(uint64_t syscall_num, uint64_t arg1, uint64_t arg2,
                         uint64_t arg3, uint64_t arg4, uint64_t arg5,
                         uint64_t arg6)
{
  uint64_t args[6] = { arg1, arg2, arg3, arg4, arg5, arg6 };

  return do_syscall(NULL, syscall_num, args);
}

int64_t compat_syscall_dispatch(const struct compat_syscall_table *table)
{
  const arch_syscall_frame_t *sf = &process_get_current()->syscall_frame;
  uint64_t args[6];
  unsigned i;

  for (i = 0; i < 6; i++)
    args[i] = syscall_frame_arg(sf, i);
  return do_syscall(table, syscall_frame_nr(sf), args);
}
