/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: test_fix_contracts.c
 * Description: ktest cases that fail if a recent kernel fix is reverted.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <tests/ktest/ktest_harness.h>
#include <ir0/process.h>
#include <kernel/entry/syscalls.h>
#include <fs/fs_path_syscalls.h>
#include <fs/fs_syscalls.h>
#include <net/socket_syscalls.h>
#include <asm/pgtable.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/files_struct.h>
#include <ir0/futex.h>
#include <ir0/ipc.h>
#include <ir0/kmem.h>
#include <ir0/mm_port.h>
#include <ir0/mman.h>
#include <ir0/paging.h>
#include <ir0/pmm.h>
#include <ir0/signals.h>
#include <ir0/stat.h>
#include <ir0/stat_user.h>
#include <ir0/sysv_shm.h>
#include <ir0/ktm/fault.h>
#include <ir0/vfs.h>
#include <config.h>
#include <string.h>

static int ktest_mount_rw(const char *path)
{
	int64_t rc;

	rc = sys_mkdir(path, 0755);
	if (rc != 0 && rc != -EEXIST)
		return (int)rc;
	rc = sys_mount("none", path, "tmpfs", 0, NULL);
	if (rc == -EBUSY)
	{
		(void)sys_umount(path, 0);
		rc = sys_mount("none", path, "tmpfs", 0, NULL);
	}
	return (int)rc;
}

void ktest_readlink_returns_copied_bytes(void)
{
	char full[64];
	char one;
	int64_t full_len;
	int64_t short_len;
	const char *path = "/proc/self/fd/0";

	KTEST_BEGIN("readlink_returns_copied_bytes");
	memset(full, 0, sizeof(full));
	full_len = sys_readlink(path, full, sizeof(full));
	if (full_len <= 1)
	{
		path = "/proc/self/exe";
		memset(full, 0, sizeof(full));
		full_len = sys_readlink(path, full, sizeof(full));
	}
	KASSERT_GT(full_len, 1);
	short_len = sys_readlink(path, &one, 1);
	KASSERT_EQ(short_len, (int64_t)1);
	KTEST_END();
}

void ktest_fstat_redirected_stdio_is_file(void)
{
	int64_t file_fd;
	int64_t saved;
	struct ir0_user_stat st;
	int mount_rc;

	KTEST_BEGIN("fstat_redirected_stdio_is_file");
	mount_rc = ktest_mount_rw("/mntfix-fstat");
	KASSERT_EQ(mount_rc, 0);
	if (mount_rc != 0)
	{
		KTEST_END();
		return;
	}

	file_fd = sys_open("/mntfix-fstat/reg",
			   KTEST_O_CREAT | KTEST_O_RDWR | KTEST_O_TRUNC, 0644);
	KASSERT_GT(file_fd, 2);
	saved = sys_dup(0);
	if (file_fd > 2)
	{
		KASSERT_EQ(sys_dup2((int)file_fd, 0), (int64_t)0);
		memset(&st, 0, sizeof(st));
		KASSERT_EQ(sys_fstat(0, (stat_t *)&st), (int64_t)0);
		KASSERT(S_ISREG(st.st_mode));
		KASSERT(!S_ISCHR(st.st_mode));
	}
	if (saved >= 0)
		(void)sys_dup2((int)saved, 0);
	else
		(void)sys_close(0);
	if (saved >= 0)
		(void)sys_close((int)saved);
	if (file_fd > 2)
		(void)sys_close((int)file_fd);
	(void)vfs_remount("/mntfix-fstat", IR0_MS_REMOUNT);
	(void)sys_umount("/mntfix-fstat", 0);
	KTEST_END();
}

void ktest_lseek_redirected_stdio_uses_file(void)
{
	int64_t file_fd;
	int64_t saved;
	int mount_rc;
	const char *payload = "abcd";

	KTEST_BEGIN("lseek_redirected_stdio_uses_file");
	mount_rc = ktest_mount_rw("/mntfix-lseek");
	KASSERT_EQ(mount_rc, 0);
	if (mount_rc != 0)
	{
		KTEST_END();
		return;
	}

	file_fd = sys_open("/mntfix-lseek/reg",
			   KTEST_O_CREAT | KTEST_O_RDWR | KTEST_O_TRUNC, 0644);
	KASSERT_GT(file_fd, 2);
	if (file_fd > 2)
	{
		KASSERT_EQ(sys_write((int)file_fd, payload, 4), (int64_t)4);
		saved = sys_dup(1);
		KASSERT_EQ(sys_dup2((int)file_fd, 1), (int64_t)1);
		KASSERT_EQ(sys_lseek(1, 0, SEEK_END), (int64_t)4);
		if (saved >= 0)
		{
			(void)sys_dup2((int)saved, 1);
			(void)sys_close((int)saved);
		}
		(void)sys_close((int)file_fd);
	}
	(void)vfs_remount("/mntfix-lseek", IR0_MS_REMOUNT);
	(void)sys_umount("/mntfix-lseek", 0);
	KTEST_END();
}

