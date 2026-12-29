/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: boot_init.c
 * Description: Boot steps (logging, smokes, optional parts); kmain() in
 *              kernel/main.c only sequences these calls.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/vga.h>
#include <ir0/oops.h>
#include <ir0/cmdline.h>
#include <ir0/boot_log_hostshare.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <ir0/kmem.h>
#include <ir0/pmm.h>
#include <ir0/reclaim.h>
#include <ir0/paging.h>
#include <ir0/cpu.h>
#include <ir0/irq.h>
#include <asm/setup.h>
#include <config.h>
#include <ir0/version.h>
#include <ir0/elf_loader.h>
#include <ir0/clock.h>
#include <ir0/init_drv.h>
#include <ir0/blockdev.h>
#include <ir0/audio.h>
#include <ir0/fb.h>
#include <ir0/console_backend.h>
#include <ir0/console.h>
#include <ir0/net.h>
#include <ir0/ktm/control.h>
#include <ir0/ktm/ktm.h>
#include <ir0/ktm/klog.h>
#include <ir0/boot_arch.h>
#include <ir0/cpu_info.h>
#include <ir0/boot_memory.h>
#include <ir0/boot_firmware_sysfs.h>
#include <ir0/netdevice.h>
#include <ir0/pci.h>
#include <ir0/vmalloc.h>
#include <ir0/sysfs.h>
#include <ir0/init_handoff.h>
#include <ir0/acpi_pm.h>
#include <ir0/vfs.h>
#include <ir0/swap.h>
#include <kernel/entry/syscalls.h>
#include <ir0/sched.h>
#include <ir0/process.h>
#include <ir0/idle.h>
#include <ir0/percpu.h>
#include <ir0/tlb.h>
#include <ir0/tlb_sync.h>
#include <ir0/process_exit.h>
#include <ir0/rootfs_base.h>
#include <ir0/boot_params.h>
#include <ir0/boot_port.h>
#include <ir0/buffer.h>
#include <ir0/filemap.h>
#include <ir0/shmem_pages.h>
#include <ir0/direct_map.h>
#include <ir0/devfs.h>
#include <ir0/heartfs.h>
#include <ir0/vdso.h>
#include "boot_init.h"

void boot_firmware_init(uintptr_t firmware_handle)
{
	struct ir0_boot_params handoff = { 0 };
	const struct ir0_boot_params *params;

	ir0_boot_port_params(firmware_handle, &handoff);
	set_boot_params(&handoff);
	params = get_boot_params();

	ir0_boot_arch_firmware_early(params);
	(void)boot_memory_snapshot_init(params);
	/* Every later phys_to_virt() relies on it (frames, roots, tables). */
	if (direct_map_init() != 0)
		panic("direct map: boot RAM inventory unusable");
	ir0_boot_firmware_sysfs_init();
	ir0_cmdline_apply_log_profile();
}

void boot_early_init(void)
{
	early_init();
	heap_init();
}

/*
 * The console comes up once the kernel address space can grow: the
 * framebuffer is ioremap()ed, which may need page tables (Linux brings up
 * fbcon after memory too; until then output is the early serial port).
 */
void boot_console_init(void)
{
#if CONFIG_ENABLE_VBE
	fb_probe_drivers();
#endif
	console_backend_init();
	if (console_backend_uses_framebuffer())
		console_backend_clear(0x0F);
}

void boot_memory_init(void)
{
	/*
	 * The architecture facade supplies reserved-free RAM banks, including
	 * memory above the old 512 MiB window. Fragmented targets use the same
	 * generic PMM path.
	 */
	if (boot_memory_init_pmm() != 0)
		panic("PMM: architecture boot-memory inventory unavailable");

	/*
	 * Pin the boot address-space root, the one the assembly bootstrap made;
	 * process roots copy its kernel half.
	 */
	paging_pin_kernel_address_space(paging_current_address_space());
	/* The vmap window, before the first process root copies the kernel half. */
	if (vmalloc_init() != 0)
		panic("vmalloc: no kernel window");
}

void boot_log_init(void)
{
	ir0_boot_port_serial_before_logging();
	(void)klog_promote_normal_ring();
}

/*
 * What the ISA's hypervisor probe found. No hypervisor found is not
 * proof of bare metal (plain emulation shows none either), so the line
 * only states what was detected.
 */
static void boot_log_hypervisor(void)
{
	static const char *const names[] = {
		[IR0_HV_NONE] = "none detected",
		[IR0_HV_KVM] = "detected kind=kvm",
		[IR0_HV_XEN] = "detected kind=xen",
	};
	enum ir0_hv_kind kind;

	if (hypervisor_kind(&kind) < 0)
		klog_info("HYPERVISOR", "probe did not run");
	else if ((unsigned)kind < sizeof(names) / sizeof(names[0]) &&
		 names[kind])
		klog_info("HYPERVISOR", names[kind]);
	else
		klog_info("HYPERVISOR", "detected kind=other");
}

