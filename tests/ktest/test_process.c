/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: test_process.c
 * Description: IR0 kernel source/header file
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <tests/ktest/ktest_harness.h>
#include <ir0/process.h>
#include <kernel/entry/syscalls.h>
#include <ir0/tls.h>
#include <ir0/errno.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/wait_status.h>
#include <ir0/clone.h>
#include <ir0/capability.h>
#include <ir0/posix_acl.h>
#include <ir0/user_namespace.h>
#include <string.h>

#define KTEST_ARCH_SET_FS 0x1002

static void ktest_wait4_child_entry(void)
{
	process_exit(42);
}

static void ktest_wait4_child_a_entry(void)
{
	process_exit(10);
}

static void ktest_wait4_child_b_entry(void)
{
	process_exit(20);
}

void ktest_boot_ok(void)
{
	KTEST_BEGIN("boot_ok");
	KASSERT(1);
	KTEST_END();
}

void ktest_process_current(void)
{
	KTEST_BEGIN("process_current");
	KASSERT(process_get_current() != NULL);
	KASSERT_GE(process_get_current()->task.pid, 0);
	int64_t pid = sys_getpid();
	KASSERT_EQ(pid, (int64_t)process_get_current()->task.pid);
	KTEST_END();
}

void ktest_wait4_status(void)
{
	pid_t pid;
	pid_t waited;
	int status = -1;
	process_t *child;

	KTEST_BEGIN("wait4_status");
	pid = spawn_kernel(ktest_wait4_child_entry, "wait4_child");
	KASSERT_GT(pid, 0);

	/*
	 * Simulate child exit without driving the scheduler (avoids QEMU hang
	 * when init is the only runnable task). Exercises zombie reap + status.
	 */
	child = process_find_by_pid(pid);
	KASSERT(child != NULL);
	process_lifecycle_publish_exit(child, 42);
	sched_remove(child);

	waited = process_wait(pid, &status, 0, NULL);
	KASSERT_EQ(waited, pid);
	KASSERT_EQ(status, (42 & 0xFF) << 8);
	KTEST_END();
}

/*
 * Body of wait4_specific_reaps_requested_child.  It arms the wait contract
 * on the current process and calls process_wait(, NULL), which clears that contract on
 * reap, so snapshot and restore every wait field the body can touch.
 */
static void ktest_wait4_specific_scenario(void)
{
	int saved_wait_blocked = process_wait_blocked(process_get_current());
	pid_t saved_wait_target = process_wait_target_pid(process_get_current());
	int saved_wait_options = process_wait_options(process_get_current());
	pid_t pid_a;
	pid_t pid_b;
	process_t *child_a;
	process_t *child_b;
	int status = -1;

	pid_a = spawn_kernel(ktest_wait4_child_a_entry, "wait_a");
	pid_b = spawn_kernel(ktest_wait4_child_b_entry, "wait_b");
	KASSERT_GT(pid_a, 0);
	KASSERT_GT(pid_b, 0);

	child_b = process_find_by_pid(pid_b);
	KASSERT(child_b != NULL);
	process_lifecycle_publish_exit(child_b, 20);
	sched_remove(child_b);

	process_wait_blocked_set(process_get_current());
	process_wait_target_pid_set(process_get_current(), pid_a);
	KASSERT_EQ(process_wait_child_matches_blocked_target(process_get_current(), child_b), 0);
	KASSERT_EQ(process_wait_child_matches_blocked_target(process_get_current(), process_find_by_pid(pid_a)), 1);
	process_wait_state_clear(process_get_current());

	child_a = process_find_by_pid(pid_a);
	KASSERT(child_a != NULL);
	process_lifecycle_publish_exit(child_a, 10);
	sched_remove(child_a);

	KASSERT(process_find_by_pid(pid_b) != NULL);
	status = -1;
	KASSERT_EQ(process_wait(pid_a, &status, 0, NULL), pid_a);
	KASSERT_EQ(status, (10 & 0xFF) << 8);
	KASSERT(process_find_by_pid(pid_a) == NULL);
	KASSERT_EQ(process_wait(pid_b, &status, 0, NULL), pid_b);
	KASSERT_EQ(status, (20 & 0xFF) << 8);
	KASSERT(process_find_by_pid(pid_b) == NULL);

	/* process_wait(, NULL) cleared the contract; put the caller's state back. */
	if (saved_wait_blocked)
		process_wait_blocked_set(process_get_current());
	else
		process_wait_blocked_clear(process_get_current());
	process_wait_target_pid_set(process_get_current(), saved_wait_target);
	process_wait_options_set(process_get_current(), saved_wait_options);
}

