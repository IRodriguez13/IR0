/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * File: procfs_process.c
 * Description: /proc process, pid, fd-link, environ, status and comm entries.
 */

#include "procfs_internal.h"
#include "vfs_internal.h"
#include <ir0/capability.h>
#include <ir0/cgroup.h>
#include <ir0/signals.h>
#include <ir0/tty.h>
#include <ir0/file.h>
#include <ir0/fs_struct.h>
#include <ir0/inode.h>
#include <ir0/path_user.h>
#include <ir0/vma.h>
#include <ir0/ptrace.h>
#include <ir0/user_namespace.h>

/* Where the name starts in a line of maps (Linux seq_pad()). */
#define PROC_MAPS_NAME_COLUMN 73


/*
 * Snapshot scalar /proc fields and pin the address space while a read path
 * walks page tables. The snapshot holds references of its own:
 * a concurrent reap could free process_t and mm while stat/cmdline still run.
 */
typedef struct proc_fs_snap
{
	char comm[16];
	pid_t pid;
	pid_t tgid;
	pid_t ppid;
	pid_t pgid;
	pid_t sid;
	pid_t session;		/* sid by the kernel's number, for the tty */
	int sched_prio;
	int nice;
	int sched_policy;
	int rt_priority;
	int kernel_thread;
	uint64_t rsslim;
	int threads;
	/* Of the whole group; the plain ones are of the one task. */
	struct task_usage group_usage;
	struct task_usage children_usage;
	struct task_usage usage;
	uint64_t cpus_allowed;
	int no_new_privs;
	int seccomp_mode;
	int seccomp_filters;
	pid_t tracer;		/* TracerPid */
	/* CapInh, CapPrm, CapEff, CapBnd, CapAmb. */
	uint64_t caps[5];
	int fd_size;
	uint32_t umask;
	uint64_t sig_pending;
	uint64_t sig_blocked;
	uint64_t sig_ignored;
	uint64_t sig_caught;
	uint64_t start_boottime;
	unsigned int cpu;
	int state;
	int stopped;
	uid_t uid;
	gid_t gid;
	uint32_t euid;
	uint32_t egid;
	uint32_t suid;
	uint32_t sgid;
	gid_t groups[IR0_NGROUPS_MAX];
	uint8_t ngroups;
	int oom_score_adj;
	char *cmdline_copy;
	size_t cmdline_len;
	uint64_t heap_start;
	/* Zeros but for the code, 1, when the reader may not look (Linux). */
	struct mm_layout layout;
	uint64_t start_brk;
	uint64_t heap_end;
	uint64_t stack_start;
	uint64_t stack_size;
	struct mmap_region *mmap_list;
	mm_struct_t *mm;
	/* /proc/[pid]/syscall: the call a blocked task is in, if any. */
	int in_syscall;
	uint64_t sc_nr;
	uint64_t sc_args[6];
	uint64_t sc_sp;
	uint64_t sc_ip;
} proc_fs_snap_t;

process_t *proc_get_task(pid_t pid)
{
	process_t *p = process_get_current();

	if (pid != -1)
		return find_get_task_by_pid(pid);
	if (p)
		get_task_struct(p);
	return p;
}

/* 1: stopped by a signal; 2: held by its tracer. Registry lock held. */
static int proc_stop_kind(const process_t *p)
{
	if (ptrace_in_stop(p))
		return 2;
	return p->jobctl_stopped ? 1 : 0;
}

static int proc_fs_snap_acquire(pid_t pid, proc_fs_snap_t *snap)
{
	process_t *proc __free(put_task) = NULL;
	const struct user_namespace *user_ns = current_user_ns();
	const struct pid_namespace *ns;
	files_struct_t *files;
	uint64_t irqf;
	unsigned int i;

	if (!snap)
		return -EINVAL;

	memset(snap, 0, sizeof(*snap));
	proc = proc_get_task(pid);
	if (!proc)
		return -ENOENT;

	ns = proc_pid_ns();
	irqf = process_registry_lock();

	strncpy(snap->comm, proc->comm, sizeof(snap->comm) - 1);
	snap->comm[sizeof(snap->comm) - 1] = '\0';
	/* The numbers of the mounter's pid namespace (0: not in it). */
	snap->pid = task_pid_nr_ns(proc, ns);
	snap->tgid = pid_nr_ns_locked(proc->tgid, ns);
	snap->ppid = pid_nr_ns_locked(proc->ppid, ns);
	snap->pgid = pid_nr_ns_locked(proc->pgid, ns);
	snap->sid = pid_nr_ns_locked(proc->sid, ns);
	snap->session = proc->sid;
	snap->sched_prio = proc->sched_prio;
	snap->nice = proc->sched_nice;
	snap->sched_policy = proc->sched_policy;
	snap->rt_priority = proc->rt_priority;
	snap->kernel_thread = proc->mode == KERNEL_MODE;
	snap->rsslim = proc->rlimits[IR0_RLIMIT_RSS].rlim_cur;
	snap->start_boottime = proc->start_boottime;
	snap->cpu = proc->task.cpu;
	snap->usage = proc->used;
	process_group_usage(proc, &snap->group_usage, &snap->children_usage);
	snap->cpus_allowed = proc->cpu_affinity;
	snap->state = (int)proc->state;
	snap->stopped = proc_stop_kind(proc);
	snap->tracer = pid_nr_ns_locked(ptrace_tracer(proc), ns);
	snap->in_syscall = proc->in_syscall;
	snap->sc_nr = syscall_frame_nr(&proc->syscall_frame);
	for (i = 0; i < 6; i++)
		snap->sc_args[i] = syscall_frame_arg(&proc->syscall_frame, i);
	snap->sc_sp = syscall_frame_sp(&proc->syscall_frame);
	snap->sc_ip = syscall_frame_ip(&proc->syscall_frame);
	snap->no_new_privs = (int)proc->no_new_privs;
	snap->seccomp_mode = proc->seccomp.mode;
	snap->seccomp_filters = proc->seccomp.filter_count;
	snap->caps[0] = proc->cap_inheritable;
	snap->caps[1] = proc->cap_permitted;
	snap->caps[2] = proc->cap_effective;
	snap->caps[3] = proc->cap_bset;
	snap->caps[4] = proc->cap_ambient;
	snap->umask = proc->umask;
	snap->sig_pending = proc->signal_pending;
	snap->sig_blocked = proc->signal_mask;
	snap->sig_ignored = 0;
	snap->sig_caught = 0;
	if (proc->sighand)
	{
		int sig;

		for (sig = 1; sig <= _NSIG; sig++)
		{
			void (*handler)(int) = proc->sighand->action[sig].handler;

			if (handler == SIG_IGN)
			{
				snap->sig_ignored |= SIGNAL_MASK(sig);
			}
			else if (handler != SIG_DFL)
			{
				snap->sig_caught |= SIGNAL_MASK(sig);
			}
		}
	}
	snap->threads = 0;
	{
		process_t *scan;

		for (scan = process_list; scan; scan = scan->next)
		{
			if (scan->tgid == proc->tgid && process_is_alive(scan))
				snap->threads++;
		}
	}
	if (snap->threads == 0)
		snap->threads = 1;
	snap->uid = from_kuid_munged(user_ns, proc->uid);
	snap->gid = from_kgid_munged(user_ns, proc->gid);
	snap->euid = from_kuid_munged(user_ns, proc->euid);
	snap->egid = from_kgid_munged(user_ns, proc->egid);
	snap->suid = from_kuid_munged(user_ns, proc->suid);
	snap->sgid = from_kgid_munged(user_ns, proc->sgid);
	snap->ngroups = proc->ngroups;
	if (snap->ngroups > IR0_NGROUPS_MAX)
	{
		snap->ngroups = IR0_NGROUPS_MAX;
	}
	{
		unsigned int gi;

		for (gi = 0; gi < snap->ngroups; gi++)
		{
			snap->groups[gi] = from_kgid_munged(user_ns, proc->groups[gi]);
		}
	}
	snap->oom_score_adj = process_oom_score_adj_get(proc);
	process_registry_unlock(irqf);

	files = get_files_struct(proc);
	if (files)
	{
		snap->fd_size = (int)files_max_fds(files);
		files_put(files);
	}
	snap->cmdline_copy = process_saved_cmdline_dup(proc, &snap->cmdline_len);
	snap->mm = get_task_mm(proc);
	if (snap->mm)
	{
		/* Until the release: the readers walk the VMAs and the tables. */
		mmap_read_lock(snap->mm);
		snap->heap_start = snap->mm->heap_start;
		snap->heap_end = snap->mm->heap_end;
		snap->stack_start = snap->mm->stack_start;
		snap->stack_size = snap->mm->stack_size;
		snap->mmap_list = snap->mm->mmap_list;
		if (ptrace_may_access(proc, PTRACE_MODE_FSCREDS))
		{
			snap->layout = snap->mm->layout;
			snap->start_brk = snap->mm->heap_start;
		}
		else
		{
			snap->layout.start_code = 1;
			snap->layout.end_code = 1;
		}
	}
	return 0;
}