void ktest_read_efault_keeps_offset(void)
{
	const char *path = "/mntfix-readoff/reg";
	int64_t file_fd = -1;
	int mount_rc;
	process_mode_t saved;
	char got[2];
	uintptr_t bad;
	int64_t rc;

	KTEST_BEGIN("read_efault_keeps_offset");
	KASSERT(process_get_current() != NULL);
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	mount_rc = ktest_mount_rw("/mntfix-readoff");
	KASSERT_EQ(mount_rc, 0);
	if (mount_rc != 0)
	{
		KTEST_END();
		return;
	}

	file_fd = sys_open(path, KTEST_O_CREAT | KTEST_O_RDWR | KTEST_O_TRUNC,
			   0644);
	KASSERT_GT(file_fd, 2);
	if (file_fd <= 2)
		goto out;

	KASSERT_EQ(sys_write((int)file_fd, "AB", 2), (int64_t)2);
	KASSERT_EQ(sys_lseek((int)file_fd, 0, SEEK_SET), (int64_t)0);

	/*
	 * Validate a user VA that passes the range check but has no PTE, so
	 * copy_to_user() fails after the VFS read has already advanced f_pos.
	 */
	bad = mm_user_va_start();
	if (is_page_mapped_in_directory(process_pgd(process_get_current()), bad,
					NULL) == 1)
		bad = mm_user_va_start() + 0x00B00000UL;

	saved = process_get_current()->mode;
	process_get_current()->mode = USER_MODE;
	rc = sys_read((int)file_fd, (void *)bad, 2);
	process_get_current()->mode = saved;
	KASSERT_EQ(rc, (int64_t)-EFAULT);

	/* A failed read must not consume the file; the same bytes stay there. */
	memset(got, 0, sizeof(got));
	rc = sys_read((int)file_fd, got, 2);
	KASSERT_EQ(rc, (int64_t)2);
	KASSERT(got[0] == 'A' && got[1] == 'B');

out:
	if (file_fd > 2)
		(void)sys_close((int)file_fd);
	(void)vfs_remount("/mntfix-readoff", IR0_MS_REMOUNT);
	(void)sys_umount("/mntfix-readoff", 0);
	KTEST_END();
}

void ktest_socket_read_efault_keeps_bytes(void)
{
	int sv[2] = { -1, -1 };
	process_mode_t saved;
	char got[2];
	uintptr_t bad;
	int64_t rc;

	KTEST_BEGIN("socket_read_efault_keeps_bytes");
	KASSERT(process_get_current() != NULL);
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	rc = sys_socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv);
	KASSERT_EQ(rc, (int64_t)0);
	if (rc != 0)
	{
		KTEST_END();
		return;
	}

	KASSERT_EQ(sys_write(sv[0], "AB", 2), (int64_t)2);

	bad = mm_user_va_start();
	if (is_page_mapped_in_directory(process_pgd(process_get_current()), bad,
					NULL) == 1)
		bad = mm_user_va_start() + 0x00B00000UL;

	saved = process_get_current()->mode;
	process_get_current()->mode = USER_MODE;
	rc = sys_read(sv[1], (void *)bad, 2);
	process_get_current()->mode = saved;
	KASSERT_EQ(rc, (int64_t)-EFAULT);

	/* EFAULT must not dequeue the peer's bytes. */
	memset(got, 0, sizeof(got));
	rc = sys_read(sv[1], got, 2);
	KASSERT_EQ(rc, (int64_t)2);
	KASSERT(got[0] == 'A' && got[1] == 'B');

	(void)sys_close(sv[0]);
	(void)sys_close(sv[1]);
	KTEST_END();
}