void boot_serial_init(void)
{
	ir0_boot_port_serial_after_driver_registry();

	klog_set_boot_phase(KLOG_BOOT_EARLY_ARCH);
	klog_boot_banner();
	klog_info("ARCH", boot_entry_name());

	klog_set_boot_phase(KLOG_BOOT_MEMORY);
	klog_info("PMM", "physical memory manager online");
	if (boot_memory_check_pmm() == 0)
		klog_smoke("PMM_RESERVED_RANGES_OK");
	else
		klog_smoke("PMM_RESERVED_RANGES_OVERLAP");
	klog_set_boot_phase(KLOG_BOOT_PLATFORM);
	boot_log_hypervisor();

#if CONFIG_ENABLE_VBE
	{
		struct fb_info *fb = registered_fb(0);

		if (console_backend_uses_framebuffer() && fb)
		{
			klog_info_fmt("BOOT", "Console: framebuffer %ux%ux%u",
				      (unsigned)fb->var.xres,
				      (unsigned)fb->var.yres,
				      (unsigned)fb->var.bits_per_pixel);
		}
		else
		{
#if DEBUG_BOOT
			klog_info_fmt(
				"BOOT",
				"Console: VGA text (80x25)%s",
				fb ? " [vbe fallback - may not be visible in graphics mode]"
				   : "");

			if (!boot_memory_snapshot())
				klog_info("BOOT", "Firmware snapshot unavailable");
#endif
		}
	}
#endif

	klog_info("CORE", "Registered and Initialized OK");
}

void boot_drivers_init(void)
{
	klog_set_boot_phase(KLOG_BOOT_DRIVERS);
	/* lo first, ifindex 1, as Linux brings it up before the drivers. */
	if (net_dev_init() != 0)
		klog_warn("BOOT", "no loopback interface");
	/* The PCI functions in /sys, BARs sized before any driver uses them. */
	if (pci_init() != 0)
		klog_warn("BOOT", "PCI scan failed");
	/* What a power-off or a reboot will need, read while it can be mapped. */
	(void)ir0_acpi_pm_init();
	init_all_drivers();
	audio_post_irq_selftest();
}

void boot_rootfs_init(void)
{
	klog_set_boot_phase(KLOG_BOOT_STORAGE);
	if (!early_lookup_bdev(ir0_cmdline_root_device()))
	{
		klog_warn("BOOT", "Configured root block device not detected");
		klog_warn("BOOT", "Filesystem initialization may fail");
	}
#if DEBUG_BOOT
	else
	{
		klog_info("BOOT",
			  "Configured root block device detected, proceeding with filesystem init");
	}
#endif

	klog_set_boot_phase(KLOG_BOOT_ROOTFS);
	vfs_init_root();
	klog_info("FILESYSTEM", "Registered and Initialized OK");

	/* Most roots have them; a mount needs its directory. */
	(void)vfs_mkdir(NULL, "/proc", 0555);
	(void)vfs_mkdir(NULL, "/heart", 0555);
	(void)vfs_mkdir(NULL, "/sys", 0555);
	if (vfs_mount("proc", "/proc", "proc", NULL) != 0)
		klog_warn("BOOT", "proc mount at /proc failed");
	if (heartfs_mount() != 0)
		klog_warn("BOOT", "heartfs mount at /heart failed");
	if (ksysfs_init() != 0)
		klog_warn("BOOT", "/sys/kernel entries missing");
	if (vfs_mount("sysfs", "/sys", "sysfs", NULL) != 0)
		klog_warn("BOOT", "sysfs mount at /sys failed");
	if (devtmpfs_mount() != 0)
		klog_warn("BOOT", "devtmpfs mount at /dev failed");
}

void boot_process_init(void)
{
	process_init();
	vdso_init();
	ir0_swap_init();
	process_exit_bind_product();
	klog_info("PROCESSES", "Registered and Initialized OK");
}

void boot_clock_init(void)
{
	klog_set_boot_phase(KLOG_BOOT_TIME);
	clock_system_init();
	klog_info("CLOCK", "monotonic clock online");
}

void boot_wallclock_init(void)
{
	clock_set_realtime_from_rtc();
}

void boot_sched_init(void)
{
	/* A policy that orders its queue wrong must not run anything. */
	if (sched_selftest() != 0)
		panic("sched: the policy selftest failed");
	klog_smoke("SCHED_POLICY_OK");
	klog_info_fmt("SCHED", "SCHED_POLICY=%s", sched_policy_name());
}

void boot_syscalls_init(void)
{
	syscall_init();
	syscalls_init();
	klog_info("SYSCALLS", "Registered and Initialized OK");
}

