/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Big kernel lock (smp-scheduler-design.md D7, stage S3; historical Linux
 * <linux/smp_lock.h> lock_kernel()). One global lock serializes all kernel
 * code that is not an interrupt handler: at most one CPU runs it at a time.
 *
 * Taken on every entry from user mode (syscall, user exception, the exit
 * work after an interrupt from user mode) and when an idle loop leaves
 * cpu_idle(); released on every return to user mode and before cpu_idle().
 * schedule() drops it before the switch and the task that resumes takes it
 * again, so a task in the kernel always holds it while it runs. Interrupt
 * handlers never take it.
 *
 * Both calls are idempotent on the calling CPU: lock_kernel() on a CPU that
 * holds it and unlock_kernel() on one that does not do nothing, so each
 * path to user mode can release it without knowing how it was entered.
 * Fine-grained locks replace it subsystem by subsystem (S5, S6).
 */
#pragma once

/* Take the lock for this CPU; spins while another CPU holds it. */
void lock_kernel(void);

/* Release it if this CPU holds it. */
void unlock_kernel(void);

/* 1 when this CPU holds the lock. */
int kernel_locked(void);
