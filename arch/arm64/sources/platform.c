/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: platform.c
 * Description: ARM64 platform ops — virt PSCI + RPi stub; board selects via arm64_board.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/cpu.h>
#include <asm/processor.h>
#include <arm64_board.h>
#include <ir0/platform_ops.h>
#include <ir0/cacheinfo.h>
#include <ir0/cpu_info.h>
#include <ir0/errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <config.h>

/* ARM DEN 0028 fast SMC32, vendor-hypervisor owner, Call UID query. */
#define ARM64_SMCCC_VENDOR_HYP_UID 0x8600ff01u

/* KVM UID 28b46fb6-2ec5-11e9-a9ca-4b564d003a74 as four SMCCC words. */
#define ARM64_SMCCC_KVM_UID_0 0xb66fb428u
#define ARM64_SMCCC_KVM_UID_1 0xe911c52eu
#define ARM64_SMCCC_KVM_UID_2 0x564bcaa9u
#define ARM64_SMCCC_KVM_UID_3 0x743a004du

/* ID_AA64ISAR0_EL1.RNDR, the top field (Arm ARM D19.2.61). */
#define ID_AA64ISAR0_RNDR_SHIFT 60

uint32_t get_cpu_id(void)
{
	return 0;
}

uint32_t get_cpu_count(void)
{
	return 1;
}

int get_cpu_vendor(char *vendor_buf)
{
	if (!vendor_buf)
		return -1;
	strncpy(vendor_buf, "Unknown", 8);
	return -1;
}

int get_cpu_signature(uint32_t *family, uint32_t *model, uint32_t *stepping)
{
	if (family)
		*family = 0;
	if (model)
		*model = 0;
	if (stepping)
		*stepping = 0;
	return -1;
}

int get_cpuid_max_leaf(uint32_t *max_leaf)
{
	if (max_leaf)
		*max_leaf = 0;
	return -1;
}

int get_cpu_brand_string(char *buf, size_t size)
{
	(void)buf;
	(void)size;
	return -1;
}

int get_cpu_feature_bits(uint32_t *out_edx, uint32_t *out_ecx)
{
	if (out_edx)
		*out_edx = 0;
	if (out_ecx)
		*out_ecx = 0;
	return -1;
}

uint32_t get_cpu_clflush_size(void)
{
	return 0;
}

static int arm64_smccc_not_supported(uint64_t r0)
{
	return r0 == ~(uint64_t)0 || (uint32_t)r0 == 0xffffffffu;
}

static int arm64_smccc_uid(uint64_t *r0, uint64_t *r1, uint64_t *r2,
			   uint64_t *r3)
{
	register uint64_t x0 __asm__("x0") = ARM64_SMCCC_VENDOR_HYP_UID;
	register uint64_t x1 __asm__("x1") = 0;
	register uint64_t x2 __asm__("x2") = 0;
	register uint64_t x3 __asm__("x3") = 0;
	enum arm64_psci_conduit conduit;

	conduit = arm64_board_boot_info()->psci_conduit;
	if (conduit == ARM64_PSCI_CONDUIT_HVC)
	{
		__asm__ volatile("hvc #0"
				 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
				 :
				 : "memory", "x4", "x5", "x6", "x7", "x8",
				   "x9", "x10", "x11", "x12", "x13", "x14",
				   "x15", "x16", "x17");
	}
	else if (conduit == ARM64_PSCI_CONDUIT_SMC)
	{
		__asm__ volatile("smc #0"
				 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
				 :
				 : "memory", "x4", "x5", "x6", "x7", "x8",
				   "x9", "x10", "x11", "x12", "x13", "x14",
				   "x15", "x16", "x17");
	}
	else
	{
		return -1;
	}
	*r0 = x0;
	*r1 = x1;
	*r2 = x2;
	*r3 = x3;
	return 0;
}

