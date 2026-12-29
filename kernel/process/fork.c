/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fork.c
 * Description: Portable POSIX fork / clone_thread — transactional, ISA-agnostic.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "process_internal.h"
#include <ir0/clock.h>
#include <ir0/timekeeping.h>
#include <ir0/clone.h>
#include <ir0/sysv_sem.h>
#include <ir0/fork.h>
#include <ir0/fs_struct.h>
#include <ir0/nsproxy.h>
#include <ir0/pid_namespace.h>
#include <ir0/pidfd.h>
#include <ir0/process_limits.h>
#include <ir0/ptrace.h>
#include <ir0/task_access.h>
#include <ir0/process_domains.h>
#include <ir0/mm_struct.h>
#include <ir0/files_struct.h>
#include <ir0/ktm/checkpoint.h>
#include <ir0/ktm/fault.h>
#include <ir0/syscall_frame.h>
#include <string.h>
#include <ir0/spinlock.h>

static ir0_spinlock_t fork_link_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

/*
 * fork_child_destroy - free a child that fork never handed to the scheduler
 *
 * The one destructor for a partially built child (Linux copy_process()
 * bad_fork_* chain). Every handle starts NULL after the memset, and each
 * step below tolerates a handle that was never acquired, so it is correct
 * whatever construction stage failed.
 */
static void fork_child_destroy(process_t *child)
{
	if (!child)
		return;

	exit_ptrace(child);
	exit_sem(child);
	exit_files(child);
	exit_fs(child);
	exit_task_namespaces(child);
	detach_pid_ns(child);
	process_fork_destroy_child_mm(child);
	process_kernel_stack_free(child);
	process_signals_drop(child);
	process_saved_environ_clear(child);
	process_saved_cmdline_clear(child);
	(void)process_set_exe_path(child, NULL);
	kfree(child);
}

/*
 * Transactional child construction — no memcpy(process_t). Each domain is
 * cloned explicitly; resource handles start NULL until their phase succeeds.
 */
static process_t *fork_process_create(process_t *parent, pid_t *child_pid_out,
				     unsigned long clone_flags)
{
	process_t *child;
	pid_t child_pid;

	if (!parent || !child_pid_out)
		return NULL;

	if (KTM_FAULT_HIT("process.fork_alloc"))
		return NULL;

	if ((uint32_t)process_live_count() >= process_limit_get())
		return NULL;

	child = alloc_task_struct();
	if (!child)
		return NULL;

	/* The registry reference and the scheduler reference (D6). */
	refcount_set(&child->usage, 2);

	child_pid = process_get_next_pid();
	if (child_pid < 0)
	{
		kfree(child);
		return NULL;
	}
	child->task.priority = parent->task.priority;
	child->task.state = TASK_READY;
	child->oom_score_adj = parent->oom_score_adj;
	child->oom_score_adj_min = parent->oom_score_adj_min;
	/* Linux cgroup_css_set_fork(): CLONE_INTO_CGROUP, else the parent. */
	child->cgroup = parent->cgroup_into ?
			(uint16_t)(parent->cgroup_into - 1) : parent->cgroup;
	/* Linux copy_process(): the default becomes the parent's slack. */
	child->timer_slack_ns = parent->timer_slack_ns;
	child->default_timer_slack_ns = parent->timer_slack_ns;
	child->cpu_affinity = parent->cpu_affinity;
	child->mempolicy = parent->mempolicy;
	task_context_clone(&child->task.arch, &parent->task.arch);
	child->start_boottime = ktime_get_ns();
	process_tls_set(child, process_tls_get(parent));

	/* Each fault point fires after its domain acquired its resources. */
	if (process_rel_init_child(child, parent, child_pid) < 0 ||
	    process_cred_clone(child, parent) < 0 ||
	    copy_user_ns(clone_flags, child) < 0 ||
	    KTM_FAULT_HIT("process.fork_cred") ||
	    process_session_attrs_clone(child, parent) < 0 ||
	    KTM_FAULT_HIT("process.fork_session_attrs") ||
	    process_fs_clone(child, parent, clone_flags) < 0 ||
	    copy_namespaces(clone_flags, child, parent) < 0 ||
	    attach_pid_ns(child, child->nsproxy->pid_ns_for_children) < 0 ||
	    process_signals_clone(child, parent, clone_flags) < 0 ||
	    copy_semundo(child, parent, clone_flags) < 0 ||
	    KTM_FAULT_HIT("process.fork_signals") ||
	    process_mm_cursor_clone(child, parent) < 0 ||
	    KTM_FAULT_HIT("process.fork_mm_cursor"))
	{
		fork_child_destroy(child);
		return NULL;
	}

	/* Last: nothing after it fails, so the tracer only sees real tasks. */
	if (ptrace_init_task(child, parent, clone_flags) < 0)
	{
		fork_child_destroy(child);
		return NULL;
	}

	/* Kstack mapping follows child address-space-root creation. */

	*child_pid_out = child_pid;
	return child;
}

