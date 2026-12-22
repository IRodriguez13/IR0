/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: platform.c
 * Description: x86-64 CPUID helpers + PC/QEMU platform power ops.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <asm/apic.h>
#include <config.h>
#include <ir0/cpu.h>
#include <asm/processor.h>
#include <ir0/delay.h>
#include <ir0/acpi_pm.h>
#include <asm/setup.h>
#include <ir0/platform_ops.h>
#include <ir0/cpu_info.h>
#include <ir0/errno.h>
#include <ir0/ktm/klog.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <asm/io.h>

/* CPUID.7.0:EBX and CPUID.1:ECX (Intel SDM volume 2A). */
#define CPUID_7_EBX_RDSEED (1U << 18)
#define CPUID_1_ECX_RDRAND (1U << 30)
/* Intel's advice: a working RDRAND does not fail ten times in a row. */
#define RDRAND_RETRIES 10

#if defined(__MINGW32__) || defined(__MINGW64__) || defined(_WIN32)
#define MINGW_BUILD 1
#else
#define MINGW_BUILD 0
#endif

/**
 * Execute CPUID instruction
 * @leaf: CPUID leaf (eax input)
 * @subleaf: CPUID subleaf (ecx input)
 * @eax: Output for EAX register
 * @ebx: Output for EBX register
 * @ecx: Output for ECX register
 * @edx: Output for EDX register
 */
static inline void cpuid_count(uint32_t leaf, uint32_t subleaf,
                         uint32_t *eax, uint32_t *ebx,
                         uint32_t *ecx, uint32_t *edx)
{
    #if MINGW_BUILD
        __asm__ __volatile__("cpuid"
                            : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                            : "a"(leaf), "c"(subleaf)
                            : "memory");
    #else
        asm volatile("cpuid"
                    : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                    : "a"(leaf), "c"(subleaf));
    #endif
}

int cpu_random_seed(uint64_t *word)
{
	uint32_t eax, ebx, ecx, edx;
	uint32_t max_leaf;
	uint8_t ok;
	int i;

	cpuid_count(0, 0, &max_leaf, &ebx, &ecx, &edx);
	if (max_leaf >= 7)
	{
		cpuid_count(7, 0, &eax, &ebx, &ecx, &edx);
		if (ebx & CPUID_7_EBX_RDSEED)
		{
			__asm__ volatile("rdseed %0; setc %1"
					 : "=r"(*word), "=qm"(ok) : : "cc");
			if (ok)
				return 1;
		}
	}
	cpuid_count(1, 0, &eax, &ebx, &ecx, &edx);
	if (!(ecx & CPUID_1_ECX_RDRAND))
		return 0;
	for (i = 0; i < RDRAND_RETRIES; i++)
	{
		__asm__ volatile("rdrand %0; setc %1"
				 : "=r"(*word), "=qm"(ok) : : "cc");
		if (ok)
			return 1;
	}
	return 0;
}

/**
 * Get CPU ID (APIC ID)
 * Returns the current CPU's APIC ID using CPUID
 */
uint32_t get_cpu_id(void)
{
    uint32_t eax, ebx, ecx, edx;
    
    /* Check if CPUID supports leaf 0x1 (basic info) */
    cpuid_count(0, 0, &eax, &ebx, &ecx, &edx);
    if (eax >= 1)
    {
        /* Get CPUID leaf 0x1 - contains APIC ID in bits 31:24 of EBX */
        cpuid_count(1, 0, &eax, &ebx, &ecx, &edx);
        return (ebx >> 24) & 0xFF;
    }
    /* Default to 0 if CPUID not available or not x86 */
    return 0;
}

/**
 * Get number of CPUs
 * For now, detects if HT/SMT is enabled and logical cores
 * Full SMP detection would require ACPI MADT parsing
 */
