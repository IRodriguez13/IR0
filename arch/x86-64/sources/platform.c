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
#include <ir0/topology.h>
#include <ir0/errno.h>
#include <ir0/ktm/klog.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <asm/io.h>
#include "cpu_flags.h"

/* CPUID.7.0:EBX and CPUID.1:ECX (Intel SDM volume 2A). */
#define CPUID_7_EBX_RDSEED (1U << 18)
#define CPUID_1_ECX_RDRAND (1U << 30)
/* Intel's advice: a working RDRAND does not fail ten times in a row. */
#define RDRAND_RETRIES 10

/* How long a reset may take before the next way is tried. */
#define RESET_WAIT_US 100000

#if defined(__MINGW32__) || defined(__MINGW64__) || defined(_WIN32)
#define MINGW_BUILD 1
#else
#define MINGW_BUILD 0
#endif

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

/* Without an IDT the CPU cannot even take the fault of the fault: reset. */
static void x86_triple_fault(void)
{
	static const struct
	{
		uint16_t limit;
		uint64_t base;
	} __attribute__((packed)) no_idt;

	__asm__ volatile("lidt %0; int3" : : "m"(no_idt));
}

static void x86_platform_reboot(void)
{
	/* A reset is not instant on real boards: each way gets time. */
	acpi_reboot();
	udelay(RESET_WAIT_US);
	outb(0x64, 0xFE);
	udelay(RESET_WAIT_US);
	/* No 8042 either: a CPU that cannot take an exception resets. */
	klog_smoke("REBOOT_TRIPLE_FAULT");
	x86_triple_fault();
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
	cpuinfo_read_words(c->words);
	c->clflush = get_cpu_clflush_size() ? get_cpu_clflush_size() : 64;
	cpuid_count(1, 0, &eax, &ebx, &ecx, &edx);
	c->initial_apicid = ebx >> 24;
	c->apicid = apic_read_id();
	c->addr_sizes = 0;
	cpuid_count(0x80000000u, 0, &eax, &ebx, &ecx, &edx);
	if (eax >= 0x80000008u)
	{
		cpuid_count(0x80000008u, 0, &eax, &ebx, &ecx, &edx);
		c->addr_sizes = eax;
	}
	x86_store_cpu_topology(cpu_id(), c->apicid);
	x86_store_cacheinfo(cpu_id(), c->apicid);
	c->valid = 1;
	return c->apicid;
}

/* Linux ELF_HWCAP: the boot CPU's CPUID.1 EDX. */
unsigned long elf_hwcap(void)
{
	return cpu_data[0].valid ? cpu_data[0].words[CPUINFO_1_EDX] : 0;
}

/*
 * Linux ELF_HWCAP2: HWCAP2_RING3MWAIT and HWCAP2_FSGSBASE, neither of
 * which IR0 enables (CR4.FSGSBASE stays clear).
 */
unsigned long elf_hwcap2(void)
{
	return 0;
}

/* physical id, siblings, core id and cpu cores, over the online CPUs. */
static void cpuinfo_topology(struct cpuinfo_out *o, unsigned int cpu)
{
	struct cpu_topology me = cpu_topology_of(cpu);
	uint64_t package = topology_core_mask(cpu) & cpu_online_mask();
	uint64_t cores_seen = 0;
	unsigned int siblings = 0;
	unsigned int cores = 0;
	unsigned int other;

	for (other = 0; other < 64; other++)
	{
		struct cpu_topology t;

		if (!(package & (UINT64_C(1) << other)))
			continue;
		siblings++;
		t = cpu_topology_of(other);
		if (t.core_id >= 0 && t.core_id < 64 && !(cores_seen & (UINT64_C(1) << t.core_id)))
		{
			cores_seen |= UINT64_C(1) << t.core_id;
			cores++;
		}
	}
	cpuinfo_uint(o, "physical id", (uint32_t)me.package_id);
	cpuinfo_uint(o, "siblings", siblings);
	cpuinfo_uint(o, "core id", (uint32_t)me.core_id);
	cpuinfo_uint(o, "cpu cores", cores);
}

/* x86 show_cpuinfo(): identification and features from @cpu's CPUID. */
int show_cpuinfo(unsigned int cpu, char *buf, size_t count)
{
	struct cpuinfo_out o = { buf, count, 0 };
	const struct x86_cpuinfo *c;
	char t[64];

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
	if (tsc_khz)
	{
		snprintf(t, sizeof(t), "%llu.%03llu", (unsigned long long)(tsc_khz / 1000),
			 (unsigned long long)(tsc_khz % 1000));
		cpuinfo_line(&o, "cpu MHz", t);
	}
	if (x86_cache_size_kb(cpu))
	{
		snprintf(t, sizeof(t), "%u KB", x86_cache_size_kb(cpu));
		cpuinfo_line(&o, "cache size", t);
	}
	cpuinfo_topology(&o, cpu);
	cpuinfo_uint(&o, "apicid", c->apicid);
	cpuinfo_uint(&o, "initial apicid", c->initial_apicid);
	cpuinfo_line(&o, "fpu", "yes");
	cpuinfo_line(&o, "fpu_exception", "yes");
	cpuinfo_uint(&o, "cpuid level", c->max_leaf);
	cpuinfo_line(&o, "wp", "yes");
	o.off += cpuinfo_flags_line(c->words, buf + o.off, count - o.off);
	if (tsc_khz)
	{
		/* Linux's delay loop runs on the TSC: lpj * HZ / 500000. */
		snprintf(t, sizeof(t), "%llu.%02llu", (unsigned long long)(tsc_khz / 500),
			 (unsigned long long)(tsc_khz / 5 % 100));
		cpuinfo_line(&o, "bogomips", t);
	}
	cpuinfo_uint(&o, "clflush size", c->clflush);
	cpuinfo_uint(&o, "cache_alignment", c->clflush);
	if (c->addr_sizes)
	{
		snprintf(t, sizeof(t), "%u bits physical, %u bits virtual",
			 c->addr_sizes & 0xffu, (c->addr_sizes >> 8) & 0xffu);
		cpuinfo_line(&o, "address sizes", t);
	}
	cpuinfo_puts(&o, "power management:\n");
	return (int)o.off;
}
