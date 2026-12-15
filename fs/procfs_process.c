/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * File: procfs_process.c
 * Description: /proc process, pid, fd-link, environ, status and comm entries.
 */

#include "procfs_internal.h"
#include <ir0/signals.h>
#include <ir0/console.h>
#include <ir0/fd_get.h>
#include <ir0/fs_struct.h>


/*
 * Snapshot scalar /proc fields and pin the address space while a read path
 * walks page tables. process_find_by_pid() drops the irq lock before return;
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
	int sched_prio;
	int nice;
	int kernel_thread;
	uint64_t rsslim;
	int threads;
	int no_new_privs;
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
	uint64_t utime;
	uint64_t stime;
	uint64_t cutime;
	uint64_t cstime;
	uint64_t nvcsw;
	uint64_t nivcsw;
	int state;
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
	uint64_t heap_end;
	uint64_t stack_start;
	uint64_t stack_size;
	struct mmap_region *mmap_list;
	mm_struct_t *mm;
} proc_fs_snap_t;

static int proc_fs_snap_acquire(pid_t pid, proc_fs_snap_t *snap)
{
	process_t *proc;
	uint64_t irqf;

	if (!snap)
		return -EINVAL;

	memset(snap, 0, sizeof(*snap));

	irqf = (uint64_t)irq_save();
	if (pid == -1)
		proc = process_get_current();
	else
		proc = process_find_by_pid(pid);

	if (!proc)
	{
		irq_restore((unsigned long)irqf);
		return -ENOENT;
	}

	strncpy(snap->comm, proc->comm, sizeof(snap->comm) - 1);
	snap->comm[sizeof(snap->comm) - 1] = '\0';
	snap->pid = proc->task.pid;
	snap->tgid = proc->tgid;
	snap->ppid = proc->ppid;
	snap->pgid = proc->pgid;
	snap->sid = proc->sid;
	snap->sched_prio = proc->sched_prio;
	snap->nice = proc->sched_nice;
	snap->kernel_thread = proc->mode == KERNEL_MODE;
	snap->rsslim = proc->rlimits[IR0_RLIMIT_RSS].rlim_cur;
	snap->start_boottime = proc->start_boottime;
	snap->cpu = proc->task.cpu;
	snap->utime = proc->utime;
	snap->stime = proc->stime;
	snap->cutime = proc->cutime;
	snap->cstime = proc->cstime;
	snap->nvcsw = proc->nvcsw;
	snap->nivcsw = proc->nivcsw;
	snap->state = (int)proc->state;
	snap->no_new_privs = (int)proc->no_new_privs;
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
			void (*handler)(int) = proc->sighand->handlers[sig];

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
	snap->fd_size = process_fd_span(proc);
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
	snap->uid = proc->uid;
	snap->gid = proc->gid;
	snap->euid = proc->euid;
	snap->egid = proc->egid;
	snap->suid = proc->suid;
	snap->sgid = proc->sgid;
	snap->ngroups = proc->ngroups;
	if (snap->ngroups > IR0_NGROUPS_MAX)
	{
		snap->ngroups = IR0_NGROUPS_MAX;
	}
	{
		unsigned int gi;

		for (gi = 0; gi < snap->ngroups; gi++)
		{
			snap->groups[gi] = proc->groups[gi];
		}
	}
	snap->oom_score_adj = process_oom_score_adj_get(proc);
	snap->cmdline_copy = NULL;
	snap->cmdline_len = 0;

	if (proc->saved_cmdline && proc->saved_cmdline_len > 0)
	{
		snap->cmdline_copy = kmalloc(proc->saved_cmdline_len);
		if (snap->cmdline_copy)
		{
			memcpy(snap->cmdline_copy, proc->saved_cmdline,
			       proc->saved_cmdline_len);
			snap->cmdline_len = proc->saved_cmdline_len;
		}
	}

	if (proc->mm)
	{
		snap->mm = mm_get(proc->mm);
		if (snap->mm)
		{
			snap->heap_start = snap->mm->heap_start;
			snap->heap_end = snap->mm->heap_end;
			snap->stack_start = snap->mm->stack_start;
			snap->stack_size = snap->mm->stack_size;
			snap->mmap_list = snap->mm->mmap_list;
		}
	}

	irq_restore((unsigned long)irqf);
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

	mm_put(snap->mm);
	snap->mm = NULL;
}

/*
 * /proc/ps: one line header then one line per process, tab-separated.
 * Header: PID\tPPID\tS\tUID\tCMD
 * State: R=runnable/running, S=sleeping(blocked), Z=zombie (§8).
 */