uint32_t get_cpu_count(void)
{
    uint32_t eax, ebx, ecx, edx;
    
    /* Check if CPUID supports leaf 0x1 */
    cpuid_count(0, 0, &eax, &ebx, &ecx, &edx);
    if (eax >= 1)
    {
        /* Get CPUID leaf 0x1 */
        cpuid_count(1, 0, &eax, &ebx, &ecx, &edx);
        
        /* Check if HT/SMT is supported */
        if (edx & (1 << 28))  /* HTT bit */
        {
            /* Get number of logical processors per package */
            /* Bits 23:16 of EBX contain maximum number of addressable IDs */
            uint32_t max_logical_cores = (ebx >> 16) & 0xFF;
            if (max_logical_cores > 0)
                return max_logical_cores;
        }
    }
    
    /* Check if CPUID supports leaf 0xB (extended topology) */
    cpuid_count(0, 0, &eax, &ebx, &ecx, &edx);
    if (eax >= 0xB)
    {
        /* Try to get logical processor count from leaf 0xB */
        cpuid_count(0xB, 0, &eax, &ebx, &ecx, &edx);
        if (ebx != 0)
        {
            /* EBX contains number of logical processors at this level */
            return ebx & 0xFFFF;
        }
    }
    /* Default to 1 for single-core or non-x86 */
    return 1;
}

/**
 * Get CPU vendor string using CPUID
 * @vendor_buf: Buffer to store vendor string (must be at least 13 bytes)
 * Returns: 0 on success, -1 on failure
 */
int get_cpu_vendor(char *vendor_buf)
{
    if (!vendor_buf)
        return -1;
    
    uint32_t eax, ebx, ecx, edx;
    cpuid_count(0, 0, &eax, &ebx, &ecx, &edx);
    
    /* Vendor string is in EBX, EDX, ECX (in that order) */
    memcpy(vendor_buf, &ebx, 4);
    memcpy(vendor_buf + 4, &edx, 4);
    memcpy(vendor_buf + 8, &ecx, 4);
    vendor_buf[12] = '\0';
    
    return 0;
}

/**
 * Get CPU family, model, and stepping from CPUID
 * @family: Output for CPU family
 * @model: Output for CPU model
 * @stepping: Output for CPU stepping
 * Returns: 0 on success, -1 on failure
 */
int get_cpu_signature(uint32_t *family, uint32_t *model, uint32_t *stepping)
{
    uint32_t eax, ebx, ecx, edx;
    
    /* Check if CPUID supports leaf 0x1 */
    cpuid_count(0, 0, &eax, &ebx, &ecx, &edx);
    if (eax >= 1)
    {
        /* Get CPUID leaf 0x1 - contains family/model/stepping in EAX */
        cpuid_count(1, 0, &eax, &ebx, &ecx, &edx);
        
        if (family)
        {
            /* Extract family: bits 11:8, extended family: bits 27:20 */
            uint32_t base_family = (eax >> 8) & 0xF;
            uint32_t ext_family = (eax >> 20) & 0xFF;
            *family = (ext_family > 0) ? (base_family + ext_family) : base_family;
        }
        
        if (model)
        {
            /* Extract model: bits 7:4, extended model: bits 19:16 */
            uint32_t base_model = (eax >> 4) & 0xF;
            uint32_t ext_model = (eax >> 16) & 0xF;
            *model = (ext_model > 0) ? ((ext_model << 4) + base_model) : base_model;
        }
        
        if (stepping)
        {
            /* Extract stepping: bits 3:0 */
            *stepping = eax & 0xF;
        }
        
        return 0;
    }
    /* Fallback values */
    if (family) *family = 0;
    if (model) *model = 0;
    if (stepping) *stepping = 0;
    return -1;
}

/**
 * Get CPUID maximum leaf (EAX from CPUID.0)
 * @max_leaf: Output for maximum supported leaf
 * Returns: 0 on success, -1 on failure
 */
int get_cpuid_max_leaf(uint32_t *max_leaf)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid_count(0, 0, &eax, &ebx, &ecx, &edx);
    if (max_leaf)
        *max_leaf = eax;
    return 0;
}

/**
 * Get CPU brand string from CPUID (leaves 0x80000002-0x80000004)
 * @buf: Output buffer (at least 49 bytes recommended)
 * @size: Buffer size
 * Returns: 0 on success, -1 if not supported or failure
 */
