/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — completions (Linux <linux/completion.h>).
 *
 * One side waits for an event that the other side signals once, from task
 * or interrupt context: a device request finishing, a thread starting.
 * Each complete() lets one wait through; complete_all() lets every present
 * and future wait through until reinit_completion().
 */

#pragma once

#include <stdint.h>
#include <ir0/wait.h>

struct completion
{
	unsigned int done;
	wait_queue_head_t wait;
};

#define COMPLETION_INITIALIZER { .done = 0, .wait = WAIT_QUEUE_HEAD_INIT }

void init_completion(struct completion *x);
/* Forget the signals already given; nobody may be waiting. */
void reinit_completion(struct completion *x);
/* Let one wait through. Safe from interrupt context. */
void complete(struct completion *x);
/* Let every wait through until reinit_completion(). Interrupt-safe. */
void complete_all(struct completion *x);
/* Sleep until complete() or complete_all(); signals do not end it. */
void wait_for_completion(struct completion *x);
/* As wait_for_completion(), until SIGKILL: 0, or -ERESTARTSYS when killed. */
int wait_for_completion_killable(struct completion *x);
/* And until any signal that is not blocked. */
int wait_for_completion_interruptible(struct completion *x);
/*
 * As wait_for_completion(), for at most @timeout_ns. Returns non-zero when
 * completed, 0 when the time ran out (Linux returns the jiffies left).
 */
int wait_for_completion_timeout(struct completion *x, uint64_t timeout_ns);
