/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Rust helpers for poll_wait() and IR0_MKDEV().
 */

#include <ir0/poll.h>
#include <ir0/rust_helpers.h>
#include <ir0/types.h>

void ir0_rust_poll_wait(struct file *f, struct wait_queue_head *wq,
			struct poll_table_struct *pt)
{
	poll_wait(f, wq, pt);
}

uint32_t ir0_rust_mkdev(uint32_t major, uint32_t minor)
{
	return IR0_MKDEV(major, minor);
}
