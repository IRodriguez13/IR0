/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: exec.c
 * Description: execve(2)/execveat(2): argument and environment copy, shared
 * mm detach and FD_CLOEXEC close before image replace.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/process.h>
#include <ir0/mm_struct.h>
#include <ir0/paging.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/vfs.h>
#include <ir0/sysv_shm.h>
#include <ir0/copy_user.h>
#include <ir0/elf_loader.h>
#include <ir0/files_struct.h>
#include <ir0/kmem.h>
#include <ir0/ktm/checkpoint.h>
#include <ir0/ktm/klog.h>
#include <ir0/mm_port.h>
#include <ir0/path_user.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/context.h>
#include <ir0/oops.h>
#include <string.h>
#include "fs_syscalls_internal.h"

/*
 * Linux fs/exec.c copy_strings(): one string, NUL included, may be
 * MAX_ARG_STRLEN (32 pages) long, and argv and envp share a bounded
 * argument space that also pays for their pointers (bprm_stack_limits());
 * overflowing either is E2BIG. There is no count limit of its own
 * (MAX_ARG_STRINGS is 0x7fffffff). IR0's space is 128 KiB so the copies
 * also fit the saved /proc cmdline and environ blobs. Each string is its
 * own heap block, and each vector one NULL-terminated heap array: the
 * loader frees the strings once the new image holds them
 * (exec_replace_current() does not return on success).
 */
#define EXEC_ARG_STRLEN_MAX (32L * 4096L)
#define EXEC_ARG_SPACE (128L * 1024L)

struct exec_args
{
	char **argv;
	char **envp;
	long used;
};

/* Threads of @self's group that have not ended, the leader's zombie apart. */
static int exec_other_threads(const process_t *self)
{
	const process_t *t;

	for (t = process_list; t; t = t->next)
	{
		if (t != self && t->tgid == self->tgid &&
		    (t->task.pid != t->tgid || !process_is_zombie(t)))
			return 1;
	}
	return 0;
}

/*
 * @self, not the leader, takes the place of the ended one: its pid, which
 * the parent waits for, and its age. The leader leaves with the tid that
 * nobody needs any more. Registry lock held.
 */
static process_t *exec_take_leader_pid(process_t *self)
{
	process_t *leader;
	pid_t tid = self->task.pid;
	process_t *t;

	for (leader = process_list; leader; leader = leader->next)
	{
		if (leader->task.pid == self->tgid)
			break;
	}
	if (!leader || leader == self)
		return NULL;
	leader->task.pid = tid;
	self->task.pid = self->tgid;
	self->start_boottime = leader->start_boottime;
	for (t = process_list; t; t = t->next)
	{
		if (t->parent_tid == tid)
			t->parent_tid = self->tgid;
	}
	return leader;
}

int de_thread(process_t *self)
{
	struct signal_struct *signal = self->signal;
	uint64_t flags = process_registry_lock();
	process_t *leader;

	if (signal->group_exit || signal->group_exec_task)
	{
		process_registry_unlock(flags);
		return -EAGAIN;
	}
	signal->group_exec_task = self;
	signal_zap_other_threads(self);
	for (;;)
	{
		/* Blocked before the test: the last thread's end wakes it. */
		set_current_state(PROCESS_BLOCKED);
		if (!exec_other_threads(self) || signal->group_exit)
			break;
		process_registry_unlock(flags);
		schedule();
		flags = process_registry_lock();
	}
	__set_current_state(PROCESS_RUNNING);
	signal->group_exec_task = NULL;
	if (signal->group_exit)
	{
		process_registry_unlock(flags);
		return -EAGAIN;
	}
	leader = exec_take_leader_pid(self);
	process_registry_unlock(flags);
	if (leader)
		process_reap_zombie_child(leader);
	return 0;
}

