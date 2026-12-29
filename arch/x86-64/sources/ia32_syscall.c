/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: ia32_syscall.c
 * Description: System calls of the 32-bit ABI, by int $0x80 (Linux
 *              arch/x86/entry/syscall_32.c and syscall_32.tbl). A 64-bit
 *              program may use it too: Wine's WoW64 sets the FS segment of
 *              its 32-bit code so, the only way Linux has.
 *
 * SYSENTER and the 32-bit SYSCALL stay closed (interface.c). Neither saves
 * where it came from: Linux returns from both to a fixed place in the 32-bit
 * vDSO, and only that vDSO uses them. Without one, AT_SYSINFO is absent and
 * the C libraries use int $0x80.
 */

#include <ir0/compat.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/fs_compat.h>
#include <ir0/process.h>
#include <ir0/sock_inet_ioctl.h>
#include <ir0/syscall_frame.h>
#include <asm/debug_trap.h>
#include <asm/segment.h>
#include <asm/unistd_32.h>
#include <asm-generic/ioctls.h>
#include <fs/io_syscalls.h>
#include <linux/seccomp.h>
#include <net/socket_syscalls.h>
#include "ia32_syscall.h"
#include "segment.h"

#define PAGE_SHIFT_MMAP2 12

/* The entry of compat_sys_@name(@type1, pointer), and with a size between. */
#define IA32_WRAP2(name, type1)                                              \
	static int64_t ia32_##name(uint64_t a1, uint64_t a2, uint64_t a3,    \
				   uint64_t a4, uint64_t a5, uint64_t a6)    \
	{                                                                    \
		(void)a3;                                                    \
		(void)a4;                                                    \
		(void)a5;                                                    \
		(void)a6;                                                    \
		return compat_sys_##name((type1)a1, (void *)a2);             \
	}
#define IA32_WRAP3(name, type1)                                              \
	static int64_t ia32_##name(uint64_t a1, uint64_t a2, uint64_t a3,    \
				   uint64_t a4, uint64_t a5, uint64_t a6)    \
	{                                                                    \
		(void)a4;                                                    \
		(void)a5;                                                    \
		(void)a6;                                                    \
		return compat_sys_##name((type1)a1, a2, (void *)a3);         \
	}

/* Where isr_common_stub_64 saved the registers, from the vector's slot. */
enum
{
	FRAME_R15 = -15,
	FRAME_R14,
	FRAME_R13,
	FRAME_R12,
	FRAME_R11,
	FRAME_R10,
	FRAME_R9,
	FRAME_R8,
	FRAME_RDI,
	FRAME_RSI,
	FRAME_RBP,
	FRAME_RBX,
	FRAME_RDX,
	FRAME_RCX,
	FRAME_RAX,
	FRAME_RIP = 2,
	FRAME_CS,
	FRAME_RFLAGS,
	FRAME_RSP,
	FRAME_SS,
};

int in_compat_syscall(void)
{
	const process_t *p = process_get_current();

	return p && p->syscall_frame.ia32;
}

void set_personality(struct process *p, int compat)
{
	uint16_t cs = compat ? USER32_CODE_SEL : USER_CODE_SEL;

	p->task.arch.cs = cs;
	p->task.arch.ss = USER_DATA_SEL;
	p->syscall_frame.cs = cs;
	p->syscall_frame.ss = USER_DATA_SEL;
	p->syscall_frame.ia32 = 0;
	p->task.arch.forced_tf = 0;
	debugregs_flush(&p->task);
	if (compat)
		segments_start_ia32(&p->task);
}

/* A 64-bit argument comes in two registers, the low half first. */
static uint64_t arg_u64(uint64_t lo, uint64_t hi)
{
	return lo | hi << 32;
}

/* A long of the 32-bit ABI that may be negative. */
static uint64_t arg_s32(uint64_t arg)
{
	return (uint64_t)(int64_t)(int32_t)arg;
}

/* lseek, truncate and ftruncate: an off_t in the second argument. */
static int adapt_off_t(uint64_t args[6])
{
	args[1] = arg_s32(args[1]);
	return 0;
}

/* truncate64 and ftruncate64: a loff_t from the second argument on. */
static int adapt_loff_t(uint64_t args[6])
{
	args[1] = arg_u64(args[1], args[2]);
	return 0;
}

/* pread64, preadv and their pairs: a loff_t after the buffers. */
static int adapt_pread64(uint64_t args[6])
{
	args[3] = arg_u64(args[3], args[4]);
	args[4] = 0;
	return 0;
}

/* readahead(fd, loff_t, count). */
static int adapt_readahead(uint64_t args[6])
{
	args[1] = arg_u64(args[1], args[2]);
	args[2] = args[3];
	return 0;
}

/* fadvise64_64(fd, loff_t, loff_t, advice). */
static int adapt_fadvise64_64(uint64_t args[6])
{
	args[1] = arg_u64(args[1], args[2]);
	args[2] = arg_u64(args[3], args[4]);
	args[3] = args[5];
	return 0;
}

