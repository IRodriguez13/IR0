/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: signals.h
 * Description: IR0 kernel source/header file
 */

// SPDX-License-Identifier: GPL-3.0-only

#ifndef _IR0_SIGNALS_H
#define _IR0_SIGNALS_H

#include <stdint.h>
#include <stddef.h>

typedef struct process process_t;

/* Standard Unix signals - essential set for error handling */
/* Hardware/CPU exceptions */
#define SIGSEGV  11   /* Segmentation violation (invalid memory access) */
#define SIGFPE    8   /* Floating point exception (divide by zero, overflow) */
#define SIGILL    4   /* Illegal instruction */
#define SIGBUS    7   /* Bus error (misaligned memory access) */
#define SIGTRAP   5   /* Trace/breakpoint trap */

/* Termination signals */
#define SIGKILL   9   /* Kill process (cannot be caught or ignored) */
#define SIGTERM  15   /* Termination signal (can be caught) */
#define SIGINT    2   /* Interrupt from keyboard (Ctrl+C) */
#define SIGHUP    1   /* Hangup on controlling terminal */
#define SIGQUIT   3   /* Quit from keyboard (Ctrl+\\) */

/* Process control */
#define SIGCHLD  17   /* Child process terminated or stopped */
#define SIGSTOP  19   /* Stop process (cannot be caught) */
#define SIGCONT  18   /* Continue if stopped */
#define SIGTSTP  20   /* Stop typed at terminal */
#define SIGTTIN  21   /* Terminal input for background process */
#define SIGTTOU  22   /* Terminal output for background process */

/* Other */
#define SIGABRT   6   /* Abort signal (from abort()) */
#define SIGALRM  14   /* Timer signal (from alarm()) */
#define SIGUSR1  10   /* User-defined signal 1 */
#define SIGUSR2  12   /* User-defined signal 2 */
#define SIGPIPE  13   /* Write on a pipe with no readers (Linux signal(7)) */
#define SIGURG   23   /* Urgent data on a socket (default: ignore) */
#define SIGXCPU  24   /* CPU time limit (RLIMIT_CPU) exceeded */
#define SIGXFSZ  25   /* File size limit (RLIMIT_FSIZE) exceeded */
#define SIGVTALRM 26  /* ITIMER_VIRTUAL expiry */
#define SIGPROF  27   /* ITIMER_PROF expiry */
#define SIGWINCH 28   /* Window size change (TTY) */
#define SIGIO    29   /* I/O readiness notification (F_SETOWN/O_ASYNC) */
#define SIGSYS   31   /* Bad system call (seccomp, signal(7) Core) */

/*
 * Linux sigset layout: signal N is bit N-1, so signals 1..64 fill one
 * uint64_t. The pending, blocked and ignored sets use it unchanged at the
 * ABI boundary.
 */
#define SIGNAL_MASK(sig) (1ULL << ((sig) - 1))

/* Never blocked, caught or ignored (Linux sigdelsetmask(SIGKILL|SIGSTOP)). */
#define SIGNAL_UNBLOCKABLE (SIGNAL_MASK(SIGKILL) | SIGNAL_MASK(SIGSTOP))

/* Linux _NSIG: valid signals are 1.._NSIG inclusive (valid_signal()). */
#define _NSIG 64

/* Real-time signals. Standard signals stay 1..31. */
#define SIGRTMIN 32
#define SIGRTMAX _NSIG

_Static_assert(SIGRTMIN == 32, "SIGRTMIN");

/* sigset_t — Linux uapi layout (128 bytes on x86-64). */
#define _IR0_SIGSET_WORDS 16

typedef struct
{
	unsigned long __val[_IR0_SIGSET_WORDS];
} sigset_t;

/* rt_sigprocmask how argument */
#define SIG_BLOCK     0  /* Add signals to mask */
#define SIG_UNBLOCK   1  /* Remove signals from mask */
#define SIG_SETMASK   2  /* Replace mask */

