/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: test_runner.c
 * Description: IR0 kernel source/header file
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <tests/ktest/ktest_harness.h>
#include <tests/ktest/ktest_decl.h>
#include <ir0/ktm/klog.h>
#include <ir0/serial_io.h>
#include <ir0/process.h>
#include <ir0/rcupdate.h>
#include <stddef.h>

int _ktest_failed;
int _ktest_count;
int _ktest_pass;
const char *_ktest_current_name;

/*
 * One row per test keeps the function, KTAP name and process requirement
 * together. The previous parallel arrays had to be edited in lockstep; a
 * missed edit silently shifted names or walked past the function table.
 */
struct ktest_case {
	void (*fn)(void);
	const char *name;
	int needs_process;
};

static const struct ktest_case ktest_cases[] = {
	{ ktest_boot_ok, "boot_ok", 0 },
	{ ktest_resource_registry, "resource_registry", 0 },
	{ ktest_resource_procfs_visibility, "resource_procfs_visibility", 1 },
	{ ktest_allocator, "allocator", 0 },
	{ ktest_allocator_stats, "allocator_stats", 0 },
	{ ktest_slab_grows_past_heap, "slab_grows_past_heap", 0 },
	{ ktest_heap_masks_irqs, "heap_masks_irqs", 0 },
	{ ktest_heap_block_check, "heap_block_check", 0 },
	{ ktest_kmalloc_large, "kmalloc_large", 0 },
	{ ktest_smp_call_function, "smp_call_function", 0 },
	{ ktest_msi_irq_contract, "msi_irq_contract", 0 },
	{ ktest_uname_build_mode, "uname_build_mode", 0 },
	{ ktest_pmm_skips_reserved_ranges, "pmm_skips_reserved_ranges", 0 },
	{ ktest_path, "path", 0 },
	{ ktest_string, "string", 0 },
	{ ktest_log_fmt_follows_klog_level, "log_fmt_follows_klog_level", 0 },
	{ ktest_syscall_getpid, "syscall_getpid", 1 },
	{ ktest_syscall_open_close, "syscall_open_close", 1 },
	{ ktest_syscall_proc_read, "syscall_proc_read", 1 },
	{ ktest_syscall_pipe, "syscall_pipe", 1 },
	{ ktest_procfs_uptime, "procfs_uptime", 1 },
	{ ktest_procfs_pid_status, "procfs_pid_status", 1 },
	{ ktest_procfs_pid_maps, "procfs_pid_maps", 1 },
	{ ktest_procfs_pid_fd, "procfs_pid_fd", 1 },
	{ ktest_procfs_pid_environ, "procfs_pid_environ", 1 },
	{ ktest_path_permission, "path_permission", 1 },
	{ ktest_path_permission_supplementary_group,
	  "path_permission_supplementary_group", 1 },
	{ ktest_procfs_self_symlink, "procfs_self_symlink", 1 },
	{ ktest_procfs_pid_exe, "procfs_pid_exe", 1 },
	{ ktest_procfs_oom_score, "procfs_oom_score", 1 },
	{ ktest_procfs_stat, "procfs_stat", 1 },
	{ ktest_process_current, "process_current", 1 },
	{ ktest_wait4_status, "wait4_status", 1 },
	{ ktest_wait4_specific_reaps_requested_child,
	  "wait4_specific_reaps_requested_child", 1 },
	{ ktest_wait4_minus_one_reaps_any_child,
	  "wait4_minus_one_reaps_any_child", 1 },
	{ ktest_wait4_specific_no_leak_after_destroy,
	  "wait4_specific_no_leak_after_destroy", 1 },
	{ ktest_wait4_wnohang_specific, "wait4_wnohang_specific", 1 },
	{ ktest_wait4_wnohang_echild_after_reap,
	  "wait4_wnohang_echild_after_reap", 1 },
	{ ktest_wait4_pgrp, "wait4_pgrp", 1 },
	{ ktest_arch_prctl_set_fs_rejects_nonuser,
	  "arch_prctl_set_fs_rejects_nonuser", 1 },
	{ ktest_vfork_complete_clears_link, "vfork_complete_clears_link", 1 },
	{ ktest_kill_sigterm_wait_status, "kill_sigterm_wait_status", 1 },
	{ ktest_sched_finish_switch, "sched_finish_switch", 1 },
	{ ktest_sched_wake_before_schedule, "sched_wake_before_schedule", 1 },
	{ ktest_sched_idle_pending_wakeup, "sched_idle_pending_wakeup", 1 },
	{ ktest_task_reap_before_finish, "task_reap_before_finish", 1 },
	{ ktest_task_exit_wait_loop, "task_exit_wait_loop", 1 },
	{ ktest_kthread_runs_on_guarded_stack, "kthread_runs_on_guarded_stack", 1 },
	{ ktest_task_killed_pending_child_dies_when_run,
	  "task_killed_pending_child_dies_when_run", 1 },
	/* After the lifetime tests: its peer ends off-CPU. */
	{ ktest_sched_cond_resched_before_start,
	  "sched_cond_resched_before_start", 1 },
	{ ktest_user_ns_capable, "user_ns_capable", 1 },
	{ ktest_user_ns_ids, "user_ns_ids", 1 },
	{ ktest_proc_blockdevices_contract, "proc_blockdevices_contract", 1 },
	{ ktest_proc_cpuinfo_contract, "proc_cpuinfo_contract", 1 },
	{ ktest_proc_version_contract, "proc_version_contract", 1 },
	{ ktest_proc_uptime_contract, "proc_uptime_contract", 1 },
	{ ktest_sysfs_hostname_contract, "sysfs_hostname_contract", 1 },
	{ ktest_sysfs_firmware_ir0_contract,
	  "sysfs_firmware_ir0_contract", 1 },
	{ ktest_boot_snapshot_acpi_rsdp_contract,
	  "boot_snapshot_acpi_rsdp_contract", 0 },
	{ ktest_sysfs_max_processes_contract,
	  "sysfs_max_processes_contract", 1 },
	{ ktest_ip_route_table, "ip_route_table", 0 },
	{ ktest_proc_netinfo_contract, "proc_netinfo_contract", 1 },
	{ ktest_proc_filesystems_contract, "proc_filesystems_contract", 1 },
	{ ktest_mount_proc_contract, "mount_proc_contract", 1 },
	{ ktest_mount_tmpfs_contract, "mount_tmpfs_contract", 1 },
	{ ktest_mount_multi_fs_contract, "mount_multi_fs_contract", 1 },
	{ ktest_mount_longest_prefix_contract,
	  "mount_longest_prefix_contract", 1 },
	{ ktest_mount_umount_remount_contract,
	  "mount_umount_remount_contract", 1 },
	{ ktest_simplefs_source_is_a_label, "simplefs_source_is_a_label", 1 },
	{ ktest_fat16_mount_any_block_device,
	  "fat16_mount_any_block_device", 1 },
	{ ktest_fsync_tells_disk_error, "fsync_tells_disk_error", 1 },
	{ ktest_fat16_mount_needs_block_device,
	  "fat16_mount_needs_block_device", 1 },
	{ ktest_block_layer_contract, "block_layer_contract", 1 },
	{ ktest_errno_string_contract, "errno_string_contract", 1 },
	{ ktest_block_hda_read_contract, "block_hda_read_contract", 1 },
	{ ktest_devfs_disk_unaligned_contract,
	  "devfs_disk_unaligned_contract", 1 },
	{ ktest_buffer_cache_contract, "buffer_cache_contract", 1 },
	{ ktest_vmap_contract, "vmap_contract", 1 },
	{ ktest_vmalloc_contract, "vmalloc_contract", 1 },
	{ ktest_pmm_buddy_contract, "pmm_buddy_contract", 1 },
	{ ktest_devfs_disk_partition_bounds,
	  "devfs_disk_partition_bounds", 1 },
	{ ktest_gpt_partition_table, "gpt_partition_table", 1 },
	{ ktest_cred_access_contract, "cred_access_contract", 1 },
	{ ktest_devfs_hci_open_contract, "devfs_hci_open_contract", 1 },
	{ ktest_disk_linux_name_contract, "disk_linux_name_contract", 1 },
	{ ktest_hci_socket_contract, "hci_socket_contract", 1 },
	{ ktest_usb_root_hub, "usb_root_hub", 1 },
	{ ktest_mmap_null_placement, "mmap_null_placement", 1 },
	{ ktest_mmap_place_skips_blockers, "mmap_place_skips_blockers", 1 },
	{ ktest_usercopy_explicit_mm_range_contract,
	  "usercopy_explicit_mm_range_contract", 1 },
	{ ktest_munmap_partial_preserves_vma,
	  "munmap_partial_preserves_vma", 1 },
	{ ktest_vma_tree_matches_list, "vma_tree_matches_list", 1 },
	{ ktest_mmap_fixed_partial_overlap_preserves_vma,
	  "mmap_fixed_partial_overlap_preserves_vma", 1 },
	{ ktest_mprotect_preserves_cow, "mprotect_preserves_cow", 1 },
	{ ktest_cow_write_fault_drops_old_once,
	  "cow_write_fault_drops_old_once", 1 },
	{ ktest_copy_to_user_cow_break_drops_old_once,
	  "copy_to_user_cow_break_drops_old_once", 1 },
	{ ktest_mprotect_updates_maps, "mprotect_updates_maps", 1 },
	{ ktest_reclaim_freed_page_tables_safely,
	  "reclaim_freed_page_tables_safely", 1 },
	{ ktest_signal_segv_deliver_irq_frame,
	  "signal_segv_deliver_irq_frame", 1 },
	{ ktest_brk_post_exec, "brk_post_exec", 1 },
	{ ktest_brk_linux_fail_returns_current,
	  "brk_linux_fail_returns_current", 1 },
	{ ktest_tty_canon_read_immediate, "tty_canon_read_immediate", 1 },
	{ ktest_completion, "completion", 1 },
	{ ktest_rcu, "rcu", 1 },
	{ ktest_tty_raw_icrnl_maps_cr, "tty_raw_icrnl_maps_cr", 1 },
	{ ktest_tty_eof_is_input, "tty_eof_is_input", 1 },
	{ ktest_oom_reclaim_before_kill, "oom_reclaim_before_kill", 1 },
	{ ktest_reclaim_kstack, "reclaim_kstack", 1 },
	{ ktest_readlink_returns_copied_bytes,
	  "readlink_returns_copied_bytes", 1 },
	{ ktest_minix_root_searchable, "minix_root_searchable", 1 },
	{ ktest_fstat_redirected_stdio_is_file,
	  "fstat_redirected_stdio_is_file", 1 },
	{ ktest_lseek_redirected_stdio_uses_file,
	  "lseek_redirected_stdio_uses_file", 1 },
	{ ktest_read_efault_keeps_offset, "read_efault_keeps_offset", 1 },
	{ ktest_socket_read_efault_keeps_bytes,
	  "socket_read_efault_keeps_bytes", 1 },
	{ ktest_fsync_null_fd_table, "fsync_null_fd_table", 1 },
	{ ktest_rename_keeps_unlink_errno, "rename_keeps_unlink_errno", 1 },
	{ ktest_pipe_read_efault_keeps_bytes,
	  "pipe_read_efault_keeps_bytes", 1 },
	{ ktest_rt_sigsuspend_consumes_pending,
	  "rt_sigsuspend_consumes_pending", 1 },
	{ ktest_futex_interrupted_wait_frees_slot,
	  "futex_interrupted_wait_frees_slot", 1 },
	{ ktest_futex_exit_drop_frees_slot, "futex_exit_drop_frees_slot", 1 },
	{ ktest_futex_pending_signal_skips_sleep,
	  "futex_pending_signal_skips_sleep", 1 },
	{ ktest_user_root_holds_no_kernel_page,
	  "user_root_holds_no_kernel_page", 1 },
	{ ktest_map_replaced_frame_is_released,
	  "map_replaced_frame_is_released", 1 },
	{ ktest_map_fixed_aborts_when_split_fails,
	  "map_fixed_aborts_when_split_fails", 1 },
	{ ktest_shmget_metadata_oom_returns_enomem,
	  "shmget_metadata_oom_returns_enomem", 1 },
	{ ktest_swap_header_and_area, "swap_header_and_area", 0 },
	{ ktest_swapoff_signal_keeps_area, "swapoff_signal_keeps_area", 1 },
	{ ktest_kernel_stack_slot_reused_after_free,
	  "kernel_stack_slot_reused_after_free", 0 },
	{ ktest_fork_rollback_alloc,
	  "fork_rollback_alloc", 1 },
	{ ktest_fork_rollback_cred,
	  "fork_rollback_cred", 1 },
	{ ktest_fork_rollback_cmdline,
	  "fork_rollback_cmdline", 1 },
	{ ktest_fork_rollback_session_attrs,
	  "fork_rollback_session_attrs", 1 },
	{ ktest_fork_rollback_signals,
	  "fork_rollback_signals", 1 },
	{ ktest_fork_rollback_mm_cursor,
	  "fork_rollback_mm_cursor", 1 },
	{ ktest_fork_rollback_mm,
	  "fork_rollback_mm", 1 },
	{ ktest_fork_rollback_page_directory,
	  "fork_rollback_page_directory", 1 },
	{ ktest_fork_rollback_kstack,
	  "fork_rollback_kstack", 1 },
	{ ktest_fork_rollback_cow,
	  "fork_rollback_cow", 1 },
	{ ktest_fork_rollback_mmap_clone,
	  "fork_rollback_mmap_clone", 1 },
	{ ktest_fork_rollback_files,
	  "fork_rollback_files", 1 },
	{ ktest_fork_rollback_arch_child,
	  "fork_rollback_arch_child", 1 },
	{ ktest_fork_rollback_enqueue,
	  "fork_rollback_enqueue", 1 },
	{ ktest_fork_rollback_published,
	  "fork_rollback_published", 1 },
	{ ktest_fork_rollback_copy_pte_at_swap,
	  "fork_rollback_copy_pte_at_swap", 1 },
	{ ktest_fork_rollback_copy_pte_after_swap,
	  "fork_rollback_copy_pte_after_swap", 1 },
	{ ktest_fork_rollback_kmem_alloc_sweep,
	  "fork_rollback_kmem_alloc_sweep", 1 },
	{ ktest_fork_swap_dup_at_ref_limit_keeps_parent_ref,
	  "fork_swap_dup_at_ref_limit_keeps_parent_ref", 1 },
	{ ktest_lock_order_reverse_panics, "lock_order_reverse_panics", 0 },
	{ ktest_pmm_owner_audit_respects_lock_order,
	  "pmm_owner_audit_respects_lock_order", 1 },
	/* Switches the live root mount; it must remain the final contract. */
	/*
	 * tty_canon_block_wake: needs cooperative schedule from a real
	 * timer/IRQ context; from kmain+holder it can spin forever.
	 * Covered by smoke-tty / manual; keep out of boot suite.
	 */
};

