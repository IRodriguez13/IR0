/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: ill_code.c
 * Description: An undefined instruction reports the Linux SIGILL si_code.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <signal.h>
#include <string.h>
#include <unistd.h>
#if defined(__aarch64__)
/* An undefined instruction is ILL_ILLOPC. */
#define ILL_EXPECT 1
#define ILLEGAL_INSN() __asm__ volatile(".inst 0x00000000")
#else
/* x86 #UD (ud2) is ILL_ILLOPN. */
#define ILL_EXPECT 2
#define ILLEGAL_INSN() __asm__ volatile("ud2")
#endif

#include "ir0/ksft.h"

static void on_ill(int sig, siginfo_t *info, void *uc)
{
	(void)sig;
	(void)uc;
	ksft_test_result(info && info->si_code == ILL_EXPECT, "ill_code");
	_exit(ksft_exit());
}

int main(void)
{
	struct sigaction sa;

	ksft_set_plan(1);
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_ill;
	sa.sa_flags = SA_SIGINFO;
	if (sigaction(SIGILL, &sa, 0) != 0)
	{
		ksft_test_result(0, "ill_code");
		return ksft_exit();
	}
	ILLEGAL_INSN();
	ksft_test_result(0, "ill_code");
	return ksft_exit();
}