/* fallocate(fd, mode, loff_t, loff_t). */
static int adapt_fallocate(uint64_t args[6])
{
	args[2] = arg_u64(args[2], args[3]);
	args[3] = arg_u64(args[4], args[5]);
	return 0;
}

/* The offset of mmap2(2) is in pages. */
static int adapt_mmap2(uint64_t args[6])
{
	args[5] <<= PAGE_SHIFT_MMAP2;
	return 0;
}

/* waitpid(2) is wait4(2) without the usage. */
static int adapt_waitpid(uint64_t args[6])
{
	args[3] = 0;
	return 0;
}

/* i386 has the TLS, a struct user_desc *, before the child's TID. */
static int adapt_clone(uint64_t args[6])
{
	uint64_t tls = args[3];

	args[3] = args[4];
	args[4] = tls;
	return 0;
}

/* fadvise64(fd, loff_t, size_t, advice). */
static int adapt_fadvise64(uint64_t args[6])
{
	args[1] = arg_u64(args[1], args[2]);
	args[2] = args[3];
	args[3] = args[4];
	return 0;
}

/* The first umount(2) and eventfd(2) have no flags. */
static int adapt_no_flags(uint64_t args[6])
{
	args[1] = 0;
	return 0;
}

/* msgrcv(id, buffer, size, type, flags): two longs with a sign. */
static int adapt_msgrcv(uint64_t args[6])
{
	args[2] = arg_s32(args[2]);
	args[3] = arg_s32(args[3]);
	return 0;
}

/*
 * The commands without a structure, and the locks (get_flock()). As in a
 * 64-bit Linux, fcntl(2) is the same call as fcntl64(2).
 */
static int adapt_fcntl(uint64_t args[6])
{
	static const uint16_t same[] = {
		F_DUPFD, F_DUPFD_CLOEXEC, F_GETFD, F_SETFD, F_GETFL, F_SETFL,
		F_GETOWN, F_SETOWN, F_SETPIPE_SZ, F_GETPIPE_SZ, F_ADD_SEALS,
		F_GET_SEALS, F_GETLK, F_SETLK, F_SETLKW, F_GETLK64, F_SETLK64,
		F_SETLKW64, F_OFD_GETLK, F_OFD_SETLK, F_OFD_SETLKW,
	};
	unsigned int i;

	for (i = 0; i < sizeof(same) / sizeof(same[0]); i++)
	{
		if (args[1] == same[i])
			return 0;
	}
	return -EINVAL;
}

/*
 * The requests whose argument is the same in both ABIs, or that who reads it
 * converts (Linux compat_ptr_ioctl() and COMPATIBLE_IOCTL()). Any other is
 * unknown to the device, as on Linux without a conversion for it.
 */
static int adapt_ioctl(uint64_t args[6])
{
	static const uint32_t same[] = {
		TCGETS, TCSETS, TCSETSW, TCSETSF, TCSBRK, TCXONC, TCFLSH,
		TIOCGWINSZ, TIOCSWINSZ, TIOCGPGRP, TIOCSPGRP, TIOCGSID,
		TIOCSCTTY, TIOCNOTTY, TIOCGPTN, TIOCSPTLCK, FIONREAD, FIONBIO,
		FIOASYNC, FIOCLEX, FIONCLEX, IR0_SIOCADDRT, IR0_SIOCDELRT,
		IR0_SIOCGIFNAME, IR0_SIOCGIFCONF, IR0_SIOCGIFFLAGS,
		IR0_SIOCSIFFLAGS, IR0_SIOCGIFADDR, IR0_SIOCSIFADDR,
		IR0_SIOCSIFDSTADDR, IR0_SIOCGIFBRDADDR, IR0_SIOCSIFBRDADDR,
		IR0_SIOCGIFNETMASK, IR0_SIOCSIFNETMASK, IR0_SIOCGIFMETRIC,
		IR0_SIOCSIFMETRIC, IR0_SIOCGIFMTU, IR0_SIOCSIFMTU,
		IR0_SIOCSIFHWADDR, IR0_SIOCGIFHWADDR, IR0_SIOCGIFINDEX,
		IR0_SIOCGIFTXQLEN, IR0_SIOCSIFTXQLEN,
		SECCOMP_IOCTL_NOTIF_RECV, SECCOMP_IOCTL_NOTIF_SEND,
		SECCOMP_IOCTL_NOTIF_ID_VALID, SECCOMP_IOCTL_NOTIF_ADDFD,
		SECCOMP_IOCTL_NOTIF_SET_FLAGS,
	};
	unsigned int i;

	for (i = 0; i < sizeof(same) / sizeof(same[0]); i++)
	{
		if (args[1] == same[i])
			return 0;
	}
	return -ENOTTY;
}