static int fork_child_mm_create(process_t *child, process_t *parent)
{
	mm_struct_t *mm;

	if (!child || !parent)
		return -ENOMEM;

	if (KTM_FAULT_HIT("process.fork_mm"))
		return -ENOMEM;

	mm = mm_create();
	if (!mm)
		return -ENOMEM;

	{
		address_space_root_t root = process_mm_create_root();

		if (!root)
		{
			mm_put(mm);
			return -ENOMEM;
		}
		mm_init_root(mm, root, 1);
	}
	if (parent->mm)
	{
		int ret = mm_context_dup(mm, parent->mm);

		if (ret < 0)
		{
			mm_put(mm);
			return ret;
		}
		mmap_write_lock(parent->mm);
		mm->task_size = parent->mm->task_size;
		mm->heap_start = parent->mm->heap_start;
		mm->heap_end = parent->mm->heap_end;
		mm->stack_start = parent->mm->stack_start;
		mm->stack_size = parent->mm->stack_size;
		mm->layout = parent->mm->layout;
		memcpy(mm->saved_auxv, parent->mm->saved_auxv,
		       sizeof(mm->saved_auxv));
		if (parent->mm->exe_file)
			mm->exe_file = get_file(parent->mm->exe_file);
		mmap_write_unlock(parent->mm);
	}
	process_mm_bind(child, mm);
	process_set_mm_root(child, (uint64_t)virt_to_phys(process_pgd(child)));

	if (KTM_FAULT_HIT("process.fork_page_directory"))
	{
		process_fork_destroy_child_mm(child);
		return -ENOMEM;
	}
	return 0;
}

/*
 * The pages and the VMA list of @parent for @child (Linux dup_mmap()): the
 * tables share the parent's user frames as COW. No thread of the parent
 * maps or faults meanwhile.
 */
static int fork_dup_mmap(process_t *child, process_t *parent)
{
	struct mmap_region *mmap_list;
	int ret;

	if (KTM_FAULT_HIT("process.fork_cow") ||
	    copy_process_memory(parent, child) != 0)
		return -ENOMEM;
	if (KTM_FAULT_HIT("process.fork_mmap_clone"))
		return -ENOMEM;
	ret = process_clone_mmap_list(process_mmap_list(parent), &mmap_list);
	if (ret != 0)
		return ret;
	process_mm_set_mmap_list(child, mmap_list);
	return 0;
}

static int fork_copy_mm(process_t *child, process_t *parent)
{
	int ret;

	if (parent->mm)
		mmap_write_lock(parent->mm);
	ret = fork_dup_mmap(child, parent);
	if (parent->mm)
		mmap_write_unlock(parent->mm);
	return ret;
}

/*
 * List @child, that @parent forked. -EINTR, and not listed, when the process
 * of @parent is being killed: nobody would tell the child.
 */
static int fork_link_child(process_t *child, process_t *parent)
{
	uint64_t irq_flags = process_registry_lock();
	int ret = 0;

	if (signal_group_dying(parent))
	{
		ret = -EINTR;
	}
	else
	{
		if (child->tgid == parent->tgid)
		{
			/* A stop that came before it was listed is its stop too. */
			child->jobctl_stop_pending = parent->jobctl_stop_pending;
		}
		else
		{
			/* setpgid(2) of another process may have moved @parent. */
			child->pgid = parent->pgid;
			child->sid = parent->sid;
			signal_inherit_delayed(child, parent->fork_delayed);
		}
		copy_seccomp(child, parent);
		process_link(child);
	}
	parent->fork_pid = 0;
	parent->fork_delayed = 0;
	process_registry_unlock(irq_flags);
	return ret;
}

