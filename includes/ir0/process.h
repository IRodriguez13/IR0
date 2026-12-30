/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: process.h
 * Description: process_t and process API, included as <ir0/process.h>.
 *              Still a large aggregate (sched, signals, wait, creds, timers,
 *              stacks); mm/files are already extracted. New code should use
 *              accessors rather than growing the struct further.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <ir0/cleanup.h>
#include <ir0/cred.h>
#include <ir0/task.h>
#include <ir0/syscall_frame.h>
#include <ir0/signals.h>
#include <ir0/mempolicy.h>
#include <ir0/types.h>
#include <ir0/timer.h>
#include <ir0/mm.h>
#include <ir0/page.h>
#include <ir0/files_struct.h>
#include <ir0/errno.h>

struct scm_rights;
#include <ir0/mm_struct.h>
#include <ir0/percpu.h>
#include <ir0/refcount.h>
#include <ir0/restart_block.h>
#include <ir0/seccomp.h>
#include <ir0/spinlock.h>
#include <ir0/vma.h>
#include <ir0/wait.h>

/* waitpid / wait4 options (Linux UAPI) and status inspection */
#include <linux/wait.h>
#include <asm/current.h>

#define WEXITSTATUS(s) (((s) >> 8) & 0xFF)
#define WIFEXITED(s) (((s) & 0x7F) == 0)

#ifndef IR0_NGROUPS_MAX
#define IR0_NGROUPS_MAX 32
#endif

struct robust_list_head;
struct file;
struct fs_struct;
struct sem_undo_list;
struct ptrace_state;

/*
 * One handler table (Linux sighand_struct). refcount is the number of tasks
 * that use it. clone(CLONE_SIGHAND) shares it; execve copies it when the
 * count is greater than 1; the last exit frees it.
 */
/* One signal's action (Linux struct k_sigaction); all zero is SIG_DFL. */
struct k_sigaction
{
	void (*handler)(int);
	void (*restorer)(void);
	uint64_t mask;
	uint32_t flags;
};

struct sighand_struct
{
	refcount_t refcount;
	struct k_sigaction action[_NSIG + 1]; /* registry lock */
	wait_queue_head_t signalfd_wqh;	/* pollers of a signalfd */
};

/* ITIMER_VIRTUAL or ITIMER_PROF: CPU time left and the reload, in ns. */
struct cpu_itimer
{
	uint64_t value;
	uint64_t interval;
};

/*
 * What a thread group shares (Linux signal_struct subset). clone
 * (CLONE_THREAD) shares it; the last task frees it. shared_pending holds
 * the signals sent to the process (kill, sigqueue) until one of its
 * threads takes them.
 */
struct signal_struct
{
	int refcount;
	uint64_t shared_pending;
	struct sigqueue *shared_queue;
	/*
	 * The group is exiting (Linux SIGNAL_GROUP_EXIT): its first fatal
	 * signal, or the exit_group(2) code when @group_exit_sig is 0. Every
	 * thread has SIGKILL pending and reports this, not its own end.
	 */
	int group_exit;
	int group_exit_sig;
	int group_exit_code;
	/*
	 * The thread that waits for the others to end, in execve(2) (Linux
	 * group_exec_task) or before a core dump. For the first they end
	 * alone: no group exit follows from it.
	 */
	struct process *group_exec_task;
	/* The core dump the threads that end leave their registers to. */
	struct core_state *core_state;
	/*
	 * The interval timers of the process (Linux real_timer and it[]):
	 * ITIMER_REAL on CLOCK_MONOTONIC, signalling @itimer_tgid, and
	 * ITIMER_VIRTUAL and ITIMER_PROF, charged with the CPU time of every
	 * thread (kernel/time/time_sys.c). Kept across execve(2), not given
	 * to a fork(2) child.
	 */
	pid_t itimer_tgid;
	struct timer_list real_timer;
	uint64_t it_real_interval_ns;
	struct cpu_itimer it[2];
	uint64_t cputime_ns;	/* of every thread, for RLIMIT_CPU */
	/* timer_create(2) timers (kernel/time/posix_timers.c) and the next id. */
	struct k_itimer *posix_timers;
	int posix_timer_next_id;
};

/* What a task used, as getrusage(2) tells it. */
struct task_usage
{
	uint64_t utime; /* ticks */
	uint64_t stime;
	uint64_t nvcsw; /* switches away while blocked */
	uint64_t nivcsw; /* and while still runnable */
	uint64_t min_flt; /* page faults that did not wait for a disk */
	uint64_t maj_flt; /* and that did */
	/* Linux task_io_accounting: bytes and calls of read and write. */
	uint64_t rchar;
	uint64_t wchar;
	uint64_t syscr;
	uint64_t syscw;
};

/* process_t.syscall_work: @ptrace is set; there is a seccomp mode. */
#define SYSCALL_WORK_PTRACE 0x1U
#define SYSCALL_WORK_SECCOMP 0x2U

/* Process execution mode */
typedef enum
{
	KERNEL_MODE = 0,  /* Running in kernel (dbgshell, embedded init) */
	USER_MODE = 1     /* Running in userspace (real processes) */
} process_mode_t;

/*
 * Sched mirror on process_t during migration — must stay in sync with
 * task.state via process_set_sched_state(). Lifecycle (alive/zombie/dead)
 * lives in process_lifecycle_t; do not use PROCESS_ZOMBIE as a sched state
 * writer path (use process_mark_zombie()).
 */
typedef enum
{
	PROCESS_READY = 0,
	PROCESS_RUNNING,
	PROCESS_BLOCKED,
	PROCESS_ZOMBIE
} process_state_t;