int get_cpu_brand_string(char *buf, size_t size)
{
    if (!buf || size < 49)
        return -1;
    uint32_t eax, ebx, ecx, edx;
    cpuid_count(0x80000000U, 0, &eax, &ebx, &ecx, &edx);
    if (eax < 0x80000004U)
        return -1;
    uint32_t *u = (uint32_t *)buf;
    cpuid_count(0x80000002U, 0, &u[0], &u[1], &u[2], &u[3]);
    cpuid_count(0x80000003U, 0, &u[4], &u[5], &u[6], &u[7]);
    cpuid_count(0x80000004U, 0, &u[8], &u[9], &u[10], &u[11]);
    buf[48] = '\0';
    /* Trim trailing spaces */
    for (int i = 47; i >= 0 && (buf[i] == ' ' || buf[i] == '\0'); i--)
        buf[i] = '\0';
    return 0;
}

/**
 * Get CPU feature bits from CPUID.1 (EDX and ECX)
 * @out_edx: Output for EDX feature flags (NULL allowed)
 * @out_ecx: Output for ECX feature flags (NULL allowed)
 * Returns: 0 on success, -1 on failure
 */
int get_cpu_feature_bits(uint32_t *out_edx, uint32_t *out_ecx)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid_count(0, 0, &eax, &ebx, &ecx, &edx);
    if (eax < 1)
        return -1;
    cpuid_count(1, 0, &eax, &ebx, &ecx, &edx);
    if (out_edx)
        *out_edx = edx;
    if (out_ecx)
        *out_ecx = ecx;
    return 0;
}

/**
 * Get CLFLUSH line size from CPUID.1 EBX bits 15:8 (units: 8 bytes)
 * Returns: size in bytes, or 0 if not reported
 */
uint32_t get_cpu_clflush_size(void)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid_count(0, 0, &eax, &ebx, &ecx, &edx);
    if (eax < 1)
        return 0;
    cpuid_count(1, 0, &eax, &ebx, &ecx, &edx);
    return ((ebx >> 8) & 0xFF) * 8;
}

int hypervisor_kind(enum ir0_hv_kind *kind)
{
	static int cached;
	static int ran;
	static enum ir0_hv_kind found;
	uint32_t eax;
	uint32_t ebx;
	uint32_t ecx;
	uint32_t edx;
	char vendor[12];

	if (!kind)
		return -1;
	if (cached)
	{
		if (!ran)
			return -1;
		*kind = found;
		return 0;
	}

	cpuid_count(0, 0, &eax, &ebx, &ecx, &edx);
	if (eax < 1)
	{
		ran = 0;
		cached = 1;
		return -1;
	}
	cpuid_count(1, 0, &eax, &ebx, &ecx, &edx);
	if ((ecx & (1u << 31)) == 0)
	{
		found = IR0_HV_NONE;
		ran = 1;
		cached = 1;
		*kind = found;
		return 0;
	}

	/* Leaf 0x40000000 vendor is ebx, ecx, edx — 12 bytes, not a C string. */
	cpuid_count(0x40000000U, 0, &eax, &ebx, &ecx, &edx);
	memcpy(vendor + 0, &ebx, 4);
	memcpy(vendor + 4, &ecx, 4);
	memcpy(vendor + 8, &edx, 4);
	if (memcmp(vendor, "KVMKVMKVM\0\0\0", 12) == 0)
		found = IR0_HV_KVM;
	else if (memcmp(vendor, "XenVMMXenVMM", 12) == 0)
		found = IR0_HV_XEN;
	else
		found = IR0_HV_OTHER;
	ran = 1;
	cached = 1;
	*kind = found;
	return 0;
}

int hypervisor_vendor(char *buf, size_t n)
{
	uint32_t eax, ebx, ecx, edx;
	char vendor[13];

	if (!buf || n < 13)
		return -1;
	if (!hypervisor_present())
	{
		buf[0] = '\0';
		return -1;
	}
	cpuid_count(0x40000000U, 0, &eax, &ebx, &ecx, &edx);
	memcpy(vendor + 0, &ebx, 4);
	memcpy(vendor + 4, &ecx, 4);
	memcpy(vendor + 8, &edx, 4);
	vendor[12] = '\0';
	memcpy(buf, vendor, 13);
	return 0;
}


