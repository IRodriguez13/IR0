/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — C entry points the Rust abstractions call.
 *
 * These exist because the public headers expose them as macros or as
 * static inline functions, which bindgen does not emit. The bodies live
 * in rust/helpers/.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

void ir0_rust_kfree(void *ptr);
void ir0_rust_panic(const char *msg);
void ir0_rust_klog_info(const char *component, const char *msg);
void ir0_rust_klog_error(const char *component, const char *msg);
void ir0_rust_klog_smoke(const char *tag);
uintptr_t ir0_rust_virt_to_phys(const void *addr);
void *ir0_rust_phys_to_virt(uintptr_t phys);

struct ir0_spinlock;
unsigned long ir0_rust_spin_lock_irqsave(struct ir0_spinlock *lock);
void ir0_rust_spin_unlock_irqrestore(struct ir0_spinlock *lock,
				     unsigned long flags);

struct file;
struct wait_queue_head;
struct poll_table_struct;
void ir0_rust_poll_wait(struct file *f, struct wait_queue_head *wq,
			struct poll_table_struct *pt);
uint32_t ir0_rust_mkdev(uint32_t major, uint32_t minor);
unsigned int ir0_rust_cpu_id(void);