void ktest_wait4_specific_reaps_requested_child(void)
{
	int saved_wait_blocked;
	pid_t saved_wait_target;
	int saved_wait_options;

	KTEST_BEGIN("wait4_specific_reaps_requested_child");

	saved_wait_blocked = process_wait_blocked(process_get_current());
	saved_wait_target = process_wait_target_pid(process_get_current());
	saved_wait_options = process_wait_options(process_get_current());

	/*
	 * Install a distinctive wait state and require the scenario to put it
	 * back.  Without this check the test would still pass while leaving the
	 * holder blocked/targeted or dropping a saved syscall frame.
	 */
	process_wait_blocked_set(process_get_current());
	process_wait_target_pid_set(process_get_current(), 0x7FFF);
	process_wait_options_set(process_get_current(), WNOHANG);

	ktest_wait4_specific_scenario();

	KASSERT_EQ(process_wait_blocked(process_get_current()), 1);
	KASSERT_EQ(process_wait_target_pid(process_get_current()), 0x7FFF);
	KASSERT_EQ(process_wait_options(process_get_current()), WNOHANG);

	/* Restore the holder exactly as it was before the test. */
	if (saved_wait_blocked)
		process_wait_blocked_set(process_get_current());
	else
		process_wait_blocked_clear(process_get_current());
	process_wait_target_pid_set(process_get_current(), saved_wait_target);
	process_wait_options_set(process_get_current(), saved_wait_options);

	KTEST_END();
}

void ktest_wait4_minus_one_reaps_any_child(void)
{
	pid_t pid_a;
	pid_t pid_b;
	process_t *child_b;
	int status = -1;

	KTEST_BEGIN("wait4_minus_one_reaps_any_child");
	pid_a = spawn_kernel(ktest_wait4_child_a_entry, "any_a");
	pid_b = spawn_kernel(ktest_wait4_child_b_entry, "any_b");
	KASSERT_GT(pid_a, 0);
	KASSERT_GT(pid_b, 0);

	child_b = process_find_by_pid(pid_b);
	KASSERT(child_b != NULL);
	process_lifecycle_publish_exit(child_b, 20);
	sched_remove(child_b);

	status = -1;
	KASSERT_EQ(process_wait((pid_t)-1, &status, 0, NULL), pid_b);
	KASSERT_EQ(status, (20 & 0xFF) << 8);
	KASSERT(process_find_by_pid(pid_b) == NULL);

	/* wait(-1) reaps one child; the READY sibling must not leak. */
	{
		process_t *child_a = process_find_by_pid(pid_a);

		KASSERT(child_a != NULL);
		if (child_a)
		{
			process_lifecycle_publish_exit(child_a, 10);
			sched_remove(child_a);
			KASSERT_EQ(process_wait(pid_a, NULL, 0, NULL), pid_a);
		}
	}
	KTEST_END();
}

void ktest_wait4_specific_no_leak_after_destroy(void)
{
	pid_t pid;
	process_t *child;

	KTEST_BEGIN("wait4_specific_no_leak_after_destroy");
	pid = spawn_kernel(ktest_wait4_child_entry, "destroy_child");
	KASSERT_GT(pid, 0);

	child = process_find_by_pid(pid);
	KASSERT(child != NULL);
	process_lifecycle_publish_exit(child, 7);
	sched_remove(child);

	KASSERT_EQ(process_wait(pid, NULL, 0, NULL), pid);
	KASSERT(process_find_by_pid(pid) == NULL);
	KTEST_END();
}

void ktest_wait4_wnohang_specific(void)
{
	pid_t pid;
	process_t *child;

	KTEST_BEGIN("wait4_wnohang_specific");
	pid = spawn_kernel(ktest_wait4_child_a_entry, "wnohang_child");
	KASSERT_GT(pid, 0);

	child = process_find_by_pid(pid);
	KASSERT(child != NULL);
	KASSERT_EQ((int)child->state, (int)PROCESS_READY);

	KASSERT_EQ(process_wait(pid, NULL, WNOHANG, NULL), 0);
	KASSERT(process_find_by_pid(pid) != NULL);

	/* WNOHANG must leave the child alive, but the test must reap it. */
	process_lifecycle_publish_exit(child, 10);
	sched_remove(child);
	KASSERT_EQ(process_wait(pid, NULL, 0, NULL), pid);
	KASSERT(process_find_by_pid(pid) == NULL);
	KTEST_END();
}