static void proc_fs_snap_release(proc_fs_snap_t *snap)
{
	if (!snap)
		return;

	if (snap->cmdline_copy)
	{
		kfree(snap->cmdline_copy);
		snap->cmdline_copy = NULL;
		snap->cmdline_len = 0;
	}

	if (!snap->mm)
		return;

	mmap_read_unlock(snap->mm);
	mm_put(snap->mm);
	snap->mm = NULL;
}

/* The state in stat and status (Linux task_state_array). */
static const char *proc_state(int state, int stopped)
{
	if (state == PROCESS_ZOMBIE)
		return "Z (zombie)";
	if (stopped == 2)
		return "t (tracing stop)";
	if (stopped)
		return "T (stopped)";
	return state == PROCESS_BLOCKED ? "S (sleeping)" : "R (running)";
}

/*
 * /proc/ps: one line header then one line per process, tab-separated.
 * Header: PID\tPPID\tS\tUID\tCMD
 * The states are those of stat.
 */
int proc_ps_read(char *buf, size_t count)
{
	const struct pid_namespace *ns;
	process_t *p;
	uint64_t irqf;
	size_t off = 0;

	if (!buf || count == 0)
		return -1;

	(void)proc_append(buf, count, &off, "PID\tPPID\tS\tUID\tCMD\n");
	ns = proc_pid_ns();
	irqf = process_registry_lock();
	for (p = process_list; p; p = p->next)
		(void)proc_append(buf, count, &off, "%d\t%d\t%c\t%u\t%s\n",
				  (int)task_pid_nr_ns(p, ns),
				  (int)pid_nr_ns_locked(p->ppid, ns),
				  proc_state((int)p->state, proc_stop_kind(p))[0],
				  (unsigned)from_kuid_munged(current_user_ns(),
							     p->uid),
				  p->comm[0] ? p->comm : "(none)");
	process_registry_unlock(irqf);
	return (int)off;
}

/* /proc/<pid>/cgroup (Linux proc_cgroup_show()): its cgroup v2 path. */
static int proc_pid_cgroup_read(char *buf, size_t count, pid_t pid)
{
	return cgroup_proc_show(pid, buf, count);
}

/*
 * What is in /proc/<pid> and in /proc/<pid>/task/<tid> (Linux
 * tgid_base_stuff, tid_base_stuff), and the only list of it: names, lookup,
 * listing, modes and handlers all come from here.
 */
static const struct proc_pid_entry proc_pid_entries[] = {
	{ .name = "status", .kind = "status", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0444,
	  .read = proc_status_read },
	{ .name = "comm", .kind = "comm", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0644,
	  .read = proc_comm_read, .write = proc_comm_write },
	{ .name = "cmdline", .kind = "cmdline", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0444,
	  .read = proc_cmdline_read },
	{ .name = "stat", .kind = "stat", .in = PROC_IN_PID,
	  .type = DT_REG, .mode = 0444,
	  .read = proc_pid_stat_read },
	{ .name = "stat", .kind = "task_stat", .in = PROC_IN_TASK,
	  .type = DT_REG, .mode = 0444, .read = proc_task_stat_read },
	{ .name = "maps", .kind = "maps", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0444,
	  .ptrace_read = 1, .read = proc_pid_maps_read },
	{ .name = "syscall", .kind = "syscall", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0400,
	  .ptrace_read = 1, .read = proc_pid_syscall_read },
	{ .name = "io", .kind = "io", .in = PROC_IN_PID,
	  .type = DT_REG, .mode = 0400,
	  .ptrace_read = 1, .read = proc_pid_io_read },
	{ .name = "io", .kind = "task_io", .in = PROC_IN_TASK,
	  .type = DT_REG, .mode = 0400,
	  .ptrace_read = 1, .read = proc_task_io_read },
	{ .name = "statm", .kind = "statm", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0444,
	  .read = proc_pid_statm_read },
	{ .name = "limits", .kind = "limits", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0444, .read = proc_pid_limits_read },
	{ .name = "mountinfo", .kind = "mountinfo", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0444, .read = proc_pid_mountinfo_read },
	{ .name = "mounts", .kind = "mounts", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0444, .read = proc_pid_mounts_read },
	{ .name = "cgroup", .kind = "cgroup", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0444, .read = proc_pid_cgroup_read },
	{ .name = "oom_score_adj", .kind = "oom_score_adj", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0644, .read = proc_pid_oom_score_adj_read,
	  .write = proc_pid_oom_score_adj_write },
	{ .name = "oom_score", .kind = "oom_score", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0444, .read = proc_pid_oom_score_read },
	{ .name = "timerslack_ns", .kind = "timerslack_ns", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0666, .read = proc_pid_timerslack_read,
	  .write = proc_pid_timerslack_write },
	{ .name = "uid_map", .kind = "uid_map", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0644, .read = proc_pid_uid_map_read,
	  .write_opened = proc_pid_uid_map_write },
	{ .name = "gid_map", .kind = "gid_map", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0644, .read = proc_pid_gid_map_read,
	  .write_opened = proc_pid_gid_map_write },
	{ .name = "setgroups", .kind = "setgroups", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0644, .read = proc_pid_setgroups_read,
	  .write_opened = proc_pid_setgroups_write },
	{ .name = "environ", .kind = "environ", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0400,
	  .ptrace_read = 1, .read = proc_pid_environ_read },
	{ .name = "auxv", .kind = "auxv", .in = PROC_IN_BOTH,
	  .type = DT_REG, .mode = 0400,
	  .ptrace_read = 1, .read = proc_pid_auxv_read },
	{ .name = "fd", .kind = "fd_dir", .in = PROC_IN_BOTH,
	  .type = DT_DIR, .mode = 0555,
	  .ptrace_read = 1 },
	{ .name = "fdinfo", .kind = "fdinfo_dir", .in = PROC_IN_BOTH,
	  .type = DT_DIR, .mode = 0555,
	  .ptrace_read = 1 },
	{ .name = "task", .kind = "task_dir", .in = PROC_IN_PID,
	  .type = DT_DIR, .mode = 0555 },
	{ .name = "exe", .kind = "exe_link", .in = PROC_IN_BOTH,
	  .type = DT_LNK, .mode = 0777,
	  .ptrace_read = 1 },
	{ .name = "cwd", .kind = "cwd_link", .in = PROC_IN_BOTH,
	  .type = DT_LNK, .mode = 0777,
	  .ptrace_read = 1 },
	{ .name = "root", .kind = "root_link", .in = PROC_IN_BOTH,
	  .type = DT_LNK, .mode = 0777,
	  .ptrace_read = 1 },
	{ .name = "net", .kind = "net_dir", .in = PROC_IN_BOTH,
	  .type = DT_DIR, .mode = 0555 },
	{ .name = "ns", .kind = "ns_dir", .in = PROC_IN_BOTH,
	  .type = DT_DIR, .mode = 0511,
	  .ptrace_read = 1 },
};

/* The links in ns/, one per kind of namespace (ns_entry_at()). */
static const struct proc_pid_entry proc_ns_link_entry = {
	.name = "ns/", .kind = "ns_link", .type = DT_LNK, .mode = 0777,
	.ptrace_read = 1,
};

/* The links in fd/ and the files in fdinfo/, which have a number for a name. */
static const struct proc_pid_entry proc_fd_entries[] = {
	{ .name = "fd/", .kind = "fd_link", .type = DT_LNK, .mode = 0777,
	  .ptrace_read = 1, .read_fd = proc_pid_fd_link_target_read },
	{ .name = "fdinfo/", .kind = "fdinfo_file", .type = DT_REG,
	  .mode = 0400, .ptrace_read = 1, .read_fd = proc_pid_fdinfo_read },
};

