/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: cpu_flags.h
 * Description: The x86 feature words /proc/cpuinfo prints, and their
 *              "flags" line (shared by the x86-64 and hosted platforms).
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * The CPUID registers /proc/cpuinfo flags come from, in the order of
 * Linux's capability words (0, 1, 4, 6, 9, 16, 18).
 */
enum cpuinfo_word
{
	CPUINFO_1_EDX,	/* leaf 1 */
	CPUINFO_E1_EDX,	/* leaf 0x80000001 */
	CPUINFO_1_ECX,
	CPUINFO_E1_ECX,
	CPUINFO_7_EBX,	/* leaf 7, subleaf 0 */
	CPUINFO_7_ECX,
	CPUINFO_7_EDX,
	CPUINFO_WORDS,
};

/* CPUID of the running CPU into @words (every word, 0 where absent). */
void cpuinfo_read_words(uint32_t words[CPUINFO_WORDS]);

/*
 * The "flags\t\t: ...\n" line of /proc/cpuinfo for @words into @buf (NUL
 * terminated, cut at @count): the features a program can use, in Linux's
 * spelling. Returns the bytes written.
 */
size_t cpuinfo_flags_line(const uint32_t words[CPUINFO_WORDS], char *buf,
			  size_t count);