void boot_irq_init(void)
{
	klog_set_boot_phase(KLOG_BOOT_INTERRUPTS);
	irq_init();
	ir0_boot_port_unmask_irqs();
	enable_interrupts();
#if DEBUG_BOOT
	klog_info("BOOT", "Interrupts enabled globally (sti)");
#endif
	klog_info("INTERRUPTS", "Registered and Initialized OK");
}

void boot_core_ready(void)
{
	klog_set_boot_phase(KLOG_BOOT_READY);
	klog_notice("BOOT", "kernel core initialization complete");
}

/*
 * Linux init_task: the boot code is the boot CPU's idle task, until its work
 * ends in kernel_idle_loop(). Other CPUs take locks from now on; boot waits
 * for one as any task does.
 */
void boot_sched_start(void)
{
	if (!fork_idle(cpu_id()))
		panic("boot: no memory for the idle task");
	sched_start_cpu();
	mm_tlb_note_root(mm_current_root());
}

void boot_diagnostics(void)
{
#if CONFIG_KTM
	ktm_core_init();
	KTM_CHECKPOINT(KTM_CP_BOOT_READY);
#if CONFIG_KTM_TEST
	ktm_scenarios_run_boot();
#endif
	klog_notice("BOOT", "KTM validation complete");
	ktm_link_serve();
#endif

	(void)ir0_boot_log_hostshare_try();

#if defined(IR0_KERNEL_TESTS)
	{
		process_t *saved = process_get_current();
		int saved_running = cpu_local()->sched_has_running_context;
		process_t *holder;

		/*
		 * The suite runs on the boot stack with @holder as current. Its
		 * tests drive the scheduler of this CPU by hand, so it and the
		 * tasks they spawn stay here, and only a test switches tasks.
		 */
		holder = create_task(kernel_idle_loop, "ktest-ctx", KERNEL_MODE);
		if (holder)
		{
			holder->cpu_affinity = 1ULL << cpu_id();
			wake_up_new_task(holder);
			process_set_current(holder);
			cpu_local()->sched_has_running_context = 0;
			if (ktm_scenario_run("kernel.ktest") != KTM_OK)
				klog_error("KTEST", "kernel.ktest scenario failed");
			cpu_local()->sched_has_running_context = saved_running;
			process_set_current(saved);
		}
		else
			klog_error("KTEST", "no process context; suite skipped");
	}
#endif
}

static int handoff_prepare_rootfs(void *context)
{
	(void)context;
	ir0_rootfs_prepare_userspace_base();
	return 0;
}

static int handoff_prepare_init_task(void *context)
{
	(void)context;
	process_prepare_pid1_for_init();
	return 0;
}

static long handoff_load_init(void *context, const char *path,
			      char *const argv[])
{
	/* Linux init/main.c envp_init: what init and its scripts start with. */
	static char *envp_init[] = { "HOME=/", "TERM=linux", NULL };

	(void)context;
	return kexecve(path, argv, envp_init);
}

static void handoff_init_loaded(void *context, long init_pid)
{
	(void)context;
	klog_info_fmt("INIT", "/sbin/init loaded (PID %d), scheduling",
		      (int)init_pid);
	klog_smoke("INIT_EXEC_LOADED_OK");
	buffer_init();
	filemap_init();
	shmem_pages_reclaim_init();
	vmscan_init();
	kswapd_init();
#if CONFIG_ENABLE_NETWORKING
	net_rx_start();
	ip_auto_config();
#endif
}

static void handoff_attach_console(void *context)
{
	(void)context;
	ir0_console_on_userspace_attach();
}

static void handoff_idle(void *context)
{
	(void)context;
	kernel_idle_loop();
}

void boot_enter_userspace(void)
{
	long init_pid;
	char *argv_init[] = { "/sbin/init", NULL };
	static const struct ir0_init_handoff_ops ops = {
		.prepare_rootfs = handoff_prepare_rootfs,
		.prepare_init_task = handoff_prepare_init_task,
		.load_init = handoff_load_init,
		.init_loaded = handoff_init_loaded,
		.attach_console = handoff_attach_console,
		.idle = handoff_idle,
	};

	klog_set_boot_phase(KLOG_BOOT_USERSPACE);
	klog_notice("BOOT", "system ready for userspace");
	ir0_boot_arch_userspace_handoff_smoke();
	klog_event(KLOG_EVENT_USERSPACE_HANDOFF, 0, KLOG_LEVEL_INFO, "INIT",
		   "exec /sbin/init");
	init_pid = ir0_init_handoff_run(&ops, NULL, "/sbin/init", argv_init);
	if (init_pid < 0)
	{
		klog_error("BOOT", "FAILED to load /sbin/init");
		panic("Failed to load /sbin/init");
	}
	panic("the boot CPU left its idle loop");
}
