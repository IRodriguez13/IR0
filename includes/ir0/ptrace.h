/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * ptrace(2): a tracer process stops, inspects and resumes its tracees
 * (Linux kernel/ptrace.c). A traced task has a struct ptrace_state; the
 * stops it enters are reported to the tracer's wait as stopped children.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <ir0/signals.h>

typedef struct process process_t;

/* What a traced task is told to do when it leaves a stop. */
enum ptrace_resume
{
	PTRACE_RESUME_CONT,	/* run until the next signal */
	PTRACE_RESUME_SYSCALL,	/* also stop at each syscall entry and exit */
	PTRACE_RESUME_STEP,	/* one instruction, or one system call */
};

/* Where a traced task stopped (PTRACE_GET_SYSCALL_INFO tells them apart). */
enum ptrace_stop_kind
{
	PTRACE_STOP_SIGNAL,
	PTRACE_STOP_SYSCALL_ENTRY,
	PTRACE_STOP_SYSCALL_EXIT,
	PTRACE_STOP_SECCOMP,
	PTRACE_STOP_EVENT,
};

struct ptrace_state
{
	pid_t tracer;		/* tgid of the tracing process */
	/*
	 * Whoever set up the tracing had CAP_SYS_PTRACE then (Linux
	 * ptracer_cred): the tracer, or the task itself with PTRACE_TRACEME.
	 */
	bool tracer_capable;
	int seized;		/* PTRACE_SEIZE: no SIGSTOP on attach */
	unsigned long options;	/* PTRACE_O_* */
	enum ptrace_resume resume;
	int in_syscall;		/* between the entry and the exit stop */
	int stopped;		/* in a ptrace stop now */
	enum ptrace_stop_kind stop_kind;
	int exit_code;		/* signal | event << 8 the stop reports */
	int reported;		/* a wait has collected the stop */
	int resume_sig;		/* signal the tracer passed on resume */
	unsigned long message;	/* PTRACE_GETEVENTMSG */
	siginfo_t siginfo;	/* signal of a signal-delivery stop */
	int has_siginfo;
	int clone_event;	/* PTRACE_EVENT_* that created it, to report */
	int new_task;		/* the stop before its first user instruction */
	int trap_stop;		/* PTRACE_INTERRUPT: a PTRACE_EVENT_STOP is due */
	int listening;		/* PTRACE_LISTEN: stopped, until a change */
};

int64_t sys_ptrace(long request, pid_t pid, uint64_t addr, uint64_t data);

/* The caller's ids and capabilities that ptrace_may_access() looks at. */
#define PTRACE_MODE_FSCREDS 0x08	/* the effective ones: a file of /proc */
#define PTRACE_MODE_REALCREDS 0x10	/* real ids, permitted set: a syscall */

/*
 * Linux ptrace_may_access(): the caller may trace @t or look into it, with
 * the credentials @mode (PTRACE_MODE_*CREDS) names. It is a thread of the
 * same process; or all the ids of @t are the caller's and so are its
 * capabilities; or the caller has CAP_SYS_PTRACE. A target that is not
 * dumpable is refused unless the caller has CAP_SYS_PTRACE
 * (task_still_dumpable()).
 */
bool ptrace_may_access(const process_t *t, unsigned int mode);

/* Linux ptracer_capable(): @t has no tracer, or one with CAP_SYS_PTRACE. */
bool ptracer_capable(const process_t *t);

/*
 * Signal-delivery stop: @sig, dequeued with @info, is shown to the tracer
 * of @p first. Returns the signal to deliver instead (0 to drop it); the
 * caller queues one that differs from @sig.
 */
int ptrace_signal(process_t *p, int sig, siginfo_t *info);

/*
 * Syscall stops of PTRACE_SYSCALL. The entry stop returns nonzero when the
 * tracer turned the call into one that must not run (number -1).
 */