static int fork_attach_pending_child(process_t *child, process_t *parent)
{
	int ret;

	if (!child || !parent)
		return -EINVAL;

	if (KTM_FAULT_HIT("process.fork_enqueue"))
		return -ENOMEM;

	ret = fork_link_child(child, parent);
	if (ret != 0)
		return ret;

	/*
	 * READY but not queued, as sched_fork() left it (Linux TASK_NEW): no
	 * wakeup starts it, only wake_up_new_task(). A signal stays pending
	 * until the child first runs.
	 *
	 * The slot owns a reference until the wake (Linux holds the new task
	 * across wake_up_new_task() the same way): a kill and a sibling
	 * thread's wait4 may release the child before the parent's fork exit.
	 */
	get_task_struct(child);
	parent->fork_pending_child = child;
	return 0;
}

void process_fork_wake_pending(process_t *parent)
{
	process_t *child;

	if (!parent)
		return;

	child = parent->fork_pending_child;
	if (!child)
		return;

	parent->fork_pending_child = NULL;
	wake_up_new_task(child);
	put_task_struct(child);
}

void process_fork_abort_pending_on_exit(process_t *parent)
{
	process_t *child;
	uint64_t irq_flags;

	if (!parent)
		return;

	irq_flags = ir0_spin_lock_irqsave(&fork_link_lock);
	child = parent->fork_pending_child;
	parent->fork_pending_child = NULL;
	ir0_spin_unlock_irqrestore(&fork_link_lock, irq_flags);

	if (!child)
		return;

	/*
	 * Parent died before fork syscall exit woke the child (signal/kill
	 * race). Linux still runs the child; reparent happens separately.
	 */
	wake_up_new_task(child);
	put_task_struct(child);
}

static void fork_rollback(process_t *child, pid_t child_pid, int enqueued)
{
	(void)child_pid;

	if (!child)
		return;

	if (enqueued)
	{
		process_t *parent = process_get_current();

		if (parent && parent->fork_pending_child == child)
		{
			parent->fork_pending_child = NULL;
			put_task_struct(child);
		}

		(void)process_remove_from_list(child);
		/* Someone may still hold it from the list: the last put frees it. */
		put_task_struct(child);
		put_task_struct(child);
		return;
	}

	fork_child_destroy(child);
}

/*
 * Linux copy_thread: the child has the parent's frame, and if clone() passed
 * a child stack it resumes with that RSP. A clone wrapper may store data on the new stack for the child
 * to pop (the thread function and its argument). Ignoring the stack makes
 * such a child pop the parent's return address and #SS on attr->__flags (SS:%rbp).
 */
static void fork_child_set_frame(process_t *child, const process_t *parent,
				 void *stack)
{
	uint64_t sp;

	child->syscall_frame = parent->syscall_frame;
	/* The step of the parent is not its child's (Linux copy_process()). */
	user_disable_single_step(child);
	if (!stack)
		return;

	sp = (uint64_t)(uintptr_t)stack;
	syscall_frame_set_sp(&child->syscall_frame, sp);
	task_set_sp(&child->task, sp);
	task_clear_frame_pointer(&child->task);
}

/*
 * fork() — clone address space (COW), files, and arrange parent/child returns
 * via arch_fork_* hooks. Child is not runnable until process_fork_wake_pending.
 *
 * Nothing from fork_process_create() to the attach sleeps or touches user
 * memory (no-preempt syscalls, polled reclaim I/O), and a fatal signal to a
 * running parent stays pending, so the parent cannot die while the half-built
 * child lives only in this frame. A sleep added here needs an unwind.
 */
pid_t fork(void)
{
	return fork_with_stack(NULL, SIGCHLD);
}

