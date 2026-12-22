/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: cpu_flags.c
 * Description: The x86 "flags" line of /proc/cpuinfo (Linux x86_cap_flags
 *              and the features it clears for state it does not manage).
 */

#include "cpu_flags.h"
#include "fpu_xstate.h"

/* Feature names, in Linux /proc/cpuinfo spelling. */
static const struct
{
	uint8_t word;
	uint8_t bit;
	const char *name;
} cpuinfo_flags[] = {
	{ CPUINFO_1_EDX, 0, "fpu" }, { CPUINFO_1_EDX, 1, "vme" },
	{ CPUINFO_1_EDX, 2, "de" }, { CPUINFO_1_EDX, 3, "pse" },
	{ CPUINFO_1_EDX, 4, "tsc" }, { CPUINFO_1_EDX, 5, "msr" },
	{ CPUINFO_1_EDX, 6, "pae" }, { CPUINFO_1_EDX, 7, "mce" },
	{ CPUINFO_1_EDX, 8, "cx8" }, { CPUINFO_1_EDX, 9, "apic" },
	{ CPUINFO_1_EDX, 11, "sep" }, { CPUINFO_1_EDX, 12, "mtrr" },
	{ CPUINFO_1_EDX, 13, "pge" }, { CPUINFO_1_EDX, 14, "mca" },
	{ CPUINFO_1_EDX, 15, "cmov" }, { CPUINFO_1_EDX, 16, "pat" },
	{ CPUINFO_1_EDX, 17, "pse36" }, { CPUINFO_1_EDX, 18, "pn" },
	{ CPUINFO_1_EDX, 19, "clflush" }, { CPUINFO_1_EDX, 21, "dts" },
	{ CPUINFO_1_EDX, 22, "acpi" }, { CPUINFO_1_EDX, 23, "mmx" },
	{ CPUINFO_1_EDX, 24, "fxsr" }, { CPUINFO_1_EDX, 25, "sse" },
	{ CPUINFO_1_EDX, 26, "sse2" }, { CPUINFO_1_EDX, 27, "ss" },
	{ CPUINFO_1_EDX, 28, "ht" }, { CPUINFO_1_EDX, 29, "tm" },
	{ CPUINFO_1_EDX, 30, "ia64" }, { CPUINFO_1_EDX, 31, "pbe" },
	{ CPUINFO_E1_EDX, 11, "syscall" }, { CPUINFO_E1_EDX, 19, "mp" },
	{ CPUINFO_E1_EDX, 20, "nx" }, { CPUINFO_E1_EDX, 22, "mmxext" },
	{ CPUINFO_E1_EDX, 25, "fxsr_opt" }, { CPUINFO_E1_EDX, 26, "pdpe1gb" },
	{ CPUINFO_E1_EDX, 27, "rdtscp" }, { CPUINFO_E1_EDX, 29, "lm" },
	{ CPUINFO_E1_EDX, 30, "3dnowext" }, { CPUINFO_E1_EDX, 31, "3dnow" },
	{ CPUINFO_1_ECX, 0, "pni" }, { CPUINFO_1_ECX, 1, "pclmulqdq" },
	{ CPUINFO_1_ECX, 2, "dtes64" }, { CPUINFO_1_ECX, 3, "monitor" },
	{ CPUINFO_1_ECX, 4, "ds_cpl" }, { CPUINFO_1_ECX, 5, "vmx" },
	{ CPUINFO_1_ECX, 6, "smx" }, { CPUINFO_1_ECX, 7, "est" },
	{ CPUINFO_1_ECX, 8, "tm2" }, { CPUINFO_1_ECX, 9, "ssse3" },
	{ CPUINFO_1_ECX, 10, "cid" }, { CPUINFO_1_ECX, 11, "sdbg" },
	{ CPUINFO_1_ECX, 12, "fma" }, { CPUINFO_1_ECX, 13, "cx16" },
	{ CPUINFO_1_ECX, 14, "xtpr" }, { CPUINFO_1_ECX, 15, "pdcm" },
	{ CPUINFO_1_ECX, 17, "pcid" }, { CPUINFO_1_ECX, 18, "dca" },
	{ CPUINFO_1_ECX, 19, "sse4_1" }, { CPUINFO_1_ECX, 20, "sse4_2" },
	{ CPUINFO_1_ECX, 21, "x2apic" }, { CPUINFO_1_ECX, 22, "movbe" },
	{ CPUINFO_1_ECX, 23, "popcnt" },
	{ CPUINFO_1_ECX, 24, "tsc_deadline_timer" },
	{ CPUINFO_1_ECX, 25, "aes" }, { CPUINFO_1_ECX, 26, "xsave" },
	{ CPUINFO_1_ECX, 28, "avx" }, { CPUINFO_1_ECX, 29, "f16c" },
	{ CPUINFO_1_ECX, 30, "rdrand" }, { CPUINFO_1_ECX, 31, "hypervisor" },
	{ CPUINFO_E1_ECX, 0, "lahf_lm" }, { CPUINFO_E1_ECX, 1, "cmp_legacy" },
	{ CPUINFO_E1_ECX, 2, "svm" }, { CPUINFO_E1_ECX, 3, "extapic" },
	{ CPUINFO_E1_ECX, 4, "cr8_legacy" }, { CPUINFO_E1_ECX, 5, "abm" },
	{ CPUINFO_E1_ECX, 6, "sse4a" }, { CPUINFO_E1_ECX, 7, "misalignsse" },
	{ CPUINFO_E1_ECX, 8, "3dnowprefetch" }, { CPUINFO_E1_ECX, 9, "osvw" },
	{ CPUINFO_E1_ECX, 10, "ibs" }, { CPUINFO_E1_ECX, 11, "xop" },
	{ CPUINFO_E1_ECX, 12, "skinit" }, { CPUINFO_E1_ECX, 13, "wdt" },
	{ CPUINFO_E1_ECX, 15, "lwp" }, { CPUINFO_E1_ECX, 16, "fma4" },
	{ CPUINFO_E1_ECX, 17, "tce" }, { CPUINFO_E1_ECX, 19, "nodeid_msr" },
	{ CPUINFO_E1_ECX, 21, "tbm" }, { CPUINFO_E1_ECX, 22, "topoext" },
	{ CPUINFO_E1_ECX, 23, "perfctr_core" },
	{ CPUINFO_E1_ECX, 24, "perfctr_nb" }, { CPUINFO_E1_ECX, 26, "bpext" },
	{ CPUINFO_E1_ECX, 27, "ptsc" }, { CPUINFO_E1_ECX, 28, "perfctr_llc" },
	{ CPUINFO_E1_ECX, 29, "mwaitx" },
	{ CPUINFO_7_EBX, 0, "fsgsbase" }, { CPUINFO_7_EBX, 1, "tsc_adjust" },
	{ CPUINFO_7_EBX, 2, "sgx" }, { CPUINFO_7_EBX, 3, "bmi1" },
	{ CPUINFO_7_EBX, 4, "hle" }, { CPUINFO_7_EBX, 5, "avx2" },
	{ CPUINFO_7_EBX, 7, "smep" }, { CPUINFO_7_EBX, 8, "bmi2" },
	{ CPUINFO_7_EBX, 9, "erms" }, { CPUINFO_7_EBX, 10, "invpcid" },
	{ CPUINFO_7_EBX, 11, "rtm" }, { CPUINFO_7_EBX, 12, "cqm" },
	{ CPUINFO_7_EBX, 14, "mpx" }, { CPUINFO_7_EBX, 15, "rdt_a" },
	{ CPUINFO_7_EBX, 16, "avx512f" }, { CPUINFO_7_EBX, 17, "avx512dq" },
	{ CPUINFO_7_EBX, 18, "rdseed" }, { CPUINFO_7_EBX, 19, "adx" },
	{ CPUINFO_7_EBX, 20, "smap" }, { CPUINFO_7_EBX, 21, "avx512ifma" },
	{ CPUINFO_7_EBX, 23, "clflushopt" }, { CPUINFO_7_EBX, 24, "clwb" },
	{ CPUINFO_7_EBX, 25, "intel_pt" }, { CPUINFO_7_EBX, 26, "avx512pf" },
	{ CPUINFO_7_EBX, 27, "avx512er" }, { CPUINFO_7_EBX, 28, "avx512cd" },
	{ CPUINFO_7_EBX, 29, "sha_ni" }, { CPUINFO_7_EBX, 30, "avx512bw" },
	{ CPUINFO_7_EBX, 31, "avx512vl" },
	{ CPUINFO_7_ECX, 1, "avx512vbmi" }, { CPUINFO_7_ECX, 2, "umip" },
	{ CPUINFO_7_ECX, 3, "pku" }, { CPUINFO_7_ECX, 4, "ospke" },
	{ CPUINFO_7_ECX, 5, "waitpkg" }, { CPUINFO_7_ECX, 6, "avx512_vbmi2" },
	{ CPUINFO_7_ECX, 8, "gfni" }, { CPUINFO_7_ECX, 9, "vaes" },
	{ CPUINFO_7_ECX, 10, "vpclmulqdq" }, { CPUINFO_7_ECX, 11, "avx512_vnni" },
	{ CPUINFO_7_ECX, 12, "avx512_bitalg" }, { CPUINFO_7_ECX, 13, "tme" },
	{ CPUINFO_7_ECX, 14, "avx512_vpopcntdq" }, { CPUINFO_7_ECX, 16, "la57" },
	{ CPUINFO_7_ECX, 22, "rdpid" }, { CPUINFO_7_ECX, 24, "bus_lock_detect" },
	{ CPUINFO_7_ECX, 25, "cldemote" }, { CPUINFO_7_ECX, 27, "movdiri" },
	{ CPUINFO_7_ECX, 28, "movdir64b" }, { CPUINFO_7_ECX, 29, "enqcmd" },
	{ CPUINFO_7_ECX, 30, "sgx_lc" },
	{ CPUINFO_7_EDX, 2, "avx512_4vnniw" }, { CPUINFO_7_EDX, 3, "avx512_4fmaps" },
	{ CPUINFO_7_EDX, 4, "fsrm" }, { CPUINFO_7_EDX, 8, "avx512_vp2intersect" },
	{ CPUINFO_7_EDX, 10, "md_clear" }, { CPUINFO_7_EDX, 14, "serialize" },
	{ CPUINFO_7_EDX, 16, "tsxldtrk" }, { CPUINFO_7_EDX, 18, "pconfig" },
	{ CPUINFO_7_EDX, 19, "arch_lbr" }, { CPUINFO_7_EDX, 20, "ibt" },
	{ CPUINFO_7_EDX, 22, "amx_bf16" }, { CPUINFO_7_EDX, 23, "avx512_fp16" },
	{ CPUINFO_7_EDX, 24, "amx_tile" }, { CPUINFO_7_EDX, 25, "amx_int8" },
	{ CPUINFO_7_EDX, 28, "flush_l1d" }, { CPUINFO_7_EDX, 29, "arch_capabilities" },
};