/* Special signal handler values */
#define SIG_DFL ((void (*)(int))0)  /* Default handler */
#define SIG_IGN ((void (*)(int))1)  /* Ignore signal */
#define SIG_ERR ((void (*)(int))-1) /* Error return */

#define SA_NOCLDSTOP  0x00000001U
#define SA_SIGINFO    4
#define SA_ONSTACK    0x08000000U
#define SA_NODEFER    0x40000000U
#define SA_RESTORER   0x04000000U
#define SA_RESTART    0x10000000U
#define SA_RESETHAND  0x80000000U
#define SA_NOCLDWAIT  0x00000002U
#define SA_EXPOSE_TAGBITS 0x00000800U

/* The flags that rt_sigaction(2) keeps and shows (Linux UAPI_SA_FLAGS). */
#define UAPI_SA_FLAGS                                                         \
	(SA_NOCLDSTOP | SA_NOCLDWAIT | SA_SIGINFO | SA_ONSTACK | SA_RESTART | \
	 SA_NODEFER | SA_RESETHAND | SA_EXPOSE_TAGBITS | SA_RESTORER)
/*
 * Never shown: the 32-bit ABI set the handler, and that is the code it is and
 * the frame it gets, whatever it interrupts (Linux SA_IA32_ABI).
 */
#define SA_COMPAT_ABI 0x02000000U

/* sigaltstack(2) ss_flags. SS_ONSTACK is only reported, never installed. */
#define SS_ONSTACK    1
#define SS_DISABLE    2

/*
 * Linux stack_t (LP64): ss_sp, ss_flags, then ss_size at offset 16.
 * Either pointer argument of sigaltstack(2) may be NULL.
 */
struct sigaltstack {
	void *ss_sp;
	int ss_flags;
	size_t ss_size;
};

_Static_assert(sizeof(struct sigaltstack) == 24, "stack_t size");
_Static_assert(offsetof(struct sigaltstack, ss_flags) == 8, "ss_flags");
_Static_assert(offsetof(struct sigaltstack, ss_size) == 16, "ss_size");

/* Linux uapi si_code for SIGSEGV (subset). */
#define SEGV_MAPERR   1
#define SEGV_ACCERR   2
#define SEGV_CPERR    10	/* control protection (CET) */

/* Linux uapi si_code for the other synchronous faults (subset). */
#define ILL_ILLOPC    1
#define ILL_ILLOPN    2
#define FPE_INTDIV    1
#define FPE_FLTDIV    3
#define FPE_FLTOVF    4
#define FPE_FLTUND    5
#define FPE_FLTRES    6
#define FPE_FLTINV    7
#define FPE_FLTUNK    14
#define BUS_ADRALN    1
#define BUS_ADRERR    2
#define TRAP_BRKPT    1
#define TRAP_TRACE    2
#define TRAP_HWBKPT   4
/* Linux uapi si_code of SIGSYS: a seccomp filter gave SECCOMP_RET_TRAP. */
#define SYS_SECCOMP   1
/* Linux uapi si_code of SIGCHLD (asm-generic/siginfo.h). */
#define CLD_EXITED    1
#define CLD_KILLED    2
#define CLD_DUMPED    3
#define CLD_STOPPED   5
#define CLD_CONTINUED 6

/* Linux uapi si_code of the senders (<= 0 come from userspace). */
#define SI_USER       0
#define SI_KERNEL     0x80
#define SI_QUEUE      (-1)
#define SI_TIMER      (-2)
#define SI_MESGQ      (-3)
#define SI_SIGIO      (-5)
#define SI_TKILL      (-6)

/*
 * siginfo_t — Linux layout: 128 bytes, the union starts at offset 16
 * (__ARCH_SI_PREAMBLE_SIZE on 64-bit): _kill for kill/tkill, _rt for
 * sigqueue, _timer for POSIX timers, _sigfault for the synchronous faults.
 */