void ktest_wait4_wnohang_echild_after_reap(void)
{
	pid_t pid;
	process_t *child;

	KTEST_BEGIN("wait4_wnohang_echild_after_reap");
	pid = spawn_kernel(ktest_wait4_child_entry, "echild_after_reap");
	KASSERT_GT(pid, 0);

	child = process_find_by_pid(pid);
	KASSERT(child != NULL);
	process_lifecycle_publish_exit(child, 5);
	sched_remove(child);

	KASSERT_EQ(process_wait(pid, NULL, 0, NULL), pid);
	KASSERT(process_find_by_pid(pid) == NULL);
	KASSERT_EQ(process_wait(pid, NULL, WNOHANG, NULL), -ECHILD);
	KTEST_END();
}

void ktest_kill_sigterm_wait_status(void)
{
	pid_t pid;
	pid_t waited;
	int status = -1;
	process_t *child;

	KTEST_BEGIN("kill_sigterm_wait_status");
	pid = spawn_kernel(ktest_wait4_child_entry, "sigterm_zombie");
	KASSERT_GT(pid, 0);
	child = process_find_by_pid(pid);
	KASSERT(child != NULL);

	/* Simulate SIGTERM death encoding (same path as a default-terminate signal + wait4). */
	child->exit_signal = SIGTERM;
	process_lifecycle_publish_exit(child, 0);
	sched_remove(child);

	waited = process_wait(pid, &status, 0, NULL);
	KASSERT_EQ(waited, pid);
	KASSERT_EQ(status, 0x000f);
	KASSERT(WIFSIGNALED(status));
	KASSERT_EQ(WTERMSIG(status), SIGTERM);
	KASSERT(process_find_by_pid(pid) == NULL);

	/*
	 * A fatal signal does not end the target: it leaves SIGKILL pending and
	 * wakes it to die by itself. A kernel thread ignores it.
	 */
	pid = spawn_kernel(ktest_wait4_child_entry, "sigterm_wake");
	KASSERT_GT(pid, 0);
	child = process_find_by_pid(pid);
	KASSERT(child != NULL);
	process_set_sched_state(child, PROCESS_BLOCKED);
	KASSERT_EQ(send_signal(pid, SIGTERM), 0);
	KASSERT_EQ((int)child->state, (int)PROCESS_BLOCKED);
	child->mode = USER_MODE;
	KASSERT_EQ(send_signal(pid, SIGTERM), 0);
	child->mode = KERNEL_MODE;
	KASSERT_EQ((int)child->state, (int)PROCESS_READY);
	KASSERT(signal_pending_set(child) & SIGNAL_MASK(SIGKILL));
	process_lifecycle_publish_exit(child, 0);
	sched_remove(child);
	KASSERT_EQ(process_wait(pid, NULL, 0, NULL), pid);
	KTEST_END();
}

void ktest_wait4_pgrp(void)
{
	pid_t pid_same;
	pid_t pid_other;
	process_t *child_same;
	process_t *child_other;
	int status = -1;

	KTEST_BEGIN("wait4_pgrp");
	pid_same = spawn_kernel(ktest_wait4_child_a_entry, "pgrp_same");
	pid_other = spawn_kernel(ktest_wait4_child_b_entry, "pgrp_other");
	KASSERT_GT(pid_same, 0);
	KASSERT_GT(pid_other, 0);

	child_same = process_find_by_pid(pid_same);
	child_other = process_find_by_pid(pid_other);
	KASSERT(child_same != NULL);
	KASSERT(child_other != NULL);

	child_same->pgid = process_get_current()->pgid;
	child_other->pgid = pid_other;

	process_wait_blocked_set(process_get_current());
	process_wait_target_pid_set(process_get_current(), 0);
	KASSERT_EQ(process_wait_child_matches_blocked_target(process_get_current(),
							     child_same),
		   1);
	KASSERT_EQ(process_wait_child_matches_blocked_target(process_get_current(),
							     child_other),
		   0);
	process_wait_target_pid_set(process_get_current(), (pid_t)(-pid_other));
	KASSERT_EQ(process_wait_child_matches_blocked_target(process_get_current(),
							     child_other),
		   1);
	KASSERT_EQ(process_wait_child_matches_blocked_target(process_get_current(),
							     child_same),
		   0);
	process_wait_state_clear(process_get_current());

	process_lifecycle_publish_exit(child_same, 10);
	sched_remove(child_same);
	process_lifecycle_publish_exit(child_other, 20);
	sched_remove(child_other);

	status = -1;
	KASSERT_EQ(process_wait(0, &status, 0, NULL), pid_same);
	KASSERT_EQ(status, (10 & 0xFF) << 8);
	KASSERT(process_find_by_pid(pid_same) == NULL);
	KASSERT(process_find_by_pid(pid_other) != NULL);

	status = -1;
	KASSERT_EQ(process_wait((pid_t)(-pid_other), &status, 0, NULL), pid_other);
	KASSERT_EQ(status, (20 & 0xFF) << 8);
	KASSERT(process_find_by_pid(pid_other) == NULL);
	KTEST_END();
}