pid_t fork_with_stack(void *child_stack, unsigned long clone_flags)
{
	process_t *parent = process_get_current();
	process_t *child;
	pid_t child_pid;
	int ret;

	if (!parent)
		return -1;

	child = fork_process_create(parent, &child_pid, clone_flags);
	if (!child)
		return -ENOMEM;

	/*
	 * CLONE_VM without CLONE_THREAD (clone_thread owns that pair) shares
	 * the parent's mm. fork() passes flags 0 and still copies.
	 */
	if (clone_flags & CLONE_VM)
	{
		if (process_mm_share(child, parent) < 0)
		{
			fork_rollback(child, child_pid, 0);
			return -ENOMEM;
		}
		process_set_mm_root(child, process_mm_root(parent));
	}
	else if (fork_child_mm_create(child, parent) != 0)
	{
		fork_rollback(child, child_pid, 0);
		return -ENOMEM;
	}

	if (process_kernel_stack_alloc(child) != 0 ||
	    KTM_FAULT_HIT("process.fork_kstack"))
	{
		fork_rollback(child, child_pid, 0);
		return -ENOMEM;
	}

	ret = clone_flags & CLONE_VM ? 0 : fork_copy_mm(child, parent);
	if (ret < 0)
	{
		fork_rollback(child, child_pid, 0);
		return ret;
	}

	if (KTM_FAULT_HIT("process.fork_files") ||
	    copy_files(clone_flags, child, parent) != 0)
	{
		fork_rollback(child, child_pid, 0);
		return -ENOMEM;
	}

	process_set_mm_root(child, (uint64_t)virt_to_phys(process_pgd(child)));
	child->task.pid = child_pid;
	process_tls_set(child, process_tls_get(parent));

	/*
	 * Child ISA setup before visibility. Parent return must NOT run until
	 * attach succeeds — otherwise enqueue fault leaves parent irreversibly
	 * mutated (§5).
	 */
	if (parent->mode == USER_MODE)
	{
		if (KTM_FAULT_HIT("process.fork_arch_child"))
		{
			fork_rollback(child, child_pid, 0);
			return -ENOMEM;
		}
		ret = fork_prepare_child_return(child, parent);
		if (ret < 0)
		{
			fork_rollback(child, child_pid, 0);
			return ret;
		}
		fork_child_set_frame(child, parent, child_stack);
	}

	ret = fork_attach_pending_child(child, parent);
	if (ret != 0)
	{
		fork_rollback(child, child_pid, 0);
		return ret;
	}

	/* Fails after the registry insert, before the parent is touched. */
	if (KTM_FAULT_HIT("process.fork_published"))
	{
		fork_rollback(child, child_pid, 1);
		return -ENOMEM;
	}

	if (parent->mode == USER_MODE)
	{
		ret = fork_prepare_parent_return(parent, child_pid);
		if (ret < 0)
		{
			fork_rollback(child, child_pid, 1);
			return ret;
		}
	}

	KTM_CHECKPOINT(KTM_CP_PROCESS_FORK);
	return child_pid;
}

#define VFORK_LINK_MAX 16

struct vfork_link
{
	process_t *parent;
	process_t *child;
};

static struct vfork_link vfork_links[VFORK_LINK_MAX];

static struct vfork_link *vfork_link_find_child(const process_t *child)
{
	int i;

	if (!child)
		return NULL;
	for (i = 0; i < VFORK_LINK_MAX; i++)
	{
		if (vfork_links[i].child == child)
			return &vfork_links[i];
	}
	return NULL;
}

static struct vfork_link *vfork_link_find_parent(const process_t *parent)
{
	int i;

	if (!parent)
		return NULL;
	for (i = 0; i < VFORK_LINK_MAX; i++)
	{
		if (vfork_links[i].parent == parent)
			return &vfork_links[i];
	}
	return NULL;
}

int process_vfork_link(process_t *parent, process_t *child)
{
	int i;
	uint64_t irq_flags;

	if (!parent || !child)
		return -EINVAL;

	irq_flags = ir0_spin_lock_irqsave(&fork_link_lock);
	for (i = 0; i < VFORK_LINK_MAX; i++)
	{
		if (!vfork_links[i].parent && !vfork_links[i].child)
		{
			vfork_links[i].parent = parent;
			vfork_links[i].child = child;
			ir0_spin_unlock_irqrestore(&fork_link_lock, irq_flags);
			return 0;
		}
	}
	ir0_spin_unlock_irqrestore(&fork_link_lock, irq_flags);
	return -EAGAIN;
}

int process_vfork_parent_blocked(const process_t *parent)
{
	uint64_t irq_flags = ir0_spin_lock_irqsave(&fork_link_lock);
	int blocked = vfork_link_find_parent(parent) != NULL;

	ir0_spin_unlock_irqrestore(&fork_link_lock, irq_flags);
	return blocked;
}