void ktest_fsync_null_fd_table(void)
{
	files_struct_t *files;
	uint32_t saved_magic;
	struct ir0_user_stat st;

	KTEST_BEGIN("fsync_null_fd_table");
	KASSERT(process_get_current() != NULL);
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}
	files = process_get_current()->files;
	KASSERT(files != NULL);
	if (!files)
	{
		KTEST_END();
		return;
	}

	saved_magic = files->magic;
	files->magic = 0;
	KASSERT_EQ(sys_fstat(0, (stat_t *)&st), (int64_t)-EBADF);
	KASSERT_EQ(sys_fsync(0), (int64_t)-EBADF);
	KASSERT_EQ(sys_ftruncate(0, 0), (int64_t)-EBADF);
	files->magic = saved_magic;
	KTEST_END();
}

void ktest_rename_keeps_unlink_errno(void)
{
	int64_t old_fd;
	int64_t new_fd;
	int mount_rc;
	int64_t rc;

	KTEST_BEGIN("rename_keeps_unlink_errno");
	mount_rc = ktest_mount_rw("/mntfix-rename");
	KASSERT_EQ(mount_rc, 0);
	if (mount_rc != 0)
	{
		KTEST_END();
		return;
	}

	old_fd = sys_open("/mntfix-rename/old",
			  KTEST_O_CREAT | KTEST_O_RDWR | KTEST_O_TRUNC, 0644);
	new_fd = sys_open("/mntfix-rename/new",
			  KTEST_O_CREAT | KTEST_O_RDWR | KTEST_O_TRUNC, 0644);
	KASSERT_GT(old_fd, 2);
	KASSERT_GT(new_fd, 2);
	if (old_fd > 2)
		(void)sys_close((int)old_fd);
	if (new_fd > 2)
		(void)sys_close((int)new_fd);

	KASSERT_EQ(vfs_remount("/mntfix-rename", IR0_MS_REMOUNT | IR0_MS_RDONLY), 0);
	rc = sys_rename("/mntfix-rename/old", "/mntfix-rename/new");
	KASSERT_EQ(rc, (int64_t)-EROFS);
	(void)vfs_remount("/mntfix-rename", IR0_MS_REMOUNT);
	(void)sys_umount("/mntfix-rename", 0);
	KTEST_END();
}

void ktest_pipe_read_efault_keeps_bytes(void)
{
	int pipefd[2];
	process_mode_t saved;
	char got[2];
	int64_t rc;
	uintptr_t bad = mm_user_va_start();

	KTEST_BEGIN("pipe_read_efault_keeps_bytes");
	KASSERT(process_get_current() != NULL);
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}
	KASSERT_EQ(sys_pipe(pipefd), (int64_t)0);
	KASSERT_EQ(sys_write(pipefd[1], "AB", 2), (int64_t)2);
	(void)sys_close(pipefd[1]);

	if (is_page_mapped_in_directory(process_pgd(process_get_current()), bad,
					NULL) == 1)
		bad = mm_user_va_start() + 0x00B00000UL;

	saved = process_get_current()->mode;
	process_get_current()->mode = USER_MODE;
	rc = sys_read(pipefd[0], (void *)bad, 2);
	process_get_current()->mode = saved;
	KASSERT_EQ(rc, (int64_t)-EFAULT);

	memset(got, 0, sizeof(got));
	rc = sys_read(pipefd[0], got, 2);
	KASSERT_EQ(rc, (int64_t)2);
	KASSERT(got[0] == 'A' && got[1] == 'B');
	(void)sys_close(pipefd[0]);
	KTEST_END();
}

