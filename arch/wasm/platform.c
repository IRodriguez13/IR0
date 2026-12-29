/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - WebAssembly: the machine
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: platform.c
 * Description: The entry the host calls, what the machine is, and the
 *              drivers of what the host gives it. Disks, a 9P share and a
 *              NIC come from the host; there is no PCI bus.
 */

#include "wasm.h"

#include <asm/hwcap.h>
#include <asm/page.h>
#include <asm/pgtable.h>
#include <asm/setup.h>
#include <config.h>
#include <drivers/net/net_drivers.h>
#include <ir0/boot_arch.h>
#include <ir0/boot_firmware_sysfs.h>
#include <ir0/boot_memory.h>
#include <ir0/boot_params.h>
#include <ir0/boot_port.h>
#include <ir0/cpu.h>
#include <ir0/cpu_info.h>
#include <ir0/driver_bootstrap.h>
#include <ir0/errno.h>
#include <ir0/fpu_backend.h>
#include <ir0/io.h>
#include <ir0/iomap.h>
#include <ir0/kernel.h>
#include <ir0/percpu.h>
#include <ir0/platform_ops.h>
#include <ir0/process.h>
#include <ir0/smp.h>
#include <ir0/timekeeping.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* WebAssembly counts memory in pages of this size. */
#define WASM_PAGE_SIZE 65536UL
/* Matches --stack-size of scripts/make/platform/wasm-link.mk. */
#define WASM_BOOT_STACK 262144U

/*
 * Shared memory has one linker stack. Each extra CPU runs C at the same
 * time, so it needs a stack of its own.
 */
static uint8_t wasm_cpu_stacks[NR_CPUS][WASM_BOOT_STACK] __attribute__((aligned(16)));

static size_t ram_size(void)
{
	return __builtin_wasm_memory_size(0) * WASM_PAGE_SIZE;
}

/* --- entry --- */

HOST_EXPORT(ir0_start) void ir0_start(void)
{
	/* Or the first call_rcu() frees what is not of the heap. */
	if ((uintptr_t)kmain < WASM_TABLE_BASE)
	{
		static const char msg[] = "wasm: functions have addresses below WASM_TABLE_BASE: "
					  "link with --table-base (wasm-link.mk)\n";

		host_console_write(msg, sizeof(msg) - 1);
		host_exit(1);
	}
	kmain(0);
	host_exit(1);
}

/* First C of a secondary CPU, on its worker: the emulator, then the generic AP. */
HOST_EXPORT(ir0_secondary_start) void ir0_secondary_start(void)
{
	wasm_emulator_init();
	percpu_init_secondary(host_cpu_self());
	fpu_init();
	secondary_start_kernel();
}

HOST_EXPORT(ir0_cpu_stack_top) uintptr_t ir0_cpu_stack_top(unsigned int cpu)
{
	if (cpu >= NR_CPUS)
		cpu = 0;
	return (uintptr_t)(wasm_cpu_stacks[cpu] + WASM_BOOT_STACK);
}

void ir0_boot_port_params(uintptr_t firmware_handle,
			  struct ir0_boot_params *params)
{
	(void)firmware_handle;
	params->protocol = IR0_BOOT_PROTOCOL_HOSTED;
	params->info = 0;
}

int ir0_boot_port_snapshot_fill(const struct ir0_boot_params *params,
				struct ir0_boot_snapshot *snapshot)
{
	(void)params;
	snapshot->usable[0].base = 0;
	snapshot->usable[0].size = ram_size();
	snapshot->usable_count = 1;
	snapshot->reserved[0].base = 0;
	snapshot->reserved[0].size = mm_kernel_heap_start() + mm_kernel_heap_size();
	snapshot->reserved_count = 1;
	snapshot->memory_map = IR0_BOOT_MEMORY_MAP_FIRMWARE_SIZE;
	(void)host_cmdline(snapshot->cmdline, sizeof(snapshot->cmdline));
	wasm_fb_fill_snapshot(&snapshot->framebuffer);
	snapshot->valid = 1;
	return 0;
}

void ir0_boot_arch_firmware_early(const struct ir0_boot_params *params)
{
	(void)params;
}

void ir0_boot_arch_userspace_handoff_smoke(void)
{
}

void ir0_boot_firmware_sysfs_fill_from_arch(struct ir0_boot_firmware_sysfs_snapshot *snap)
{
	snprintf(snap->boot_detail, sizeof(snap->boot_detail),
		 "hosted_ram_bytes=%llu\n",
		 (unsigned long long)ram_size());
}

const char *boot_entry_name(void)
{
	return "wasm entry";
}

static void wasm_power_off(void)
{
	host_exit(0);
}

static const struct ir0_platform_ops wasm_platform_ops = {
	.halt = wasm_power_off,
	.reboot = wasm_power_off,
	.poweroff = wasm_power_off,
};

void early_init(void)
{
	wasm_emulator_init();
	fpu_init();
	ir0_platform_ops_set(&wasm_platform_ops);
}

void syscall_init(void)
{
}

/* --- the CPU --- */

struct ir0_cpu_local *cpu_local(void)
{
	return this_wasm_cpu()->local;
}

void cpu_local_install(struct ir0_cpu_local *cpu)
{
	this_wasm_cpu()->local = cpu;
}

const char *get_arch_name(void)
{
	return "wasm64";
}

/* What the programs run on (uname(2)). */
const char *get_arch_uname_machine(void)
{
	return "aarch64";
}

void smp_mb(void)
{
	__sync_synchronize();
}

void mb(void)
{
	__sync_synchronize();
}

void cpu_sync(void)
{
	barrier();
}

int cpu_random_seed(uint64_t *word)
{
	host_random(word, sizeof(*word));
	return 1;
}