typedef enum
{
	PROCESS_LIFECYCLE_ALIVE = 0,
	PROCESS_LIFECYCLE_ZOMBIE,
	PROCESS_LIFECYCLE_DEAD
} process_lifecycle_t;

/*
 * ISA-owned thread TLS state. The compatibility alias preserves the assembly
 * layout while portable code uses process_tls_* exclusively.
 */
typedef struct arch_thread_state
{
	uint64_t tls_base;
} arch_thread_state_t;

/* Linux INIT_TASK timer_slack_ns: 50 us. */
#define PROCESS_TIMER_SLACK_NS 50000ULL
/* process_t::task_dead: how a task that never runs again is released. */
#define TASK_DEAD_EXITED 1	/* by its last switch-out, on its CPU */
#define TASK_DEAD_OFF_CPU 2	/* by the reaper, from the off-CPU list */

typedef struct process
{
	/*
	 * Aggregate still owns lifecycle, signals, wait, syscall-resume, creds,
	 * timers, and stacks. mm and files are the extracted domains so far.
	 */
	task_t task;
	/*
	 * TLS / arch thread state. Prefer process_tls_get/set and
	 * p->arch_thread.tls_base — not open-coded fs_base outside asm_offsets.
	 */
	union
	{
		uint64_t fs_base;
		arch_thread_state_t arch_thread;
	};
	/*
	 * The thread group of the parent: a child belongs to the process, and
	 * any thread of it waits for the child. A thread has its leader's.
	 */
	pid_t ppid;
	/* The thread that forked this task: its end sends pdeathsig. */
	pid_t parent_tid;
	/*
	 * Address space: process->mm owns page_directory (SoT) plus
	 * mmap/heap/stack. process_mm_root()/process_pgd() read that root.
	 * task_mm_root() is the hardware snapshot used at switch; bind
	 * keeps it aligned (ISA register lives only in arch_task).
	 */
	struct mm_struct *mm;
	struct files_struct *files;
	/* The files in flight left to close, while this task closes some. */
	struct scm_rights **scm_dying;
	process_state_t state; /* sched mirror — use process_set_sched_state() */
	process_lifecycle_t lifecycle; /* ALIVE / ZOMBIE / DEAD */
	process_mode_t mode;  /* Execution mode (kernel vs user) */
	int exit_code;
	int exit_signal; /* >0 if killed by signal (wait WIFSIGNALED / WTERMSIG) */
	/* A core file was started for exit_signal: WCOREDUMP (Linux 0x80). */
	uint8_t core_dumped;
	struct process *next;
	/*
	 * Linux task_struct::usage. Creation sets 2: the registry reference,
	 * which the reap drops, and the scheduler reference, which
	 * finish_task_switch() drops after the last switch-out. A lookup that
	 * keeps the pointer takes one more (find_get_task_by_vpid()).
	 */
	refcount_t usage;
	/*
	 * Linux TASK_DEAD: the task never runs again. TASK_DEAD_EXITED: it
	 * ended itself, and the finish_task_switch() of its last switch-out,
	 * on its CPU, frees its stacks and drops the scheduler reference.
	 * TASK_DEAD_OFF_CPU: it was ended while not running; it waits on the
	 * off-CPU list (@dead_next) for the reaper to release it once it is
	 * off every CPU and runqueue.
	 */
	uint8_t task_dead;
	struct process *dead_next;

	/*
	 * User and permissions. The ids are those of the initial user namespace;
	 * the capabilities are over @user_ns, referenced (Linux cred->user_ns).
	 */
	struct user_namespace *user_ns;
	uint32_t uid;
	uint32_t gid;
	uint32_t euid;
	uint32_t egid;
	uint32_t umask;
	gid_t groups[IR0_NGROUPS_MAX];
	uint8_t ngroups;
	struct ir0_task_cred cred_view; /* ir0_current_cred(): the task only */
	/*
	 * POSIX saved set-user-ID / set-group-ID: written from the effective IDs
	 * on setuid-on-exec, so a privileged program can drop and regain its
	 * effective ID (setuid(2) / setresuid(2) semantics).
	 */
	uint32_t suid;
	uint32_t sgid;
	/* prctl(PR_SET_NO_NEW_PRIVS): execve must not raise privileges. */
	uint8_t no_new_privs;
	/* prctl(PR_SET_DUMPABLE): 1 dumpable, 0 not. Fork copies it. */
	uint8_t dumpable;
	/*
	 * Linux struct cred capability sets (bit n = capability n) and
	 * securebits (SECBIT_*, PR_SET_KEEPCAPS is SECBIT_KEEP_CAPS). Fork
	 * copies them; execve and the setuid family transform them
	 * (kernel/process/capability.c).
	 */
	uint64_t cap_inheritable;
	uint64_t cap_permitted;
	uint64_t cap_effective;
	uint64_t cap_bset;
	uint64_t cap_ambient;
	uint32_t securebits;
	/*
	 * prctl(PR_SET_CHILD_SUBREAPER): orphaned descendants are reparented
	 * here instead of to init. Fork starts the child at 0.
	 */
	uint8_t is_child_subreaper;
	/*
	 * prctl(PR_SET_PDEATHSIG). 0 means none. The child starts at 0
	 * (fork zeroes the task); exec keeps the value.
	 */
	int pdeathsig;
	/*
	 * prctl(PR_SET_TIMERSLACK) and /proc/<pid>/timerslack_ns (Linux
	 * task_struct timer_slack_ns): the slack in ns, and the value 0
	 * restores. Fork gives the child the parent's slack as both.
	 */
	uint64_t timer_slack_ns;
	uint64_t default_timer_slack_ns;
	/* sched_setaffinity(2) CPU mask (bit n = CPU n); fork copies it. */
	uint64_t cpu_affinity;
	/*
	 * Set by a successful execve (Linux !PF_FORKNOEXEC); fork starts it at
	 * 0. A parent's setpgid(2) on a child that exec'd is EACCES.
	 */
	uint8_t did_exec;
	/* AT_SECURE of the running image; recomputed on every execve. */
	uint8_t at_secure;
	pid_t tgid;
	pid_t sid;  /* session id (Linux setsid) */
	pid_t pgid; /* process group id */
	/* CLOCK_MONOTONIC ns at creation (Linux start_boottime); /proc/[pid]/stat starttime. */
	uint64_t start_boottime;
	/* Scheduler tick accounting (USER_HZ jiffies) for /proc/stat and pid stat. */
	uint64_t utime;
	uint64_t stime;
	struct robust_list_head *robust_list;
	/* The same of set_robust_list(2) by the 32-bit ABI; 0: none. */
	uint32_t compat_robust_list;
	
	/* Root and current directory (Linux fs_struct), shared under CLONE_FS. */
	struct fs_struct *fs;
	/*
	 * The namespaces it is in (Linux nsproxy), under task_lock(); NULL
	 * once it exited. Only the task itself changes it.
	 */
	struct nsproxy *nsproxy;
	/*
	 * Its PID namespace (Linux task_active_pid_ns(); NULL: the initial
	 * one), referenced, and its numbers in the namespaces of levels 1 ..
	 * pid_ns->level (pid_nrs[level - 1]); task.pid is the initial one.
	 */
	struct pid_namespace *pid_ns;
	pid_t *pid_nrs;
	/* Pollers of a pidfd on it, woken when it exits and when it is reaped. */
	wait_queue_head_t wait_pidfd;
	/* SEM_UNDO adjustments; shared by CLONE_SYSVSEM (Linux sysvsem). */
	struct sem_undo_list *sysvsem;
	/* ptrace(2): set while a tracer holds this task. */
	struct ptrace_state *ptrace;
	/*
	 * What a system call of this task has to do before it runs, or 0 (Linux
	 * syscall_work): SYSCALL_WORK_*. Written with the registry lock held,
	 * by other tasks too; the task reads it without.
	 */
	uint32_t syscall_work;
	struct seccomp seccomp;
	/* set_mempolicy(2); clone(2) copies it, execve(2) keeps it. */
	struct mempolicy_spec mempolicy;
	
	/* Process command name (for ps) */
	char comm[16]; /* Process command name (max 15 chars + null) */
	/*
	 * Absolute path of the running image, as resolved by execve. Linux
	 * exposes it as the /proc/<pid>/exe symlink (proc(5)), which a program
	 * may execve(2) to run itself again; comm[] cannot serve because it is
	 * only the basename.
	 */
	char *exe_path; /* heap, sized to the name; NULL before the first exec */
	/*
	 * Which mm, files, exe_path and saved blobs the task has (Linux
	 * alloc_lock). The task itself reads them without it.
	 */
	ir0_spinlock_t alloc_lock;
	/*
	 * NUL-separated environment blob copied at exec (Linux /proc/pid/environ).
	 * Not walked from user stack at read time.
	 */
	char *saved_environ;
	size_t saved_environ_len;
	/* User VA of envp[] built on the stack at last exec (rdx at entry). */
	uint64_t exec_envp_user;
	/* NUL-separated argv blob for /proc/<pid>/cmdline (set at exec). */
	char *saved_cmdline;
	size_t saved_cmdline_len;

	/* Resource limits (Linux rlimit indices 0..15). */
#define IR0_RLIM_NLIMITS 16
#define IR0_RLIMIT_CPU 0
#define IR0_RLIMIT_FSIZE 1
#define IR0_RLIMIT_CORE 4
#define IR0_RLIMIT_RSS 5
#define IR0_RLIMIT_NOFILE 7
#define IR0_RLIMIT_SIGPENDING 11
#define IR0_RLIMIT_NICE 13
#define IR0_RLIMIT_RTPRIO 14
#define IR0_RLIMIT_RTTIME 15
/* Default RLIMIT_SIGPENDING, soft and hard (Linux: max_threads / 2). */
#define IR0_SIGPENDING_DEFAULT 1024
	struct
	{
		uint64_t rlim_cur;
		uint64_t rlim_max;
	} rlimits[IR0_RLIM_NLIMITS];

	/*
	 * Linux oom_score_adj (-1000..1000): per-process bias for the OOM victim
	 * policy. IR0_OOM_SCORE_ADJ_MIN makes the task ineligible; 0 is neutral.
	 * Inherited across fork and preserved across execve.
	 */
	int16_t oom_score_adj;
	/*
	 * Below this a write of oom_score_adj needs CAP_SYS_RESOURCE; such a
	 * privileged write sets it (Linux signal->oom_score_adj_min).
	 */
	int16_t oom_score_adj_min;
	/*
	 * Its cgroup v2 group (Linux task->cgroups), and whether the group counts
	 * it: from its publication in the registry until it leaves.
	 */
	uint16_t cgroup;
	uint8_t cgroup_counted;
	/*
	 * clone3(CLONE_INTO_CGROUP): group the next child is born in, plus
	 * one; 0 inherits this task's group. Set only for the duration of
	 * that syscall (cgroup_clone_into_begin/end).
	 */
	uint16_t cgroup_into;
	
	/* Wait-queue entries this task has queued (<ir0/wait.h>). */
	struct wait_queue_entry *wait_entries;
	/* The memalloc noio/nofs scopes it is in (<ir0/gfp.h>). */
	unsigned int memalloc_flags;

	/* Wakes the task at the deadline of a timed wait (clock_wait.h). */
	struct timer_list sleep_timer;

	/* Signal management. Pending and masks stay on the task. */
	/* Sent to this thread (tkill, faults); signal N is bit N-1. */
	uint64_t signal_pending;
	/*
	 * Linux sighand: handler, sa_flags, sa_mask and restorer. Shared when
	 * clone(CLONE_SIGHAND) is set; otherwise the child has its own copy.
	 */
	struct sighand_struct *sighand;
	uint64_t signal_mask;  /* Mask of signals to block */
	/*
	 * Linux TIF_RESTORE_SIGMASK: rt_sigsuspend runs with a temporary mask
	 * and parks the caller's mask here. The handler frame saves it, or the
	 * syscall exit puts it back when no handler runs.
	 */
	uint64_t saved_sigmask;
	uint8_t restore_sigmask;
	struct restart_block restart_block; /* of restart_syscall(2) */
	/*
	 * Linux real_blocked: the caller's mask while rt_sigtimedwait waits
	 * with the awaited signals unblocked. A signal in it is neither
	 * dropped as ignored nor killed at send time: the waiter takes it.
	 */
	uint64_t real_blocked;
	int *set_tid_ptr;      /* set_tid_address(2) userspace pointer */
	/*
	 * The user registers of the current syscall (Linux pt_regs): captured
	 * at entry, written back at exit, edited in between for a restart or
	 * a signal handler.
	 */
	arch_syscall_frame_t syscall_frame;
	/* Inside a syscall: its frame above names the call (/proc/[pid]/syscall). */
	int in_syscall;
	/*
	 * wait4 blocked-syscall contract (D1.17): while blocked in wait4,
	 * wait_target_pid holds the pid argument:
	 *   >0  specific child; -1 any child; 0 same process group;
	 *   < -1 process group whose id is -pid.
	 * Wake/reap paths must honour this — never complete wait4(pid>0) for
	 * another child.
	 */
	uint8_t wait_blocked;
	pid_t wait_target_pid;
	int wait_options;

	/*
	 * Job control (Linux JOBCTL_STOP_*), under the registry lock. A stop
	 * signal marks every thread of the group stop_pending; each holds
	 * itself (stopped) on its way to user mode until SIGCONT. The leader
	 * keeps what is the group's: group_stop is the signal while threads
	 * are still to stop, stop_sig and continued what the parent has not
	 * waited for yet.
	 */
	uint8_t jobctl_stop_pending;
	uint8_t jobctl_stopped;
	uint8_t jobctl_continued;
	int jobctl_group_stop;
	int jobctl_stop_sig;

	/*
	 * Child blocked off runqueue until parent completes fork syscall return
	 * (process_fork_wake_pending at syscall exit; IRQs remain disabled until
	 * the ISA completes its userspace return). Holds a task reference that
	 * the wake drops.
	 */
	struct process *fork_pending_child;
	/*
	 * A fork under way, under the registry lock: the pid its child will
	 * have, taken though no task shows it yet, and the signals sent to a
	 * process group meanwhile, which the child takes too (Linux
	 * struct multiprocess_signals).
	 */
	pid_t fork_pid;
	uint64_t fork_delayed;

	/*
	 * Per-process kernel stack (IR0_PROC_KSTACK_SIZE). Mapped supervisor-only
	 * at IR0_KSTACK_VA_BASE+slot (not kmalloc identity). kstack_top feeds
	 * this CPU's kernel_stack_top and TSS.rsp0.
	 */
	void *kstack_base;
	uint64_t kstack_top;
	/*
	 * Priority-band scheduler (CONFIG_SCHEDULER "prio"): 0 = lowest,
	 * IR0_SCHED_PRIO_MAX = highest. RR and CFS-alias backends ignore this.
	 */
	int sched_prio;

	/*
	 * setpriority(2)/getpriority(2) nice value (-20..19). Kept alongside
	 * sched_prio because the band is a lossy 8-step projection of it and
	 * getpriority must return what the caller set.
	 */
	int8_t sched_nice;
	/*
	 * sched_setscheduler(2): the policy, its priority (1 to 99 for
	 * SCHED_FIFO and SCHED_RR, 0 for the others), whether children start
	 * without them, the ticks an SCHED_RR task used of its turn, and those
	 * a real-time one ran since it last slept, for RLIMIT_RTTIME.
	 */
	uint8_t sched_policy;
	uint8_t rt_priority;
	uint8_t sched_reset_on_fork;
	uint32_t rt_slice;
	uint32_t rt_timeout;

	/* personality(2) persona (Linux uapi/linux/personality.h). */
	uint32_t personality;

	/*
	 * sigaltstack(2). sas_ss_size 0 means disabled (Linux sas_ss_size).
	 * Per task: fork copies it, exec clears it, CLONE_VM starts with none.
	 */
	uint64_t sas_ss_sp;
	uint64_t sas_ss_size;
	int sas_ss_flags;

	/*
	 * siginfo of each instance in signal_pending, oldest first (Linux
	 * struct sigpending list). A pending bit with no entry was raised by
	 * the kernel without info.
	 */
	struct sigqueue *sigqueue;
	struct signal_struct *signal;

	struct task_usage used;
	/*
	 * In the leader of the group, under the registry lock: of the threads
	 * that ended, and of the children waited for with theirs (Linux
	 * signal->utime, signal->cutime).
	 */
	struct task_usage ended_usage;
	struct task_usage children_usage;
} process_t;