void ktest_rt_sigsuspend_consumes_pending(void)
{
	process_t *p;
	void (*saved_handler)(int);
	uint64_t saved_pending;
	uint64_t saved_mask;
	uint64_t saved_ignored;
	uint64_t zero_mask = 0;
	arch_syscall_frame_t saved_regs;
	int64_t rc;

	KTEST_BEGIN("rt_sigsuspend_consumes_pending");
	p = process_get_current();
	KASSERT(p != NULL);
	if (!p)
	{
		KTEST_END();
		return;
	}

	saved_handler = p->sighand->handlers[SIGUSR1];
	saved_pending = p->signal_pending;
	saved_mask = p->signal_mask;
	saved_ignored = p->signal_ignored;

	/*
	 * A pending SIGUSR1 ends the suspend at once with the temporary mask
	 * installed and the caller's parked for the syscall exit. Address 2
	 * is neither SIG_DFL nor SIG_IGN nor a user pointer: the exit's
	 * do_signal() drops it instead of killing the task, settles the
	 * restart code and puts the caller's mask back. Returning with the
	 * bit still set would make every later rt_sigsuspend return at once.
	 */
	saved_regs = p->syscall_frame;
	p->sighand->handlers[SIGUSR1] = (void (*)(int))(uintptr_t)2;
	p->signal_ignored &= ~SIGNAL_MASK(SIGUSR1);
	p->signal_pending = SIGNAL_MASK(SIGUSR1);
	rc = sys_rt_sigsuspend((const sigset_t *)&zero_mask, sizeof(zero_mask));
	KASSERT_EQ(rc, (int64_t)-ERESTARTNOHAND);
	KASSERT_EQ(p->signal_mask, 0u);
	KASSERT_EQ((unsigned)p->restore_sigmask, 1u);
	KASSERT_EQ(p->saved_sigmask, saved_mask);

	syscall_frame_set_return(&p->syscall_frame, (uint64_t)rc);
	do_signal(p, NULL);
	KASSERT_EQ(p->signal_pending & SIGNAL_MASK(SIGUSR1), (uint32_t)0);
	KASSERT_EQ(p->signal_mask, saved_mask);
	KASSERT_EQ((unsigned)p->restore_sigmask, 0u);
	p->syscall_frame = saved_regs;

	p->sighand->handlers[SIGUSR1] = saved_handler;
	p->signal_pending = saved_pending;
	p->signal_mask = saved_mask;
	p->signal_ignored = saved_ignored;
	KTEST_END();
}

static int futex_word;
static int futex_drop_wake;

/* A blocked SIGUSR1 would not count; an unblocked one interrupts. */
static void futex_signal_on_sleep(process_t *proc)
{
	proc->signal_pending |= SIGNAL_MASK(SIGUSR1);
	process_set_sched_state(proc, PROCESS_READY);
}

static void futex_drop_on_sleep(process_t *proc)
{
	ir0_futex_drop_process(proc);
	futex_drop_wake = ir0_futex_wake(proc, &futex_word, 0, 1,
					  FUTEX_BITSET_MATCH_ANY);
	futex_signal_on_sleep(proc);
}

void ktest_futex_interrupted_wait_frees_slot(void)
{
	int rc;
	uint64_t saved_pending;
	uint64_t saved_mask;

	KTEST_BEGIN("futex_interrupted_wait_frees_slot");
	KASSERT(process_get_current() != NULL);
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	futex_word = 0;
	saved_pending = process_get_current()->signal_pending;
	saved_mask = process_get_current()->signal_mask;
	process_get_current()->signal_mask &= ~SIGNAL_MASK(SIGUSR1);
	ir0_futex_before_sleep = futex_signal_on_sleep;
	rc = ir0_futex_wait(process_get_current(), &futex_word, 0, 0,
			    FUTEX_BITSET_MATCH_ANY, IR0_FUTEX_NO_TIMEOUT);
	ir0_futex_before_sleep = NULL;
	process_get_current()->signal_pending = saved_pending;
	process_get_current()->signal_mask = saved_mask;
	KASSERT_EQ(rc, -ERESTARTSYS);
	KASSERT_EQ(ir0_futex_wake(process_get_current(), &futex_word, 0, 1,
				  FUTEX_BITSET_MATCH_ANY), 0);
	KTEST_END();
}

void ktest_futex_exit_drop_frees_slot(void)
{
	int rc;
	uint64_t saved_pending;
	uint64_t saved_mask;

	KTEST_BEGIN("futex_exit_drop_frees_slot");
	KASSERT(process_get_current() != NULL);
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	futex_word = 0;
	futex_drop_wake = -1;
	saved_pending = process_get_current()->signal_pending;
	saved_mask = process_get_current()->signal_mask;
	process_get_current()->signal_mask &= ~SIGNAL_MASK(SIGUSR1);
	ir0_futex_before_sleep = futex_drop_on_sleep;
	rc = ir0_futex_wait(process_get_current(), &futex_word, 0, 0,
			    FUTEX_BITSET_MATCH_ANY, IR0_FUTEX_NO_TIMEOUT);
	ir0_futex_before_sleep = NULL;
	process_get_current()->signal_pending = saved_pending;
	process_get_current()->signal_mask = saved_mask;
	KASSERT_EQ(rc, -ERESTARTSYS);
	KASSERT_EQ(futex_drop_wake, 0);
	KASSERT_EQ(ir0_futex_wake(process_get_current(), &futex_word, 0, 1,
				  FUTEX_BITSET_MATCH_ANY), 0);
	KTEST_END();
}