void ktest_arch_prctl_set_fs_rejects_nonuser(void)
{
	uint64_t saved;
	int64_t rc;

	KTEST_BEGIN("arch_prctl_set_fs_rejects_nonuser");
	KASSERT(process_get_current() != NULL);

	saved = process_tls_get(process_get_current());

	/* Live crash: addr=0xffffffffffffffe2 (-EROFS) as ARCH_SET_FS. */
	rc = sys_arch_prctl(KTEST_ARCH_SET_FS, 0xffffffffffffffe2UL);
	KASSERT_EQ(rc, -EPERM);
	KASSERT_EQ(process_tls_get(process_get_current()), saved);

	rc = sys_arch_prctl(KTEST_ARCH_SET_FS, ~0UL);
	KASSERT_EQ(rc, -EPERM);
	KASSERT_EQ(process_tls_get(process_get_current()), saved);

	rc = sys_arch_prctl(KTEST_ARCH_SET_FS, 0);
	KASSERT_EQ(rc, 0);
	KASSERT_EQ(process_tls_get(process_get_current()), 0UL);

	process_tls_set(process_get_current(), saved);
	set_tls(saved);
	KTEST_END();
}

void ktest_vfork_complete_clears_link(void)
{
	process_t dummy;
	process_t *parent = process_get_current();

	KTEST_BEGIN("vfork_complete_clears_link");
	KASSERT(parent != NULL);
	KASSERT_EQ(CLONE_VFORK, 0x00004000UL);

	memset(&dummy, 0, sizeof(dummy));
	KASSERT_EQ(process_vfork_link(parent, &dummy), 0);
	KASSERT_EQ(process_vfork_parent_blocked(parent), 1);
	process_vfork_complete(&dummy);
	KASSERT_EQ(process_vfork_parent_blocked(parent), 0);

	KASSERT_EQ(process_vfork_link(parent, &dummy), 0);
	process_mm_release_on_exit(&dummy);
	KASSERT_EQ(process_vfork_parent_blocked(parent), 0);
	KTEST_END();
}

/*
 * Capabilities reach the task's user namespace and those below, never the one
 * above nor a sibling; who made a namespace has them all in it, from its
 * parent only (Linux cap_capable()).
 */
void ktest_user_ns_capable(void)
{
	static struct user_namespace child;
	static struct user_namespace sibling;
	static struct user_namespace grandchild;
	static process_t p;

	KTEST_BEGIN("user_ns_capable");
	child.parent = &init_user_ns;
	child.level = 1;
	child.owner = 1000;
	sibling = child;
	grandchild.parent = &child;
	grandchild.level = 2;
	grandchild.owner = 2000;

	/* Root of a namespace of its own. */
	p.user_ns = &child;
	p.euid = 1000;
	p.cap_effective = CAP_VALID_MASK;
	KASSERT(!task_ns_capable(&p, &init_user_ns, CAP_SYS_ADMIN));
	KASSERT(!task_ns_capable(&p, &sibling, CAP_SYS_ADMIN));
	KASSERT(task_ns_capable(&p, &child, CAP_SYS_ADMIN));
	KASSERT(task_ns_capable(&p, &grandchild, CAP_SYS_ADMIN));
	KASSERT(!task_ns_capable(&p, &child, CAP_LAST_CAP + 1));

	/* No capability: what it made, and only from the parent. */
	p.user_ns = &init_user_ns;
	p.cap_effective = 0;
	KASSERT(!task_ns_capable(&p, &init_user_ns, CAP_KILL));
	KASSERT(task_ns_capable(&p, &child, CAP_KILL));
	KASSERT(task_ns_capable(&p, &grandchild, CAP_KILL));
	p.euid = 2000;
	KASSERT(!task_ns_capable(&p, &child, CAP_KILL));
	KASSERT(!task_ns_capable(&p, &grandchild, CAP_KILL));

	/* One capability of the system is over all of them. */
	p.cap_effective = 1ULL << CAP_KILL;
	KASSERT(task_ns_capable(&p, &grandchild, CAP_KILL));
	KASSERT(!task_ns_capable(&p, &grandchild, CAP_SYS_ADMIN));
	KTEST_END();
}