/* 1 when @sp lies inside the task's alternate signal stack. */
static inline int process_on_altstack(const process_t *p, uint64_t sp)
{
	uint64_t base;
	uint64_t size;

	if (!p || p->sas_ss_size == 0)
		return 0;
	base = p->sas_ss_sp;
	size = p->sas_ss_size;
	if (sp < base)
		return 0;
	return (sp - base) < size;
}

/* Boot-time reset of the current-process slot and the process registry. */
void process_init(void);

/* Scheduler/boot ownership transition; keeps the per-CPU task slot coherent. */
void process_set_current(process_t *process);
void process_registry_reset(void);
void process_registry_insert(process_t *process);

#ifndef IR0_SCHED_PRIO_BANDS
#define IR0_SCHED_PRIO_BANDS 8
#endif
#ifndef IR0_SCHED_PRIO_DEFAULT
#define IR0_SCHED_PRIO_DEFAULT 4
#endif
#ifndef IR0_SCHED_PRIO_MAX
#define IR0_SCHED_PRIO_MAX (IR0_SCHED_PRIO_BANDS - 1)
#endif

/* What each ISA's assembly takes for granted of the layout. */
PROCESS_CONTEXT_ASSERT_LAYOUT(process_t);

static inline int process_nofile_limit(const process_t *p)
{
	uint64_t cur;

	if (!p)
		return 0;
	cur = p->rlimits[IR0_RLIMIT_NOFILE].rlim_cur;
	/* What a descriptor can be, whatever the limit says. */
	if (cur > INT32_MAX)
		return INT32_MAX;
	return (int)cur;
}