/* What the emulator runs, as the bits of AT_HWCAP and their names. */
static const struct
{
	uint64_t isa;
	unsigned long hwcap;
	const char *name;
} features[] = {
	{ 0, HWCAP_FP, "fp" },
	{ 0, HWCAP_ASIMD, "asimd" },
	{ KW_ISA_AES, HWCAP_AES, "aes" },
	{ KW_ISA_PMULL, HWCAP_PMULL, "pmull" },
	{ KW_ISA_SHA1, HWCAP_SHA1, "sha1" },
	{ KW_ISA_SHA2, HWCAP_SHA2, "sha2" },
	{ KW_ISA_CRC32, HWCAP_CRC32, "crc32" },
	{ KW_ISA_LSE, HWCAP_ATOMICS, "atomics" },
	{ KW_ISA_FP16, HWCAP_FPHP, "fphp" },
	{ KW_ISA_FP16, HWCAP_ASIMDHP, "asimdhp" },
	{ KW_ISA_JSCVT, HWCAP_JSCVT, "jscvt" },
	{ KW_ISA_LRCPC, HWCAP_LRCPC, "lrcpc" },
	{ KW_ISA_SHA3, HWCAP_SHA3, "sha3" },
	{ KW_ISA_DOTPROD, HWCAP_ASIMDDP, "asimddp" },
	{ KW_ISA_SHA512, HWCAP_SHA512, "sha512" },
	{ KW_ISA_LRCPC, HWCAP_ILRCPC, "ilrcpc" },
};

static int has_feature(size_t i)
{
	return !features[i].isa || (kw_isa_supported() & features[i].isa) != 0;
}

unsigned long elf_hwcap(void)
{
	unsigned long hwcap = 0;
	size_t i;

	for (i = 0; i < sizeof(features) / sizeof(features[0]); i++)
	{
		if (has_feature(i))
			hwcap |= features[i].hwcap;
	}
	return hwcap;
}

unsigned long elf_hwcap2(void)
{
	return 0;
}

int show_cpuinfo(unsigned int cpu, char *buf, size_t count)
{
	int n;
	size_t i;

	if (!buf || count == 0 || cpu >= host_cpu_count())
		return -EINVAL;
	n = snprintf(buf, count,
		     "processor\t: %u\nmodel name\t: ARMv8 on WebAssembly\nFeatures\t:",
		     cpu);
	for (i = 0; i < sizeof(features) / sizeof(features[0]); i++)
	{
		if (has_feature(i) && n > 0 && (size_t)n < count)
			n += snprintf(buf + n, count - (size_t)n, " %s",
				      features[i].name);
	}
	if (n > 0 && (size_t)n < count)
		n += snprintf(buf + n, count - (size_t)n, "\n");
	return n;
}

/* None that a program could ask. */
int hypervisor_kind(enum ir0_hv_kind *kind)
{
	(void)kind;
	return -ENODEV;
}

/* The CPUs the host started, each a worker. */
void smp_prepare_cpus(void)
{
	unsigned int cpu;
	unsigned int n = host_cpu_count();

	if (n == 0)
		n = 1;
	if (n > NR_CPUS)
		n = NR_CPUS;
	for (cpu = 0; cpu < n; cpu++)
	{
		set_cpu_possible(cpu);
		set_cpu_present(cpu);
	}
}

int __cpu_up(unsigned int cpu, struct process *idle)
{
	if (cpu == 0 || cpu >= NR_CPUS || cpu >= host_cpu_count() || !idle)
		return -EINVAL;
	return host_cpu_start(cpu) == 0 ? 0 : -EIO;
}

uint64_t cpuinfo_store_cpu(void)
{
	return host_cpu_self();
}

/* --- devices: the host gives them; there is no PCI bus --- */

void *ioremap(uintptr_t phys, size_t size)
{
	size_t ram = ram_size();

	if (size == 0 || phys >= ram || size > ram - phys)
		return NULL;
	/* RAM is the linear memory: a physical address is the pointer. */
	return (void *)phys;
}

void *ioremap_wc(uintptr_t phys, size_t size)
{
	return ioremap(phys, size);
}

void *ioport_map(unsigned long port, unsigned int nr)
{
	(void)port;
	(void)nr;
	return NULL;
}

/* Nobody has a cookie for these. A read says what an empty bus says. */
uint8_t ioread8(const void *addr)
{
	(void)addr;
	return 0xff;
}

void iowrite8(uint8_t value, void *addr)
{
	(void)value;
	(void)addr;
}

void iowrite32(uint32_t value, void *addr)
{
	(void)value;
	(void)addr;
}

void ioread16_rep(const void *addr, void *buf, unsigned long count)
{
	(void)addr;
	memset(buf, 0xff, count * sizeof(uint16_t));
}

void iowrite16_rep(void *addr, const void *buf, unsigned long count)
{
	(void)addr;
	(void)buf;
	(void)count;
}

/* Standard output works from the first instruction. */
void ir0_boot_port_serial_before_logging(void)
{
}

void ir0_boot_port_serial_after_driver_registry(void)
{
}

/* --- drivers and power --- */

extern const struct net_driver wasm_net_driver;

const struct net_driver *const net_drivers[] = {
	&wasm_net_driver,
	NULL,
};

static const struct driver_boot_entry wasm_boot_drivers[] = {
	{ "wasm_input", wasm_input_init, DRIVER_BOOT_STAGE_INPUT, 1 },
	{ "wasm_disk", wasm_disks_init, DRIVER_BOOT_STAGE_STORAGE, 1 },
	{ "wasm_share", wasm_share_init, DRIVER_BOOT_STAGE_STORAGE, 1 },
};

const struct driver_boot_table ir0_boot_arch_driver_table =
	DRIVER_BOOT_TABLE(wasm_boot_drivers);