static int futex_presleep_calls;

/* Counts sleeps; READY keeps a task that did sleep from blocking forever. */
static void futex_count_sleep(process_t *proc)
{
	futex_presleep_calls++;
	process_set_sched_state(proc, PROCESS_READY);
}

/*
 * A signal that is already pending when the wait starts must end it
 * before the task sleeps: send_signal() only wakes a task it finds
 * BLOCKED, so a waiter that sleeps first would miss it.
 */
void ktest_futex_pending_signal_skips_sleep(void)
{
	int rc;
	uint64_t saved_pending;
	uint64_t saved_mask;

	KTEST_BEGIN("futex_pending_signal_skips_sleep");
	KASSERT(process_get_current() != NULL);
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	futex_word = 0;
	futex_presleep_calls = 0;
	saved_pending = process_get_current()->signal_pending;
	saved_mask = process_get_current()->signal_mask;
	process_get_current()->signal_mask &= ~SIGNAL_MASK(SIGUSR1);
	process_get_current()->signal_pending |= SIGNAL_MASK(SIGUSR1);
	ir0_futex_before_sleep = futex_count_sleep;
	rc = ir0_futex_wait(process_get_current(), &futex_word, 0, 0,
			    FUTEX_BITSET_MATCH_ANY, IR0_FUTEX_NO_TIMEOUT);
	ir0_futex_before_sleep = NULL;
	process_get_current()->signal_pending = saved_pending;
	process_get_current()->signal_mask = saved_mask;
	KASSERT_EQ(rc, -ERESTARTSYS);
	KASSERT_EQ(futex_presleep_calls, 0);
	KASSERT_EQ(ir0_futex_wake(process_get_current(), &futex_word, 0, 1,
				  FUTEX_BITSET_MATCH_ANY), 0);
	KTEST_END();
}

static void ipc_fill_on_sleep(ipc_channel_t *channel)
{
	char byte = 'Z';

	(void)ring_buffer_write(&channel->rb, &byte, 1);
}

void ktest_ipc_read_rechecks_after_enqueue(void)
{
	ipc_channel_t *channel;
	char got = 0;
	ssize_t n;

	KTEST_BEGIN("ipc_read_rechecks_after_enqueue");
	KASSERT(process_get_current() != NULL);
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	channel = ipc_channel_create(0x4b544553u);
	KASSERT(channel != NULL);
	if (!channel)
	{
		KTEST_END();
		return;
	}

	channel->writers = 1;
	ipc_sleep_recheck_probe = ipc_fill_on_sleep;
	n = ipc_channel_read(channel, &got, 1);
	ipc_sleep_recheck_probe = NULL;
	KASSERT_EQ(n, (ssize_t)1);
	KASSERT(got == 'Z');
	KASSERT_EQ((unsigned)process_get_current()->state, (unsigned)PROCESS_READY);
	ipc_channel_destroy(channel);
	KTEST_END();
}

void ktest_ipc_wait_queue_tail_survives_exit_purge(void)
{
	ipc_channel_t *channel;
	process_t exiting;
	process_t newcomer;
	uint32_t id = 0x4b54514eu; /* "KTQN" */

	KTEST_BEGIN("ipc_wait_queue_tail_survives_exit_purge");
	KASSERT(process_get_current() != NULL);
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}
	memset(&exiting, 0, sizeof(exiting));
	memset(&newcomer, 0, sizeof(newcomer));
	channel = ipc_channel_get_or_create(id);
	KASSERT(channel != NULL);
	if (!channel)
	{
		KTEST_END();
		return;
	}
	ipc_channel_ref(channel);
	wait_queue_add(&channel->read_queue, process_get_current());
	wait_queue_add(&channel->read_queue, &exiting);
	ipc_purge_waiters_for_process(&exiting);
	wait_queue_add(&channel->read_queue, &newcomer);
	KASSERT(channel->read_queue.head != NULL);
	KASSERT(channel->read_queue.tail != NULL);
	KASSERT(channel->read_queue.head->process == process_get_current());
	KASSERT(channel->read_queue.tail->process == &newcomer);
	KASSERT(channel->read_queue.head->next == channel->read_queue.tail);
	/* Purge both nodes before dropping the only channel reference, so teardown
	 * does not schedule synthetic test processes. */
	ipc_purge_waiters_for_process(&newcomer);
	ipc_purge_waiters_for_process(process_get_current());
	process_set_sched_state(process_get_current(), PROCESS_READY);
	ipc_channel_unref(channel);
	KTEST_END();
}