static int64_t ia32_set_thread_area(uint64_t a1, uint64_t a2, uint64_t a3,
				    uint64_t a4, uint64_t a5, uint64_t a6)
{
	(void)a2;
	(void)a3;
	(void)a4;
	(void)a5;
	(void)a6;
	return sys_set_thread_area((struct user_desc *)a1);
}

static int64_t ia32_get_thread_area(uint64_t a1, uint64_t a2, uint64_t a3,
				    uint64_t a4, uint64_t a5, uint64_t a6)
{
	(void)a2;
	(void)a3;
	(void)a4;
	(void)a5;
	(void)a6;
	return sys_get_thread_area((struct user_desc *)a1);
}

static int64_t sys_ia32_sigreturn(uint64_t a1, uint64_t a2, uint64_t a3,
				  uint64_t a4, uint64_t a5, uint64_t a6)
{
	(void)a1;
	(void)a2;
	(void)a3;
	(void)a4;
	(void)a5;
	(void)a6;
	return ia32_sigreturn();
}

static int64_t sys_ia32_rt_sigreturn(uint64_t a1, uint64_t a2, uint64_t a3,
				     uint64_t a4, uint64_t a5, uint64_t a6)
{
	(void)a1;
	(void)a2;
	(void)a3;
	(void)a4;
	(void)a5;
	(void)a6;
	return ia32_rt_sigreturn();
}

/* _llseek(fd, high, low, result, whence). */
static int64_t ia32_llseek(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
			   uint64_t a5, uint64_t a6)
{
	(void)a6;
	return sys_llseek((int)a1, (off_t)arg_u64(a3, a2), (int64_t *)a4,
			  (int)a5);
}

static int64_t ia32_socketcall(uint64_t a1, uint64_t a2, uint64_t a3,
			       uint64_t a4, uint64_t a5, uint64_t a6)
{
	(void)a3;
	(void)a4;
	(void)a5;
	(void)a6;
	return compat_sys_socketcall((int)a1, (const uint32_t *)a2);
}

static int64_t ia32_sendfile(uint64_t a1, uint64_t a2, uint64_t a3,
			     uint64_t a4, uint64_t a5, uint64_t a6)
{
	(void)a5;
	(void)a6;
	return compat_sys_sendfile((int)a1, (int)a2, (void *)a3, a4);
}

static int64_t ia32_ipc(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
			uint64_t a5, uint64_t a6)
{
	return compat_sys_ipc((uint32_t)a1, (int)a2, (int)a3, (uint32_t)a4,
			      (uint32_t)a5, (uint32_t)a6);
}

IA32_WRAP2(old_getrlimit, unsigned int)
IA32_WRAP2(getrlimit, unsigned int)
IA32_WRAP2(setrlimit, unsigned int)
IA32_WRAP2(statfs, const char *)
IA32_WRAP2(fstatfs, int)
IA32_WRAP3(statfs64, const char *)
IA32_WRAP3(fstatfs64, int)

#define NATIVE(id_)		{ .id = IR0_SYSCALL_##id_ }
#define ADAPT(id_, adapt_)	{ .id = IR0_SYSCALL_##id_, .adapt = adapt_ }
#define TIME32(id_)		{ .id = IR0_SYSCALL_##id_, .time32 = 1 }
#define IA32(handler_)		{ .handler = handler_ }
#define IA32_TIME32(handler_)	{ .handler = handler_, .time32 = 1 }

/*
 * Linux syscall_32.tbl. What is not here is ENOSYS: IR0 has no such call, or
 * nothing converts yet a structure it takes. The 16-bit user IDs of the first
 * numbers are left out too: the C libraries use the *32 ones.
 */