void process_vfork_complete(process_t *child)
{
	struct vfork_link *link;
	process_t *parent;
	uint64_t irq_flags;

	if (!child)
		return;

	/*
	 * The wake is under the lock: a parent that dies takes itself out of
	 * the link there first, so the one found here is still a task.
	 */
	irq_flags = ir0_spin_lock_irqsave(&fork_link_lock);
	link = vfork_link_find_child(child);
	if (link)
	{
		parent = link->parent;
		link->parent = NULL;
		link->child = NULL;
		if (parent && parent->lifecycle == PROCESS_LIFECYCLE_ALIVE)
			wake_up_process(parent);
	}
	ir0_spin_unlock_irqrestore(&fork_link_lock, irq_flags);
}

void process_mm_release_on_exit(process_t *dying)
{
	struct vfork_link *link;
	uint64_t irq_flags;
	mm_struct_t *mm;
	uintptr_t user_root;
	uintptr_t kernel_root;

	if (!dying)
		return;

	process_vfork_complete(dying);

	irq_flags = ir0_spin_lock_irqsave(&fork_link_lock);
	link = vfork_link_find_parent(dying);
	if (link)
	{
		link->parent = NULL;
		link->child = NULL;
	}
	ir0_spin_unlock_irqrestore(&fork_link_lock, irq_flags);

	/*
	 * Linux kernel/exit.c exit_mm(): drop current->mm before mmput, and
	 * stop walking those tables first. IR0 is UP, so activate the pinned
	 * kernel root instead of enter_lazy_tlb(). If that root is missing
	 * or is the user root itself, keep the mm for a later reap — mm_put
	 * must not destroy the live TTBR/CR3.
	 */
	mm = dying->mm;
	if (!mm)
		return;
	user_root = mm->page_directory ? virt_to_phys(mm->page_directory) : 0;
	if (user_root && paging_current_address_space() == user_root)
	{
		kernel_root = paging_kernel_address_space();
		if (!kernel_root || kernel_root == user_root)
			return;
		paging_activate_address_space(kernel_root);
	}
	process_mm_bind(dying, NULL);
	mm_put(mm);
}

/*
 * vfork() — share mm, run the child immediately, block the parent until the
 * child calls process_vfork_complete() from exec or _exit.
 */
pid_t vfork_process(void *child_stack, unsigned long clone_flags,
		    struct file *pidfile)
{
	process_t *parent = process_get_current();
	process_t *child;
	pid_t child_pid;
	int ret;

	if (!parent)
		return -ESRCH;
	if (!parent->mm)
		return -ENOMEM;

	/* vfork(2) passes CLONE_VFORK|CLONE_VM; CLONE_SIGHAND shares the table. */
	child = fork_process_create(parent, &child_pid, clone_flags);
	if (!child)
		return -ENOMEM;

	if (process_mm_share(child, parent) < 0)
	{
		fork_rollback(child, child_pid, 0);
		return -ENOMEM;
	}
	process_set_mm_root(child, process_mm_root(parent));

	if (process_kernel_stack_alloc(child) != 0)
	{
		fork_rollback(child, child_pid, 0);
		return -ENOMEM;
	}

	if (copy_files(clone_flags, child, parent) != 0)
	{
		fork_rollback(child, child_pid, 0);
		return -ENOMEM;
	}

	child->task.pid = child_pid;
	process_tls_set(child, process_tls_get(parent));

	if (parent->mode == USER_MODE)
	{
		ret = fork_prepare_child_return(child, parent);
		if (ret < 0)
		{
			fork_rollback(child, child_pid, 0);
			return ret;
		}
		fork_child_set_frame(child, parent, child_stack);
		ret = fork_prepare_parent_return(parent, child_pid);
		if (ret < 0)
		{
			fork_rollback(child, child_pid, 0);
			return ret;
		}
	}

	if (process_vfork_link(parent, child) != 0)
	{
		fork_rollback(child, child_pid, 0);
		return -EAGAIN;
	}
	ret = fork_link_child(child, parent);
	if (ret != 0)
	{
		process_vfork_complete(child);
		fork_rollback(child, child_pid, 0);
		return ret;
	}