static inline process_t *task_to_process(task_t *task)
{
	return (process_t *)((char *)task - offsetof(process_t, task));
}

static inline const process_t *task_to_process_const(const task_t *task)
{
	return (const process_t *)((const char *)task - offsetof(process_t, task));
}

static inline uint64_t process_mm_root(const process_t *p)
{
	if (!p)
		return 0;
	if (p->mm && p->mm->page_directory)
		return (uint64_t)virt_to_phys(p->mm->page_directory);
	return task_mm_root(&p->task);
}

static inline uint64_t *process_pgd(const process_t *p)
{
	return (p && p->mm) ? p->mm->page_directory : NULL;
}

static inline void process_set_pgd(process_t *p, uint64_t *pgd)
{
	if (!p || !p->mm)
		return;
	p->mm->page_directory = pgd;
	if (!pgd)
		p->mm->owns_tables = 0;
	task_set_mm_root(&p->task, (uint64_t)virt_to_phys(pgd));
}

static inline struct mmap_region *process_mmap_list(const process_t *p)
{
	return (p && p->mm) ? p->mm->mmap_list : NULL;
}

static inline uint64_t process_heap_start(const process_t *p)
{
	return (p && p->mm) ? p->mm->heap_start : 0;
}

static inline uint64_t process_heap_end(const process_t *p)
{
	return (p && p->mm) ? p->mm->heap_end : 0;
}