static const struct compat_syscall ia32_syscalls[] = {
	[__NR_restart_syscall] = NATIVE(RESTART_SYSCALL),
	[__NR_exit] = NATIVE(EXIT),
	[__NR_fork] = NATIVE(FORK),
	[__NR_read] = NATIVE(READ),
	[__NR_write] = NATIVE(WRITE),
	[__NR_open] = NATIVE(OPEN),
	[__NR_close] = NATIVE(CLOSE),
	[__NR_waitpid] = ADAPT(WAIT4, adapt_waitpid),
	[__NR_creat] = NATIVE(CREAT),
	[__NR_link] = NATIVE(LINK),
	[__NR_unlink] = NATIVE(UNLINK),
	[__NR_execve] = NATIVE(EXECVE),
	[__NR_chdir] = NATIVE(CHDIR),
	[__NR_time] = NATIVE(TIME),
	[__NR_mknod] = NATIVE(MKNOD),
	[__NR_chmod] = NATIVE(CHMOD),
	[__NR_lseek] = ADAPT(LSEEK, adapt_off_t),
	[__NR_getpid] = NATIVE(GETPID),
	[__NR_mount] = NATIVE(MOUNT),
	[__NR_umount] = ADAPT(UMOUNT2, adapt_no_flags),
	[__NR_ptrace] = NATIVE(PTRACE),
	[__NR_alarm] = NATIVE(ALARM),
	[__NR_pause] = NATIVE(PAUSE),
	[__NR_access] = NATIVE(ACCESS),
	[__NR_sync] = NATIVE(SYNC),
	[__NR_kill] = NATIVE(KILL),
	[__NR_rename] = NATIVE(RENAME),
	[__NR_mkdir] = NATIVE(MKDIR),
	[__NR_rmdir] = NATIVE(RMDIR),
	[__NR_dup] = NATIVE(DUP),
	[__NR_pipe] = NATIVE(PIPE),
	[__NR_times] = NATIVE(TIMES),
	[__NR_brk] = NATIVE(BRK),
	[__NR_umount2] = NATIVE(UMOUNT2),
	[__NR_ioctl] = ADAPT(IOCTL, adapt_ioctl),
	[__NR_fcntl] = ADAPT(FCNTL, adapt_fcntl),
	[__NR_setpgid] = NATIVE(SETPGID),
	[__NR_umask] = NATIVE(UMASK),
	[__NR_chroot] = NATIVE(CHROOT),
	[__NR_dup2] = NATIVE(DUP2),
	[__NR_getppid] = NATIVE(GETPPID),
	[__NR_getpgrp] = NATIVE(GETPGRP),
	[__NR_setsid] = NATIVE(SETSID),
	[__NR_sethostname] = NATIVE(SETHOSTNAME),
	[__NR_setrlimit] = IA32(ia32_setrlimit),
	[__NR_getrlimit] = IA32(ia32_old_getrlimit),
	[__NR_getrusage] = NATIVE(GETRUSAGE),
	[__NR_gettimeofday] = NATIVE(GETTIMEOFDAY),
	[__NR_settimeofday] = NATIVE(SETTIMEOFDAY),
	[__NR_symlink] = NATIVE(SYMLINK),
	[__NR_readlink] = NATIVE(READLINK),
	[__NR_swapon] = NATIVE(SWAPON),
	[__NR_reboot] = NATIVE(REBOOT),
	[__NR_munmap] = NATIVE(MUNMAP),
	[__NR_truncate] = ADAPT(TRUNCATE, adapt_off_t),
	[__NR_ftruncate] = ADAPT(FTRUNCATE, adapt_off_t),
	[__NR_fchmod] = NATIVE(FCHMOD),
	[__NR_getpriority] = NATIVE(GETPRIORITY),
	[__NR_setpriority] = NATIVE(SETPRIORITY),
	[__NR_statfs] = IA32(ia32_statfs),
	[__NR_fstatfs] = IA32(ia32_fstatfs),
	[__NR_socketcall] = IA32_TIME32(ia32_socketcall),
	[__NR_syslog] = NATIVE(SYSLOG),
	[__NR_setitimer] = NATIVE(SETITIMER),
	[__NR_getitimer] = NATIVE(GETITIMER),
	[__NR_wait4] = NATIVE(WAIT4),
	[__NR_swapoff] = NATIVE(SWAPOFF),
	[__NR_sysinfo] = NATIVE(SYSINFO),
	[__NR_ipc] = IA32_TIME32(ia32_ipc),
	[__NR_fsync] = NATIVE(FSYNC),
	[__NR_sigreturn] = IA32(sys_ia32_sigreturn),
	[__NR_clone] = ADAPT(CLONE, adapt_clone),
	[__NR_setdomainname] = NATIVE(SETDOMAINNAME),
	[__NR_uname] = NATIVE(UNAME),
	[__NR_modify_ldt] = NATIVE(MODIFY_LDT),
	[__NR_mprotect] = NATIVE(MPROTECT),
	[__NR_getpgid] = NATIVE(GETPGID),
	[__NR_fchdir] = NATIVE(FCHDIR),
	[__NR_personality] = NATIVE(PERSONALITY),
	[__NR__llseek] = IA32(ia32_llseek),
	[__NR__newselect] = NATIVE(SELECT),
	[__NR_flock] = NATIVE(FLOCK),
	[__NR_msync] = NATIVE(MSYNC),
	[__NR_readv] = NATIVE(READV),
	[__NR_writev] = NATIVE(WRITEV),
	[__NR_getsid] = NATIVE(GETSID),
	[__NR_fdatasync] = NATIVE(FDATASYNC),
	[__NR_mlock] = NATIVE(MLOCK),
	[__NR_munlock] = NATIVE(MUNLOCK),
	[__NR_mlockall] = NATIVE(MLOCKALL),
	[__NR_munlockall] = NATIVE(MUNLOCKALL),
	[__NR_sched_setparam] = NATIVE(SCHED_SETPARAM),
	[__NR_sched_getparam] = NATIVE(SCHED_GETPARAM),
	[__NR_sched_setscheduler] = NATIVE(SCHED_SETSCHEDULER),
	[__NR_sched_getscheduler] = NATIVE(SCHED_GETSCHEDULER),
	[__NR_sched_yield] = NATIVE(SCHED_YIELD),
	[__NR_sched_get_priority_max] = NATIVE(SCHED_GET_PRIORITY_MAX),
	[__NR_sched_get_priority_min] = NATIVE(SCHED_GET_PRIORITY_MIN),
	[__NR_sched_rr_get_interval] = TIME32(SCHED_RR_GET_INTERVAL),
	[__NR_nanosleep] = TIME32(NANOSLEEP),
	[__NR_mremap] = NATIVE(MREMAP),
	[__NR_poll] = NATIVE(POLL),
	[__NR_prctl] = NATIVE(PRCTL),
	[__NR_rt_sigreturn] = IA32(sys_ia32_rt_sigreturn),
	[__NR_rt_sigaction] = NATIVE(RT_SIGACTION),
	[__NR_rt_sigprocmask] = NATIVE(RT_SIGPROCMASK),
	[__NR_rt_sigpending] = NATIVE(RT_SIGPENDING),
	[__NR_rt_sigtimedwait] = TIME32(RT_SIGTIMEDWAIT),
	[__NR_rt_sigqueueinfo] = NATIVE(RT_SIGQUEUEINFO),
	[__NR_rt_sigsuspend] = NATIVE(RT_SIGSUSPEND),
	[__NR_pread64] = ADAPT(PREAD64, adapt_pread64),
	[__NR_pwrite64] = ADAPT(PWRITE64, adapt_pread64),
	[__NR_getcwd] = NATIVE(GETCWD),
	[__NR_capget] = NATIVE(CAPGET),
	[__NR_capset] = NATIVE(CAPSET),
	[__NR_sigaltstack] = NATIVE(SIGALTSTACK),
	[__NR_sendfile] = IA32(ia32_sendfile),
	[__NR_vfork] = NATIVE(VFORK),
	[__NR_ugetrlimit] = IA32(ia32_getrlimit),
	[__NR_mmap2] = ADAPT(MMAP, adapt_mmap2),
	[__NR_truncate64] = ADAPT(TRUNCATE, adapt_loff_t),
	[__NR_ftruncate64] = ADAPT(FTRUNCATE, adapt_loff_t),
	[__NR_stat64] = NATIVE(STAT),
	[__NR_lstat64] = NATIVE(LSTAT),
	[__NR_fstat64] = NATIVE(FSTAT),
	[__NR_lchown32] = NATIVE(LCHOWN),
	[__NR_getuid32] = NATIVE(GETUID),
	[__NR_getgid32] = NATIVE(GETGID),
	[__NR_geteuid32] = NATIVE(GETEUID),
	[__NR_getegid32] = NATIVE(GETEGID),
	[__NR_setreuid32] = NATIVE(SETREUID),
	[__NR_setregid32] = NATIVE(SETREGID),
	[__NR_getgroups32] = NATIVE(GETGROUPS),
	[__NR_setgroups32] = NATIVE(SETGROUPS),
	[__NR_fchown32] = NATIVE(FCHOWN),
	[__NR_setresuid32] = NATIVE(SETRESUID),
	[__NR_getresuid32] = NATIVE(GETRESUID),
	[__NR_setresgid32] = NATIVE(SETRESGID),
	[__NR_getresgid32] = NATIVE(GETRESGID),
	[__NR_chown32] = NATIVE(CHOWN),
	[__NR_setuid32] = NATIVE(SETUID),
	[__NR_setgid32] = NATIVE(SETGID),
	[__NR_pivot_root] = NATIVE(PIVOT_ROOT),
	[__NR_mincore] = NATIVE(MINCORE),
	[__NR_madvise] = NATIVE(MADVISE),
	[__NR_getdents64] = NATIVE(GETDENTS64),
	[__NR_fcntl64] = ADAPT(FCNTL, adapt_fcntl),
	[__NR_gettid] = NATIVE(GETTID),
	[__NR_readahead] = ADAPT(READAHEAD, adapt_readahead),
	[__NR_setxattr] = NATIVE(SETXATTR),
	[__NR_lsetxattr] = NATIVE(LSETXATTR),
	[__NR_fsetxattr] = NATIVE(FSETXATTR),
	[__NR_getxattr] = NATIVE(GETXATTR),
	[__NR_lgetxattr] = NATIVE(LGETXATTR),
	[__NR_fgetxattr] = NATIVE(FGETXATTR),
	[__NR_listxattr] = NATIVE(LISTXATTR),
	[__NR_llistxattr] = NATIVE(LLISTXATTR),
	[__NR_flistxattr] = NATIVE(FLISTXATTR),
	[__NR_removexattr] = NATIVE(REMOVEXATTR),
	[__NR_lremovexattr] = NATIVE(LREMOVEXATTR),
	[__NR_fremovexattr] = NATIVE(FREMOVEXATTR),
	[__NR_tkill] = NATIVE(TKILL),
	[__NR_sendfile64] = NATIVE(SENDFILE),
	[__NR_futex] = TIME32(FUTEX),
	[__NR_sched_setaffinity] = NATIVE(SCHED_SETAFFINITY),
	[__NR_sched_getaffinity] = NATIVE(SCHED_GETAFFINITY),
	[__NR_set_thread_area] = IA32(ia32_set_thread_area),
	[__NR_get_thread_area] = IA32(ia32_get_thread_area),
	[__NR_fadvise64] = ADAPT(FADVISE64, adapt_fadvise64),
	[__NR_exit_group] = NATIVE(EXIT_GROUP),
	[__NR_epoll_create] = NATIVE(EPOLL_CREATE),
	[__NR_epoll_ctl] = NATIVE(EPOLL_CTL),
	[__NR_epoll_wait] = NATIVE(EPOLL_WAIT),
	[__NR_set_tid_address] = NATIVE(SET_TID_ADDRESS),
	[__NR_timer_create] = NATIVE(TIMER_CREATE),
	[__NR_timer_settime] = TIME32(TIMER_SETTIME),
	[__NR_timer_gettime] = TIME32(TIMER_GETTIME),
	[__NR_timer_getoverrun] = NATIVE(TIMER_GETOVERRUN),
	[__NR_timer_delete] = NATIVE(TIMER_DELETE),
	[__NR_clock_settime] = TIME32(CLOCK_SETTIME),
	[__NR_clock_gettime] = TIME32(CLOCK_GETTIME),
	[__NR_clock_getres] = TIME32(CLOCK_GETRES),
	[__NR_clock_nanosleep] = TIME32(CLOCK_NANOSLEEP),
	[__NR_statfs64] = IA32(ia32_statfs64),
	[__NR_fstatfs64] = IA32(ia32_fstatfs64),
	[__NR_tgkill] = NATIVE(TGKILL),
	[__NR_fadvise64_64] = ADAPT(FADVISE64, adapt_fadvise64_64),
	[__NR_mq_open] = NATIVE(MQ_OPEN),
	[__NR_mq_unlink] = NATIVE(MQ_UNLINK),
	[__NR_mq_timedsend] = TIME32(MQ_TIMEDSEND),
	[__NR_mq_timedreceive] = TIME32(MQ_TIMEDRECEIVE),
	[__NR_mq_notify] = NATIVE(MQ_NOTIFY),
	[__NR_mq_getsetattr] = NATIVE(MQ_GETSETATTR),
	[__NR_waitid] = NATIVE(WAITID),
	[__NR_inotify_init] = NATIVE(INOTIFY_INIT),
	[__NR_inotify_add_watch] = NATIVE(INOTIFY_ADD_WATCH),
	[__NR_inotify_rm_watch] = NATIVE(INOTIFY_RM_WATCH),
	[__NR_openat] = NATIVE(OPENAT),
	[__NR_mkdirat] = NATIVE(MKDIRAT),
	[__NR_mknodat] = NATIVE(MKNODAT),
	[__NR_fchownat] = NATIVE(FCHOWNAT),
	[__NR_fstatat64] = NATIVE(NEWFSTATAT),
	[__NR_unlinkat] = NATIVE(UNLINKAT),
	[__NR_renameat] = NATIVE(RENAMEAT),
	[__NR_linkat] = NATIVE(LINKAT),
	[__NR_symlinkat] = NATIVE(SYMLINKAT),
	[__NR_readlinkat] = NATIVE(READLINKAT),
	[__NR_fchmodat] = NATIVE(FCHMODAT),
	[__NR_faccessat] = NATIVE(FACCESSAT),
	[__NR_pselect6] = TIME32(PSELECT6),
	[__NR_ppoll] = TIME32(PPOLL),
	[__NR_unshare] = NATIVE(UNSHARE),
	[__NR_set_robust_list] = NATIVE(SET_ROBUST_LIST),
	[__NR_get_robust_list] = NATIVE(GET_ROBUST_LIST),
	[__NR_splice] = NATIVE(SPLICE),
	[__NR_tee] = NATIVE(TEE),
	[__NR_vmsplice] = NATIVE(VMSPLICE),
	[__NR_getcpu] = NATIVE(GETCPU),
	[__NR_epoll_pwait] = NATIVE(EPOLL_PWAIT),
	[__NR_utimensat] = TIME32(UTIMENSAT),
	[__NR_signalfd] = NATIVE(SIGNALFD),
	[__NR_timerfd_create] = NATIVE(TIMERFD_CREATE),
	[__NR_eventfd] = ADAPT(EVENTFD2, adapt_no_flags),
	[__NR_fallocate] = ADAPT(FALLOCATE, adapt_fallocate),
	[__NR_timerfd_settime] = TIME32(TIMERFD_SETTIME),
	[__NR_timerfd_gettime] = TIME32(TIMERFD_GETTIME),
	[__NR_signalfd4] = NATIVE(SIGNALFD4),
	[__NR_eventfd2] = NATIVE(EVENTFD2),
	[__NR_epoll_create1] = NATIVE(EPOLL_CREATE1),
	[__NR_dup3] = NATIVE(DUP3),
	[__NR_pipe2] = NATIVE(PIPE2),
	[__NR_inotify_init1] = NATIVE(INOTIFY_INIT1),
	[__NR_preadv] = ADAPT(PREADV, adapt_pread64),
	[__NR_pwritev] = ADAPT(PWRITEV, adapt_pread64),
	[__NR_rt_tgsigqueueinfo] = NATIVE(RT_TGSIGQUEUEINFO),
	[__NR_recvmmsg] = TIME32(RECVMMSG),
	[__NR_prlimit64] = NATIVE(PRLIMIT64),
	[__NR_sendmmsg] = NATIVE(SENDMMSG),
	[__NR_syncfs] = NATIVE(SYNCFS),
	[__NR_setns] = NATIVE(SETNS),
	[__NR_sched_setattr] = NATIVE(SCHED_SETATTR),
	[__NR_sched_getattr] = NATIVE(SCHED_GETATTR),
	[__NR_seccomp] = NATIVE(SECCOMP),
	[__NR_getrandom] = NATIVE(GETRANDOM),
	[__NR_memfd_create] = NATIVE(MEMFD_CREATE),
	[__NR_execveat] = NATIVE(EXECVEAT),
	[__NR_socket] = NATIVE(SOCKET),
	[__NR_socketpair] = NATIVE(SOCKETPAIR),
	[__NR_bind] = NATIVE(BIND),
	[__NR_connect] = NATIVE(CONNECT),
	[__NR_listen] = NATIVE(LISTEN),
	[__NR_accept4] = NATIVE(ACCEPT4),
	[__NR_getsockopt] = NATIVE(GETSOCKOPT),
	[__NR_setsockopt] = NATIVE(SETSOCKOPT),
	[__NR_getsockname] = NATIVE(GETSOCKNAME),
	[__NR_getpeername] = NATIVE(GETPEERNAME),
	[__NR_sendto] = NATIVE(SENDTO),
	[__NR_sendmsg] = NATIVE(SENDMSG),
	[__NR_recvfrom] = NATIVE(RECVFROM),
	[__NR_recvmsg] = NATIVE(RECVMSG),
	[__NR_shutdown] = NATIVE(SHUTDOWN),
	[__NR_mlock2] = NATIVE(MLOCK2),
	[__NR_copy_file_range] = NATIVE(COPY_FILE_RANGE),
	[__NR_preadv2] = ADAPT(PREADV2, adapt_pread64),
	[__NR_pwritev2] = ADAPT(PWRITEV2, adapt_pread64),
	[__NR_statx] = NATIVE(STATX),
	[__NR_semget] = NATIVE(SEMGET),
	[__NR_semctl] = NATIVE(SEMCTL),
	[__NR_shmget] = NATIVE(SHMGET),
	[__NR_shmctl] = NATIVE(SHMCTL),
	[__NR_shmat] = NATIVE(SHMAT),
	[__NR_shmdt] = NATIVE(SHMDT),
	[__NR_msgget] = NATIVE(MSGGET),
	[__NR_msgsnd] = NATIVE(MSGSND),
	[__NR_msgrcv] = ADAPT(MSGRCV, adapt_msgrcv),
	[__NR_msgctl] = NATIVE(MSGCTL),
	[__NR_clock_gettime64] = NATIVE(CLOCK_GETTIME),
	[__NR_clock_settime64] = NATIVE(CLOCK_SETTIME),
	[__NR_clock_getres_time64] = NATIVE(CLOCK_GETRES),
	[__NR_clock_nanosleep_time64] = NATIVE(CLOCK_NANOSLEEP),
	[__NR_timer_gettime64] = NATIVE(TIMER_GETTIME),
	[__NR_timer_settime64] = NATIVE(TIMER_SETTIME),
	[__NR_timerfd_gettime64] = NATIVE(TIMERFD_GETTIME),
	[__NR_timerfd_settime64] = NATIVE(TIMERFD_SETTIME),
	[__NR_utimensat_time64] = NATIVE(UTIMENSAT),
	[__NR_pselect6_time64] = NATIVE(PSELECT6),
	[__NR_ppoll_time64] = NATIVE(PPOLL),
	[__NR_recvmmsg_time64] = NATIVE(RECVMMSG),
	[__NR_mq_timedsend_time64] = NATIVE(MQ_TIMEDSEND),
	[__NR_mq_timedreceive_time64] = NATIVE(MQ_TIMEDRECEIVE),
	[__NR_semtimedop_time64] = NATIVE(SEMTIMEDOP),
	[__NR_rt_sigtimedwait_time64] = NATIVE(RT_SIGTIMEDWAIT),
	[__NR_futex_time64] = NATIVE(FUTEX),
	[__NR_sched_rr_get_interval_time64] = NATIVE(SCHED_RR_GET_INTERVAL),
	[__NR_pidfd_send_signal] = NATIVE(PIDFD_SEND_SIGNAL),
	[__NR_pidfd_open] = NATIVE(PIDFD_OPEN),
	[__NR_clone3] = NATIVE(CLONE3),
	[__NR_close_range] = NATIVE(CLOSE_RANGE),
	[__NR_openat2] = NATIVE(OPENAT2),
	[__NR_pidfd_getfd] = NATIVE(PIDFD_GETFD),
	[__NR_faccessat2] = NATIVE(FACCESSAT2),
	[__NR_fchmodat2] = NATIVE(FCHMODAT2),
};