int hypervisor_kind(enum ir0_hv_kind *kind)
{
	static int cached;
	static int ran;
	static enum ir0_hv_kind found;
	const struct arm64_board_boot_info *info;
	uint64_t r0;
	uint64_t r1;
	uint64_t r2;
	uint64_t r3;
	int probed = 0;

	if (!kind)
		return -1;
	if (cached)
	{
		if (!ran)
			return -1;
		*kind = found;
		return 0;
	}

	info = arm64_board_boot_info();
	if (info == NULL)
	{
		cached = 1;
		ran = 0;
		return -1;
	}
	if (info->fdt_valid)
		probed = 1;
	found = IR0_HV_NONE;
	if (arm64_smccc_uid(&r0, &r1, &r2, &r3) == 0)
	{
		probed = 1;
		if (!arm64_smccc_not_supported(r0))
		{
			if ((uint32_t)r0 == ARM64_SMCCC_KVM_UID_0 &&
			    (uint32_t)r1 == ARM64_SMCCC_KVM_UID_1 &&
			    (uint32_t)r2 == ARM64_SMCCC_KVM_UID_2 &&
			    (uint32_t)r3 == ARM64_SMCCC_KVM_UID_3)
				found = IR0_HV_KVM;
			else
				found = IR0_HV_OTHER;
		}
	}
	if (found != IR0_HV_KVM && info->hypervisor_kind == ARM64_HV_XEN)
		found = IR0_HV_XEN;
	if (!probed)
	{
		cached = 1;
		ran = 0;
		return -1;
	}
	ran = 1;
	cached = 1;
	*kind = found;
	return 0;
}

int hypervisor_vendor(char *buf, size_t n)
{
	/*
	 * This ISA has no CPUID vendor leaf. An empty answer is not a
	 * synthesized x86 vendor string.
	 */
	if (buf && n)
		buf[0] = '\0';
	return -1;
}

/*
 * PSCI call over the conduit the device tree names (@fallback_conduit when
 * it names none); x0 back, or PSCI_RET_NOT_SUPPORTED with no conduit.
 */
int64_t arm64_psci_call(uint64_t fn, uint64_t arg0, uint64_t arg1,
			uint64_t arg2, enum arm64_psci_conduit fallback_conduit)
{
	enum arm64_psci_conduit conduit = arm64_board_boot_info()->psci_conduit;

	if (conduit == ARM64_PSCI_CONDUIT_UNKNOWN)
		conduit = fallback_conduit;
	if (conduit != ARM64_PSCI_CONDUIT_HVC &&
	    conduit != ARM64_PSCI_CONDUIT_SMC)
		return ARM64_PSCI_RET_NOT_SUPPORTED;
	/*
	 * Bind the argument registers only now: a function call between a
	 * register variable's assignment and the asm that reads it reuses
	 * x0-x3, so the conduit is looked up first.
	 */
	{
		register uint64_t x0 __asm__("x0") = fn;
		register uint64_t x1 __asm__("x1") = arg0;
		register uint64_t x2 __asm__("x2") = arg1;
		register uint64_t x3 __asm__("x3") = arg2;

		if (conduit == ARM64_PSCI_CONDUIT_HVC)
			__asm__ volatile("hvc #0"
					 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
					 :: "memory");
		else
			__asm__ volatile("smc #0"
					 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
					 :: "memory");
		return (int64_t)x0;
	}
}


/*
 * PSCI 0.2 SYSTEM_RESET / SYSTEM_OFF do not return on success; returning
 * means the call failed and kernel_system_shutdown() panics. Halt needs no
 * platform step: machine_halt() stops the CPU.
 */
static void arm64_virt_reboot(void)
{
	/* QEMU virt: HVC conduit unless the boot info names one. */
	(void)arm64_psci_call(0x84000009UL, 0, 0, 0, ARM64_PSCI_CONDUIT_HVC);
}

static void arm64_virt_poweroff(void)
{
	(void)arm64_psci_call(0x84000008UL, 0, 0, 0, ARM64_PSCI_CONDUIT_HVC);
}