static inline void process_set_heap_start(process_t *p, uint64_t v)
{
	if (p && p->mm)
		p->mm->heap_start = v;
}

static inline void process_set_heap_end(process_t *p, uint64_t v)
{
	if (p && p->mm)
		p->mm->heap_end = v;
}

static inline uint64_t process_stack_start(const process_t *p)
{
	return (p && p->mm) ? p->mm->stack_start : 0;
}

static inline uint64_t process_stack_size(const process_t *p)
{
	return (p && p->mm) ? p->mm->stack_size : 0;
}

static inline void process_set_stack_layout(process_t *p, uint64_t start,
					   uint64_t size)
{
	if (!p || !p->mm)
		return;
	p->mm->stack_start = start;
	p->mm->stack_size = size;
}

static inline void process_set_mm_root(process_t *p, uint64_t root)
{
	if (!p)
		return;
	task_set_mm_root(&p->task, root);
	if (p->mm)
		p->mm->page_directory = root ? phys_to_virt((uintptr_t)root) : NULL;
}

static inline pid_t process_pid(const process_t *p)
{
	return p ? p->task.pid : 0;
}

static inline uint64_t process_tls_get(const process_t *p)
{
	return p ? p->arch_thread.tls_base : 0;
}

static inline void process_tls_set(process_t *p, uint64_t tls)
{
	if (p)
		p->arch_thread.tls_base = tls;
}

/* Opaque syscall-frame accessors — ISA decode lives in <asm/syscall_frame.h>. */
static inline uint64_t process_syscall_ip(const process_t *p)
{
	return p ? syscall_frame_ip(&p->syscall_frame) : 0;
}

static inline uint64_t process_syscall_sp(const process_t *p)
{
	return p ? syscall_frame_sp(&p->syscall_frame) : 0;
}

static inline uint64_t process_syscall_flags(const process_t *p)
{
	return p ? syscall_frame_flags(&p->syscall_frame) : 0;
}

static inline void process_syscall_set_ip(process_t *p, uint64_t ip)
{
	if (p)
		syscall_frame_set_ip(&p->syscall_frame, ip);
}

static inline void process_syscall_set_sp(process_t *p, uint64_t sp)
{
	if (p)
		syscall_frame_set_sp(&p->syscall_frame, sp);
}

static inline void process_syscall_set_flags(process_t *p, uint64_t flags)
{
	if (p)
		syscall_frame_set_flags(&p->syscall_frame, flags);
}