void ktest_ipc_ring_buffer_oom_is_recoverable(void)
{
	ring_buffer_t rb;

	KTEST_BEGIN("ipc_ring_buffer_oom_is_recoverable");
	memset(&rb, 0, sizeof(rb));
	KASSERT_EQ(ktm_fault_configure("kmem.alloc", KTM_FAULT_ONCE, 0), 0);
	KASSERT_EQ(ring_buffer_init(&rb, 64), -1);
	KASSERT(rb.buffer == NULL);
	KTEST_END();
}

void ktest_user_root_identity_maps_pmm(void)
{
	address_space_root_t root;
	uintptr_t pmm_last;

	KTEST_BEGIN("user_root_identity_maps_pmm");
	if (!mm_large_identity_supported())
	{
		KTEST_END();
		return;
	}
	root = mm_create_user_root();
	KASSERT(root != NULL);
	if (!root)
	{
		KTEST_END();
		return;
	}
	pmm_last = (uintptr_t)PMM_PHYS_BASE + (uintptr_t)PMM_PHYS_SIZE -
		   (uintptr_t)PAGE_SIZE_2MB;
	KASSERT_EQ(is_page_mapped_in_directory(root, PMM_PHYS_BASE, NULL), 1);
	KASSERT_EQ(is_page_mapped_in_directory(root, pmm_last, NULL), 1);
	mm_destroy_user_root(root);
	KTEST_END();
}

/* Free a scratch root built with kmalloc_aligned() and its table levels. */
static void scratch_root_release(address_space_root_t root)
{
	paging_reclaim_user_tables(root);
	kfree_aligned(root);
}

void ktest_unmap_splits_2mb_leaf(void)
{
	address_space_root_t root;
	const uintptr_t base = 0x200000UL;
	size_t allocs_before;
	size_t allocs_after;

	KTEST_BEGIN("unmap_splits_2mb_leaf");
	ir0_mm_alloc_stats(NULL, NULL, &allocs_before);
	root = kmalloc_aligned(PAGE_SIZE_4KB, PAGE_SIZE_4KB);
	KASSERT(root != NULL);
	if (!root)
	{
		KTEST_END();
		return;
	}
	memset(root, 0, PAGE_SIZE_4KB);
	KASSERT_EQ(map_supervisor_identity_2mb(root, base, base + PAGE_SIZE_2MB), 0);
	KASSERT_EQ(is_page_mapped_in_directory(root, base, NULL), 1);
	KASSERT(paging_get_pte(root, base) == NULL);
	KASSERT_EQ(unmap_page_in_directory(root, base), 0);
	KASSERT_EQ(is_page_mapped_in_directory(root, base, NULL), 0);
	KASSERT_EQ(is_page_mapped_in_directory(root, base + PAGE_SIZE_4KB, NULL), 1);
	KASSERT(paging_get_pte(root, base + PAGE_SIZE_4KB) != NULL);
	scratch_root_release(root);
	ir0_mm_alloc_stats(NULL, NULL, &allocs_after);
	KASSERT_EQ(allocs_after, allocs_before);
	KTEST_END();
}