int exec_detach_shared_mm(process_t *proc)
{
	mm_struct_t *old;
	mm_struct_t *fresh;
	address_space_root_t root;

	if (!proc || !proc->mm)
		return -EINVAL;
	if (mm_users(proc->mm) <= 1)
		return 0;

	fresh = mm_create();
	if (!fresh)
		return -ENOMEM;

	root = process_mm_create_root();
	if (!root)
	{
		mm_put(fresh);
		return -ENOMEM;
	}

	mm_init_root(fresh, root, 1);
	old = proc->mm;
	/*
	 * Still the shared tables. Unmap this task's attaches before the
	 * fresh root is installed; a failure above has not switched yet.
	 */
	sysv_shm_detach_process(proc);
	/*
	 * Linux exec_mmap: bind + activate the private mm, then
	 * complete_vfork_done, then mmput(old). switch_to_user() must
	 * load the new root so a vfork child does not fetch the new
	 * image against the parent's tables.
	 */
	process_mm_bind(proc, fresh);
	process_set_mm_root(proc, (uint64_t)virt_to_phys(root));
	if (proc == process_get_current())
		paging_activate_address_space(virt_to_phys(root));
	process_vfork_complete(proc);
	mm_put(old);
	return 0;
}

/* Length of the user string @u, or @max when it has no NUL within @max. */
static long exec_strnlen_user(const char *u, long max)
{
	char chunk[128];
	long len = 0;

	while (len < max)
	{
		long want = max - len;
		long n;

		if (want > (long)sizeof(chunk))
			want = (long)sizeof(chunk);
		n = strncpy_from_user(chunk, u + len, want);
		if (n < 0)
			return n;
		len += n;
		if (n < want)
			return len;
	}
	return max;
}

/* Charge @len bytes plus the NUL to the argument space and copy them. */
static char *exec_args_store(struct exec_args *args, const char *src,
			     long len, int from_user)
{
	char *dst;

	if (len >= EXEC_ARG_SPACE - args->used)
		return NULL;
	dst = kmalloc((size_t)len + 1);
	if (!dst)
		return NULL;
	if (from_user)
	{
		if (copy_from_user(dst, src, (size_t)len) != 0)
		{
			kfree(dst);
			return NULL;
		}
	}
	else
	{
		memcpy(dst, src, (size_t)len);
	}
	dst[len] = '\0';
	args->used += len + 1;
	return dst;
}

/* Free the strings of the NULL-terminated vector @vec and the vector. */
static void exec_vector_release(char **vec)
{
	int i;

	if (!vec)
		return;
	for (i = 0; vec[i]; i++)
		kfree(vec[i]);
	kfree(vec);
}

static void exec_args_release(struct exec_args *args)
{
	exec_vector_release(args->argv);
	exec_vector_release(args->envp);
	args->argv = NULL;
	args->envp = NULL;
}

/*
 * Charge @count pointers plus the terminating NULL to the argument space
 * and allocate the zeroed vector into @out.
 */
static int exec_vector_alloc(struct exec_args *args, long count, char ***out)
{
	long bytes = (count + 1) * (long)sizeof(char *);

	if (bytes >= EXEC_ARG_SPACE - args->used)
		return -E2BIG;
	*out = kcalloc((size_t)count + 1, sizeof(char *));
	if (!*out)
		return -ENOMEM;
	args->used += bytes;
	return 0;
}

/* Pointers in the NULL-terminated user vector @uvec, or -EFAULT / -E2BIG. */
static long exec_count_user(char *const *uvec)
{
	long max = EXEC_ARG_SPACE / (long)sizeof(char *);
	long i;

	/* Linux: a NULL vector is an empty one. */
	if (!uvec)
		return 0;
	for (i = 0; i < max; i++)
	{
		const char *uptr;

		if (copy_from_user(&uptr, (const char *)uvec + i * sizeof(char *),
				   sizeof(uptr)) != 0)
			return -EFAULT;
		if (!uptr)
			return i;
	}
	return -E2BIG;
}

/*
 * Copy the NULL-terminated user vector @uvec into a new vector at @out.
 * Returns the count or -EFAULT / -E2BIG / -ENOMEM.
 */