int proc_ps_read(char *buf, size_t count)
{
	typedef struct
	{
		pid_t pid;
		pid_t ppid;
		uid_t uid;
		char comm[16];
		int state;
	} proc_ps_row_t;

	proc_ps_row_t rows[64];
	int row_count = 0;
	process_t *p;
	uint64_t irqf;
	size_t off = 0;
	int n;
	int i;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	n = snprintf(buf, count, "PID\tPPID\tS\tUID\tCMD\n");
	if (n < 0)
		return -1;
	if (n >= (int)count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	off += (size_t)n;

	irqf = (uint64_t)irq_save();
	for (p = process_list; p && row_count < (int)(sizeof(rows) / sizeof(rows[0]));
	     p = p->next)
	{
		rows[row_count].pid = p->task.pid;
		rows[row_count].ppid = p->ppid;
		rows[row_count].uid = p->uid;
		rows[row_count].state = (int)p->state;
		strncpy(rows[row_count].comm, p->comm, sizeof(rows[row_count].comm) - 1);
		rows[row_count].comm[sizeof(rows[row_count].comm) - 1] = '\0';
		row_count++;
	}
	irq_restore((unsigned long)irqf);

	for (i = 0; i < row_count && off < count - 1; i++)
	{
		const char *state_str = "?";
		const char *name = rows[i].comm[0] ? rows[i].comm : "(none)";

		if (rows[i].state == PROCESS_ZOMBIE)
			state_str = "Z";
		else
		{
			switch (rows[i].state)
			{
			case PROCESS_READY:   state_str = "R"; break;
			case PROCESS_RUNNING: state_str = "R"; break;
			case PROCESS_BLOCKED: state_str = "S"; break;
			default:              state_str = "?"; break;
			}
		}

		n = snprintf(buf + off, count - off,
			     "%d\t%d\t%s\t%u\t%s\n",
			     (int)rows[i].pid, (int)rows[i].ppid, state_str,
			     (unsigned)rows[i].uid, name);
		if (n < 0)
			break;
		if (n >= (int)(count - off))
		{
			n = (int)(count - off) - 1;
			off += (size_t)n;
			break;
		}
		off += (size_t)n;
	}

	if (off < count)
		buf[off] = '\0';
	return (int)off;
}

/*
 * The entries of /proc/<pid> and of /proc/<pid>/task/<tid> (Linux
 * tid_base_stuff), and the kind proc_parse_path() returns for each.
 */
static const struct
{
	const char *name;
	const char *kind;
} proc_pid_entries[] = {
	{ "status", "status" },
	{ "comm", "comm" },
	{ "cmdline", "cmdline" },
	{ "stat", "stat" },
	{ "maps", "maps" },
	{ "statm", "statm" },
	{ "oom_score_adj", "oom_score_adj" },
	{ "oom_score", "oom_score" },
	{ "timerslack_ns", "timerslack_ns" },
	{ "fd", "fd_dir" },
	{ "environ", "environ" },
	{ "exe", "exe_link" },
	{ "cwd", "cwd_link" },
	{ "root", "root_link" },
};

#define PROC_PID_ENTRIES (sizeof(proc_pid_entries) / sizeof(proc_pid_entries[0]))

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
	process_t *p = process_find_by_pid(tid);

	return p && p->tgid == pid;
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
		if (strcmp(rest, proc_pid_entries[i].name) == 0)
			return proc_pid_entries[i].kind;
	}
	if (strncmp(rest, "fd/", 3) == 0 && proc_is_number(rest + 3, strlen(rest + 3)))
		return "fd_link";
	if (in_task || strncmp(rest, "task", 4) != 0)
		return NULL;
	if (rest[4] == '\0')
		return "task_dir";
	if (rest[4] != '/')
		return NULL;
	rest += 5;
	slash = strchr(rest, '/');
	tid = proc_parse_pid(rest, slash ? (size_t)(slash - rest) : strlen(rest));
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
		if (!process_get_current())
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
		*pid_out = pid;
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
	process_t *proc;
	unsigned long irqf;

	if (!uid || !gid)
		return -EINVAL;

	irqf = irq_save();
	if (pid == -1)
		proc = process_get_current();
	else
	{
		proc = process_list;
		while (proc && proc->task.pid != pid)
			proc = proc->next;
	}
	if (!proc)
	{
		irq_restore(irqf);
		return -ENOENT;
	}

	*uid = (uid_t)proc->euid;
	*gid = (gid_t)proc->egid;
	irq_restore(irqf);
	return 0;
}