void ktest_map_replaced_frame_is_released(void)
{
	address_space_root_t root;
	uintptr_t first;
	uintptr_t second;
	const uint64_t va = 0x800000UL;
	size_t allocs_before;
	size_t allocs_after;

	KTEST_BEGIN("map_replaced_frame_is_released");
	ir0_mm_alloc_stats(NULL, NULL, &allocs_before);
	root = kmalloc_aligned(PAGE_SIZE_4KB, PAGE_SIZE_4KB);
	KASSERT(root != NULL);
	if (!root)
	{
		KTEST_END();
		return;
	}
	memset(root, 0, PAGE_SIZE_4KB);
	first = pmm_alloc_frame();
	second = pmm_alloc_frame();
	KASSERT(first != 0);
	KASSERT(second != 0);
	KASSERT(first != second);
	if (first == 0 || second == 0)
	{
		if (first)
			pmm_free_frame(first);
		if (second)
			pmm_free_frame(second);
		scratch_root_release(root);
		KTEST_END();
		return;
	}

	KASSERT_EQ(pmm_frame_refcount(first), 1u);
	KASSERT_EQ(map_page_in_directory(root, va, first, PAGE_RW), 0);
	KASSERT_EQ(map_page_in_directory(root, va, second, PAGE_RW), 0);
	KASSERT_EQ(pmm_frame_refcount(first), 0u);
	KASSERT_EQ(pmm_frame_refcount(second), 1u);
	KASSERT_EQ(map_page_in_directory(root, va, second, PAGE_RW), 0);
	KASSERT_EQ(pmm_frame_refcount(second), 1u);
	KASSERT_EQ(unmap_page_in_directory(root, va), 0);
	KASSERT_EQ(pmm_frame_refcount(second), 0u);
	scratch_root_release(root);
	ir0_mm_alloc_stats(NULL, NULL, &allocs_after);
	KASSERT_EQ(allocs_after, allocs_before);
	KTEST_END();
}

static uintptr_t map_fixed_fail_va;

static int map_fixed_unmap_fails_one_page(address_space_root_t root, uintptr_t va)
{
	(void)root;
	if (va == map_fixed_fail_va)
		return -EIO;
	return -EOPNOTSUPP;
}

void ktest_map_fixed_aborts_when_unmap_fails(void)
{
	void *region;
	void *fixed;
	uintptr_t base;
	uint64_t *kept;
	uint64_t kept_pte;
	const int flags = MAP_PRIVATE | MAP_ANONYMOUS;
	const int prot = PROT_READ | PROT_WRITE;

	KTEST_BEGIN("map_fixed_aborts_when_unmap_fails");
	KASSERT(process_get_current() != NULL);
	if (!process_get_current())
	{
		KTEST_END();
		return;
	}

	region = sys_mmap(NULL, 2 * PAGE_SIZE_4KB, prot, flags, -1, 0);
	KASSERT(region != NULL && region != (void *)(intptr_t)-1);
	if (region == NULL || region == (void *)(intptr_t)-1)
	{
		KTEST_END();
		return;
	}

	base = (uintptr_t)region;
	map_fixed_fail_va = base + PAGE_SIZE_4KB;
	kept = paging_get_pte(process_pgd(process_get_current()), map_fixed_fail_va);
	KASSERT(kept != NULL);
	if (!kept)
	{
		(void)sys_munmap(region, 2 * PAGE_SIZE_4KB);
		KTEST_END();
		return;
	}
	kept_pte = *kept;

	paging_unmap_test_hook = map_fixed_unmap_fails_one_page;
	fixed = sys_mmap(region, 2 * PAGE_SIZE_4KB, prot, flags | MAP_FIXED, -1, 0);
	paging_unmap_test_hook = NULL;

	KASSERT(fixed == (void *)(intptr_t)(-ENOMEM));
	KASSERT(is_page_mapped_in_directory(process_pgd(process_get_current()), base,
					    NULL) != 1);
	kept = paging_get_pte(process_pgd(process_get_current()), map_fixed_fail_va);
	KASSERT(kept != NULL);
	if (kept)
		KASSERT_EQ(*kept, kept_pte);

	(void)sys_munmap((void *)map_fixed_fail_va, PAGE_SIZE_4KB);
	KTEST_END();
}

void ktest_shmget_metadata_oom_returns_enomem(void)
{
	int64_t ret;

	KTEST_BEGIN("shmget_metadata_oom_returns_enomem");
	KASSERT_EQ(ktm_fault_configure("kmem.alloc", KTM_FAULT_ONCE, 0), 0);
	ret = sys_shmget(IR0_IPC_PRIVATE, 4096u, 0);
	KASSERT_EQ(ret, (int64_t)-ENOMEM);
	KTEST_END();
}

/*
 * mkfs.minix makes the root directory 0755: everyone may search it. The
 * in-kernel format of a blank disk must not leave it 0744, or no
 * unprivileged path walk gets past "/".
 */
void ktest_minix_root_searchable(void)
{
	stat_t st;

	KTEST_BEGIN("minix_root_searchable");
	KASSERT_EQ(vfs_stat("/", &st), 0);
	KASSERT(S_ISDIR(st.st_mode));
	KASSERT_EQ((unsigned)(st.st_mode & 0111), 0111U);
	KTEST_END();
}