static void x86_platform_halt(void)
{
	/*
	 * QEMU isa-debug-exit (iobase 0xf4): write (status << 1) | 1.
	 * status 0 → guest exit code 1 (QEMU quirk); still terminates cleanly.
	 * Print the success tag before outb — QEMU exits the VM on the write.
	 */
	klog_smoke("ISA_DEBUG_EXIT_OK");
	outb(0xf4, 0x01);
}

static void x86_platform_reboot(void)
{
	outb(0x64, 0xFE);
	/* The reset pulse is not instant on real boards: give it time. */
	udelay(100000);
}

static void x86_platform_poweroff(void)
{
	/*
	 * isa-debug-exit FIRST. With QEMU -no-shutdown, an ACPI PM1a write
	 * pauses the VM immediately ("QEMU [Paused]") and never reaches a
	 * later outb(0xf4). Exit the process when the device is present;
	 * then try ACPI. Returning means both failed.
	 */
	klog_smoke("ISA_DEBUG_EXIT_OK");
	outb(0xf4, 0x01);
	(void)ir0_acpi_pm_try_poweroff();
	udelay(100000);
}

static const struct ir0_platform_ops x86_platform_ops = {
	.halt = x86_platform_halt,
	.reboot = x86_platform_reboot,
	.poweroff = x86_platform_poweroff,
};

/* Register this ISA's power ops for kernel_system_shutdown(). */
void x86_platform_register(void)
{
	ir0_platform_ops_set(&x86_platform_ops);
}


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
 * clears these the same way when it does not manage their state). The FP
 * state is saved with FXSAVE, not XSAVE: no AVX state, so nothing VEX or
 * EVEX encoded and no AMX; no protection keys; paging has four levels.
 */
static const uint32_t cpuinfo_unusable[CPUINFO_WORDS] = {
	[CPUINFO_1_ECX] = 1U << 12 | 1U << 26 | 1U << 27 | 1U << 28 | 1U << 29,
	[CPUINFO_E1_ECX] = 1U << 11 | 1U << 16 | 1U << 21,
	[CPUINFO_7_EBX] = 1U << 5 | 1U << 16 | 1U << 17 | 1U << 21 | 1U << 26 |
			  1U << 27 | 1U << 28 | 1U << 30 | 1U << 31,
	[CPUINFO_7_ECX] = 1U << 1 | 1U << 3 | 1U << 4 | 1U << 6 | 1U << 9 |
			  1U << 10 | 1U << 11 | 1U << 12 | 1U << 14 | 1U << 16,
	[CPUINFO_7_EDX] = 1U << 2 | 1U << 3 | 1U << 8 | 1U << 22 | 1U << 23 |
			  1U << 24 | 1U << 25,
};

struct cpuinfo_out
{
	char *buf;
	size_t count;
	size_t off;
};

static void cpuinfo_puts(struct cpuinfo_out *o, const char *s)
{
	while (*s && o->off + 1 < o->count)
		o->buf[o->off++] = *s++;
	o->buf[o->off] = '\0';
}

static void cpuinfo_line(struct cpuinfo_out *o, const char *key,
			 const char *value)
{
	cpuinfo_puts(o, key);
	cpuinfo_puts(o, strlen(key) < 8 ? "\t\t: " : "\t: ");
	cpuinfo_puts(o, value);
	cpuinfo_puts(o, "\n");
}

static void cpuinfo_uint(struct cpuinfo_out *o, const char *key, uint32_t v)
{
	char t[16];

	snprintf(t, sizeof(t), "%u", v);
	cpuinfo_line(o, key, t);
}

/*
 * CPUID of each CPU, executed by that CPU at bring-up (Linux
 * identify_secondary_cpu()): /proc/cpuinfo shows each core's own values,
 * which differ on hybrid parts and always in the APIC id.
 */
struct x86_cpuinfo
{
	int valid;
	char vendor[13];
	char model_name[49];
	uint32_t family;
	uint32_t model;
	uint32_t stepping;
	uint32_t max_leaf;
	uint32_t words[CPUINFO_WORDS];	/* CPUID registers, see cpuinfo_word */
	uint32_t clflush;
	uint32_t apicid;
	uint32_t initial_apicid;
	uint32_t addr_sizes;	/* CPUID 0x80000008 EAX; 0 when absent */
};