/*
 * What the CPU has but a program here cannot use, so not shown (Linux
 * clears these the same way when it does not manage their state): the
 * AVX-512 and AMX state, protection keys, five-level paging.
 */
static const uint32_t cpuinfo_unusable[CPUINFO_WORDS] = {
	[CPUINFO_7_EBX] = 1U << 16 | 1U << 17 | 1U << 21 | 1U << 26 |
			  1U << 27 | 1U << 28 | 1U << 30 | 1U << 31,
	[CPUINFO_7_ECX] = 1U << 1 | 1U << 3 | 1U << 4 | 1U << 6 | 1U << 11 |
			  1U << 12 | 1U << 14 | 1U << 16,
	[CPUINFO_7_EDX] = 1U << 2 | 1U << 3 | 1U << 8 | 1U << 22 | 1U << 23 |
			  1U << 24 | 1U << 25,
};

/* VEX-encoded features: usable only with the AVX state in XCR0. */
static const uint32_t cpuinfo_needs_ymm[CPUINFO_WORDS] = {
	[CPUINFO_1_ECX] = 1U << 12 | 1U << 28 | 1U << 29,
	[CPUINFO_E1_ECX] = 1U << 11 | 1U << 16 | 1U << 21,
	[CPUINFO_7_EBX] = 1U << 3 | 1U << 5 | 1U << 8,
	[CPUINFO_7_ECX] = 1U << 9 | 1U << 10,
};