static inline uint64_t process_syscall_arg(const process_t *p, unsigned n)
{
	return p ? syscall_frame_arg(&p->syscall_frame, n) : 0;
}

static inline void process_syscall_set_arg(process_t *p, unsigned n, uint64_t v)
{
	if (p)
		syscall_frame_set_arg(&p->syscall_frame, n, v);
}

void process_capture_syscall_frame_at_entry(uint64_t *frame_base, uint64_t ip);
void process_apply_syscall_frame_to_task(task_t *task, const syscall_user_frame_t *sf,
                                         uint64_t ret);
/* Soft syscall-frame→task mirror while the task state is a user one. */
void process_sync_task_user_ip_from_syscall_frame(process_t *p);

void process_restore_user_task_segments(process_t *p);

__attribute__((noreturn)) void process_exit(int code);
void process_pre_zombie_teardown(process_t *dying);

/*
 * process_exit_notify - Settle a task that just became a zombie (Linux
 * exit_notify()): a non-leader thread is released at once (autoreap),
 * any other task notifies its parent.
 */
void process_exit_notify(process_t *dying);

/*
 * Linux tasklist_lock: process_list and the links between its tasks. Taken
 * with interrupts masked, because handlers walk the list too (a signal from
 * the terminal or a timer, the load average).
 */
uint64_t process_registry_lock(void);
void process_registry_unlock(uint64_t irq_flags);
/* Change a limit of the process of @p, with the registry lock held. */
void process_set_rlimit(process_t *p, unsigned int resource, uint64_t cur,
			uint64_t max);

/*
 * Task lifetime (Linux get_task_struct() / put_task_struct()). The last
 * put frees the process_t, on whichever CPU drops it.
 */
static inline void get_task_struct(process_t *p)
{
	refcount_inc(&p->usage);
}

void put_task_struct(process_t *p);

/* Name @p: at most 15 bytes of @name (Linux set_task_comm()). */
void set_task_comm(process_t *p, const char *name);

/* A zeroed process_t with one reference (Linux alloc_task_struct_node()). */
process_t *alloc_task_struct(void);

static inline unsigned long task_lock(process_t *p)
{
	return ir0_spin_lock_irqsave(&p->alloc_lock);
}

static inline void task_unlock(process_t *p, unsigned long flags)
{
	ir0_spin_unlock_irqrestore(&p->alloc_lock, flags);
}

/* The address space or the file table of @p, referenced, or NULL. */
mm_struct_t *get_task_mm(process_t *p);
files_struct_t *get_files_struct(process_t *p);

/*
 * Sleep once while other threads of @self's group have not ended, or if
 * @released while any but the leader is on the task list, as one that its
 * tracer has to collect; returns whether there were any.
 * signal->group_exec_task is @self, whom their ends wake. The registry lock,
 * with its @flags, is held but for the sleep.
 */
int process_wait_for_threads(process_t *self, int released, uint64_t *flags);

/*
 * Linux find_get_task_by_vpid(): the task the caller calls @pid (a number
 * of its pid namespace), referenced, or NULL.
 */
process_t *find_get_task_by_vpid(pid_t pid);
/* The same by the initial number the kernel keeps (task.pid, ppid, tgid). */
process_t *find_get_task_by_pid(pid_t pid);
/* The live or dead task with the lowest pid above @pid, referenced, or NULL. */
process_t *find_get_next_task(pid_t pid);
/* __free(put_task): drop the reference when the scope ends. */
DEFINE_FREE(put_task, process_t *, if (_T) put_task_struct(_T))

/*
 * put_task_dead - Release @p after its last switch-out (Linux
 * finish_task_switch() on a TASK_DEAD prev: put_task_stack() and
 * put_task_struct_rcu_user()): free its stacks and drop the scheduler
 * reference. Only finish_task_switch() calls it, on the stack of the task
 * that switched in, with @p off the CPU.
 */
void put_task_dead(process_t *p);
void process_resources_release_on_exit(process_t *dying);

/* What a wait learns of the child it reports, besides its status word. */
struct wait_child
{
	struct task_usage usage; /* of it and the children it waited for */
	uint32_t uid; /* its real uid (Linux task_uid()) */
};

/* wait4(2). *@child, if not NULL, describes the child that is reported. */
int process_wait(pid_t pid, int *status, int options, struct wait_child *child);

struct rusage;
void task_usage_add(struct task_usage *sum, const struct task_usage *more);
/*
 * A read (@write 0) or write call of the current task that returned @ret,
 * which it returns (Linux add_rchar() and inc_syscr() in vfs_read()).
 */
int64_t task_io_account(int64_t ret, int write);
void task_usage_to_rusage(const struct task_usage *usage, struct rusage *ru);

/*
 * What the whole group of @p used, threads that ended included, and its
 * reaped children; either can be NULL. Registry lock held.
 */
void process_group_usage(const process_t *p, struct task_usage *self,
			 struct task_usage *children);
/* @dying, not a leader, leaves its usage to its group. Registry lock held. */
void process_thread_usage_keep(const process_t *dying);

/*
 * Single writers for sched vs lifecycle (§4A). Prefer these over raw
 * p->state / p->task.state assignments so the two views cannot diverge.
 */
/*
 * Trace hook for sleep/wake transitions (KTM_EVENT_BLOCK / KTM_EVENT_WAKE).
 * Out of line so this header stays free of KTM includes, and called only for
 * the two transitions that can carry a lost wakeup — RUNNING/READY churn on
 * every tick would overrun the 256-entry ring before anyone reads it.
 */
