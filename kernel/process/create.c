/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: create.c
 * Description: spawn/spawn_user/spawn_kernel and kernel stack allocation.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "process_internal.h"
#include <ir0/capability.h>
#include <ir0/fs_struct.h>
#include <ir0/nsproxy.h>
#include <ir0/idle.h>
#include <ir0/process_domains.h>
#include <ir0/sched.h>
#include <ir0/task_ops.h>
#include <ir0/timekeeping.h>
#include <ir0/user_namespace.h>

/*
 * spawn() creates a new process with an explicit mode (kernel vs user).
 * POSIX fork()/clone() live in fork.c: they build the child with
 * fork_process_create() and domain clones (mm, files, ...). They do not
 * call spawn() internally.
 *
 * __create_task() builds and publishes the task without queueing it; the
 * caller says whether it is the idle task, never its name. Every CPU's idle
 * task has pid 0 and is in no list (Linux init_idle_pids()): the first pid
 * handed out is init's, however many CPUs came up before it.
 */
static process_t *__create_task(void (*entry)(void), const char *name,
				process_mode_t mode, int idle)
{
	process_t *creator = process_get_current();
	process_t *proc;

	/* Boot starts tasks as nobody's children, free to run on any CPU. */
	if (is_idle_task(creator))
		creator = NULL;

	klog_debug_fmt("KERN", "spawn: begin %s", name);

	proc = alloc_task_struct();
	if (!proc) {
		klog_debug("KERN", "[ERROR] Failed to allocate process structure");
		return NULL;
	}

	/* The registry reference and the scheduler reference (D6). */
	refcount_set(&proc->usage, 2);

	/* Default unlimited resource limits (Linux RLIM_INFINITY = ~0ULL). */
	for (int ri = 0; ri < IR0_RLIM_NLIMITS; ri++)
	{
		proc->rlimits[ri].rlim_cur = (uint64_t)-1;
		proc->rlimits[ri].rlim_max = (uint64_t)-1;
	}
	/* Soft NOFILE is Linux INR_OPEN; the table grows up to the hard cap. */
	proc->rlimits[IR0_RLIMIT_NOFILE].rlim_cur = IR0_NOFILE_SOFT_DEFAULT;
	proc->rlimits[IR0_RLIMIT_NOFILE].rlim_max = IR0_NOFILE_CEILING;
	/* RLIMIT_STACK soft 8 MiB (Linux-like default). */
	proc->rlimits[3].rlim_cur = 8ULL * 1024ULL * 1024ULL;
	proc->rlimits[3].rlim_max = (uint64_t)-1;
	/* RLIMIT_MEMLOCK: Linux MLOCK_LIMIT, 8 MiB soft and hard. */
	proc->rlimits[8].rlim_cur = 8ULL * 1024ULL * 1024ULL;
	proc->rlimits[8].rlim_max = 8ULL * 1024ULL * 1024ULL;
	/* RLIMIT_CORE soft 0 (no dump by default). */
	proc->rlimits[4].rlim_cur = 0;
	proc->rlimits[4].rlim_max = (uint64_t)-1;
	/* No priority above the default without CAP_SYS_NICE (Linux). */
	proc->rlimits[IR0_RLIMIT_NICE].rlim_cur = 0;
	proc->rlimits[IR0_RLIMIT_NICE].rlim_max = 0;
	proc->rlimits[IR0_RLIMIT_RTPRIO].rlim_cur = 0;
	proc->rlimits[IR0_RLIMIT_RTPRIO].rlim_max = 0;
	/* Queued signals per user: Linux sets soft and hard alike. */
	proc->rlimits[IR0_RLIMIT_SIGPENDING].rlim_cur = IR0_SIGPENDING_DEFAULT;
	proc->rlimits[IR0_RLIMIT_SIGPENDING].rlim_max = IR0_SIGPENDING_DEFAULT;
	/* RLIMIT_AS remains unlimited soft/hard. */

	/* Basic process setup */
	proc->task.pid = idle ? 0 : process_get_next_pid();
	if (proc->task.pid < 0)
	{
		kfree(proc);
		return NULL;
	}
	proc->tgid = proc->task.pid;
	proc->sid = proc->task.pid;
	proc->pgid = proc->task.pid;
	proc->ppid = creator ? creator->tgid : 0;
	proc->parent_tid = creator ? creator->task.pid : 0;
	proc->start_boottime = ktime_get_ns();
	sched_fork(proc, NULL);
	proc->personality = 0; /* PER_LINUX */

	/* Explicit mode specification - no magic address detection */
	proc->mode = mode;

	/*
	 * The idle task reuses the active kernel address-space root (boot/kmain
	 * tables). Avoids
	 * remapping ~48MB of supervisor pages on every idle spawn (slow + PMM).
	 * Lowest sched band so priority pick never starves userspace (IRQ
	 * preempt is ring-3-only today).
	 */
	{
		mm_struct_t *mm = mm_create();

		if (!mm)
		{
			kfree(proc);
			return NULL;
		}

		if (idle)
		{
			uintptr_t kcr3 = paging_current_address_space();

			proc->sched_prio = 0;
			mm_init_root(mm, phys_to_virt(kcr3), 0);
			process_mm_bind(proc, mm);
			process_set_mm_root(proc, kcr3);
			klog_debug("KERN", "spawn: kernel mm root shared (idle)");
		}
		else
		{
			address_space_root_t root = process_mm_create_root();

			if (!root)
			{
				mm_put(mm);
				klog_debug("KERN", "[ERROR] Failed to create page directory for process");
				kfree(proc);
				return NULL;
			}
			mm_init_root(mm, root, 1);
			process_mm_bind(proc, mm);
			klog_debug("KERN", "spawn: page directory OK");
			process_set_mm_root(proc, (uint64_t)virt_to_phys(process_pgd(proc)));
		}
	}

	/* Inherit permissions from current process or default to root */
	if (creator) {
		proc->user_ns = get_user_ns(creator->user_ns);
		proc->uid = creator->uid;
		proc->gid = creator->gid;
		proc->euid = creator->euid;
		proc->egid = creator->egid;
		proc->suid = creator->suid;
		proc->sgid = creator->sgid;
		proc->no_new_privs = creator->no_new_privs;
		proc->dumpable = creator->dumpable;
		proc->cap_inheritable = creator->cap_inheritable;
		proc->cap_permitted = creator->cap_permitted;
		proc->cap_effective = creator->cap_effective;
		proc->cap_bset = creator->cap_bset;
		proc->cap_ambient = creator->cap_ambient;
		proc->securebits = creator->securebits;
		proc->timer_slack_ns = creator->timer_slack_ns;
		proc->default_timer_slack_ns = creator->timer_slack_ns;
		proc->cpu_affinity = creator->cpu_affinity;
		proc->at_secure = creator->at_secure;
		proc->umask = creator->umask;
	} else {
		proc->user_ns = get_user_ns(&init_user_ns);
		proc->uid = ROOT_UID;
		proc->gid = ROOT_GID;
		proc->euid = ROOT_UID;
		proc->egid = ROOT_GID;
		proc->suid = ROOT_UID;
		proc->sgid = ROOT_GID;
		proc->no_new_privs = 0;
		proc->dumpable = 1;
		cap_init_full(proc);
		proc->at_secure = 0;
		proc->timer_slack_ns = PROCESS_TIMER_SLACK_NS;
		proc->default_timer_slack_ns = PROCESS_TIMER_SLACK_NS;
		proc->cpu_affinity = ~0ULL;
		proc->umask = DEFAULT_UMASK;
	}

	/* Set command name */
	strncpy(proc->comm, name, sizeof(proc->comm) - 1);
	proc->comm[sizeof(proc->comm) - 1] = '\0';

	/* A program gives a user task its stack (exec_flush_mm()). */
	if (proc->mode == USER_MODE)
	{
		/* Setup stack pointer just below USER_STACK_TOP (stack grows down) */
		task_set_sp(&proc->task, USER_STACK_TOP - 16);
		task_set_frame_pointer(&proc->task, task_get_sp(&proc->task));
	}

	/* Setup task registers for clean start */
	task_set_ip(&proc->task, (uint64_t)entry);
	if (proc->mode == USER_MODE)
		task_set_flags(&proc->task, task_initial_user_status());
	else
		task_set_flags(&proc->task, task_initial_kernel_status());
	if (proc->mode == KERNEL_MODE)
		task_set_kernel_segments(&proc->task);
	else
		task_set_user_segments(&proc->task);

	/* Initialize file descriptor table */
	process_init_fd_table(proc);
	/* The creator's root and cwd, or "/" for the first tasks. */
	if (process_fs_clone(proc, creator, 0) != 0 ||
	    copy_namespaces(0, proc, creator) != 0)
		goto fail_proc;

	if (process_signals_init(proc) != 0)
		goto fail_proc;
	proc->robust_list = NULL;
	proc->compat_robust_list = 0;

	/* Private kernel stack for syscall/IRQ entry (see IR0_PROC_KSTACK_SIZE). */
	if (process_kernel_stack_alloc(proc) != 0)
	{
		klog_debug("KERN", "spawn: kernel stack alloc failed");
		if (process_mm_owns_tables(proc))
			process_unmap_user_pages_all(process_pgd(proc), NULL);
		goto fail_proc;
	}
	/*
	 * A kernel thread runs on that stack, over its guard page (Linux
	 * kernel threads, CONFIG_VMAP_STACK): too deep faults, it never writes
	 * over the heap.
	 */
	if (proc->mode == KERNEL_MODE)
	{
		task_set_sp(&proc->task, proc->kstack_top - 16);
		task_set_frame_pointer(&proc->task, task_get_sp(&proc->task));
	}

	/* Publish only after the process owns all mandatory resources. */
	if (!idle)
		process_registry_insert(proc);
	return proc;

fail_proc:
	exit_fs(proc);
	exit_task_namespaces(proc);
	process_signals_drop(proc);
	put_task_stack(proc);
	if (proc->mm)
	{
		mm_put(proc->mm);
		proc->mm = NULL;
	}
	kfree(proc);
	return NULL;
}

process_t *create_task(void (*entry)(void), const char *name,
		       process_mode_t mode)
{
	return __create_task(entry, name, mode, 0);
}

pid_t spawn(void (*entry)(void), const char *name, process_mode_t mode)
{
	process_t *proc;

	if (!entry || !name)
		return -1;
	proc = create_task(entry, name, mode);
	if (!proc)
		return -ENOMEM;
	wake_up_new_task(proc);
	return proc->task.pid;
}

process_t *fork_idle(unsigned int cpu)
{
	process_t *idle = __create_task(kernel_idle_loop, "idle", KERNEL_MODE, 1);

	if (idle)
		init_idle(idle, cpu);
	return idle;
}

/* Convenience wrapper for kernel-mode processes */
pid_t spawn_kernel(void (*entry)(void), const char *name)
{
	return spawn(entry, name, KERNEL_MODE);
}