static void cpuid_regs(uint32_t leaf, uint32_t r[4])
{
	__asm__ volatile("cpuid"
			 : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
			 : "a"(leaf), "c"(0));
}

void cpuinfo_read_words(uint32_t words[CPUINFO_WORDS])
{
	uint32_t r[4];
	uint32_t top;
	int i;

	for (i = 0; i < CPUINFO_WORDS; i++)
		words[i] = 0;
	cpuid_regs(0, r);
	top = r[0];
	cpuid_regs(1, r);
	words[CPUINFO_1_EDX] = r[3];
	words[CPUINFO_1_ECX] = r[2];
	if (top >= 7)
	{
		cpuid_regs(7, r);
		words[CPUINFO_7_EBX] = r[1];
		words[CPUINFO_7_ECX] = r[2];
		words[CPUINFO_7_EDX] = r[3];
	}
	cpuid_regs(0x80000000u, r);
	if (r[0] >= 0x80000001u)
	{
		cpuid_regs(0x80000001u, r);
		words[CPUINFO_E1_EDX] = r[3];
		words[CPUINFO_E1_ECX] = r[2];
	}
}

static void flags_puts(char *buf, size_t count, size_t *off, const char *s)
{
	while (*s && *off + 1 < count)
		buf[(*off)++] = *s++;
	buf[*off] = '\0';
}

size_t cpuinfo_flags_line(const uint32_t words[CPUINFO_WORDS], char *buf,
			  size_t count)
{
	int ymm = (fpu_xstate_features(0) & FPU_XFEATURE_YMM) != 0;
	size_t off = 0;
	size_t i;

	if (!buf || count == 0)
		return 0;
	flags_puts(buf, count, &off, "flags\t\t:");
	for (i = 0; i < sizeof(cpuinfo_flags) / sizeof(cpuinfo_flags[0]); i++)
	{
		uint8_t w = cpuinfo_flags[i].word;
		uint32_t bit = 1U << cpuinfo_flags[i].bit;

		if (!(words[w] & bit) || (cpuinfo_unusable[w] & bit) ||
		    ((cpuinfo_needs_ymm[w] & bit) && !ymm))
			continue;
		flags_puts(buf, count, &off, " ");
		flags_puts(buf, count, &off, cpuinfo_flags[i].name);
	}
	flags_puts(buf, count, &off, "\n");
	return off;
}