#define PROC_FD_ENTRIES (sizeof(proc_fd_entries) / sizeof(proc_fd_entries[0]))

#define PROC_PID_ENTRIES (sizeof(proc_pid_entries) / sizeof(proc_pid_entries[0]))

const struct proc_pid_entry *proc_pid_entry_at(size_t i)
{
	return i < PROC_PID_ENTRIES ? &proc_pid_entries[i] : NULL;
}

/* @fd is open in task @pid: fd/<fd> and fdinfo/<fd> exist. */
static int proc_task_has_fd(pid_t pid, int fd)
{
	process_t *proc __free(put_task) = proc_get_task(pid);
	struct file *f __free(fput) = proc ? fget_task(proc, fd) : NULL;

	return f != NULL;
}

const struct proc_pid_entry *proc_pid_entry_of(const char *path, pid_t *pid_out)
{
	const char *kind = proc_parse_path(path, pid_out);
	size_t i;

	if (!kind)
		return NULL;
	/* Of /proc itself, only the two shorthands for the caller are its. */
	if (*pid_out == -1 && strcmp(kind, "status") != 0 &&
	    strcmp(kind, "comm") != 0)
		return NULL;
	if (strcmp(kind, proc_ns_link_entry.kind) == 0)
		return &proc_ns_link_entry;
	for (i = 0; i < PROC_FD_ENTRIES; i++)
		if (strcmp(kind, proc_fd_entries[i].kind) == 0)
			return proc_task_has_fd(*pid_out, atoi(strrchr(path, '/') + 1)) ?
				       &proc_fd_entries[i] : NULL;
	for (i = 0; i < PROC_PID_ENTRIES; i++)
		if (strcmp(kind, proc_pid_entries[i].kind) == 0)
			return &proc_pid_entries[i];
	for (i = 0; i < proc_net_entry_count; i++)
		if (strcmp(kind, proc_net_entries[i].kind) == 0)
			return &proc_net_entries[i];
	return NULL;
}

/* The @len bytes at @s are a decimal number (an fd or a pid). */
static int proc_is_number(const char *s, size_t len)
{
	size_t i;

	if (len == 0 || len > 9)
		return 0;
	for (i = 0; i < len; i++)
	{
		if (s[i] < '0' || s[i] > '9')
			return 0;
	}
	return 1;
}

/* Decimal pid of @len bytes at @s; 0 when it is not one. */
static pid_t proc_parse_pid(const char *s, size_t len)
{
	pid_t pid = 0;
	size_t i;

	if (!proc_is_number(s, len))
		return 0;
	for (i = 0; i < len; i++)
		pid = pid * 10 + (pid_t)(s[i] - '0');
	return pid;
}

/* @tid is a live thread of the group led by @pid. */
static int proc_tid_in_group(pid_t pid, pid_t tid)
{
	process_t *p __free(put_task) = find_get_task_by_pid(tid);

	return p && p->tgid == pid;
}

/* The kind of namespace the link ns/@name is of, or NULL. */
static const struct proc_ns_operations *proc_ns_kind(const char *name)
{
	const struct proc_ns_operations *ops;
	size_t i;

	for (i = 0; (ops = ns_entry_at(i)) != NULL; i++)
	{
		if (strcmp(name, ops->name) == 0)
			return ops;
	}
	return NULL;
}

/*
 * What follows /proc/<pid>/ in @rest. In a task directory (@in_task)
 * there is no nested task/.
 */
static const char *proc_parse_pid_rest(const char *rest, pid_t *pid_out,
				       int in_task)
{
	const char *slash;
	pid_t tid;
	size_t i;

	if (rest[0] == '\0')
		return "pid_subdir";
	for (i = 0; i < PROC_PID_ENTRIES; i++)
	{
		if (strcmp(rest, proc_pid_entries[i].name) == 0 &&
		    (proc_pid_entries[i].in &
		     (in_task ? PROC_IN_TASK : PROC_IN_PID)))
			return proc_pid_entries[i].kind;
	}
	for (i = 0; i < PROC_FD_ENTRIES; i++)
	{
		size_t len = strlen(proc_fd_entries[i].name);

		if (strncmp(rest, proc_fd_entries[i].name, len) == 0 &&
		    proc_is_number(rest + len, strlen(rest + len)))
			return proc_fd_entries[i].kind;
	}
	for (i = 0; i < proc_net_entry_count; i++)
	{
		if (strcmp(rest, proc_net_entries[i].name) == 0)
			return proc_net_entries[i].kind;
	}
	if (strncmp(rest, proc_ns_link_entry.name, 3) == 0 &&
	    proc_ns_kind(rest + 3))
		return proc_ns_link_entry.kind;
	if (in_task || strncmp(rest, "task/", 5) != 0)
		return NULL;
	rest += 5;
	slash = strchr(rest, '/');
	tid = proc_parse_pid(rest, slash ? (size_t)(slash - rest) : strlen(rest));
	if (tid > 0)
		tid = pid_from_nr_ns(tid, proc_pid_ns());
	if (tid <= 0 || !proc_tid_in_group(*pid_out, tid))
		return NULL;
	*pid_out = tid;
	return proc_parse_pid_rest(slash ? slash + 1 : "", pid_out, 1);
}

/*
 * Parse a /proc path: the kind of node it names ("pid_subdir", "stat",
 * "fd_link", ...) with the pid it belongs to in @pid_out, or the name below
 * /proc for a kernel node (@pid_out -1). /proc/self and /proc/<pid>/task/
 * <tid> resolve to the pid they name. NULL when no such node can exist.
 */
const char *proc_parse_path(const char *path, pid_t *pid_out)
{
	const char *after_proc;
	const char *slash;
	pid_t pid;

	if (!is_proc_path(path))
		return NULL;
	after_proc = path + 6;
	slash = strchr(after_proc, '/');

	if (strncmp(after_proc, "self", 4) == 0 &&
	    (after_proc[4] == '\0' || after_proc[4] == '/'))
	{
		if (!process_get_current() ||
		    !task_pid_nr_ns(process_get_current(), proc_pid_ns()))
			return NULL;
		*pid_out = process_get_current()->task.pid;
		if (after_proc[4] == '\0')
			return "self_link";
		return proc_parse_pid_rest(after_proc + 5, pid_out, 0);
	}

	/* IR0 shorthands for the current task. */
	if (strcmp(after_proc, "status") == 0 || strcmp(after_proc, "comm") == 0)
	{
		*pid_out = -1;
		return after_proc;
	}

	pid = proc_parse_pid(after_proc, slash ? (size_t)(slash - after_proc)
					       : strlen(after_proc));
	if (pid > 0)
	{
		/* The reader's number; the kernel's from here on. */
		*pid_out = pid_from_nr_ns(pid, proc_pid_ns());
		if (!*pid_out)
			return NULL;
		return proc_parse_pid_rest(slash ? slash + 1 : "", pid_out, 0);
	}

	/* Kernel nodes: /proc/meminfo, /proc/net/dev, ... */
	*pid_out = -1;
	return after_proc;
}

const char *proc_resolve_path(const char *path, pid_t *pid_out)
{
    if (!pid_out)
        return NULL;

    return proc_parse_path(path, pid_out);
}

int proc_pid_get_owner(pid_t pid, uid_t *uid, gid_t *gid)
{
	process_t *proc __free(put_task) = proc_get_task(pid);

	if (!uid || !gid)
		return -EINVAL;
	if (!proc)
		return -ENOENT;
	*uid = (uid_t)proc->euid;
	*gid = (gid_t)proc->egid;
	return 0;
}

bool proc_judges_opener(const char *path)
{
	pid_t pid;
	const struct proc_pid_entry *entry = proc_pid_entry_of(path, &pid);

	return entry && entry->write_opened;
}

int proc_write_opened(const char *path, const struct ns_cred *opener,
		      const char *buf, size_t count, off_t offset)
{
	pid_t pid;
	const struct proc_pid_entry *entry = proc_pid_entry_of(path, &pid);

	if (!entry || !entry->write_opened)
		return -ENOENT;
	return entry->write_opened(pid, opener, buf, count, offset);
}