int proc_access_path(const char *path, uid_t euid)
{
	pid_t pid;
	const char *filename;
	uid_t target_euid;
	gid_t target_egid;
	int rc;

	filename = proc_resolve_path(path, &pid);
	if (!filename)
		return -ENOENT;

	if (pid == -1 && strcmp(filename, "status") != 0)
		return 0;

	rc = proc_pid_get_owner(pid, &target_euid, &target_egid);
	if (rc != 0)
		return rc;
	(void)target_egid;

	/*
	 * Linux protects these files with PTRACE_MODE_READ_FSCREDS. IR0 does
	 * not yet model the complete ptrace/capability/namespace decision;
	 * approximate it with root-or-same-effective-UID.
	 */
	if ((strcmp(filename, "environ") == 0 ||
	     strcmp(filename, "maps") == 0 ||
	     strcmp(filename, "fd_dir") == 0 ||
	     strcmp(filename, "fd_link") == 0 ||
	     strcmp(filename, "exe_link") == 0 ||
	     strcmp(filename, "cwd_link") == 0 ||
	     strcmp(filename, "root_link") == 0) &&
	    euid != ROOT_UID && euid != target_euid)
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
           strcmp(filename, "task_dir") == 0 ||
           strcmp(filename, "self_link") == 0;
}

/*
 * The Vm and Rss figures of status, in kB. A MAP_SHARED file mapping is
 * file memory, a MAP_SHARED anonymous one shmem and the rest anonymous;
 * a private file page counts as anonymous (IR0 does not tell a clean
 * private file page from a copied one). VmData is the heap plus the
 * private writable mappings, as Linux's data_vm.
 */
struct proc_mem_kb
{
	uint64_t size;
	uint64_t rss;
	uint64_t rss_file;
	uint64_t rss_shmem;
	uint64_t data;
	uint64_t stk;
	uint64_t pte;
};

static void proc_mem_kb(const proc_fs_snap_t *snap, struct proc_mem_kb *m)
{
	const uint64_t kb = (uint64_t)IR0_MM_PAGE_SIZE / 1024ULL;
	const struct mmap_region *r;
	uint64_t heap = 0;
	uint64_t resident = 0;
	uint64_t tables = 0;

	memset(m, 0, sizeof(*m));
	if (snap->heap_end > snap->heap_start)
		heap = snap->heap_end - snap->heap_start;
	m->size = heap + snap->stack_size;
	m->data = heap;
	for (r = snap->mmap_list; r; r = r->next)
	{
		uint64_t pages = 0;

		m->size += (uint64_t)r->length;
		if (!(r->flags & MAP_SHARED) && (r->prot & PROT_WRITE))
			m->data += (uint64_t)r->length;
		if ((r->flags & MAP_SHARED) && snap->mm)
			pages = mm_count_resident_range(snap->mm,
							(uint64_t)(uintptr_t)r->addr,
							(uint64_t)r->length);
		if (r->flags & MAP_SHARED)
		{
			if (r->file_id)
				m->rss_file += pages * kb;
			else
				m->rss_shmem += pages * kb;
		}
	}
	if (snap->mm)
		mm_count_user_pages(snap->mm, &resident, &tables);
	m->size /= 1024ULL;
	m->data /= 1024ULL;
	m->stk = snap->stack_size / 1024ULL;
	m->rss = resident * kb;
	m->pte = tables * kb;
}