static uint32_t ktest_child_id(uint32_t id)
{
	return id < 10 ? id + 1000 : (uint32_t)-1;
}

/*
 * A task whose namespace has the ids 0 to 9, 1000 to 1009 outside, gives and
 * gets those; the kernel keeps the outer ones. One it does not have is EINVAL
 * going in and 65534 coming out.
 */
void ktest_user_ns_ids(void)
{
	static struct uid_gid_extent ten = { 0, 1000, 10 };
	static struct user_namespace child;
	static const uint8_t acl_in[] = {
		2, 0, 0, 0,				/* version */
		2, 0, 7, 0, 3, 0, 0, 0,			/* user 3 */
		8, 0, 7, 0, 200, 0, 0, 0,		/* group 200 */
	};
	process_t *p = process_get_current();
	struct user_namespace *own = p->user_ns;
	uint32_t ids[6] = { p->uid, p->euid, p->suid, p->gid, p->egid, p->sgid };
	uint64_t caps = p->cap_effective;
	uint64_t permitted = p->cap_permitted;
	uint32_t opt;
	uint8_t acl[sizeof(acl_in)];
	uid_t r;
	uid_t e;
	uid_t s;

	KTEST_BEGIN("user_ns_ids");
	child.parent = &init_user_ns;
	child.level = 1;
	child.uid_map.extent = &ten;
	child.gid_map.extent = &ten;
	atomic_set(&child.uid_map.nr, 1);
	atomic_set(&child.gid_map.nr, 1);

	p->user_ns = &child;
	p->cap_effective = CAP_VALID_MASK;
	KASSERT_EQ(sys_setresgid(4, 5, 6), 0);
	KASSERT(p->gid == 1004 && p->egid == 1005 && p->sgid == 1006);
	KASSERT(sys_getgid() == 4 && sys_getegid() == 5);
	KASSERT_EQ(sys_setuid(10), -EINVAL);
	KASSERT_EQ(sys_setgid(1004), -EINVAL);
	KASSERT_EQ(sys_setresuid(1, 2, 10), -EINVAL);
	KASSERT_EQ(sys_setresuid(1, 2, 3), 0);
	KASSERT(p->uid == 1001 && p->euid == 1002 && p->suid == 1003);
	KASSERT_EQ(sys_setreuid((uid_t)-1, 1), 0);
	KASSERT(p->uid == 1001 && p->euid == 1001);
	p->uid = 0;
	p->suid = 1009;
	KASSERT_EQ(sys_getuid(), OVERFLOW_ID);
	KASSERT_EQ(sys_getresuid(&r, &e, &s), 0);
	KASSERT(r == OVERFLOW_ID && e == 1 && s == 9);

	opt = (uint32_t)-1;
	KASSERT(current_make_kuid(&opt) == 0 && opt == (uint32_t)-1);
	opt = 7;
	KASSERT(current_make_kgid(&opt) == 0 && opt == 1007);
	KASSERT(from_kuid(&child, 0) == (uint32_t)-1);
	KASSERT(from_kuid(&init_user_ns, 0) == 0);

	/* CAP_SETUID in a namespace is none over the one above. */
	p->user_ns = &init_user_ns;
	p->cap_effective = 0;
	p->cap_permitted = 0;
	KASSERT_EQ(sys_setuid(0), 0);
	KASSERT_EQ(sys_setuid(77), -EPERM);

	p->user_ns = own;
	p->uid = ids[0];
	p->euid = ids[1];
	p->suid = ids[2];
	p->gid = ids[3];
	p->egid = ids[4];
	p->sgid = ids[5];
	p->cap_effective = caps;
	p->cap_permitted = permitted;

	memcpy(acl, acl_in, sizeof(acl));
	KASSERT_EQ(posix_acl_map_ids(acl, sizeof(acl), ktest_child_id,
				     ktest_child_id), -EINVAL);
	KASSERT(acl[8] == 0xeb && acl[9] == 0x03 && acl[16] == 0xff);
	KTEST_END();
}