/* QEMU virt (default) — selected via arm64_board_get(). */
const struct ir0_platform_ops arm64_virt_platform_ops = {
	.reboot = arm64_virt_reboot,
	.poweroff = arm64_virt_poweroff,
};

/*
 * Raspberry Pi: PSCI through the conduit the boot info found.
 * Selected via arm64_board (rpi4 / rpi5) or ir0_platform_ops_set().
 */
static void arm64_rpi_reboot(void)
{
	(void)arm64_psci_call(0x84000009UL, 0, 0, 0, ARM64_PSCI_CONDUIT_UNKNOWN);
}

static void arm64_rpi_poweroff(void)
{
	(void)arm64_psci_call(0x84000008UL, 0, 0, 0, ARM64_PSCI_CONDUIT_UNKNOWN);
}

const struct ir0_platform_ops arm64_rpi_platform_ops = {
	.reboot = arm64_rpi_reboot,
	.poweroff = arm64_rpi_poweroff,
};

/* The ID registers the user-visible features come from. */
enum arm64_id_reg
{
	ARM64_PFR0,	/* ID_AA64PFR0_EL1 */
	ARM64_ISAR0,	/* ID_AA64ISAR0_EL1 */
	ARM64_ISAR1,	/* ID_AA64ISAR1_EL1 */
	ARM64_ID_REGS,
};

/*
 * Linux arm64_elf_hwcaps: a feature is there when its 4-bit field is at
 * least @min (fields marked @sign are signed: 0xf is "not implemented").
 * Word 0 is AT_HWCAP, word 1 AT_HWCAP2; in Linux's cpuinfo order. Only
 * what EL0 can use without more kernel support (no SVE, no pointer
 * authentication, no MRS emulation).
 */
static const struct
{
	uint8_t reg;
	uint8_t shift;
	uint8_t min;
	uint8_t sign;
	uint8_t word;
	uint8_t bit;
	const char *name;
} arm64_hwcaps[] = {
	{ ARM64_PFR0, 16, 0, 1, 0, 0, "fp" },
	{ ARM64_PFR0, 20, 0, 1, 0, 1, "asimd" },
	{ ARM64_ISAR0, 4, 1, 0, 0, 3, "aes" },
	{ ARM64_ISAR0, 4, 2, 0, 0, 4, "pmull" },
	{ ARM64_ISAR0, 8, 1, 0, 0, 5, "sha1" },
	{ ARM64_ISAR0, 12, 1, 0, 0, 6, "sha2" },
	{ ARM64_ISAR0, 16, 1, 0, 0, 7, "crc32" },
	{ ARM64_ISAR0, 20, 2, 0, 0, 8, "atomics" },
	{ ARM64_PFR0, 16, 1, 1, 0, 9, "fphp" },
	{ ARM64_PFR0, 20, 1, 1, 0, 10, "asimdhp" },
	{ ARM64_ISAR0, 28, 1, 0, 0, 12, "asimdrdm" },
	{ ARM64_ISAR1, 12, 1, 0, 0, 13, "jscvt" },
	{ ARM64_ISAR1, 16, 1, 0, 0, 14, "fcma" },
	{ ARM64_ISAR1, 20, 1, 0, 0, 15, "lrcpc" },
	{ ARM64_ISAR0, 32, 1, 0, 0, 17, "sha3" },
	{ ARM64_ISAR0, 36, 1, 0, 0, 18, "sm3" },
	{ ARM64_ISAR0, 40, 1, 0, 0, 19, "sm4" },
	{ ARM64_ISAR0, 44, 1, 0, 0, 20, "asimddp" },
	{ ARM64_ISAR0, 12, 2, 0, 0, 21, "sha512" },
	{ ARM64_ISAR0, 48, 1, 0, 0, 23, "asimdfhm" },
	{ ARM64_ISAR1, 20, 2, 0, 0, 26, "ilrcpc" },
	{ ARM64_ISAR0, 52, 1, 0, 0, 27, "flagm" },
	{ ARM64_ISAR1, 36, 1, 0, 0, 29, "sb" },
	{ ARM64_ISAR0, 52, 2, 0, 1, 7, "flagm2" },
	{ ARM64_ISAR1, 32, 1, 0, 1, 8, "frint" },
	{ ARM64_ISAR1, 52, 1, 0, 1, 13, "i8mm" },
	{ ARM64_ISAR1, 44, 1, 0, 1, 14, "bf16" },
	{ ARM64_ISAR0, 60, 1, 0, 1, 16, "rng" },
};

