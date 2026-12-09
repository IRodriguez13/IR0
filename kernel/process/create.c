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
#include <ir0/idle.h>
#include <ir0/process_domains.h>
#include <ir0/task_ops.h>

/*
 * spawn() creates a new process with an explicit mode (kernel vs user).
 * POSIX fork()/clone() live in fork.c: they build the child with
 * fork_process_create() and domain clones (mm, files, ...). They do not
 * call spawn() internally.
 *
 * create_task() builds and publishes the task without queueing it; the
 * caller says whether it is the idle task, never its name.
 */
static process_t *create_task(void (*entry)(void), const char *name,
			      process_mode_t mode, int idle)
{
	process_t *proc;

	klog_debug_fmt("KERN", "SERIAL: spawn: begin %s", name);

	proc = kmalloc(sizeof(process_t));
	if (!proc) {
		klog_debug("KERN", "[ERROR] Failed to allocate process structure\n");
		return NULL;
	}

	memset(proc, 0, sizeof(process_t));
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
	/* RLIMIT_CORE soft 0 (no dump by default). */
	proc->rlimits[4].rlim_cur = 0;
	proc->rlimits[4].rlim_max = (uint64_t)-1;
	/* Queued signals per user: Linux sets soft and hard alike. */
	proc->rlimits[IR0_RLIMIT_SIGPENDING].rlim_cur = IR0_SIGPENDING_DEFAULT;
	proc->rlimits[IR0_RLIMIT_SIGPENDING].rlim_max = IR0_SIGPENDING_DEFAULT;
	/* RLIMIT_AS remains unlimited soft/hard. */

	/* Basic process setup */
	proc->task.pid = process_get_next_pid();
	if (proc->task.pid < 0)
	{
		kfree(proc);
		return NULL;
	}
	proc->tgid = proc->task.pid;
	proc->sid = proc->task.pid;
	proc->pgid = proc->task.pid;
	proc->ppid = process_get_current() ? process_get_current()->task.pid : 0;
	proc->start_ticks = clock_get_tick_count();
	sched_fork(proc);
	proc->sched_prio = IR0_SCHED_PRIO_DEFAULT;
	proc->sched_nice = 0;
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
			klog_debug("KERN", "SERIAL: spawn: kernel mm root shared (idle)\n");
		}
		else
		{
			address_space_root_t root = process_mm_create_root();

			if (!root)
			{
				mm_put(mm);
				klog_debug("KERN", "[ERROR] Failed to create page directory for process\n");
				kfree(proc);
				return NULL;
			}
			mm_init_root(mm, root, 1);
			process_mm_bind(proc, mm);
			klog_debug("KERN", "SERIAL: spawn: page directory OK\n");
			process_set_mm_root(proc, (uint64_t)virt_to_phys(process_pgd(proc)));
		}
	}

	/* Inherit permissions from current process or default to root */
	if (process_get_current()) {
		proc->uid = process_get_current()->uid;
		proc->gid = process_get_current()->gid;
		proc->euid = process_get_current()->euid;
		proc->egid = process_get_current()->egid;
		proc->suid = process_get_current()->suid;
		proc->sgid = process_get_current()->sgid;
		proc->no_new_privs = process_get_current()->no_new_privs;
		proc->dumpable = process_get_current()->dumpable;
		proc->cap_inheritable = process_get_current()->cap_inheritable;
		proc->cap_permitted = process_get_current()->cap_permitted;
		proc->cap_effective = process_get_current()->cap_effective;
		proc->cap_bset = process_get_current()->cap_bset;
		proc->cap_ambient = process_get_current()->cap_ambient;
		proc->securebits = process_get_current()->securebits;
		proc->timer_slack_ns = process_get_current()->timer_slack_ns;
		proc->default_timer_slack_ns = process_get_current()->timer_slack_ns;
		proc->cpu_affinity = process_get_current()->cpu_affinity;
		proc->at_secure = process_get_current()->at_secure;
		proc->umask = process_get_current()->umask;
		strncpy(proc->cwd, process_get_current()->cwd, sizeof(proc->cwd) - 1);
		proc->cwd[sizeof(proc->cwd) - 1] = '\0';
		strncpy(proc->root, process_get_current()->root, sizeof(proc->root) - 1);
		proc->root[sizeof(proc->root) - 1] = '\0';
	} else {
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
		strncpy(proc->cwd, "/", sizeof(proc->cwd) - 1);
		proc->cwd[sizeof(proc->cwd) - 1] = '\0';
		strncpy(proc->root, "/", sizeof(proc->root) - 1);
		proc->root[sizeof(proc->root) - 1] = '\0';
	}
	if (proc->cwd[0] != '/')
	{
		strncpy(proc->cwd, "/", sizeof(proc->cwd) - 1);
		proc->cwd[sizeof(proc->cwd) - 1] = '\0';
	}
	if (proc->root[0] != '/')
	{
		strncpy(proc->root, "/", sizeof(proc->root) - 1);
		proc->root[sizeof(proc->root) - 1] = '\0';
	}
	
	/* Set command name */
	strncpy(proc->comm, name, sizeof(proc->comm) - 1);
	proc->comm[sizeof(proc->comm) - 1] = '\0';

	/* Create user stack in userspace (only for USER_MODE processes) */
	if (proc->mode == USER_MODE)
	{
		/* User stack: [USER_STACK_TOP - USER_STACK_SIZE, USER_STACK_TOP) */
		process_set_stack_layout(proc, USER_STACK_TOP - USER_STACK_SIZE,
					 USER_STACK_SIZE);

		/*
		 * Map under the kernel address-space root: map_user_region_in_directory()
		 * allocates translation tables from the kernel heap and must not run with
		 * the child root active.
		 */
		if (map_user_region_in_directory(process_pgd(proc), process_stack_start(proc), process_stack_size(proc), PAGE_RW) != 0)
		{
			klog_debug("KERN", "SERIAL: spawn: stack map failed\n");
			process_unmap_user_pages_all(process_pgd(proc), NULL);
			goto fail_proc;
		}
		klog_debug("KERN", "SERIAL: spawn: stack mapped\n");

		/* Setup stack pointer just below USER_STACK_TOP (stack grows down) */
		task_set_sp(&proc->task, USER_STACK_TOP - 16);
		task_set_frame_pointer(&proc->task, task_get_sp(&proc->task));
	}
	else
	{
		/* Kernel mode: allocate from kernel heap (existing behavior) */
		void *kstack = kmalloc(0x2000);

		if (!kstack)
		{
			if (process_mm_owns_tables(proc))
				process_unmap_user_pages_all(process_pgd(proc), NULL);
			goto fail_proc;
		}
		proc->stack = kstack;
		process_set_stack_layout(proc, (uint64_t)(uintptr_t)kstack, 0x2000);
		memset(kstack, 0, 0x2000);
		task_set_sp(&proc->task, process_stack_start(proc) + process_stack_size(proc) - 16);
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

	if (process_signals_init(proc) != 0)
		goto fail_proc;
	proc->robust_list = NULL;

	/* Private kernel stack for syscall/IRQ entry (see IR0_PROC_KSTACK_SIZE). */
	if (process_kernel_stack_alloc(proc) != 0)
	{
		klog_debug("KERN", "SERIAL: spawn: kernel stack alloc failed\n");
		if (!proc->stack && process_mm_owns_tables(proc))
			process_unmap_user_pages_all(process_pgd(proc), NULL);
		goto fail_proc;
	}

	/* Publish only after the process owns all mandatory resources. */
	process_registry_insert(proc);
	return proc;

fail_proc:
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

pid_t spawn(void (*entry)(void), const char *name, process_mode_t mode)
{
	process_t *proc;

	if (!entry || !name)
		return -1;
	proc = create_task(entry, name, mode, 0);
	if (!proc)
		return -ENOMEM;
	wake_up_new_task(proc);
	return proc->task.pid;
}

process_t *fork_idle(void)
{
	process_t *idle = create_task(kernel_idle_loop, "idle", KERNEL_MODE, 1);

	if (idle)
		init_idle(idle);
	return idle;
}

/* Convenience wrapper for user-mode processes */
pid_t spawn_user(void (*entry)(void), const char *name)
{
	return spawn(entry, name, USER_MODE);
}

/* Convenience wrapper for kernel-mode processes */
pid_t spawn_kernel(void (*entry)(void), const char *name)
{
	return spawn(entry, name, KERNEL_MODE);
}