/* /proc/[pid]/status — Linux proc(5) lines (Name:, Uid:, ...). */
int proc_status_read(char *buf, size_t count, pid_t pid)
{
	proc_fs_snap_t snap;
	const char *state_str = "?";
	const char *state_paren = "unknown";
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

	switch (snap.state)
	{
		case PROCESS_READY:
		case PROCESS_RUNNING:
			state_str = "R";
			state_paren = "running";
			break;
		case PROCESS_BLOCKED:
			state_str = "S";
			state_paren = "sleeping";
			break;
		case PROCESS_ZOMBIE:
			state_str = "Z";
			state_paren = "zombie";
			break;
	}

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

	/* Linux proc(5) order. TracerPid stays 0: there is no ptrace attach. */
	len = snprintf(buf, count,
		       "Name:\t%s\n"
		       "Umask:\t%04o\n"
		       "State:\t%s (%s)\n"
		       "Tgid:\t%d\n"
		       "Pid:\t%d\n"
		       "PPid:\t%d\n"
		       "TracerPid:\t0\n"
		       "Uid:\t%d\t%d\t%d\t%d\n"
		       "Gid:\t%d\t%d\t%d\t%d\n"
		       "FDSize:\t%d\n"
		       "%s"
		       "VmSize:\t%8llu kB\n"
		       "VmRSS:\t%8llu kB\n"
		       "RssAnon:\t%8llu kB\n"
		       "RssFile:\t%8llu kB\n"
		       "RssShmem:\t%8llu kB\n"
		       "VmData:\t%8llu kB\n"
		       "VmStk:\t%8llu kB\n"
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
		       "voluntary_ctxt_switches:\t%llu\n"
		       "nonvoluntary_ctxt_switches:\t%llu\n",
		       snap.comm[0] ? snap.comm : "(none)",
		       snap.umask,
		       state_str, state_paren,
		       (int)snap.tgid,
		       (int)snap.pid, (int)snap.ppid,
		       (int)snap.uid, (int)snap.euid, (int)snap.suid,
		       (int)snap.uid,
		       (int)snap.gid, (int)snap.egid, (int)snap.sgid,
		       (int)snap.gid,
		       snap.fd_size,
		       groups_line,
		       (unsigned long long)mem.size,
		       (unsigned long long)mem.rss,
		       (unsigned long long)anon_kb,
		       (unsigned long long)mem.rss_file,
		       (unsigned long long)mem.rss_shmem,
		       (unsigned long long)mem.data,
		       (unsigned long long)mem.stk,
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
		       (unsigned long long)snap.nvcsw,
		       (unsigned long long)snap.nivcsw);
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

/* Linux PF_KTHREAD: ps brackets the names of kernel threads. */
#define IR0_PF_KTHREAD 0x00200000

/*
 * /proc/[pid]/stat — the 52 fields of proc(5), in order. Times are clock_t
 * (USER_HZ). Counters IR0 does not keep (page faults, guest time, the code
 * and argument bounds) are 0, as Linux prints them for a task it may not
 * inspect. Field 7 (tty_nr) is the /dev/console device id: IR0 exposes a
 * single console today, so every process on it shares that terminal, and
 * tpgid (8) is its foreground process group.
 */
int proc_pid_stat_read(char *buf, size_t count, pid_t pid)
{
	proc_fs_snap_t snap;
	const char *state_str = "?";
	int tty_nr = IR0_PROC_CONSOLE_TTY_NR;
	uint64_t vsize = 0;
	uint64_t rss = 0;
	int len;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;

	switch (snap.state)
	{
		case PROCESS_READY:   state_str = "R"; break;
		case PROCESS_RUNNING: state_str = "R"; break;
		case PROCESS_BLOCKED: state_str = "S"; break;
		case PROCESS_ZOMBIE:  state_str = "Z"; break;
	}

	if (snap.heap_end > snap.heap_start)
		vsize = snap.heap_end - snap.heap_start;
	vsize += snap.stack_size;
	{
		const struct mmap_region *r;

		for (r = snap.mmap_list; r; r = r->next)
			vsize += (uint64_t)r->length;
	}

	if (snap.mm)
		rss = mm_count_resident_user_pages(snap.mm);

	len = snprintf(buf, count,
		       "%d (%s) %s %d %d %d %d %d "            /*  1-8  */
		       "%u 0 0 0 0 %llu %llu %llu %llu %d %d %d " /*  9-20 */
		       "0 %llu %llu %llu %llu "                 /* 21-25 */
		       "0 0 0 0 0 "                             /* 26-30 */
		       "%llu %llu %llu %llu "                   /* 31-34 */
		       "0 0 0 %d %u 0 0 0 0 0 "                 /* 35-44 */
		       "0 0 %llu 0 0 0 0 0\n",                  /* 45-52 */
		       (int)snap.pid,
		       snap.comm[0] ? snap.comm : "none",
		       state_str,
		       (int)snap.ppid,
		       (int)snap.pgid,
		       (int)snap.sid,
		       tty_nr,
		       (int)ir0_console_get_fg_pgid(),
		       snap.kernel_thread ? IR0_PF_KTHREAD : 0u,
		       (unsigned long long)jiffies_to_clock_t(snap.utime),
		       (unsigned long long)jiffies_to_clock_t(snap.stime),
		       (unsigned long long)jiffies_to_clock_t(snap.cutime),
		       (unsigned long long)jiffies_to_clock_t(snap.cstime),
		       20 + snap.nice,                 /* 18: priority */
		       snap.nice,                      /* 19: nice */
		       snap.threads,                   /* 20: num_threads */
		       (unsigned long long)nsec_to_clock_t(snap.start_boottime),
		       (unsigned long long)vsize,      /* 23: vsize (bytes) */
		       (unsigned long long)rss,        /* 24: rss (pages) */
		       (unsigned long long)snap.rsslim,
		       (unsigned long long)snap.sig_pending,
		       (unsigned long long)snap.sig_blocked,
		       (unsigned long long)snap.sig_ignored,
		       (unsigned long long)snap.sig_caught,
		       /* 38: exit_signal; a thread signals no one. */
		       snap.pid == snap.tgid ? SIGCHLD : -1,
		       snap.cpu,                       /* 39: processor */
		       (unsigned long long)snap.heap_start); /* 47: start_brk */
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
 * /proc/[pid]/maps — Linux proc(5) layout:
 *   <start>-<end> <perms> <offset> <dev> <inode>    <pathname>
 *
 * IR0 emits the regions it actually tracks in mm_struct: the brk heap, the
 * demand-paged mmap regions (with their real prot/shared bits), and the user
 * stack. offset/dev/inode are 0/00:00/0 because user mappings are not backed
 * by on-disk inodes yet; nothing here is fabricated.
 */
int proc_pid_maps_read(char *buf, size_t count, pid_t pid)
{
	proc_fs_snap_t snap;
	const struct mmap_region *r;
	int len = 0;
	int n;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;

	if (snap.heap_end > snap.heap_start)
	{
		n = snprintf(buf + len, count - (size_t)len,
			     "%08llx-%08llx rw-p 00000000 00:00 0          [heap]\n",
			     (unsigned long long)snap.heap_start,
			     (unsigned long long)snap.heap_end);
		if (n > 0 && n < (int)(count - (size_t)len))
			len += n;
	}

	for (r = snap.mmap_list; r; r = r->next)
	{
		uint64_t start = (uint64_t)(uintptr_t)r->addr;
		uint64_t end = start + (uint64_t)r->length;
		char perms[5];

		perms[0] = (r->prot & PROT_READ) ? 'r' : '-';
		perms[1] = (r->prot & PROT_WRITE) ? 'w' : '-';
		perms[2] = (r->prot & PROT_EXEC) ? 'x' : '-';
		perms[3] = (r->flags & MAP_SHARED) ? 's' : 'p';
		perms[4] = '\0';

		n = snprintf(buf + len, count - (size_t)len,
			     "%08llx-%08llx %s 00000000 00:00 0\n",
			     (unsigned long long)start,
			     (unsigned long long)end, perms);
		if (n > 0 && n < (int)(count - (size_t)len))
			len += n;
		else
			break;
	}

	if (snap.stack_size > 0)
	{
		uint64_t sstart = snap.stack_start;
		uint64_t send = sstart + snap.stack_size;

		n = snprintf(buf + len, count - (size_t)len,
			     "%08llx-%08llx rw-p 00000000 00:00 0          [stack]\n",
			     (unsigned long long)sstart,
			     (unsigned long long)send);
		if (n > 0 && n < (int)(count - (size_t)len))
			len += n;
	}

	proc_fs_snap_release(&snap);
	buf[count - 1] = '\0';
	return len;
}

/*
 * /proc/[pid]/statm — Linux proc(5): size resident shared text lib data dt
 * (units are pages). IR0 reports real total virtual size and resident pages
 * from mm_struct; shared/text/lib/data/dt are 0 (no per-segment accounting).
 */
int proc_pid_statm_read(char *buf, size_t count, pid_t pid)
{
	proc_fs_snap_t snap;
	uint64_t vsize = 0;
	uint64_t size_pages;
	uint64_t rss = 0;
	int len;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;

	if (snap.heap_end > snap.heap_start)
		vsize = snap.heap_end - snap.heap_start;
	vsize += snap.stack_size;
	{
		const struct mmap_region *r;

		for (r = snap.mmap_list; r; r = r->next)
			vsize += (uint64_t)r->length;
	}
	if (snap.mm)
		rss = mm_count_resident_user_pages(snap.mm);

	size_pages = vsize / (uint64_t)IR0_MM_PAGE_SIZE;

	len = snprintf(buf, count, "%llu %llu 0 0 0 0 0\n",
		       (unsigned long long)size_pages,
		       (unsigned long long)rss);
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
 * /proc/[pid]/oom_score_adj write. Only the task itself or a privileged
 * (euid 0) task may change the bias, mirroring the Linux capability check.
 */
int proc_pid_oom_score_adj_write(pid_t pid, const char *buf, size_t count)
{
	process_t *target;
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

	if (pid == -1)
		pid = process_get_current()->task.pid;
	target = process_find_by_pid(pid);
	if (!target)
		return -ENOENT;
	if (target != process_get_current() && process_get_current()->euid != 0)
		return -EPERM;
	/*
	 * Linux requires CAP_SYS_RESOURCE to lower oom_score_adj. Without this
	 * check an unprivileged task can write -1000 to /proc/self and make
	 * itself permanently immune to global OOM selection.
	 */
	if (value < process_oom_score_adj_get(target) &&
	    process_get_current()->euid != 0)
		return -EPERM;

	rc = process_oom_score_adj_set(target, (int)value);
	if (rc != 0)
		return rc;
	return (int)count;
}

/*
 * /proc/[pid]/timerslack_ns — Linux proc(5): the task's timer slack in ns,
 * as prctl(PR_GET_TIMERSLACK) reports it.
 */
int proc_pid_timerslack_read(char *buf, size_t count, pid_t pid)
{
	process_t *target;
	int len;

	if (!buf || count == 0)
		return -EINVAL;
	if (pid == -1 && process_get_current())
		pid = process_get_current()->task.pid;
	target = process_find_by_pid(pid);
	if (!target)
		return -ENOENT;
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
	process_t *target;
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

	if (pid == -1)
		pid = process_get_current()->task.pid;
	target = process_find_by_pid(pid);
	if (!target)
		return -ESRCH;
	if (target != process_get_current() && process_get_current()->euid != 0)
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
	uint64_t resident = 0;
	uint64_t tables = 0;
	uint64_t score;
	int len;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	if (proc_fs_snap_acquire(pid, &snap) != 0)
		return -ENOENT;

	if (snap.mm)
		mm_count_user_pages(snap.mm, &resident, &tables);
	score = oom_badness_score(resident, tables, snap.oom_score_adj,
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

int proc_fd_snap_acquire(pid_t pid, proc_fd_snap_t *snap)
{
	process_t *proc;
	unsigned long irqf;

	if (!snap)
		return -EINVAL;

	memset(snap, 0, sizeof(*snap));

	irqf = irq_save();
	if (pid == -1)
		proc = process_get_current();
	else
	{
		proc = process_list;
		while (proc && proc->task.pid != pid)
			proc = proc->next;
	}

	if (proc && proc->files && files_struct_live(proc->files) &&
	    proc->files->fd_table && proc->files->max_fds > 0)
	{
		int span = proc->files->max_fds;
		fd_entry_t *copy = kmalloc(sizeof(*copy) * (size_t)span);

		if (copy)
		{
			memcpy(copy, proc->files->fd_table,
			       sizeof(*copy) * (size_t)span);
			snap->table = copy;
			snap->span = span;
			snap->valid = 1;
		}
	}
	irq_restore(irqf);
	return snap->valid;
}

void proc_fd_snap_release(proc_fd_snap_t *snap)
{
	if (!snap || !snap->table)
		return;
	kfree(snap->table);
	snap->table = NULL;
	snap->span = 0;
	snap->valid = 0;
}

int proc_fd_link_parse(const char *path, pid_t *pid_out, int *fd_out)
{
	const char *name;
	const char *fd_slash;
	int fd;

	if (!path || !pid_out || !fd_out)
		return -EINVAL;

	name = proc_parse_path(path, pid_out);
	if (!name || strcmp(name, "fd_link") != 0)
		return -ENOENT;

	fd_slash = strstr(path, "/fd/");
	if (!fd_slash)
		return -ENOENT;

	fd = atoi(fd_slash + 4);
	if (fd < 0 || fd >= IR0_NOFILE_CEILING)
		return -EINVAL;

	*fd_out = fd;
	return 0;
}

static int proc_fd_entry_target(const fd_entry_t *ent, char *buf, size_t count)
{
	if (!ent || !ent->in_use)
		return -ENOENT;

	if (fd_entry_path(ent)[0] != '\0')
		return snprintf(buf, count, "%s", fd_entry_path(ent));
	if (ent->is_pipe)
		return snprintf(buf, count, "[pipe]");
	if (ent->is_socket)
		return snprintf(buf, count, "[socket]");
	if (ent->is_epoll)
		return snprintf(buf, count, "[eventpoll]");
	if (ent->is_eventfd)
		return snprintf(buf, count, "[eventfd]");
	if (ent->is_timerfd)
		return snprintf(buf, count, "[timerfd]");
	if (ent->is_memfd)
		return snprintf(buf, count, "[memfd]");
	if (ent->is_devfs)
		return snprintf(buf, count, "[dev]");
	return snprintf(buf, count, "[anon]");
}

int proc_pid_fd_link_target_read(char *buf, size_t count, pid_t pid, int fd_num)
{
	proc_fd_snap_t snap;
	int len;

	if (!buf || count == 0)
		return -1;

	if (!proc_fd_snap_acquire(pid, &snap))
		return -ENOENT;

	if (fd_num < 0 || fd_num >= snap.span ||
	    !snap.table[fd_num].in_use)
	{
		proc_fd_snap_release(&snap);
		return -ENOENT;
	}

	len = proc_fd_entry_target(&snap.table[fd_num], buf, count);
	proc_fd_snap_release(&snap);
	if (len < 0)
		return len;
	if ((size_t)len >= count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	buf[len] = '\0';
	return len;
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

	proc = pid > 0 ? find_get_task_by_vpid(pid) : process_get_current();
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
	process_t *proc;
	unsigned long irqf;
	int len;

	if (!buf || count == 0)
		return -1;

	irqf = irq_save();
	if (pid == -1)
		proc = process_get_current();
	else
	{
		proc = process_list;
		while (proc && proc->task.pid != pid)
			proc = proc->next;
	}

	if (!proc || !proc->exe_path)
	{
		irq_restore(irqf);
		return -ENOENT;
	}

	len = snprintf(buf, count, "%s", proc->exe_path);
	irq_restore(irqf);
	if (len < 0)
		return -1;
	if ((size_t)len >= count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	buf[len] = '\0';
	return len;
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
	process_t *proc;
	char *blob;
	size_t blob_len;
	unsigned long irqf;
	int live_len;

	if (!buf || count == 0)
		return -1;

	memset(buf, 0, count);

	irqf = irq_save();
	if (pid == -1)
		proc = process_get_current();
	else
	{
		proc = process_list;
		while (proc && proc->task.pid != pid)
			proc = proc->next;
	}

	if (!proc)
	{
		irq_restore(irqf);
		return 0;
	}

	if (proc == process_get_current() && proc->mode == USER_MODE)
	{
		irq_restore(irqf);
		live_len = proc_environ_read_live(proc, buf, count);
		if (live_len > 0)
			return live_len;
		irqf = irq_save();
	}

	if (!proc->saved_environ || proc->saved_environ_len == 0)
	{
		irq_restore(irqf);
		return 0;
	}

	blob = proc->saved_environ;
	blob_len = proc->saved_environ_len;
	irq_restore(irqf);

	if (blob_len > count)
	{
		memcpy(buf, blob, count);
		return (int)count;
	}

	memcpy(buf, blob, blob_len);
	return (int)blob_len;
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
	int fd_num;
	int len;

	if (!path || !buf || buflen == 0)
		return -EINVAL;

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
		len = snprintf(buf, buflen, "%d", (int)process_get_current()->task.pid);
		return proc_readlink_finish(buf, buflen, len);
	}

	if (strcmp(name, "exe_link") == 0)
	{
		len = proc_pid_exe_link_target_read(buf, buflen, pid);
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