int ptrace_report_syscall_entry(process_t *p);
void ptrace_report_syscall_exit(process_t *p);
/*
 * PTRACE_EVENT_SECCOMP: a filter of @p asks its tracer about the call, with
 * @data. -ENOSYS without a tracer that wants to know; if not, whether the call
 * must not run: 1, or 0 for the call that is in the frame now.
 */
int ptrace_report_seccomp(process_t *p, uint32_t data);
/* The tracer of @p has PTRACE_O_SUSPEND_SECCOMP: its filters do not run. */
bool ptrace_suspends_seccomp(const process_t *p);

/*
 * A handler of @p is entered next: the step it was in, if any, ends here, and
 * the handler's frame does not have it. 1 when ptrace_report_handler() has to
 * stop @p at the handler, once it is set up.
 */
int ptrace_handler_ends_step(process_t *p);
void ptrace_report_handler(process_t *p);

/* A successful execve of a traced task. */
void ptrace_report_exec(process_t *p);

/*
 * fork, vfork and clone (Linux ptrace_init_task()): when the tracer of
 * @parent follows this kind of child, or CLONE_PTRACE asks for it, @child
 * is traced by it too. 0 or -ENOMEM.
 */
int ptrace_init_task(process_t *child, process_t *parent,
		     unsigned long clone_flags);
/* A traced new task stops before its first user instruction. */
void ptrace_report_new_task(process_t *p);
/*
 * The PTRACE_EVENT_FORK, VFORK or CLONE stop of @p for its new @child (its
 * number as @p sees it), once; the child runs from here on.
 */
void ptrace_report_clone(process_t *p, pid_t child);
/* PTRACE_EVENT_VFORK_DONE: the vfork @child released the memory. */
void ptrace_report_vfork_done(process_t *p, pid_t child);
void ptrace_report_exit(process_t *p, int status);
void ptrace_jobctl_trap(process_t *p);
int ptrace_group_stop(process_t *p, int sig);

/* /proc: the tgid tracing @p (0: none), and whether @p is in a ptrace stop. */
pid_t ptrace_tracer(const process_t *p);
int ptrace_in_stop(const process_t *p);

/*
 * The group of @dying is gone: its tracees are let go (killed under
 * PTRACE_O_EXITKILL), and those that ended reported to their parents. Returns
 * @released with the tasks to put. Registry lock held.
 */
process_t *exit_ptrace(process_t *dying, process_t *released);
/* Let tracee @t go, stopped or not, with signal @sig. Registry lock held. */
void ptrace_unlink(process_t *t, int sig);
/* @p, that nobody finds any more, was traced or not. */
void ptrace_free(process_t *p);

/*
 * The requests of one ISA (x86 PTRACE_GETREGS, ...) for stopped @t;
 * -EIO for one it does not have.
 */
int64_t ptrace_isa_request(process_t *t, long request, uint64_t addr,
			   uint64_t data);

/*
 * PTRACE_SINGLESTEP: @t, that does not run, stops with SIGTRAP after its next
 * instruction, or -EIO on an ISA without it; and no more (Linux functions of
 * the same names).
 */
int user_enable_single_step(process_t *t);
void user_disable_single_step(process_t *t);

/*
 * All the registers @type (NT_*) of stopped @t to @ubuf, or from it if @set,
 * in the layout of the caller's ABI (PTRACE_GETREGS and the like).
 */
int64_t ptrace_getset_regs(process_t *t, uint32_t type, int set, void *ubuf);

/* @child is traced by the process @tracer_tgid. */
int ptrace_traced_by(const process_t *child, pid_t tracer_tgid);
/* @child is traced, and not by the process @tgid. */
int ptrace_traced_by_other(const process_t *child, pid_t tgid);

/* A ptrace stop of @child not yet collected by a wait, and its status. */
int ptrace_stop_reportable(const process_t *child);
int ptrace_stop_status(const process_t *child);
/* The wait collected it (not with WNOWAIT). Registry lock held. */
void ptrace_stop_collected(process_t *child);
