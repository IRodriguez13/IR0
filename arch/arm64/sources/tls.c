/* SPDX-License-Identifier: GPL-3.0-only */
/* ARM64 userspace TLS-base provider. */

#include <ir0/errno.h>
#include <ir0/tls.h>

void tls_set_base(uint64_t base)
{
	__asm__ volatile("msr tpidr_el0, %0" :: "r"(base) : "memory");
}

/* arm64 has no arch_prctl(2) and no other user base register. */
int64_t tls_arch_prctl(struct task *t, int code, unsigned long addr)
{
	(void)t;
	(void)code;
	(void)addr;
	return -EINVAL;
}

void tls_flush_thread(struct task *t)
{
	(void)t;
}