typedef struct
{
	int si_signo;
	int si_errno;
	int si_code;
	union
	{
		char _pad[128 - 4 * (int)sizeof(int)];
		struct
		{
			int32_t si_pid;
			uint32_t si_uid;
		} _kill;
		struct
		{
			int32_t si_pid;
			uint32_t si_uid;
			uint64_t si_value;
		} _rt;
		struct
		{
			int32_t si_tid; /* the timer id */
			int32_t si_overrun;
			uint64_t si_value;
			int32_t si_sys_private;
		} _timer;
		struct
		{
			void *si_addr;
		} _sigfault;
		struct
		{
			int32_t si_pid;
			uint32_t si_uid;
			int32_t si_status;
			int64_t si_utime;
			int64_t si_stime;
		} _sigchld;
		struct
		{
			int64_t si_band;
			int32_t si_fd;
		} _sigpoll;
		struct
		{
			void *si_call_addr; /* after the instruction */
			int32_t si_syscall;
			uint32_t si_arch; /* AUDIT_ARCH_* */
		} _sigsys;
	} _sifields;
} siginfo_t;

_Static_assert(sizeof(siginfo_t) == 128, "siginfo_t must match Linux");
_Static_assert(offsetof(siginfo_t, _sifields) == 16, "siginfo_t preamble");

struct sigpending_user;

/*
 * One queued signal instance (Linux struct sigqueue); @user is the account
 * it is charged to for RLIMIT_SIGPENDING (Linux ucounts).
 */
struct sigqueue
{
	struct sigqueue *next;
	struct sigpending_user *user;
	siginfo_t info;
};

/**
 * struct sigaction — Linux rt_sigaction layout (kernel struct sigaction size).
 */
struct sigaction {
    void (*sa_handler)(int);
    unsigned long sa_flags;
    void (*sa_restorer)(void);
    sigset_t sa_mask;
};

/*
 * ISA-specific sigcontext (Linux uapi: x86-64 and aarch64).
 * Portable code: arch_task_load/store_sigcontext / arch_signal_* only.
 */
#include <asm/sigcontext.h>

/**
 * struct sigframe - Signal frame on userspace stack
 * Complete context saved when signal handler is invoked; rt_sigreturn reads
 * it back from the handler's SP.
 *
 * Layout on stack (low→high): [return slot][sigframe…]. The return slot is
 * SIGFRAME_RETURN_SLOT bytes: the 8-byte restorer on x86-64, empty on arm64
 * (x30 holds it). sizeof must be 0 mod 16 so that after aligning SP the
 * handler entry SP is 8 mod 16 on x86-64 (SysV psABI: as after a call, so
 * aligned SSE stores in the handler do not #GP) and 16-byte aligned on
 * arm64 (AAPCS64).
 */
struct sigframe {
    void (*handler)(int);     /* Signal handler function */
    int signum;               /* Signal number */
    int __pad0;
#ifdef IR0_SIGFRAME_CTX_IS_MCONTEXT
    /*
     * Pre-delivery signal_mask (Linux ucontext uc_sigmask role, compact).
     * rt_sigreturn restores this; also used if userspace abandons the frame.
     */
    uint64_t oldmask;
    siginfo_t info;           /* SA_SIGINFO second argument */
    /*
     * Linux ucontext_t header. ctx is the mcontext and follows this array
     * with no gap, so the handler's ucontext and rt_sigreturn share one
     * copy. A second sigcontext does not fit a SIGSTKSZ stack once a
     * handler nests another signal.
     */
    unsigned char ucontext[IR0_UCONTEXT_MCONTEXT_OFF]
	    __attribute__((aligned(16)));
    struct sigcontext ctx;
#else
    struct sigcontext ctx;    /* Saved CPU context */
    /*
     * Pre-delivery signal_mask (Linux ucontext uc_sigmask role, compact).
     * rt_sigreturn restores this; also used if userspace abandons the frame.
     */
    uint64_t oldmask;
    siginfo_t info;           /* SA_SIGINFO second argument */
    /*
     * SA_SIGINFO third argument: Linux ucontext_t. rt_sigreturn resumes
     * from its mcontext, so the handler can edit the restored registers.
     * The stored size is rounded up so the whole frame stays 16-aligned.
     * The ISA sigcontext above stays too: its layout is not the mcontext.
     */
    unsigned char ucontext[(IR0_UCONTEXT_BYTES + 15u) & ~15u];
#endif
};