static void ktest_print_decimal(uint32_t n)
{
	char buf[12];
	uint32_t i = 0;
	uint32_t d;

	if (n == 0) {
		klog_print("0");
		return;
	}
	for (d = n; d; d /= 10)
		buf[i++] = (char)('0' + (d % 10));
	while (i > 0)
		serial_putchar(buf[--i]);
}

int kernel_test_run_all(void)
{
	const int total = (int)(sizeof(ktest_cases) / sizeof(ktest_cases[0]));
	int skipped = 0;
	int idx;

	_ktest_count = 0;
	_ktest_pass = 1;

	/*
	 * KTAP + summary must hit serial at INFO (klog_debug is filtered in
	 * quiet/normal profiles — make kernel-tests greps these strings).
	 */
	klog_print("1..");
	ktest_print_decimal((uint32_t)total);
	klog_print("\n");
	klog_info("KTEST", "IR0 kernel test suite (in-kernel)");

	for (idx = 0; idx < total; idx++) {
		const struct ktest_case *tc = &ktest_cases[idx];

		_ktest_failed = 0;
		if (tc->needs_process && process_get_current() == NULL) {
			skipped++;
			klog_print("ok ");
			ktest_print_decimal((uint32_t)(idx + 1));
			klog_print(" - ");
			klog_print(tc->name ? tc->name : "unknown");
			klog_print(" # SKIP need process\n");
			continue;
		}
		/* Memory that RCU still has to free is not of this test. */
		rcu_barrier();
		tc->fn();
		/* KTAP: ok N - name / not ok N - name */
		if (_ktest_failed) {
			klog_print("not ok ");
			_ktest_pass = 0;
		} else {
			klog_print("ok ");
		}
		ktest_print_decimal((uint32_t)(idx + 1));
		klog_print(" - ");
		klog_print(tc->name ? tc->name : "unknown");
		klog_print("\n");
	}

	if (_ktest_pass) {
		if (skipped == 0) {
			klog_print("[KTEST] All ");
			ktest_print_decimal((uint32_t)total);
			klog_print(" test(s) passed.\n");
		} else {
			klog_print("[KTEST] ");
			ktest_print_decimal((uint32_t)(total - skipped));
			klog_print(" test(s) passed, ");
			ktest_print_decimal((uint32_t)skipped);
			klog_print(" skipped (total ");
			ktest_print_decimal((uint32_t)total);
			klog_print(").\n");
		}
		klog_info("KTEST", "suite passed");
	} else {
		klog_print("[KTEST] Some tests FAILED (total ");
		ktest_print_decimal((uint32_t)total);
		klog_print(").\n");
		klog_error("KTEST", "suite failed");
	}
	klog_debug("KERN", "[KTEST] ========================================\n");
	return _ktest_pass ? 0 : -1;
}
