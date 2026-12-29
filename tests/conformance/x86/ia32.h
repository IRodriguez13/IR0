/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * What the i386 programs of cases_x86_ia32.c share: system calls by int $0x80
 * and the report of the first check that fails, with exit status 1.
 */

#pragma once

#include <stdint.h>
#include <asm/unistd_32.h>

#define NARGS(a)	((long)(a))
#define SC(nr, a, b, c, d, e, f)                                             \
	sys(nr, NARGS(a), NARGS(b), NARGS(c), NARGS(d), NARGS(e), NARGS(f))
#define SC3(nr, a, b, c) SC(nr, a, b, c, 0, 0, 0)
#define CHECK(cond)                                                          \
	do                                                                   \
	{                                                                    \
		if (!(cond))                                                 \
			fail(__FILE__, __LINE__);                            \
	} while (0)

static inline long sys(long nr, long a, long b, long c, long d, long e, long f)
{
	long args[7] = { nr, b, c, d, e, f, a };
	long ret;

	/* EBX and EBP by hand: the compiler may need them. */
	__asm__ volatile("push %%ebx\n"
			 "push %%ebp\n"
			 "mov 24(%%eax), %%ebx\n"
			 "mov 4(%%eax), %%ecx\n"
			 "mov 8(%%eax), %%edx\n"
			 "mov 12(%%eax), %%esi\n"
			 "mov 16(%%eax), %%edi\n"
			 "mov 20(%%eax), %%ebp\n"
			 "mov (%%eax), %%eax\n"
			 "int $0x80\n"
			 "pop %%ebp\n"
			 "pop %%ebx\n"
			 : "=a"(ret)
			 : "0"(args)
			 : "ecx", "edx", "esi", "edi", "memory", "cc");
	return ret;
}

static __attribute__((noreturn)) void quit(int code)
{
	for (;;)
		SC3(__NR_exit_group, code, 0, 0);
}

static inline uint32_t length(const char *s)
{
	uint32_t n = 0;

	while (s[n])
		n++;
	return n;
}

static inline int same(const char *a, const char *b)
{
	while (*a && *a == *b)
	{
		a++;
		b++;
	}
	return *a == *b;
}

static __attribute__((noreturn)) void fail(const char *file, int line)
{
	char text[] = ":0000\n";
	int i;

	for (i = 4; i > 0; i--, line /= 10)
		text[i] = (char)('0' + line % 10);
	SC3(__NR_write, 1, "# ", 2);
	SC3(__NR_write, 1, file, length(file));
	SC3(__NR_write, 1, text, sizeof(text) - 1);
	quit(1);
}