int proc_access_path(const char *path)
{
	const struct proc_pid_entry *entry;
	pid_t pid;
	process_t *target __free(put_task) = NULL;

	if (!proc_parse_path(path, &pid))
		return -ENOENT;
	entry = proc_pid_entry_of(path, &pid);
	if (!entry && pid == -1)
		return 0;

	target = proc_get_task(pid);
	if (!target)
		return -ENOENT;
	if (entry && entry->ptrace_read &&
	    !ptrace_may_access(target, PTRACE_MODE_FSCREDS))
		return -EACCES;
	return 0;
}

int proc_is_virtual_subdir(const char *path)
{
    pid_t pid;
    const char *filename;

    filename = proc_resolve_path(path, &pid);
    if (!filename)
        return 0;

    return strcmp(filename, "pid_subdir") == 0 ||
           strcmp(filename, "fd_dir") == 0 ||
           strcmp(filename, "fdinfo_dir") == 0 ||
           strcmp(filename, "ns_dir") == 0 ||
           strcmp(filename, "net_dir") == 0 ||
           strcmp(filename, "task_dir") == 0 ||
           strcmp(filename, "self_link") == 0;
}

/*
 * The Vm and Rss figures of status, in kB. A MAP_SHARED file mapping is
 * file memory, a MAP_SHARED anonymous one shmem and the rest anonymous;
 * a private file page counts as anonymous (IR0 does not tell a clean
 * private file page from a copied one). VmData is the private writable
 * mappings but the stack, as Linux's data_vm.
 */
struct proc_mem_kb
{
	uint64_t size;
	uint64_t peak; /* Linux VmPeak: hiwater_vm or size */
	uint64_t rss;
	uint64_t rss_file;
	uint64_t rss_shmem;
	uint64_t data;
	uint64_t stk;
	uint64_t pte;
	uint64_t text; /* code of the program */
	uint64_t lib;  /* code of anything else */
	uint64_t lck;  /* mlock(2)ed mappings (Linux locked_vm) */
};

/* @r maps the program itself. */
static int proc_vma_is_exe(const proc_fs_snap_t *snap,
			   const struct mmap_region *r)
{
	const struct vfs_file *a = r->file ? file_vfs(r->file) : NULL;
	const struct vfs_file *b = snap->mm && snap->mm->exe_file ?
					   file_vfs(snap->mm->exe_file) : NULL;

	return a && b && a->inode && a->inode == b->inode;
}

static void proc_mem_kb(const proc_fs_snap_t *snap, struct proc_mem_kb *m)
{
	const uint64_t kb = (uint64_t)IR0_MM_PAGE_SIZE / 1024ULL;
	const struct mmap_region *r;
	struct mm_page_count count = { 0 };

	memset(m, 0, sizeof(*m));
	for (r = snap->mmap_list; r; r = r->next)
	{
		uint64_t pages = 0;

		m->size += (uint64_t)r->length;
		if (r->vm_flags & VMA_LOCKED)
			m->lck += (uint64_t)r->length;
		if ((r->prot & PROT_EXEC) && !(r->prot & PROT_WRITE))
			*(proc_vma_is_exe(snap, r) ? &m->text : &m->lib) +=
				(uint64_t)r->length;
		if (!(r->flags & MAP_SHARED) && (r->prot & PROT_WRITE) &&
		    (uint64_t)(uintptr_t)r->addr != snap->stack_start)
			m->data += (uint64_t)r->length;
		if ((r->flags & MAP_SHARED) && snap->mm)
			pages = mm_count_resident_range(snap->mm,
							(uint64_t)(uintptr_t)r->addr,
							(uint64_t)r->length);
		if (r->flags & MAP_SHARED)
		{
			if (!file_is(r->file, FILE_SHMEM))
				m->rss_file += pages * kb;
			else
				m->rss_shmem += pages * kb;
		}
	}
	if (snap->mm)
		mm_count_user_pages(snap->mm, &count);
	m->peak = snap->mm ? snap->mm->hiwater_vm : 0;
	if (m->peak < m->size)
		m->peak = m->size;
	m->size /= 1024ULL;
	m->peak /= 1024ULL;
	m->data /= 1024ULL;
	m->text /= 1024ULL;
	m->lib /= 1024ULL;
	m->lck /= 1024ULL;
	m->stk = snap->stack_size / 1024ULL;
	m->rss = count.resident * kb;
	m->pte = count.tables * kb;
}