_Static_assert((sizeof(struct sigframe) % 16) == 0,
	       "sigframe size must be 16-byte multiple for handler RSP ABI");

/*
 * Linux AT_MINSIGSTKSZ: the stack one signal delivery takes (the frame,
 * its return slot, the frame's 16-byte alignment).
 */
unsigned long signal_min_stack(void);
#ifdef IR0_SIGFRAME_CTX_IS_MCONTEXT
_Static_assert(offsetof(struct sigframe, ctx) ==
		       offsetof(struct sigframe, ucontext) +
			       IR0_UCONTEXT_MCONTEXT_OFF,
	       "sigframe ctx must be the ucontext mcontext");
_Static_assert(IR0_UCONTEXT_MCONTEXT_OFF + sizeof(struct sigcontext) ==
		       IR0_UCONTEXT_BYTES,
	       "ucontext must be the header plus one mcontext");
#endif

/**
 * send_signal - Send a kernel-raised signal (SI_KERNEL) to a process
 * @pid: Target process ID
 * @signal: Signal number to send
 *
 * Returns: 0 on success, -1 on error
 */
int send_signal(int pid, int signal);

/**
 * send_sig_info - Queue @sig with @info (Linux send_sig_info() and
 * group_send_sig_info()).
 * @group: 0 sends to the thread @t (tkill, tgkill); 1 sends to @t's
 *         process, and any of its threads that does not block @sig
 *         takes it (kill, sigqueue).
 *
 * Ignored signals are dropped, a standard signal already pending is not
 * queued again, real-time signals queue one entry per send. Wakes the
 * receiving thread. Returns 0, or -EAGAIN when a real-time signal from
 * sigqueue cannot be queued.
 */
int send_sig_info(int sig, const siginfo_t *info, process_t *t, int group);
/* The same with the registry lock held; @info NULL is the kernel's (SI_KERNEL). */
int send_signal_locked(int sig, const siginfo_t *info, process_t *t, int group);

/*
 * Signal state of a new task: nothing pending; with CLONE_THREAD it joins
 * @parent's thread group, otherwise (or with no @parent) it starts one.
 * signals_task_release() undoes it when the task exits, registry lock held:
 * it returns the group's signal_struct once its last task let go, for
 * signal_struct_free() after the lock is dropped.
 */
int signals_task_init(process_t *p, const process_t *parent,
		      unsigned long clone_flags);
struct signal_struct *signals_task_release(process_t *p);
void signal_struct_free(struct signal_struct *sig);

/* Every signal pending for @p, blocked or not (Linux sigpending set). */
uint64_t signal_pending_set(const process_t *p);

/* Drop the signals in @mask from @p's pending set with their siginfo. */
void signal_flush(process_t *p, uint64_t mask);

/**
 * send_signal_pgrp - Deliver @signal to every live process with pgid == @pgid.
 * Returns count of processes signaled (≥0).
 */
int send_signal_pgrp(int32_t pgid, int signal);

/**
 * signal_exit_current - Terminate the current task by @sig (default action).
 *
 * The single exit path for a fatal signal: wait(2) reports
 * WIFSIGNALED(@sig). Callers decide that no handler applies; this never
 * returns.
 */
void signal_exit_current(int sig) __attribute__((noreturn));

/*
 * make_task_dead - End the current task by @sig without a core dump (Linux
 * make_task_dead() after a kernel-mode fault): wait(2) still reports
 * WIFSIGNALED(@sig). signal_exit_current() is this plus the Core action.
 */
void make_task_dead(int sig) __attribute__((noreturn));