/* A 4-bit ID register field. */
static unsigned int cpuinfo_field(uint64_t reg, unsigned int shift)
{
	return (unsigned int)((reg >> shift) & 0xfu);
}

static size_t cpuinfo_cat(char *buf, size_t count, size_t off, const char *s)
{
	while (*s && off + 1 < count)
		buf[off++] = *s++;
	buf[off] = '\0';
	return off;
}

/*
 * arm64 show_cpuinfo() (Linux arch/arm64/kernel/cpuinfo.c): Features from
 * the ID registers (arm64_hwcaps), then the MIDR_EL1 identification. BogoMIPS
 * comes from the generic timer, which the delay loop runs on.
 */
/*
 * Identification registers of each CPU, read by that CPU at bring-up
 * (Linux cpuinfo_store_cpu()): /proc/cpuinfo shows each core's own values,
 * which differ on big.LITTLE parts.
 */
struct arm64_cpuinfo
{
	int valid;
	uint64_t midr;
	uint64_t mpidr;
	uint64_t id[ARM64_ID_REGS];	/* see arm64_id_reg */
};

static struct arm64_cpuinfo cpu_data[NR_CPUS];

/*
 * The cache levels and types of CLIDR_EL1 (Linux init_cache_level()).
 * Sizes are left out as Linux does: CCSIDR_EL1 is for cache maintenance
 * and need not describe the real geometry; firmware tables would. No
 * table says which CPUs share a cache, so each CPU has its own.
 */
static void arm64_store_cacheinfo(unsigned int cpu)
{
	struct cpu_cacheinfo *info = get_cpu_cacheinfo(cpu);
	uint64_t clidr;
	unsigned int level;

	if (!info)
		return;
	__asm__ volatile("mrs %0, clidr_el1" : "=r"(clidr));
	info->num_leaves = 0;
	for (level = 1; level <= 7 && info->num_leaves + 2 <= CACHE_MAX_LEAVES; level++)
	{
		unsigned int ctype = (unsigned int)(clidr >> (3 * (level - 1))) & 7u;
		struct cacheinfo *c = &info->info_list[info->num_leaves];

		if (ctype == 0 || ctype > CACHE_TYPE_UNIFIED)
			break;
		if (ctype == CACHE_TYPE_SEPARATE)
		{
			*c++ = (struct cacheinfo){ .id = cpu, .type = CACHE_TYPE_DATA, .level = level };
			info->num_leaves++;
			ctype = CACHE_TYPE_INST;
		}
		*c = (struct cacheinfo){ .id = cpu, .type = (enum cache_type)ctype, .level = level };
		info->num_leaves++;
	}
}

uint64_t cpuinfo_store_cpu(void)
{
	struct arm64_cpuinfo *c = &cpu_data[cpu_id()];

	__asm__ volatile("mrs %0, midr_el1" : "=r"(c->midr));
	__asm__ volatile("mrs %0, mpidr_el1" : "=r"(c->mpidr));
	__asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(c->id[ARM64_PFR0]));
	__asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(c->id[ARM64_ISAR0]));
	__asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(c->id[ARM64_ISAR1]));
	arm64_store_cacheinfo(cpu_id());
	c->valid = 1;
	return c->mpidr & 0xff00ffffffUL;
}