/* /proc/[pid]/status — Linux proc(5) lines (Name:, Uid:, ...). */
int proc_status_read(char *buf, size_t count, pid_t pid)
{
	proc_fs_snap_t snap;
	struct proc_mem_kb mem;
	uint64_t anon_kb;
	char groups_line[sizeof("Groups:\t") + IR0_NGROUPS_MAX * 11 + 1];
	int groups_len;
	int gi;
	int len;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;

	proc_mem_kb(&snap, &mem);
	anon_kb = mem.rss - mem.rss_file - mem.rss_shmem;
	if (mem.rss < mem.rss_file + mem.rss_shmem)
		anon_kb = 0;

	groups_len = snprintf(groups_line, sizeof(groups_line), "Groups:\t");
	if (groups_len < 0 || (size_t)groups_len >= sizeof(groups_line))
	{
		groups_line[0] = '\0';
	}
	else
	{
		for (gi = 0; gi < (int)snap.ngroups; gi++)
		{
			int wrote;

			if ((size_t)groups_len >= sizeof(groups_line))
			{
				break;
			}
			wrote = snprintf(groups_line + groups_len,
					 sizeof(groups_line) - (size_t)groups_len,
					 "%s%u",
					 gi ? " " : "",
					 (unsigned int)snap.groups[gi]);
			if (wrote < 0 ||
			    (size_t)groups_len + (size_t)wrote >= sizeof(groups_line))
			{
				break;
			}
			groups_len += wrote;
		}
		if ((size_t)groups_len + 1 < sizeof(groups_line))
		{
			groups_line[groups_len] = '\n';
			groups_line[groups_len + 1] = '\0';
		}
	}

	/* Linux proc(5) order. */
	len = snprintf(buf, count,
		       "Name:\t%s\n"
		       "Umask:\t%04o\n"
		       "State:\t%s\n"
		       "Tgid:\t%d\n"
		       "Pid:\t%d\n"
		       "PPid:\t%d\n"
		       "TracerPid:\t%d\n"
		       "Uid:\t%d\t%d\t%d\t%d\n"
		       "Gid:\t%d\t%d\t%d\t%d\n"
		       "FDSize:\t%d\n"
		       "%s"
		       "VmPeak:\t%8llu kB\n"
		       "VmSize:\t%8llu kB\n"
		       "VmLck:\t%8llu kB\n"
		       "VmPin:\t%8llu kB\n"
		       "VmHWM:\t%8llu kB\n"
		       "VmRSS:\t%8llu kB\n"
		       "RssAnon:\t%8llu kB\n"
		       "RssFile:\t%8llu kB\n"
		       "RssShmem:\t%8llu kB\n"
		       "VmData:\t%8llu kB\n"
		       "VmStk:\t%8llu kB\n"
		       "VmExe:\t%8llu kB\n"
		       "VmLib:\t%8llu kB\n"
		       "VmPTE:\t%8llu kB\n"
		       "Threads:\t%d\n"
		       "SigPnd:\t%016llx\n"
		       "SigBlk:\t%016llx\n"
		       "SigIgn:\t%016llx\n"
		       "SigCgt:\t%016llx\n"
		       "CapInh:\t%016llx\n"
		       "CapPrm:\t%016llx\n"
		       "CapEff:\t%016llx\n"
		       "CapBnd:\t%016llx\n"
		       "CapAmb:\t%016llx\n"
		       "NoNewPrivs:\t%d\n"
		       "Seccomp:\t%d\n"
		       "Seccomp_filters:\t%d\n"
		       "Cpus_allowed:\t%llx\n"
		       "voluntary_ctxt_switches:\t%llu\n"
		       "nonvoluntary_ctxt_switches:\t%llu\n",
		       snap.comm[0] ? snap.comm : "(none)",
		       snap.umask,
		       proc_state(snap.state, snap.stopped),
		       (int)snap.tgid,
		       (int)snap.pid, (int)snap.ppid, (int)snap.tracer,
		       (int)snap.uid, (int)snap.euid, (int)snap.suid,
		       (int)snap.uid,
		       (int)snap.gid, (int)snap.egid, (int)snap.sgid,
		       (int)snap.gid,
		       snap.fd_size,
		       groups_line,
		       (unsigned long long)mem.peak,
		       (unsigned long long)mem.size,
		       (unsigned long long)mem.lck,
		       0ULL,
		       /* No RSS peak is kept: VmHWM reads VmRSS. */
		       (unsigned long long)mem.rss,
		       (unsigned long long)mem.rss,
		       (unsigned long long)anon_kb,
		       (unsigned long long)mem.rss_file,
		       (unsigned long long)mem.rss_shmem,
		       (unsigned long long)mem.data,
		       (unsigned long long)mem.stk,
		       (unsigned long long)mem.text,
		       (unsigned long long)mem.lib,
		       (unsigned long long)mem.pte,
		       snap.threads,
		       (unsigned long long)snap.sig_pending,
		       (unsigned long long)snap.sig_blocked,
		       (unsigned long long)snap.sig_ignored,
		       (unsigned long long)snap.sig_caught,
		       (unsigned long long)snap.caps[0],
		       (unsigned long long)snap.caps[1],
		       (unsigned long long)snap.caps[2],
		       (unsigned long long)snap.caps[3],
		       (unsigned long long)snap.caps[4],
		       snap.no_new_privs,
		       snap.seccomp_mode,
		       snap.seccomp_filters,
		       (unsigned long long)(snap.cpus_allowed &
					    cpu_online_mask()),
		       (unsigned long long)snap.usage.nvcsw,
		       (unsigned long long)snap.usage.nivcsw);
	proc_fs_snap_release(&snap);
	if (len < 0)
		return -1;
	if (len >= (int)count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	buf[len] = '\0';
	return len;
}

/* /proc/[pid]/comm — task comm (at most 15 bytes) and one newline. */
int proc_comm_read(char *buf, size_t count, pid_t pid)
{
	proc_fs_snap_t snap;
	size_t name_len;
	size_t i;
	size_t out;

	if (!buf || count == 0)
		return -EINVAL;

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;

	name_len = 0;
	while (name_len < sizeof(snap.comm) - 1 && snap.comm[name_len] != '\0')
	{
		name_len++;
	}

	out = name_len + 1;
	if (out > count)
		out = count;

	for (i = 0; i < out; i++)
	{
		if (i < name_len)
			buf[i] = snap.comm[i];
		else
			buf[i] = '\n';
	}

	proc_fs_snap_release(&snap);
	return (int)out;
}

/* Linux comm_write(): what does not fit is dropped, not an error. */
int proc_comm_write(pid_t pid, const char *buf, size_t count)
{
	process_t *target __free(put_task) = proc_get_task(pid);
	char name[sizeof(target->comm)] = { 0 };

	if (!target)
		return -ESRCH;
	if (target->tgid != process_get_current()->tgid)
		return -EINVAL;
	memcpy(name, buf, count < sizeof(name) ? count : sizeof(name) - 1);
	set_task_comm(target, name);
	return (int)count;
}

/* Linux PF_KTHREAD: ps brackets the names of kernel threads. */
#define IR0_PF_KTHREAD 0x00200000

/*
 * /proc/[pid]/stat — the 52 fields of proc(5), in order. Times are clock_t
 * (USER_HZ). Counters IR0 does not keep (guest time) are 0. Fields 7 and 8 are the session's terminal and its foreground
 * process group.
 */
/* stat of the task, or with the usage of its whole group (Linux do_task_stat()). */
static int proc_do_task_stat(char *buf, size_t count, pid_t pid, int whole)
{
	proc_fs_snap_t snap;
	const struct task_usage *used = whole ? &snap.group_usage : &snap.usage;
	uint32_t tty_nr;
	int32_t tpgid;
	uint64_t vsize = 0;
	uint64_t rss = 0;
	int len;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;

	tty_session_info(snap.session, &tty_nr, &tpgid);
	if (tpgid > 0)
		tpgid = pid_nr_ns(tpgid, proc_pid_ns());
	{
		const struct mmap_region *r;

		for (r = snap.mmap_list; r; r = r->next)
			vsize += (uint64_t)r->length;
	}

	if (snap.mm)
		rss = mm_count_resident_user_pages(snap.mm);

	len = snprintf(buf, count,
		       "%d (%s) %c %d %d %d %d %d "            /*  1-8  */
		       "%u %llu %llu %llu %llu "                /*  9-13 */
		       "%llu %llu %llu %llu %d %d %d "          /* 14-20 */
		       "0 %llu %llu %llu %llu "                 /* 21-25 */
		       "%llu %llu %llu 0 0 "                    /* 26-30 */
		       "%llu %llu %llu %llu "                   /* 31-34 */
		       "0 0 0 %d %u %d %d 0 0 0 "               /* 35-44 */
		       "%llu %llu %llu %llu %llu %llu %llu 0\n", /* 45-52 */
		       (int)snap.pid,
		       snap.comm[0] ? snap.comm : "none",
		       proc_state(snap.state, snap.stopped)[0],
		       (int)snap.ppid,
		       (int)snap.pgid,
		       (int)snap.sid,
		       (int)tty_nr,
		       (int)tpgid,
		       snap.kernel_thread ? IR0_PF_KTHREAD : 0u,
		       (unsigned long long)used->min_flt,
		       (unsigned long long)snap.children_usage.min_flt,
		       (unsigned long long)used->maj_flt,
		       (unsigned long long)snap.children_usage.maj_flt,
		       (unsigned long long)jiffies_to_clock_t(used->utime),
		       (unsigned long long)jiffies_to_clock_t(used->stime),
		       (unsigned long long)jiffies_to_clock_t(
			       snap.children_usage.utime),
		       (unsigned long long)jiffies_to_clock_t(
			       snap.children_usage.stime),
		       /* 18: priority (Linux task_prio()) */
		       snap.rt_priority ? -1 - snap.rt_priority
					: 20 + snap.nice,
		       snap.nice,                      /* 19: nice */
		       snap.threads,                   /* 20: num_threads */
		       (unsigned long long)nsec_to_clock_t(snap.start_boottime),
		       (unsigned long long)vsize,      /* 23: vsize (bytes) */
		       (unsigned long long)rss,        /* 24: rss (pages) */
		       (unsigned long long)snap.rsslim,
		       (unsigned long long)snap.layout.start_code,
		       (unsigned long long)snap.layout.end_code,
		       (unsigned long long)snap.layout.start_stack,
		       (unsigned long long)snap.sig_pending,
		       (unsigned long long)snap.sig_blocked,
		       (unsigned long long)snap.sig_ignored,
		       (unsigned long long)snap.sig_caught,
		       /* 38: exit_signal; a thread signals no one. */
		       snap.pid == snap.tgid ? SIGCHLD : -1,
		       snap.cpu,                       /* 39: processor */
		       snap.rt_priority,               /* 40: rt_priority */
		       snap.sched_policy,              /* 41: policy */
		       (unsigned long long)snap.layout.start_data,
		       (unsigned long long)snap.layout.end_data,
		       (unsigned long long)snap.start_brk,
		       (unsigned long long)snap.layout.arg_start,
		       (unsigned long long)snap.layout.arg_end,
		       (unsigned long long)snap.layout.env_start,
		       (unsigned long long)snap.layout.env_end);
	proc_fs_snap_release(&snap);
	if (len < 0)
		return -1;
	if (len >= (int)count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	buf[len] = '\0';
	return len;
}

int proc_pid_stat_read(char *buf, size_t count, pid_t pid)
{
	return proc_do_task_stat(buf, count, pid, 1);
}

int proc_task_stat_read(char *buf, size_t count, pid_t pid)
{
	return proc_do_task_stat(buf, count, pid, 0);
}

/* /proc/[pid]/limits: getrlimit(2) of the task (Linux proc_pid_limits()). */
int proc_pid_limits_read(char *buf, size_t count, pid_t pid)
{
	static const struct
	{
		const char *name;
		const char *unit;
	} names[IR0_RLIM_NLIMITS] = {
		{ "Max cpu time", "seconds" },
		{ "Max file size", "bytes" },
		{ "Max data size", "bytes" },
		{ "Max stack size", "bytes" },
		{ "Max core file size", "bytes" },
		{ "Max resident set", "bytes" },
		{ "Max processes", "processes" },
		{ "Max open files", "files" },
		{ "Max locked memory", "bytes" },
		{ "Max address space", "bytes" },
		{ "Max file locks", "locks" },
		{ "Max pending signals", "signals" },
		{ "Max msgqueue size", "bytes" },
		{ "Max nice priority", "" },
		{ "Max realtime priority", "" },
		{ "Max realtime timeout", "us" },
	};
	process_t *proc __free(put_task) = proc_get_task(pid);
	size_t off = 0;
	int i;

	if (!proc)
		return -ENOENT;
	(void)proc_append(buf, count, &off, "%-25s %-20s %-20s %-10s\n",
			  "Limit", "Soft Limit", "Hard Limit", "Units");
	for (i = 0; i < IR0_RLIM_NLIMITS; i++)
	{
		uint64_t v[2] = { proc->rlimits[i].rlim_cur,
				  proc->rlimits[i].rlim_max };
		char text[2][24];
		int j;

		for (j = 0; j < 2; j++)
		{
			if (v[j] == (uint64_t)-1)
				strncpy(text[j], "unlimited", sizeof(text[j]));
			else
				snprintf(text[j], sizeof(text[j]), "%llu",
					 (unsigned long long)v[j]);
		}
		(void)proc_append(buf, count, &off, "%-25s %-20s %-20s ",
				  names[i].name, text[0], text[1]);
		(void)proc_append(buf, count, &off,
				  names[i].unit[0] ? "%-10s\n" : "%s\n",
				  names[i].unit);
	}
	return (int)off;
}

/* What memory without a file is for (Linux arch_vma_name(), vma_is_*()). */
static const char *proc_vma_name(const proc_fs_snap_t *snap,
				 const struct mmap_region *r)
{
	uint64_t start = (uint64_t)(uintptr_t)r->addr;

	if (start < snap->heap_end && vma_end(r) > snap->heap_start)
		return "[heap]";
	if (start < snap->stack_start + snap->stack_size &&
	    vma_end(r) > snap->stack_start)
		return "[stack]";
	if (r->vm_ops && r->vm_ops->name)
		return r->vm_ops->name(r);
	return NULL;
}

/* The name of @f as fd/ and maps show it (Linux d_path()): its length. */
static int proc_file_name(struct file *f, char *buf, size_t count)
{
	int len;

	len = f->op->dname ? f->op->dname(f, buf, count) : -ENOENT;
	if (len < 0 && file_path(f)[0] == '/' && file_name_now(f, buf, count) == 0)
		len = (int)strlen(buf);
	else if (len < 0 && file_path(f)[0] != '\0')
		len = snprintf(buf, count, "%s", file_path(f));
	else if (len < 0)
		len = snprintf(buf, count, "anon_inode:%s", f->op->name);
	if (len >= 0 && (size_t)len >= count)
		len = (int)(count - 1);
	return len;
}

/* /proc/[pid]/maps: Linux show_map_vma(). */
int proc_pid_maps_read(char *buf, size_t count, pid_t pid)
{
	proc_fs_snap_t snap;
	const struct mmap_region *r;
	char *path __free(putname) = NULL;
	size_t off = 0;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	path = __getname();
	if (!path)
		return -ENOMEM;
	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;

	for (r = snap.mmap_list; r; r = r->next)
	{
		const struct vfs_file *vf = r->file ? file_vfs(r->file) : NULL;
		const char *name = r->file ? path : proc_vma_name(&snap, r);
		stat_t st;
		size_t line = off;
		size_t pad;

		if (r->file && proc_file_name(r->file, path, VFS_PATH_MAX) < 0)
			path[0] = '\0';
		memset(&st, 0, sizeof(st));
		if (vf && vf->inode)
			(void)inode_stat(vf->inode, &st);
		(void)proc_append(buf, count, &off,
			 "%08llx-%08llx %c%c%c%c %08llx %02x:%02x %llu ",
			 (unsigned long long)(uintptr_t)r->addr,
			 (unsigned long long)vma_end(r),
			 (r->prot & PROT_READ) ? 'r' : '-',
			 (r->prot & PROT_WRITE) ? 'w' : '-',
			 (r->prot & PROT_EXEC) ? 'x' : '-',
			 (r->flags & MAP_SHARED) ? 's' : 'p',
			 (unsigned long long)r->pgoff * PAGE_SIZE_4KB,
			 IR0_MAJOR(st.st_dev), IR0_MINOR(st.st_dev),
			 (unsigned long long)st.st_ino);
		for (pad = line + PROC_MAPS_NAME_COLUMN - off;
		     name && pad > 0 && pad <= PROC_MAPS_NAME_COLUMN; pad--)
			(void)proc_append(buf, count, &off, " ");
		(void)proc_append(buf, count, &off, "%s\n", name ? name : "");
	}

	proc_fs_snap_release(&snap);
	return (int)off;
}

/*
 * /proc/[pid]/statm: size resident shared text lib data dt, in pages. lib and
 * dt are 0 since Linux 2.6; data is the writable private memory and the stack.
 */
/* Linux do_io_accounting(); no block I/O is counted, so those read 0. */
static int proc_io_read(char *buf, size_t count, pid_t pid, int whole)
{
	struct task_usage io;
	proc_fs_snap_t snap;
	size_t off = 0;

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;
	io = snap.usage;
	if (whole)
	{
		/* The group's, with its reaped children's (Linux sig->ioac). */
		io = snap.group_usage;
		task_usage_add(&io, &snap.children_usage);
	}
	proc_fs_snap_release(&snap);
	(void)proc_append(buf, count, &off,
			  "rchar: %llu\nwchar: %llu\nsyscr: %llu\n"
			  "syscw: %llu\nread_bytes: 0\nwrite_bytes: 0\n"
			  "cancelled_write_bytes: 0\n",
			  (unsigned long long)io.rchar,
			  (unsigned long long)io.wchar,
			  (unsigned long long)io.syscr,
			  (unsigned long long)io.syscw);
	return (int)off;
}

int proc_pid_io_read(char *buf, size_t count, pid_t pid)
{
	return proc_io_read(buf, count, pid, 1);
}

int proc_task_io_read(char *buf, size_t count, pid_t pid)
{
	return proc_io_read(buf, count, pid, 0);
}

/*
 * /proc/[pid]/syscall (Linux proc(5)): "running" for a task on a CPU or
 * ready for one; a blocked task shows its call number, six arguments, stack
 * pointer and program counter, or -1 and the two pointers outside a call.
 */
int proc_pid_syscall_read(char *buf, size_t count, pid_t pid)
{
	proc_fs_snap_t snap;
	size_t off = 0;
	unsigned int i;

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;
	proc_fs_snap_release(&snap);
	if (snap.state != PROCESS_BLOCKED && !snap.stopped)
	{
		(void)proc_append(buf, count, &off, "running\n");
		return (int)off;
	}
	if (!snap.in_syscall)
	{
		(void)proc_append(buf, count, &off, "-1 0x%llx 0x%llx\n",
				  (unsigned long long)snap.sc_sp,
				  (unsigned long long)snap.sc_ip);
		return (int)off;
	}
	(void)proc_append(buf, count, &off, "%llu",
			  (unsigned long long)snap.sc_nr);
	for (i = 0; i < 6; i++)
		(void)proc_append(buf, count, &off, " 0x%llx",
				  (unsigned long long)snap.sc_args[i]);
	(void)proc_append(buf, count, &off, " 0x%llx 0x%llx\n",
			  (unsigned long long)snap.sc_sp,
			  (unsigned long long)snap.sc_ip);
	return (int)off;
}

int proc_pid_statm_read(char *buf, size_t count, pid_t pid)
{
	const uint64_t page_kb = (uint64_t)IR0_MM_PAGE_SIZE / BYTES_PER_KB;
	struct proc_mem_kb mem;
	proc_fs_snap_t snap;
	size_t off = 0;

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;
	proc_mem_kb(&snap, &mem);
	proc_fs_snap_release(&snap);
	(void)proc_append(buf, count, &off, "%llu %llu %llu %llu 0 %llu 0\n",
			  (unsigned long long)(mem.size / page_kb),
			  (unsigned long long)(mem.rss / page_kb),
			  (unsigned long long)((mem.rss_file + mem.rss_shmem) /
					       page_kb),
			  (unsigned long long)(mem.text / page_kb),
			  (unsigned long long)((mem.data + mem.stk) / page_kb));
	return (int)off;
}

/*
 * /proc/[pid]/oom_score_adj — Linux proc(5): signed bias in [-1000, 1000].
 * IR0_OOM_SCORE_ADJ_MIN (-1000) removes the task from OOM consideration.
 */
int proc_pid_oom_score_adj_read(char *buf, size_t count, pid_t pid)
{
	proc_fs_snap_t snap;
	int len;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;

	len = snprintf(buf, count, "%d\n", snap.oom_score_adj);
	proc_fs_snap_release(&snap);
	if (len < 0)
		return -1;
	if (len >= (int)count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	buf[len] = '\0';
	return len;
}

/*
 * /proc/[pid]/oom_score_adj write. The file is its owner's (mode 0644, the
 * euid of the process): the owner or CAP_DAC_OVERRIDE writes it, and
 * process_oom_score_adj_set() applies the CAP_SYS_RESOURCE floor.
 */
int proc_pid_oom_score_adj_write(pid_t pid, const char *buf, size_t count)
{
	process_t *target __free(put_task) = NULL;
	char value_buf[16];
	long value;
	char *end;
	int rc;

	if (!buf || count == 0)
		return -EINVAL;
	if (!process_get_current())
		return -ESRCH;
	/* Never accept a valid prefix while silently discarding excess input. */
	if (count >= sizeof(value_buf))
		return -EINVAL;

	memcpy(value_buf, buf, count);
	value_buf[count] = '\0';

	value = strtol(value_buf, &end, 10);
	if (end == value_buf)
		return -EINVAL;
	while (*end == '\n' || *end == '\r' || *end == ' ' || *end == '\t')
		end++;
	if (*end != '\0')
		return -EINVAL;
	if (value < IR0_OOM_SCORE_ADJ_MIN || value > IR0_OOM_SCORE_ADJ_MAX)
		return -EINVAL;

	target = proc_get_task(pid);
	if (!target)
		return -ENOENT;
	if (target->euid != process_get_current()->euid &&
	    !capable(CAP_DAC_OVERRIDE))
		return -EACCES;

	rc = process_oom_score_adj_set(target, (int)value);
	if (rc != 0)
		return rc;
	return (int)count;
}

/*
 * /proc/[pid]/timerslack_ns — Linux proc(5): the task's timer slack in ns,
 * as prctl(PR_GET_TIMERSLACK) reports it. Anyone may open it; another task's
 * takes CAP_SYS_NICE to read or write.
 */
int proc_pid_timerslack_read(char *buf, size_t count, pid_t pid)
{
	process_t *target __free(put_task) = NULL;
	int len;

	if (!buf || count == 0)
		return -EINVAL;
	target = proc_get_task(pid);
	if (!target)
		return -ENOENT;
	if (target != process_get_current() && !capable(CAP_SYS_NICE))
		return -EPERM;
	len = snprintf(buf, count, "%llu\n",
		       (unsigned long long)target->timer_slack_ns);
	if (len < 0)
		return -EINVAL;
	if (len >= (int)count)
		len = (int)count - 1;
	buf[len] = '\0';
	return len;
}

/*
 * /proc/[pid]/timerslack_ns write (Linux timerslack_ns_write()): 0 restores
 * the default. Another task's slack needs privilege (CAP_SYS_NICE).
 */
int proc_pid_timerslack_write(pid_t pid, const char *buf, size_t count)
{
	process_t *target __free(put_task) = NULL;
	char value_buf[24];
	unsigned long value;
	char *end;

	if (!buf || count == 0)
		return -EINVAL;
	if (!process_get_current())
		return -ESRCH;
	if (count >= sizeof(value_buf))
		return -EINVAL;
	memcpy(value_buf, buf, count);
	value_buf[count] = '\0';
	value = strtoul(value_buf, &end, 10);
	if (end == value_buf)
		return -EINVAL;
	while (*end == '\n' || *end == ' ' || *end == '\t')
		end++;
	if (*end != '\0')
		return -EINVAL;

	target = proc_get_task(pid);
	if (!target)
		return -ESRCH;
	if (target != process_get_current() && !capable(CAP_SYS_NICE))
		return -EPERM;
	target->timer_slack_ns = value ? (uint64_t)value :
		target->default_timer_slack_ns;
	return (int)count;
}

/*
 * /proc/[pid]/oom_score — Linux proc(5): badness normalised to 0..1000.
 * Computed from a pinned snapshot so a concurrent reap cannot free the mm
 * while the page-table walk runs.
 */
int proc_pid_oom_score_read(char *buf, size_t count, pid_t pid)
{
	proc_fs_snap_t snap;
	struct mm_page_count pages = { 0 };
	uint64_t score;
	int len;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;

	if (snap.mm)
		mm_count_user_pages(snap.mm, &pages);
	score = oom_badness_score(pages.resident + pages.swapped + pages.tables,
				  snap.oom_score_adj,
				  (uint64_t)pmm_total_frames());
	proc_fs_snap_release(&snap);

	len = snprintf(buf, count, "%llu\n", (unsigned long long)score);
	if (len < 0)
		return -1;
	if (len >= (int)count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	buf[len] = '\0';
	return len;
}

const struct proc_pid_entry *proc_fd_parse(const char *path, pid_t *pid_out,
					   int *fd_out)
{
	const struct proc_pid_entry *e;
	int fd;

	if (!path || !pid_out || !fd_out)
		return NULL;
	e = proc_pid_entry_of(path, pid_out);
	if (!e || !e->read_fd)
		return NULL;
	fd = atoi(strrchr(path, '/') + 1);
	if (fd < 0)
		return NULL;
	*fd_out = fd;
	return e;
}

int proc_fd_link_parse(const char *path, pid_t *pid_out, int *fd_out)
{
	const struct proc_pid_entry *e = proc_fd_parse(path, pid_out, fd_out);

	return e && e->read_fd == proc_pid_fd_link_target_read ? 0 : -ENOENT;
}

/* proc_jump_link() of fd/@fd of @task: where its file is, or that itself. */
static int proc_fd_jump(process_t *task, int fd, struct path *to,
			struct file **file)
{
	struct file *f = fget_task(task, fd);
	int ret = f ? file_get_path(f, to) : -ENOENT;

	if (ret == -EBADF)
	{
		*file = f;
		return 0;
	}
	if (f)
		fput(f);
	return ret;
}

static int proc_exe_jump(pid_t pid, struct path *to)
{
	proc_fs_snap_t snap;
	int ret;

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;
	/* A kernel thread runs no file (Linux proc_exe_link()). */
	ret = snap.mm && snap.mm->exe_file ?
		      file_get_path(snap.mm->exe_file, to) : -ENOENT;
	proc_fs_snap_release(&snap);
	return ret;
}

int proc_jump_link(const char *path, struct path *to, struct file **file)
{
	process_t *task __free(put_task) = NULL;
	const char *kind;
	pid_t pid;
	int ret;
	int fd;

	kind = proc_parse_path(path, &pid);
	if (!kind || (strcmp(kind, "exe_link") && strcmp(kind, "cwd_link") &&
		      strcmp(kind, "root_link") && strcmp(kind, "ns_link") &&
		      proc_fd_link_parse(path, &pid, &fd) != 0))
		return 1;
	ret = proc_access_path(path);
	if (ret != 0)
		return ret;
	task = proc_get_task(pid);
	if (!task)
		return -ENOENT;
	if (strcmp(kind, "ns_link") == 0)
		return ns_task_file(task, proc_ns_kind(strrchr(path, '/') + 1),
				    file);
	if (strcmp(kind, "exe_link") == 0)
		return proc_exe_jump(pid, to);
	if (strcmp(kind, "cwd_link") && strcmp(kind, "root_link"))
		return proc_fd_jump(task, fd, to, file);
	ret = kind[0] == 'c' ? get_fs_pwd(task, to) : get_fs_root(task, to);
	/* A place with no dentry is "/" from before anybody moved. */
	return ret == 0 && !to->dentry ? 1 : ret;
}

int proc_pid_fd_link_target_read(char *buf, size_t count, pid_t pid, int fd_num)
{
	process_t *proc __free(put_task) = proc_get_task(pid);
	struct file *f __free(fput) = proc ? fget_task(proc, fd_num) : NULL;

	if (!buf || count == 0)
		return -1;
	if (!f)
		return -ENOENT;

	return proc_file_name(f, buf, count);
}

int proc_pid_fdinfo_read(char *buf, size_t count, pid_t pid, int fd)
{
	process_t *proc __free(put_task) = proc_get_task(pid);
	files_struct_t *files = proc ? get_files_struct(proc) : NULL;
	struct file *f __free(fput) = files ? fget_task(proc, fd) : NULL;
	struct path path;
	int cloexec = files ? files_fd_cloexec(files, fd) : -EBADF;
	stat_t st;
	off_t pos;
	size_t off = 0;

	if (files)
		files_put(files);
	if (!f || cloexec < 0)
		return -ENOENT;
	/* Linux reads f_pos without its lock: a read in progress may move it. */
	pos = file_vfs(f) ? file_vfs(f)->pos : (off_t)f->offset;
	(void)file_get_path(f, &path);
	if (file_getattr(f, &st) != 0)
		st.st_ino = 0;
	(void)proc_append(buf, count, &off,
			  "pos:\t%lld\nflags:\t0%o\nmnt_id:\t%d\nino:\t%llu\n",
			  (long long)pos,
			  (unsigned int)(f->flags | (cloexec ? O_CLOEXEC : 0)),
			  path.mnt ? path.mnt->mnt_id : 0,
			  (unsigned long long)st.st_ino);
	path_put(&path);
	if (f->op->show_fdinfo && off + 1 < count)
	{
		int n = f->op->show_fdinfo(f, buf + off, count - off);

		if (n > 0)
			off += (size_t)n < count - off ? (size_t)n : count - off - 1;
	}
	return (int)off;
}

/*
 * Linux proc_cwd_link() / proc_root_link(): the name of the task's cwd
 * (@pwd) or root as the reader sees it.
 */
static int proc_pid_fs_link_target_read(char *buf, size_t count, pid_t pid,
					 int pwd)
{
	process_t *proc;
	struct path path;
	int len;

	proc = pid > 0 ? find_get_task_by_pid(pid) : process_get_current();
	if (!proc)
		return -ENOENT;
	/* A task without an fs_struct (a zombie) has no cwd (Linux ENOENT). */
	len = pwd ? get_fs_pwd(proc, &path) : get_fs_root(proc, &path);
	if (len == 0)
		len = d_path(&path, buf, count);
	path_put(&path);
	if (pid > 0)
		put_task_struct(proc);
	return len;
}

static int proc_pid_exe_link_target_read(char *buf, size_t count, pid_t pid)
{
	process_t *proc __free(put_task) = proc_get_task(pid);
	char *path;
	int len;

	if (!buf || count == 0)
		return -1;
	path = proc ? process_exe_path_dup(proc) : NULL;
	if (!path)
		return -ENOENT;
	len = snprintf(buf, count, "%s", path);
	kfree(path);
	if (len < 0)
		return -1;
	return (size_t)len < count ? len : (int)(count - 1);
}

#define PROC_ENVIRON_VARS_MAX 256
#define PROC_ENVIRON_ENTRY_MAX 4096

/*
 * Linux /proc/pid/environ reflects the process entry envp[] (live user memory),
 * not only the exec-time snapshot. OpenRC's proc mount test compares md5sum of
 * /proc/self/environ with VAR=a vs VAR=b — they must differ.
 */
static int proc_environ_read_live(const process_t *proc, char *buf, size_t count)
{
	uint64_t envp_array;
	size_t pos = 0;
	int i;

	if (!proc || proc->mode != USER_MODE || proc != process_get_current())
		return 0;

	envp_array = proc->exec_envp_user;
	if (!envp_array ||
	    !access_ok((const void *)(uintptr_t)envp_array, sizeof(uint64_t)))
		return 0;

	for (i = 0; i < PROC_ENVIRON_VARS_MAX; i++)
	{
		uint64_t str_ptr = 0;
		char entry[PROC_ENVIRON_ENTRY_MAX];
		long entry_len;
		const void *slot = (const void *)(uintptr_t)(envp_array +
							     (uint64_t)i *
							     sizeof(uint64_t));
		size_t len;

		if (copy_from_user(&str_ptr, slot, sizeof(str_ptr)) != 0)
			break;
		if (str_ptr == 0)
			break;
		entry_len = strncpy_from_user(entry,
					      (const char *)(uintptr_t)str_ptr,
					      sizeof(entry));
		if (entry_len < 0 || (size_t)entry_len == sizeof(entry))
			break;

		len = strlen(entry) + 1;
		if (pos + len > count)
		{
			memcpy(buf + pos, entry, count - pos);
			return (int)count;
		}
		memcpy(buf + pos, entry, len);
		pos += len;
	}

	return (int)pos;
}

int proc_pid_environ_read(char *buf, size_t count, pid_t pid)
{
	process_t *proc __free(put_task) = proc_get_task(pid);
	size_t len;
	char *blob;
	int live_len;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);
	if (!proc)
		return 0;
	live_len = proc_environ_read_live(proc, buf, count);
	if (live_len > 0)
		return live_len;
	blob = process_saved_environ_dup(proc, &len);
	if (!blob)
		return 0;
	if (len > count)
		len = count;
	memcpy(buf, blob, len);
	kfree(blob);
	return (int)len;
}

/* Linux auxv_read(): in the words of the program, whoever reads. */
int proc_pid_auxv_read(char *buf, size_t count, pid_t pid)
{
	process_t *proc __free(put_task) = proc_get_task(pid);
	mm_struct_t *mm = proc ? get_task_mm(proc) : NULL;
	uint64_t image[2 * MM_SAVED_AUXV_PAIRS];
	size_t len;

	if (!mm)
		return 0;
	len = mm_auxv(mm, image);
	mm_put(mm);
	if (len > count)
		len = count;
	memcpy(buf, image, len);
	return (int)len;
}

static int proc_readlink_finish(char *buf, size_t buflen, int len)
{
	if (len < 0)
		return len;
	if ((size_t)len >= buflen)
	{
		buf[buflen - 1] = '\0';
		return (int)(buflen - 1);
	}
	buf[len] = '\0';
	return len;
}

int proc_readlink(const char *path, char *buf, size_t buflen)
{
	pid_t pid;
	const char *name;
	const char *link;
	int fd_num;
	int len;

	if (!path || !buf || buflen == 0)
		return -EINVAL;

	link = proc_link_target(path);
	if (link)
		return proc_readlink_finish(buf, buflen, snprintf(buf, buflen, "%s", link));

	if (proc_fd_link_parse(path, &pid, &fd_num) == 0)
	{
		len = proc_pid_fd_link_target_read(buf, buflen, pid, fd_num);
		return proc_readlink_finish(buf, buflen, len);
	}

	name = proc_parse_path(path, &pid);
	if (!name)
		return -ENOENT;

	if (strcmp(name, "self_link") == 0)
	{
		if (!process_get_current())
			return -ENOENT;
		/* proc_parse_path() made sure this proc's namespace sees it. */
		len = snprintf(buf, buflen, "%d",
			       (int)task_pid_nr_ns(process_get_current(),
						   proc_pid_ns()));
		return proc_readlink_finish(buf, buflen, len);
	}

	if (strcmp(name, "exe_link") == 0)
	{
		len = proc_pid_exe_link_target_read(buf, buflen, pid);
		return proc_readlink_finish(buf, buflen, len);
	}

	if (strcmp(name, "ns_link") == 0)
	{
		process_t *task __free(put_task) = proc_get_task(pid);

		len = task ? ns_get_name(buf, buflen, task,
					 proc_ns_kind(strrchr(path, '/') + 1))
			   : -ENOENT;
		return proc_readlink_finish(buf, buflen, len);
	}

	if (strcmp(name, "cwd_link") == 0 || strcmp(name, "root_link") == 0)
	{
		len = proc_pid_fs_link_target_read(buf, buflen, pid,
						   name[0] == 'c');
		return proc_readlink_finish(buf, buflen, len);
	}

	return -ENOENT;
}

/* Generate /proc/[pid]/cmdline content (NUL-separated argv, Linux proc(5)). */
int proc_cmdline_read(char *buf, size_t count, pid_t pid)
{
	proc_fs_snap_t snap;
	size_t n;

	if (!buf || count == 0)
		return -1;

	memset(buf, 0, count);

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;

	if (!snap.cmdline_copy || snap.cmdline_len == 0)
	{
		proc_fs_snap_release(&snap);
		return 0;
	}

	n = snap.cmdline_len;
	if (n > count)
		n = count;
	memcpy(buf, snap.cmdline_copy, n);
	proc_fs_snap_release(&snap);

	if (n >= count && count > 0)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	return (int)n;
}