static const struct compat_syscall_table ia32_syscall_table = {
	.calls = ia32_syscalls,
	.count = sizeof(ia32_syscalls) / sizeof(ia32_syscalls[0]),
};

int in_time32_syscall(void)
{
	const process_t *p = process_get_current();
	uint64_t nr;

	if (!in_compat_syscall())
		return 0;
	nr = syscall_frame_nr(&p->syscall_frame);
	return nr < ia32_syscall_table.count && ia32_syscalls[nr].time32;
}

/* The registers of the program, whole: 64-bit code gets them back. */
static void ia32_frame_capture(syscall_user_frame_t *sf, const uint64_t *stack)
{
	sf->rip = stack[FRAME_RIP];
	sf->rflags = stack[FRAME_RFLAGS];
	sf->rsp = stack[FRAME_RSP];
	sf->rbx = stack[FRAME_RBX];
	sf->rbp = stack[FRAME_RBP];
	sf->r12 = stack[FRAME_R12];
	sf->r13 = stack[FRAME_R13];
	sf->r14 = stack[FRAME_R14];
	sf->r15 = stack[FRAME_R15];
	sf->rdi = stack[FRAME_RDI];
	sf->rsi = stack[FRAME_RSI];
	sf->rdx = stack[FRAME_RDX];
	sf->r10 = stack[FRAME_R10];
	sf->r8 = stack[FRAME_R8];
	sf->r9 = stack[FRAME_R9];
	sf->rax = stack[FRAME_RAX];
	sf->orig_rax = (uint32_t)stack[FRAME_RAX];
	sf->rcx = stack[FRAME_RCX];
	sf->r11 = stack[FRAME_R11];
	sf->cs = (uint16_t)stack[FRAME_CS];
	sf->ss = (uint16_t)stack[FRAME_SS];
	sf->ia32 = 1;
}