/* Has @c the feature of arm64_hwcaps[@i]? */
static int arm64_has_cap(const struct arm64_cpuinfo *c, size_t i)
{
	unsigned int v = cpuinfo_field(c->id[arm64_hwcaps[i].reg],
				       arm64_hwcaps[i].shift);

	if (arm64_hwcaps[i].sign && v == 0xf)
		return 0;
	return v >= arm64_hwcaps[i].min;
}

/*
 * AT_HWCAP (@word 0) or AT_HWCAP2 (1): the features every CPU online has
 * (Linux's system-wide view, the safe one on big.LITTLE parts).
 */
static unsigned long arm64_hwcap_word(unsigned int word)
{
	unsigned long caps = 0;
	unsigned int cpu;
	size_t i;
	int any = 0;

	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		unsigned long mine = 0;

		if (!cpu_data[cpu].valid)
			continue;
		for (i = 0; i < sizeof(arm64_hwcaps) / sizeof(arm64_hwcaps[0]); i++)
		{
			if (arm64_hwcaps[i].word == word &&
			    arm64_has_cap(&cpu_data[cpu], i))
				mine |= 1UL << arm64_hwcaps[i].bit;
		}
		caps = any ? (caps & mine) : mine;
		any = 1;
	}
	return caps;
}

unsigned long elf_hwcap(void)
{
	return arm64_hwcap_word(0);
}

unsigned long elf_hwcap2(void)
{
	return arm64_hwcap_word(1);
}

int cpu_random_seed(uint64_t *word)
{
	uint64_t isar0;
	uint64_t failed;

	__asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
	if (isar0 >> ID_AA64ISAR0_RNDR_SHIFT == 0)
		return 0;
	/* RNDRRS, reseeded for this read; Z says that it had nothing. */
	__asm__ volatile("mrs %0, s3_3_c2_c4_1\n\tcset %1, eq"
			 : "=r"(*word), "=r"(failed) : : "cc");
	return !failed;
}

int show_cpuinfo(unsigned int cpu, char *buf, size_t count)
{
	const struct arm64_cpuinfo *c;
	uint64_t midr;
	char line[160];
	uint64_t frq;
	size_t i;
	size_t off = 0;
	int n;

	if (!buf || count == 0 || cpu >= NR_CPUS || !cpu_data[cpu].valid)
		return -EINVAL;
	buf[0] = '\0';
	c = &cpu_data[cpu];
	midr = c->midr;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
	/* loops_per_jiffy * HZ / 500000, with the timer as the delay loop. */
	n = snprintf(line, sizeof(line), "processor\t: %u\nBogoMIPS\t: %llu.%02llu\nFeatures\t:",
		     cpu, (unsigned long long)(frq / 500000), (unsigned long long)(frq / 5000 % 100));
	if (n < 0)
		return -EIO;
	off = cpuinfo_cat(buf, count, off, line);
	for (i = 0; i < sizeof(arm64_hwcaps) / sizeof(arm64_hwcaps[0]); i++)
	{
		if (!arm64_has_cap(c, i))
			continue;
		off = cpuinfo_cat(buf, count, off, " ");
		off = cpuinfo_cat(buf, count, off, arm64_hwcaps[i].name);
	}
	n = snprintf(line, sizeof(line),
		     "\nCPU implementer\t: 0x%02x\n"
		     "CPU architecture: 8\n"
		     "CPU variant\t: 0x%x\n"
		     "CPU part\t: 0x%03x\n"
		     "CPU revision\t: %u\n",
		     (unsigned int)((midr >> 24) & 0xffu),
		     cpuinfo_field(midr, 20),
		     (unsigned int)((midr >> 4) & 0xfffu),
		     cpuinfo_field(midr, 0));
	if (n < 0)
		return -EIO;
	off = cpuinfo_cat(buf, count, off, line);
	return (int)off;
}