/*
 * signal_group_kill - @sig ends @p's whole group (Linux complete_signal()):
 * SIGKILL becomes pending on every thread and each one exits by itself on
 * its way back to user mode. Registry lock held.
 */
void signal_group_kill(process_t *p, int sig);

/* Every thread of @p's group but @p gets SIGKILL. Registry lock held. */
void signal_zap_other_threads(process_t *p);
/* The current task dies here if SIGKILL is pending; its group's end counts. */
void exit_if_killed(void);
/* SIGKILL pending on @t alone, awake to notice it. */
void signal_kill_thread(process_t *t);
void ptrace_signal_wake_up(process_t *t);
/* exit_group(2): the current task's group ends with @code (Linux). */
void do_group_exit(int code) __attribute__((noreturn));

struct ir0_fault;

/**
 * signal_deliver_fault - Report a synchronous fault of the current task and
 * hand @sig to its user handler.
 * @irq_frame: ISA exception frame to redirect into the handler, or NULL to
 *             queue @sig for delivery on the next return to userspace.
 *
 * Logs USER_FAULT_FRAME first. Returns 1 when a handler will run, 0 when
 * the default action applies (the caller then calls signal_exit_current()).
 */
int signal_deliver_fault(int sig, const struct ir0_fault *fault,
			 void *irq_frame);

/*
 * Linux force_sig_info_to_task(): @sig becomes pending for current @p, and
 * its default action does when it is blocked or ignored.
 */
void force_sig_info(process_t *p, int sig, const siginfo_t *info);

/**
 * force_sig_fault - Synchronous fault: run the handler or apply the default
 * action. Returns only when a handler will run (Linux force_sig_fault()).
 */
void force_sig_fault(int sig, const struct ir0_fault *fault, void *irq_frame);

/**
 * do_signal - Signal work on the way out of a syscall (Linux
 * arch_do_signal_or_restart()).
 * @p: the current task; its syscall frame holds the syscall's result
 * @interrupted: NULL at a syscall exit. rt_sigreturn passes the context it
 *               restored: that is the state a handler frame saves, and no
 *               syscall result is settled or restarted.
 *
 * Applies default actions, then either sets the frame up to enter the next
 * caught signal's handler, or restarts an interrupted syscall. A result of
 * -ERESTARTSYS / -ERESTARTNOHAND / -ERESTARTNOINTR is settled here: the
 * call restarts or fails with EINTR, never reaching userspace as such.
 */
void do_signal(process_t *p, const struct sigcontext *interrupted);

/*
 * signal_pending - @p has a signal that must end an interruptible sleep
 * (Linux signal_pending()). Blocking syscalls test it after setting
 * PROCESS_BLOCKED and return -ERESTARTSYS (or -EINTR) when it is set.
 */
int signal_pending(process_t *p);

/*
 * fatal_signal_pending - @p is being killed: SIGKILL is pending (Linux
 * fatal_signal_pending()). Ends a killable sleep.
 */
int fatal_signal_pending(process_t *p);

/*
 * signal_dequeue_set - Take the next pending signal of @p that is in @set
 * (Linux dequeue_signal() with a mask): fault signals first, then the
 * lowest number. Fills @info and returns the signal, or 0 when none.
 */
int signal_dequeue_set(process_t *p, uint64_t set, siginfo_t *info);

/**
 * set_current_blocked - Install @mask as the current task's blocked set
 * (Linux set_current_blocked()). SIGKILL and SIGSTOP are dropped from it:
 * every path that takes a mask from userspace goes through here.
 */
void set_current_blocked(uint64_t mask);

/*
 * Linux do_sigaction() for the caller's group: the action of @sig into @old,
 * then @act; either may be NULL. -EFAULT for a handler outside userspace.
 */
struct k_sigaction;
int do_sigaction(int sig, const struct k_sigaction *act,
		 struct k_sigaction *old);

/* Is the process of @t being killed? Registry lock held. */
int signal_group_dying(const process_t *t);