static int exec_copy_strings(struct exec_args *args, char *const *uvec,
			     char ***out)
{
	long count = exec_count_user(uvec);
	long i;
	int rc;

	if (count < 0)
		return (int)count;
	rc = exec_vector_alloc(args, count, out);
	if (rc < 0)
		return rc;
	for (i = 0; i < count; i++)
	{
		const char *uptr;
		long limit;
		long len;

		if (copy_from_user(&uptr, (const char *)uvec + i * sizeof(char *),
				   sizeof(uptr)) != 0)
			return -EFAULT;
		/* Another thread may shorten the vector under us (Linux too). */
		if (!uptr)
			return (int)i;
		limit = EXEC_ARG_SPACE - args->used;
		if (limit > EXEC_ARG_STRLEN_MAX)
			limit = EXEC_ARG_STRLEN_MAX;
		len = exec_strnlen_user(uptr, limit);
		if (len < 0)
			return (int)len;
		if (len == limit)
			return -E2BIG;
		(*out)[i] = exec_args_store(args, uptr, len, 1);
		if (!(*out)[i])
			return -ENOMEM;
	}
	return (int)count;
}

/*
 * Run the file at @path, which the caller named @filename, with the argument
 * vectors of user space (Linux: a NULL one is empty). Returns only on error.
 */
static int64_t do_execve(const char *path, const char *filename,
			 char *const argv[], char *const envp[])
{
	process_t *p = process_get_current();
	struct exec_args args;
	int64_t ret;

	memset(&args, 0, sizeof(args));
	ret = exec_copy_strings(&args, argv, &args.argv);
	if (ret >= 0)
		ret = exec_copy_strings(&args, envp, &args.envp);
	if (ret >= 0)
	{
		KTM_CHECKPOINT(KTM_CP_PROCESS_EXEC);
		ret = exec_replace_current(path, filename, args.argv, args.envp);
	}
	exec_args_release(&args);
	if (ret < 0 && ret != -ENOENT)
		klog_notice_fmt("EXEC", "exec refused pid=%d err=%d path=%s\n",
				(int)p->task.pid, (int)-ret, path);
	return ret;
}

/* Enter the image do_execve() made, or end the task when it has none. */
static void exec_enter(int64_t ret) __attribute__((noreturn));
static void exec_enter(int64_t ret)
{
	process_t *p = process_get_current();

	if (ret != 0)
		signal_exit_current(SIGSEGV);
	exit_if_killed();
	paging_activate_address_space((uintptr_t)process_mm_root(p));
	switch_to_user((uintptr_t)task_get_ip(&p->task),
		       (uintptr_t)task_get_sp(&p->task));
	panic("exec: switch_to_user returned");
}

int64_t sys_execveat(int dirfd, const char *pathname, char *const argv[],
		     char *const envp[], int flags)
{
	char *filename;
	char *path;
	int64_t ret;

	if (flags & ~IR0_AT_EMPTY_PATH)
		return -EINVAL;
	filename = kmalloc(IR0_VFS_PATH_MAX);
	path = kmalloc(IR0_VFS_PATH_MAX);
	ret = filename && path ? 0 : -ENOMEM;
	if (ret == 0)
		ret = copy_path_from_user(filename, pathname, IR0_PATH_MAX);
	if (ret >= 0 && filename[0] == '\0')
	{
		/* fexecve(3): the file @dirfd is. */
		ret = flags & IR0_AT_EMPTY_PATH ?
			fs_resolve_at_empty(dirfd, path, IR0_VFS_PATH_MAX) :
			-ENOENT;
		snprintf(filename, IR0_VFS_PATH_MAX, "/dev/fd/%d", dirfd);
	}
	else if (ret >= 0)
	{
		ret = ir0_resolve_path_at(dirfd, pathname, path,
					  IR0_VFS_PATH_MAX);
	}
	if (ret >= 0)
		ret = do_execve(path, filename, argv, envp);
	kfree(filename);
	kfree(path);
	if (ret >= 0)
		exec_enter(ret);
	return ret;
}

int64_t sys_exec(const char *pathname, char *const argv[], char *const envp[])
{
	return sys_execveat(IR0_AT_FDCWD, pathname, argv, envp, 0);
}