static struct x86_cpuinfo cpu_data[NR_CPUS];

uint64_t cpuinfo_store_cpu(void)
{
	struct x86_cpuinfo *c = &cpu_data[cpu_id()];
	uint32_t eax, ebx, ecx, edx;

	if (get_cpu_vendor(c->vendor) < 0)
		strncpy(c->vendor, "unknown", sizeof(c->vendor) - 1);
	get_cpu_signature(&c->family, &c->model, &c->stepping);
	if (get_cpu_brand_string(c->model_name, sizeof(c->model_name)) < 0)
		strncpy(c->model_name, "unknown", sizeof(c->model_name) - 1);
	get_cpuid_max_leaf(&c->max_leaf);
	get_cpu_feature_bits(&c->words[CPUINFO_1_EDX], &c->words[CPUINFO_1_ECX]);
	if (c->max_leaf >= 7)
	{
		cpuid_count(7, 0, &eax, &ebx, &ecx, &edx);
		c->words[CPUINFO_7_EBX] = ebx;
		c->words[CPUINFO_7_ECX] = ecx;
		c->words[CPUINFO_7_EDX] = edx;
	}
	c->clflush = get_cpu_clflush_size() ? get_cpu_clflush_size() : 64;
	cpuid_count(1, 0, &eax, &ebx, &ecx, &edx);
	c->initial_apicid = ebx >> 24;
	c->apicid = apic_read_id();
	c->addr_sizes = 0;
	cpuid_count(0x80000000u, 0, &eax, &ebx, &ecx, &edx);
	if (eax >= 0x80000001u)
	{
		uint32_t top = eax;

		cpuid_count(0x80000001u, 0, &eax, &ebx, &ecx, &edx);
		c->words[CPUINFO_E1_EDX] = edx;
		c->words[CPUINFO_E1_ECX] = ecx;
		eax = top;
	}
	if (eax >= 0x80000008u)
	{
		cpuid_count(0x80000008u, 0, &eax, &ebx, &ecx, &edx);
		c->addr_sizes = eax;
	}
	c->valid = 1;
	return c->apicid;
}

/* x86 show_cpuinfo(): identification and features from @cpu's CPUID. */
int show_cpuinfo(unsigned int cpu, char *buf, size_t count)
{
	struct cpuinfo_out o = { buf, count, 0 };
	const struct x86_cpuinfo *c;
	char t[64];
	size_t i;

	if (!buf || count == 0 || cpu >= NR_CPUS || !cpu_data[cpu].valid)
		return -EINVAL;
	buf[0] = '\0';
	c = &cpu_data[cpu];

	cpuinfo_uint(&o, "processor", cpu);
	cpuinfo_line(&o, "vendor_id", c->vendor);
	cpuinfo_uint(&o, "cpu family", c->family);
	cpuinfo_uint(&o, "model", c->model);
	cpuinfo_line(&o, "model name", c->model_name);
	cpuinfo_uint(&o, "stepping", c->stepping);
	cpuinfo_uint(&o, "apicid", c->apicid);
	cpuinfo_uint(&o, "initial apicid", c->initial_apicid);
	cpuinfo_uint(&o, "cpuid level", c->max_leaf);
	cpuinfo_puts(&o, "flags\t\t:");
	for (i = 0; i < sizeof(cpuinfo_flags) / sizeof(cpuinfo_flags[0]); i++)
	{
		uint8_t w = cpuinfo_flags[i].word;
		uint32_t bit = 1U << cpuinfo_flags[i].bit;

		if ((c->words[w] & bit) && !(cpuinfo_unusable[w] & bit))
		{
			cpuinfo_puts(&o, " ");
			cpuinfo_puts(&o, cpuinfo_flags[i].name);
		}
	}
	cpuinfo_puts(&o, "\n");
	cpuinfo_uint(&o, "clflush size", c->clflush);
	if (c->addr_sizes)
	{
		snprintf(t, sizeof(t), "%u bits physical, %u bits virtual",
			 c->addr_sizes & 0xffu, (c->addr_sizes >> 8) & 0xffu);
		cpuinfo_line(&o, "address sizes", t);
	}
	return (int)o.off;
}
