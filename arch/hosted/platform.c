/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: the machine
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: platform.c
 * Description: Boot, the CPU and the power switch of a machine that
 *              is a process.
 */

#include "host.h"
#include "hosted.h"

#include <asm/page.h>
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
#include <ir0/ktm/control.h>
#include <ir0/percpu.h>
#include <ir0/platform_ops.h>
#include <ir0/process.h>
#include <ir0/smp.h>
#include <ir0/timekeeping.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <arch/x86-64/sources/cpu_flags.h>

/* RAM below this is the kernel's: its root page, then its heap. */
#define HOSTED_RAM_KERNEL_END 0x02000000UL

static const char *boot_cmdline;
static size_t boot_ram_size;
/*
 * Each CPU is a thread of the host: its area is thread-local. cpu_local()
 * reads it at every call, so a task that goes on on another CPU finds that
 * one's.
 */
static __thread struct ir0_cpu_local *this_cpu;

/* --- entry --- */

void hosted_start(const char *cmdline, size_t ram_size)
{
	static const char no_ram[] = "hosted: the host gives no RAM\n";

	boot_cmdline = cmdline;
	boot_ram_size = ram_size;
	if (host_ram_map(IR0_ARCH_PAGE_OFFSET, ram_size) != 0)
	{
		host_console_write(no_ram, sizeof(no_ram) - 1);
		host_exit(2);
	}
	kmain(0);
	host_exit(1);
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
	snapshot->usable[0].size = boot_ram_size;
	snapshot->usable_count = 1;
	snapshot->reserved[0].base = 0;
	snapshot->reserved[0].size = HOSTED_RAM_KERNEL_END;
	snapshot->reserved_count = 1;
	snapshot->memory_map = IR0_BOOT_MEMORY_MAP_FIRMWARE_SIZE;
	strncpy(snapshot->cmdline, boot_cmdline, sizeof(snapshot->cmdline) - 1);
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
		 (unsigned long long)boot_ram_size);
}

const char *boot_entry_name(void)
{
	return "hosted entry";
}

void early_init(void)
{
	fpu_init();
	hosted_platform_register();
}

void syscall_init(void)
{
}

/* --- the CPU --- */

__attribute__((noinline)) struct ir0_cpu_local *cpu_local(void)
{
	return this_cpu;
}

void cpu_local_install(struct ir0_cpu_local *cpu)
{
	this_cpu = cpu;
}

const char *get_arch_name(void)
{
	return "x86-64 (hosted)";
}

const char *get_arch_uname_machine(void)
{
	return "x86_64";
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
	__asm__ volatile("" ::: "memory");
}

int cpu_random_seed(uint64_t *word)
{
	return host_random(word, sizeof(*word)) == 0;
}

int show_cpuinfo(unsigned int cpu, char *buf, size_t count)
{
	uint32_t words[CPUINFO_WORDS];
	uint32_t reg[4];
	char vendor[13];
	int n;

	if (!buf || count == 0 || cpu >= host_cpu_count())
		return -EINVAL;
	/* The host's CPU runs this code: ask it. */
	__asm__ volatile("cpuid"
			 : "=a"(reg[0]), "=b"(reg[1]), "=d"(reg[2]), "=c"(reg[3])
			 : "0"(0), "3"(0));
	memcpy(vendor, &reg[1], 12);
	vendor[12] = '\0';
	cpuinfo_read_words(words);
	n = snprintf(buf, count,
		     "processor\t: %u\nvendor_id\t: %s\nmodel name\t: IR0 hosted\n",
		     cpu, vendor);
	if (n < 0 || (size_t)n >= count)
		return n;
	return n + (int)cpuinfo_flags_line(words, buf + n, count - (size_t)n);
}

/* x86's: the CPUID.1 EDX of the host's CPU, which runs the guest. */
unsigned long elf_hwcap(void)
{
	uint32_t words[CPUINFO_WORDS];

	cpuinfo_read_words(words);
	return words[CPUINFO_1_EDX];
}

/* Nothing of HWCAP2 (ring-3 MWAIT, FSGSBASE) is the guest's to use. */
unsigned long elf_hwcap2(void)
{
	return 0;
}

/* The host is not a hypervisor: no instruction is trapped or translated. */
int hypervisor_kind(enum ir0_hv_kind *kind)
{
	(void)kind;
	return -ENODEV;
}

/* The CPUs the host was given (smp=), each a thread. */
void smp_prepare_cpus(void)
{
	unsigned int cpu;

	for (cpu = 0; cpu < host_cpu_count() && cpu < NR_CPUS; cpu++)
	{
		set_cpu_possible(cpu);
		set_cpu_present(cpu);
	}
}

/* The thread of @cpu, on its idle task's stack: as an AP's first C code. */
static void __attribute__((noreturn)) hosted_secondary_start(unsigned int cpu)
{
	hosted_kasan_switched();
	percpu_init_secondary(cpu);
	fpu_init();
	secondary_start_kernel();
}

static void hosted_cpu_thread(unsigned int cpu, uintptr_t stack_top)
{
	hosted_kasan_switch(stack_top - 16);
	hosted_cpu_enter(stack_top, hosted_secondary_start, cpu);
}

int __cpu_up(unsigned int cpu, struct process *idle)
{
	if (cpu == 0 || cpu >= NR_CPUS || !idle || !idle->kstack_top)
		return -EINVAL;
	return host_cpu_start(cpu, hosted_cpu_thread, idle->kstack_top) == 0 ?
		       0 : -EIO;
}

/* Each CPU's thread has a timer of its own. */
void cpu_local_timer_init(void)
{
	if (host_timer_start(TICK_NSEC) != 0)
		panic("hosted: the host gives this CPU no timer");
}

uint64_t cpuinfo_store_cpu(void)
{
	return 0;
}

/* --- devices: there is no bus --- */

void *ioremap(uintptr_t phys, size_t size)
{
	(void)phys;
	(void)size;
	return NULL;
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

const struct net_driver *const net_drivers[] = {
	NULL,
};

static const struct ktm_link hosted_ktm_link = {
	.name = "the ktm= socket",
	.receive = host_link_receive,
	.send = host_link_send,
};

static int hosted_ktm_init(void)
{
	return host_link_present() ? ktm_link_register(&hosted_ktm_link) : 0;
}

static const struct driver_boot_entry hosted_boot_drivers[] = {
	{ "ktm_link", hosted_ktm_init, DRIVER_BOOT_STAGE_PLATFORM, CONFIG_KTM },
	{ "hosted_disk", hosted_disks_init, DRIVER_BOOT_STAGE_STORAGE, 1 },
};

const struct driver_boot_table ir0_boot_arch_driver_table =
	DRIVER_BOOT_TABLE(hosted_boot_drivers);

static void hosted_power_off(void)
{
	host_exit(0);
}

static const struct ir0_platform_ops hosted_platform_ops = {
	.halt = hosted_power_off,
	.reboot = hosted_power_off,
	.poweroff = hosted_power_off,
};

void hosted_platform_register(void)
{
	ir0_platform_ops_set(&hosted_platform_ops);
}