/*
 * What the call, a signal or a tracer left there. IRETQ takes any CS, SS and
 * RIP: a bad one is the program's fault (isr_stubs_64.asm).
 */
static void ia32_frame_restore(const syscall_user_frame_t *sf, uint64_t *stack)
{
	stack[FRAME_RIP] = sf->rip;
	stack[FRAME_RFLAGS] =
		ir0_rflags_sanitize_user(sf->rflags | 2ULL | RFLAGS_IF);
	stack[FRAME_RSP] = sf->rsp;
	stack[FRAME_RBX] = sf->rbx;
	stack[FRAME_RBP] = sf->rbp;
	stack[FRAME_R12] = sf->r12;
	stack[FRAME_R13] = sf->r13;
	stack[FRAME_R14] = sf->r14;
	stack[FRAME_R15] = sf->r15;
	stack[FRAME_RDI] = sf->rdi;
	stack[FRAME_RSI] = sf->rsi;
	stack[FRAME_RDX] = sf->rdx;
	stack[FRAME_R10] = sf->r10;
	stack[FRAME_R8] = sf->r8;
	stack[FRAME_R9] = sf->r9;
	stack[FRAME_RAX] = sf->rax;
	stack[FRAME_RCX] = sf->rcx;
	stack[FRAME_R11] = sf->r11;
	stack[FRAME_CS] = sf->cs | SEGMENT_RPL_MASK;
	stack[FRAME_SS] = sf->ss | SEGMENT_RPL_MASK;
}

void compat_redirect_irq_frame(uint64_t *frame,
			       const struct arch_syscall_frame *regs)
{
	ia32_frame_restore(regs, frame);
}

int compat_seccomp_strict(uint64_t nr)
{
	return nr == __NR_read || nr == __NR_write || nr == __NR_exit ||
	       nr == __NR_sigreturn;
}

void ia32_syscall(uint64_t *stack)
{
	process_t *p = process_get_current();
	syscall_user_frame_t *sf;

	if (!p || p->mode != USER_MODE || !exception_frame_is_user(stack))
		return;
	sf = &p->syscall_frame;
	ia32_frame_capture(sf, stack);
	process_sync_task_user_ip_from_syscall_frame(p);
	enable_interrupts();
	(void)compat_syscall_dispatch(&ia32_syscall_table);
	disable_interrupts();
	sf->ia32 = 0;
	ia32_frame_restore(sf, stack);
}