	if (pidfile)
		pidfd_bind(pidfile, child);
	wake_up_new_task(child);
	if (parent->ptrace)
		ptrace_report_clone(parent, pid_vnr(child_pid));
	/*
	 * Linux wait_for_vfork_done(): the child uses this memory, so only a
	 * fatal signal ends the wait. Any other one is taken afterwards.
	 */
	for (;;)
	{
		/* Blocked before the test: the child's end wakes it. */
		set_current_state(PROCESS_BLOCKED);
		if (!process_vfork_parent_blocked(parent) ||
		    (signal_pending_set(parent) & SIGNAL_MASK(SIGKILL)))
			break;
		schedule();
	}
	__set_current_state(PROCESS_RUNNING);
	if (parent->ptrace)
		ptrace_report_vfork_done(parent, child_pid);

	KTM_CHECKPOINT(KTM_CP_PROCESS_FORK);
	return child_pid;
}

/*
 * clone_thread — CLONE_VM|CLONE_THREAD (+ optional CLONE_FILES / SETTLS / tid).
 */
pid_t clone_thread(unsigned long flags, void *stack, int *parent_tid,
		   int *child_tid, unsigned long tls)
{
	process_t *parent = process_get_current();
	process_t *child;
	pid_t child_pid;
	uintptr_t child_sp;
	int ret;

	if (!parent)
		return -ESRCH;
	if (!(flags & CLONE_THREAD) || !(flags & CLONE_VM))
		return -EINVAL;
	if (!stack)
		return -EINVAL;

	child = fork_process_create(parent, &child_pid, flags);
	if (!child)
		return -ENOMEM;

	if (process_mm_share(child, parent) < 0)
	{
		fork_rollback(child, child_pid, 0);
		return -ENOMEM;
	}
	process_set_mm_root(child, process_mm_root(parent));
	child->tgid = parent->tgid;
	child->ppid = parent->ppid;
	child->parent_tid = 0;

	if (process_kernel_stack_alloc(child) != 0)
	{
		fork_rollback(child, child_pid, 0);
		return -ENOMEM;
	}

	process_tls_set(child, process_tls_get(parent));

	if (copy_files(flags, child, parent) != 0)
	{
		fork_rollback(child, child_pid, 0);
		return -ENOMEM;
	}

	child_sp = (uintptr_t)stack;
	child->task.pid = child_pid;

	if (parent->mode == USER_MODE)
	{
		int cret;

		if (KTM_FAULT_HIT("process.fork_arch_child"))
		{
			fork_rollback(child, child_pid, 0);
			return -ENOMEM;
		}
		cret = fork_prepare_child_return(child, parent);
		if (cret < 0)
		{
			fork_rollback(child, child_pid, 0);
			return cret;
		}
		fork_child_set_frame(child, parent, (void *)child_sp);
	}
	else
	{
		task_set_sp(&child->task, (uint64_t)child_sp);
		task_clear_frame_pointer(&child->task);
	}

	/* After the parent's registers, over which it goes. */
	if (flags & CLONE_SETTLS)
	{
		int tls_ret = process_set_tls(child, tls);

		if (tls_ret < 0 && tls_ret != -EOPNOTSUPP)
		{
			fork_rollback(child, child_pid, 0);
			return tls_ret;
		}
		if (tls_ret == -EOPNOTSUPP)
			process_tls_set(child, tls);
	}

	if (flags & CLONE_PARENT_SETTID && parent_tid)
	{
		int tid = (int)task_pid_vnr(child);

		(void)copy_to_user(parent_tid, &tid, sizeof(tid));
	}
	if (flags & CLONE_CHILD_SETTID && child_tid)
	{
		int tid = (int)task_pid_vnr(child);

		(void)copy_to_user(child_tid, &tid, sizeof(tid));
	}
	if (flags & CLONE_CHILD_CLEARTID && child_tid)
		child->set_tid_ptr = child_tid;

	ret = fork_attach_pending_child(child, parent);
	if (ret != 0)
	{
		fork_rollback(child, child_pid, 0);
		return ret;
	}

	if (parent->mode == USER_MODE)
	{
		int pret = fork_prepare_parent_return(parent, child_pid);

		if (pret < 0)
		{
			fork_rollback(child, child_pid, 1);
			return pret;
		}
	}

	return child_pid;
}