void process_sched_state_trace(const process_t *p, process_state_t prev,
			       process_state_t next, void *caller);

static inline void process_set_sched_state(process_t *p, process_state_t st)
{
	process_state_t prev;

	if (!p || st == PROCESS_ZOMBIE)
		return;

	prev = p->state;
	if (st == PROCESS_BLOCKED ||
	    (prev == PROCESS_BLOCKED && st == PROCESS_READY))
		process_sched_state_trace(p, prev, st,
					  __builtin_return_address(0));

	p->state = st;
	switch (st)
	{
	case PROCESS_READY:
		p->task.state = TASK_SCHED_RUNNABLE;
		break;
	case PROCESS_RUNNING:
		p->task.state = TASK_SCHED_RUNNING;
		break;
	case PROCESS_BLOCKED:
		p->task.state = TASK_SCHED_SLEEPING;
		break;
	default:
		break;
	}
}

static inline void process_mark_zombie(process_t *p)
{
	if (!p)
		return;
	p->lifecycle = PROCESS_LIFECYCLE_ZOMBIE;
	p->state = PROCESS_ZOMBIE;
	p->task.state = TASK_SCHED_TERMINATED;
}

static inline void process_mark_dead(process_t *p)
{
	if (!p)
		return;
	p->lifecycle = PROCESS_LIFECYCLE_DEAD;
	p->state = PROCESS_ZOMBIE;
	p->task.state = TASK_SCHED_TERMINATED;
}

static inline int process_is_zombie(const process_t *p)
{
	return p && (p->lifecycle == PROCESS_LIFECYCLE_ZOMBIE ||
		     p->state == PROCESS_ZOMBIE);
}

static inline int process_is_alive(const process_t *p)
{
	return p && p->lifecycle == PROCESS_LIFECYCLE_ALIVE &&
	       p->state != PROCESS_ZOMBIE;
}

/*
 * True when @parent sleeps in a wait4 that @child satisfies. Registry lock
 * held, as for process_wait_wake_blocked_parent(), process_group_dead() and
 * process_lifecycle_exit_reportable().
 */
int process_wait_child_matches_blocked_target(const process_t *parent,
					      const process_t *child);
void process_wait_wake_blocked_parent(process_t *parent, process_t *child);
/*
 * Tell the parent of @leader that its group stopped or went on (@why is
 * CLD_STOPPED or CLD_CONTINUED; Linux do_notify_parent_cldstop()).
 * Registry lock held.
 */
void do_notify_parent_cldstop(process_t *leader, int why);

/* Linux wait status word for a zombie (exit << 8 or WTERMSIG). */
int process_child_wait_status_word(const process_t *child);
void process_lifecycle_publish_exit(process_t *process, int code);
int process_lifecycle_wait_status(const process_t *child);
/*
 * 1 when wait(2) may report @child's exit: it is a zombie and, as a thread
 * group leader, no thread of its group is left, nor one that ended and that
 * its tracer has to collect (Linux delay_group_leader()).
 */
int process_lifecycle_exit_reportable(const process_t *child);
/* 1 when every thread of @p's group is a zombie or gone. */
int process_group_dead(const process_t *p);
int process_lifecycle_child_matches(const process_t *parent,
				    const process_t *child, pid_t wait_pid);
int process_lifecycle_prepare_reap(const process_t *process);
/*
 * Fatal default action for kill(2): SIGKILL always; SIGTERM/SIGHUP when not
 * caught or ignored. Returns 1 if @target is now a zombie (or self-exited).
 */

/*
 * The task's /proc/<pid>/exe name becomes a copy of @path (NULL: none).
 * 0 or -ENOMEM (the old name stays).
 */
int process_set_exe_path(process_t *p, const char *path);
void process_saved_environ_clear(process_t *p);
int process_saved_environ_set(process_t *p, char *const envp[]);
int process_saved_environ_clone(process_t *dst, const process_t *src);
void process_saved_cmdline_clear(process_t *p);
int process_saved_cmdline_set(process_t *p, char *const argv[]);
int process_saved_cmdline_clone(process_t *dst, const process_t *src);
/* Copies for another task to read, to kfree(); NULL when @p has none. */
char *process_saved_environ_dup(process_t *p, size_t *len);
char *process_saved_cmdline_dup(process_t *p, size_t *len);
char *process_exe_path_dup(process_t *p);
/* Take over @name, a kmalloc block or NULL, as the running image's path. */
void process_exe_path_replace(process_t *p, char *name);

int process_wait_blocked(const process_t *p);
void process_wait_blocked_set(process_t *p);
void process_wait_blocked_clear(process_t *p);
pid_t process_wait_target_pid(const process_t *p);
void process_wait_target_pid_set(process_t *p, pid_t pid);
int process_wait_options(const process_t *p);
void process_wait_options_set(process_t *p, int options);
void process_wait_state_arm(process_t *p, pid_t pid, int options);
void process_wait_state_clear(process_t *p);

/*
 * Reap a zombie child when resuming a blocked wait4 syscall.
 * Must run after the child has finished process_exit(), before returning to user.
 */

/* spawn() — explicit-mode process creation (kernel vs user). */
pid_t spawn(void (*entry)(void), const char *name, process_mode_t mode);

/*
 * spawn() without the start (Linux kthread_create()): the caller finishes the
 * task and then calls wake_up_new_task(). NULL without memory.
 */
process_t *create_task(void (*entry)(void), const char *name,
		       process_mode_t mode);

/* Convenience wrapper for explicit mode specification */
pid_t spawn_kernel(void (*entry)(void), const char *name);

