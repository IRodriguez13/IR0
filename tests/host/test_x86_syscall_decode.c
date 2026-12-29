/* SPDX-License-Identifier: GPL-3.0-only */

#include "test_harness.h"

#include <stdbool.h>
#include <ir0/syscall_id.h>
#include <ir0/syscall_linux.h>

extern enum ir0_syscall_id x86_test_syscall_decode_number(uint64_t abi_number);

void test_x86_syscall_decode_contract(void)
{
	unsigned int decoded = 0;
	unsigned int number;
	bool seen[IR0_SYSCALL_COUNT] = { false };

	TEST_BEGIN("x86-64 syscall ABI decoder contract");
	ASSERT(x86_test_syscall_decode_number(__NR_read) == IR0_SYSCALL_READ);
	ASSERT(x86_test_syscall_decode_number(__NR_rt_sigreturn) ==
	       IR0_SYSCALL_RT_SIGRETURN);
	ASSERT(x86_test_syscall_decode_number(__NR_clone) == IR0_SYSCALL_CLONE);
	ASSERT(x86_test_syscall_decode_number(__NR_fork) == IR0_SYSCALL_FORK);
	ASSERT(x86_test_syscall_decode_number(435) == IR0_SYSCALL_CLONE3);
	ASSERT(x86_test_syscall_decode_number(436) ==
	       IR0_SYSCALL_CLOSE_RANGE);
	ASSERT(x86_test_syscall_decode_number(187) == IR0_SYSCALL_READAHEAD);
	ASSERT(x86_test_syscall_decode_number(221) == IR0_SYSCALL_FADVISE64);
	ASSERT(x86_test_syscall_decode_number(__NR_timer_create) ==
	       IR0_SYSCALL_TIMER_CREATE);
	ASSERT(x86_test_syscall_decode_number(__NR_mremap) == IR0_SYSCALL_MREMAP);
	ASSERT(x86_test_syscall_decode_number(64) == IR0_SYSCALL_SEMGET);
	ASSERT(x86_test_syscall_decode_number(220) == IR0_SYSCALL_SEMTIMEDOP);
	ASSERT(x86_test_syscall_decode_number(70) == IR0_SYSCALL_MSGRCV);
	ASSERT(x86_test_syscall_decode_number(71) == IR0_SYSCALL_MSGCTL);
	ASSERT(x86_test_syscall_decode_number(101) == IR0_SYSCALL_PTRACE);
	ASSERT(x86_test_syscall_decode_number(317) == IR0_SYSCALL_SECCOMP);
	ASSERT(x86_test_syscall_decode_number(237) == IR0_SYSCALL_MBIND);
	ASSERT(x86_test_syscall_decode_number(279) == IR0_SYSCALL_MOVE_PAGES);
	ASSERT(x86_test_syscall_decode_number(__NR_signalfd4) ==
	       IR0_SYSCALL_SIGNALFD4);
	ASSERT(x86_test_syscall_decode_number(__NR_timer_delete) ==
	       IR0_SYSCALL_TIMER_DELETE);
	ASSERT(x86_test_syscall_decode_number(__NR_clock_gettime) ==
	       IR0_SYSCALL_CLOCK_GETTIME);
	ASSERT(x86_test_syscall_decode_number(__NR_clock_gettime64) ==
	       IR0_SYSCALL_CLOCK_GETTIME64);
	ASSERT(x86_test_syscall_decode_number(__NR_swapon) == IR0_SYSCALL_SWAPON);
	ASSERT(x86_test_syscall_decode_number(__NR_swapoff) ==
	       IR0_SYSCALL_SWAPOFF);
	ASSERT(x86_test_syscall_decode_number(__NR_pread64) ==
	       IR0_SYSCALL_PREAD64);
	ASSERT(x86_test_syscall_decode_number(__NR_pwrite64) ==
	       IR0_SYSCALL_PWRITE64);
	ASSERT(x86_test_syscall_decode_number(__NR_sendfile) ==
	       IR0_SYSCALL_SENDFILE);
	ASSERT(x86_test_syscall_decode_number(__NR_preadv2) ==
	       IR0_SYSCALL_PREADV2);
	ASSERT(x86_test_syscall_decode_number(__NR_copy_file_range) ==
	       IR0_SYSCALL_COPY_FILE_RANGE);
	ASSERT(x86_test_syscall_decode_number(__NR_linkat) == IR0_SYSCALL_LINKAT);
	ASSERT(x86_test_syscall_decode_number(__NR_statx) == IR0_SYSCALL_STATX);
	ASSERT(x86_test_syscall_decode_number(__NR_time) == IR0_SYSCALL_TIME);
	ASSERT(x86_test_syscall_decode_number(__NR_lchown) == IR0_SYSCALL_LCHOWN);
	ASSERT(x86_test_syscall_decode_number(__NR_madvise) ==
	       IR0_SYSCALL_MADVISE);
	ASSERT(x86_test_syscall_decode_number(UINT64_MAX) == IR0_SYSCALL_UNKNOWN);
	/* glibc's getpgrp() takes its result unchecked: it must be decoded. */
	ASSERT(x86_test_syscall_decode_number(111) == IR0_SYSCALL_GETPGRP);
	/* creat(2) exists on x86_64 only; libICE's lock file uses it. */
	ASSERT(x86_test_syscall_decode_number(85) == IR0_SYSCALL_CREAT);
	/* modify_ldt(2) exists on x86 only; Wine's WoW64 uses it. */
	ASSERT(x86_test_syscall_decode_number(__NR_modify_ldt) ==
	       IR0_SYSCALL_MODIFY_LDT);
	/* pivot_root(2) is 155 on x86_64. systemd switch-root uses it. */
	ASSERT(x86_test_syscall_decode_number(__NR_pivot_root) ==
	       IR0_SYSCALL_PIVOT_ROOT);
	ASSERT(x86_test_syscall_decode_number(306) == IR0_SYSCALL_SYNCFS);
	for (number = 0; number < 1024; number++)
	{
		enum ir0_syscall_id id = x86_test_syscall_decode_number(number);

		if (id == IR0_SYSCALL_UNKNOWN)
			continue;
		ASSERT(id > IR0_SYSCALL_UNKNOWN && id < IR0_SYSCALL_COUNT);
		ASSERT(!seen[id]);
		seen[id] = true;
		decoded++;
	}
	/* Keep the native ABI catalog and its regression test in lockstep.
	 * 252 plus the twelve x86_64 xattr syscalls exported for POSIX ACLs
	 * and modify_ldt, which no other ISA has. */
	ASSERT(decoded == 277);
	TEST_END();
}