/*
 * @p ends and may have been the thread woken for a signal of the group: wake
 * the others that can take it (Linux retarget_shared_pending()). Registry
 * lock held.
 */
void signal_retarget_shared(process_t *p);

/* Make the signals @delayed pending for the new process @child. */
void signal_inherit_delayed(process_t *child, uint64_t delayed);

/*
 * @sig went to a process group, @leader's process in it: a child that one of
 * its threads is forking takes it as well. Registry lock held.
 */
void signal_delay_for_forks(const process_t *leader, int sig);

/*
 * @t stopped, or ended, while its group stops: the parent hears of the stop
 * when no thread is left to wait for. Registry lock held.
 */
void signal_group_stop_check(process_t *t);
/*
 * The children of @parent leave nothing to wait for: it ignores SIGCHLD, or has
 * SA_NOCLDWAIT (sigaction(2)). Registry lock held.
 */
int sigchld_autoreaps(const process_t *parent);

/* A siginfo_t in user memory, of the ABI of the system call. 0 or -EFAULT. */
int copy_siginfo_to_user(siginfo_t *to, const siginfo_t *from);
int copy_siginfo_from_user(siginfo_t *to, const siginfo_t *from);
/*
 * Linux do_sigaltstack() for the caller, that runs on its syscall frame's
 * stack: what it has into @old, then @ss instead. Either may be NULL.
 */
int do_sigaltstack(const struct sigaltstack *ss, struct sigaltstack *old);
/*
 * Linux force_sigsegv(): the caller gets SIGSEGV on its way to user mode, as
 * no frame of @sig's handler could be set up or read back (@sig 0: whose is
 * not known). Without a handler that can take it, or when it was SIGSEGV's
 * own frame, that ends the process.
 */
void force_sigsegv(int sig);
/* Mark @sig, without a siginfo, pending for the thread @t; wakes nobody. */
void signal_raise(process_t *t, int sig);
/**
 * signal_ignore - Ignore a signal for current process
 * @signal: Signal number to ignore
 *
 * Returns: 0 on success, -1 on error
 */

/*
 * Returns 1 if @sig has a deliverable userspace handler (not DFL/IGN/blocked).
 */
int signals_has_user_handler(process_t *p, int sig);

/** execve: drop pending signals and handlers; keep signal_mask. */
/*
 * Linux flush_signal_handlers(): every caught signal of @p's handler table
 * goes back to SIG_DFL, an ignored one stays ignored; flags and masks clear.
 */
void flush_signal_handlers(process_t *p);
void signals_reset_on_exec(process_t *p);

/*
 * Deliver @sig synchronously from a user #PF IRQ @frame (isr_common_stub layout).
 * @fault_addr is the ISA-decoded faulting virtual address (stored in siginfo
 * for SA_SIGINFO). @si_code is the Linux si_code (SEGV_MAPERR / SEGV_ACCERR)
 * or 0 when the signal is not a page fault.
 * Returns 1 if redirected to handler; 0 if caller should terminate/default.
 */
int signals_deliver_from_irq_frame(process_t *p, int sig, uint64_t *frame,
				   uint64_t fault_addr, int si_code);

/* Linux valid_signal() plus the "no signal 0" rule of every caller. */
static inline int valid_signal(int sig)
{
	return sig >= 1 && sig <= _NSIG;
}

/*
 * The kernel set is the first word of a Linux sigset_t, in the same
 * layout (signal N in bit N-1); the other words are always zero.
 */
static inline uint64_t ir0_sigset_word(const sigset_t *set)
{
	if (!set)
		return 0;
	return (uint64_t)set->__val[0];
}

static inline void ir0_sigset_set_word(sigset_t *set, uint64_t mask)
{
	size_t i;

	if (!set)
		return;

	for (i = 0; i < _IR0_SIGSET_WORDS; i++)
		set->__val[i] = 0;
	set->__val[0] = (unsigned long)mask;
}

#endif /* _IR0_SIGNALS_H */