/*
 * Linux fork_idle(cpu) + init_idle(): the idle task of @cpu, a kernel
 * thread on the kernel address-space root in the lowest band, never
 * queued. An AP starts on its kernel stack. NULL when it cannot be created.
 */
process_t *fork_idle(unsigned int cpu);

/* POSIX fork/clone: kernel/process/fork.c (not spawn internally). */
pid_t fork(void);
/* clone_flags is the Linux clone(2) word. CLONE_SIGHAND shares handlers. */
pid_t fork_with_stack(void *child_stack, unsigned long clone_flags);
/*
 * clone_flags is honored for CLONE_SIGHAND. vfork(2) passes 0. A
 * @pidfile from pidfd_prepare() (CLONE_PIDFD) names the child before it
 * runs; NULL for none.
 */
pid_t vfork_process(void *child_stack, unsigned long clone_flags,
		    struct file *pidfile);
int process_vfork_link(process_t *parent, process_t *child);
int process_vfork_parent_blocked(const process_t *parent);
void process_vfork_complete(process_t *child);
/* Linux exit_mm: switch off the user root, then drop the mm. */
void process_mm_release_on_exit(process_t *dying);
pid_t clone_thread(unsigned long flags, void *stack, int *parent_tid,
		   int *child_tid, unsigned long tls);

/*
 * Enqueue fork_pending_child after parent syscall retval is committed.
 * Called from syscall_dispatch on fork/clone/vfork exit only.
 */
void process_fork_wake_pending(process_t *parent);
void process_fork_abort_pending_on_exit(process_t *parent);
void process_syscall_restore_exit_regs(uint64_t *exit_frame);

pid_t process_get_pid(void);
pid_t process_get_ppid(void);

/* The only reader of current; process_set_current() is the only writer. */
static inline process_t *process_get_current(void)
{
	struct task *task = get_current();

	return task ? task_to_process(task) : NULL;
}

void process_save_user_exception_frame(void *frame);
/* Arm @p's ITIMER_REAL @value ns from now (0 disarms), then every @interval ns. */
void process_itimer_cpu_tick(process_t *p, int user_tick, uint64_t ticks);
/*
 * Linux <linux/threads.h>: pids are below pid_max (/proc/sys/kernel/pid_max,
 * PID_MAX_DEFAULT at boot, RESERVED_PIDS + 1 .. PID_MAX_LIMIT on 64-bit).
 */
#define PID_MAX_DEFAULT 0x8000
#define PID_MAX_LIMIT (4 * 1024 * 1024)
#define RESERVED_PIDS 300
extern int pid_max;
/* Linux alloc_pid(): the next free pid below pid_max, or -EAGAIN. */
pid_t process_get_next_pid(void);
pid_t process_last_assigned_pid(void);
/* Tasks created since boot, threads included (/proc/stat processes). */
unsigned long process_total_forks(void);
void process_prepare_pid1_for_init(void);
process_t *process_find_by_pid(pid_t pid);  /* Find process by PID */
/*
 * Linux find_task_by_vpid(): the task the caller calls @pid. Registry lock
 * held, as long as the task is used.
 */
process_t *find_task_by_vpid(pid_t pid);
/* The same by the initial number (Linux find_task_by_pid_ns(@pid, &init_pid_ns)). */
process_t *find_task_by_pid(pid_t pid);

address_space_root_t process_mm_create_root(void);
void process_init_fd_table(process_t *process);

/* Process lifecycle management */
void process_reap_zombie_child(process_t *child);
void process_destroy(process_t *p);

/*
 * Per-process kernel stack lifecycle (IR0_PROC_KSTACK_SIZE). alloc returns
 * 0 on success or a negative errno; free is idempotent (NULL-safe).
 */
int process_kernel_stack_alloc(process_t *p);
void process_kernel_stack_free(process_t *p);
int process_remove_from_list(process_t *target);

/*
 * Count present 4 KiB-equivalent user leaf pages under @p's page tables.
 * Used for /proc/[pid]/stat rss (Linux reports pages, not bytes). Read-only
 * walk; 2 MiB huge leaves count as 512 pages each.
 */

/* Page-table walk; the caller has a reference to @mm and its mmap_lock. */
uint64_t mm_count_resident_user_pages(const mm_struct_t *mm);

/* What a program holds, in 4 KiB pages (Linux get_mm_rss(), MM_SWAPENTS). */
struct mm_page_count
{
	uint64_t resident;
	uint64_t swapped;
	uint64_t tables;	/* its page tables, the root included */
};

/* Walk the tables of @mm, whose mmap_lock is held at least for reading. */
void mm_count_user_pages(const mm_struct_t *mm, struct mm_page_count *out);

/* Resident user pages in [start, start + len); same lifetime rule. */
uint64_t mm_count_resident_range(const mm_struct_t *mm, uint64_t start,
				 uint64_t len);

bool process_user_va_range_overlaps(process_t *proc, uintptr_t addr, size_t length);
/* The mmap(2) region of @proc that contains @addr, or NULL (Linux find_vma). */
struct mmap_region *find_vma(process_t *proc, uintptr_t addr);
/* Nonzero when @addr lies in a MAP_SHARED region of @proc. */
int vma_is_shared(process_t *proc, uintptr_t addr);
/*
 * Nonzero when fork(2) copies the page at @addr of @proc into the child:
 * not for a MADV_DONTFORK or MADV_WIPEONFORK region (Linux dup_mmap()).
 */
int vma_fork_copies_pages(process_t *proc, uintptr_t addr);

extern process_t *process_list;
