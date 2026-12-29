/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: ktest_decl.h
 * Description: Prototypes for in-kernel ktest_* functions.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

void ktest_boot_ok(void);
void ktest_resource_registry(void);
void ktest_resource_procfs_visibility(void);
void ktest_allocator(void);
void ktest_allocator_stats(void);
void ktest_slab_grows_past_heap(void);
void ktest_heap_masks_irqs(void);
void ktest_heap_block_check(void);
void ktest_kmalloc_large(void);
void ktest_smp_call_function(void);
void ktest_msi_irq_contract(void);
void ktest_completion(void);
void ktest_rcu(void);
void ktest_uname_build_mode(void);
void ktest_pmm_skips_reserved_ranges(void);
void ktest_path(void);
void ktest_string(void);
void ktest_log_fmt_follows_klog_level(void);
void ktest_syscall_getpid(void);
void ktest_syscall_open_close(void);
void ktest_syscall_proc_read(void);
void ktest_syscall_pipe(void);
void ktest_procfs_uptime(void);
void ktest_procfs_pid_status(void);
void ktest_procfs_pid_maps(void);
void ktest_procfs_pid_fd(void);
void ktest_procfs_pid_environ(void);
void ktest_path_permission(void);
void ktest_path_permission_supplementary_group(void);
void ktest_procfs_self_symlink(void);
void ktest_procfs_pid_exe(void);
void ktest_procfs_oom_score(void);
void ktest_procfs_stat(void);
void ktest_process_current(void);
void ktest_wait4_status(void);
void ktest_wait4_specific_reaps_requested_child(void);
void ktest_wait4_minus_one_reaps_any_child(void);
void ktest_wait4_specific_no_leak_after_destroy(void);
void ktest_wait4_wnohang_specific(void);
void ktest_wait4_wnohang_echild_after_reap(void);
void ktest_wait4_pgrp(void);
void ktest_arch_prctl_set_fs_rejects_nonuser(void);
void ktest_vfork_complete_clears_link(void);
void ktest_kill_sigterm_wait_status(void);
void ktest_sched_finish_switch(void);
void ktest_sched_wake_before_schedule(void);
void ktest_sched_idle_pending_wakeup(void);
void ktest_sched_cond_resched_before_start(void);
void ktest_user_ns_capable(void);
void ktest_user_ns_ids(void);
void ktest_task_reap_before_finish(void);
void ktest_kthread_runs_on_guarded_stack(void);
void ktest_task_exit_wait_loop(void);
void ktest_task_killed_pending_child_dies_when_run(void);
void ktest_proc_blockdevices_contract(void);
void ktest_proc_cpuinfo_contract(void);
void ktest_proc_version_contract(void);
void ktest_proc_uptime_contract(void);
void ktest_sysfs_hostname_contract(void);
void ktest_sysfs_firmware_ir0_contract(void);
void ktest_boot_snapshot_acpi_rsdp_contract(void);
void ktest_sysfs_max_processes_contract(void);
void ktest_ip_route_table(void);
void ktest_proc_netinfo_contract(void);
void ktest_proc_filesystems_contract(void);
void ktest_mount_proc_contract(void);
void ktest_mount_tmpfs_contract(void);
void ktest_mount_multi_fs_contract(void);
void ktest_mount_longest_prefix_contract(void);
void ktest_mount_umount_remount_contract(void);
void ktest_simplefs_source_is_a_label(void);
void ktest_fat16_mount_any_block_device(void);
void ktest_fsync_tells_disk_error(void);
void ktest_fat16_mount_needs_block_device(void);
/* "/dev/<name>" of a RAM block device holding a FAT16 volume (test_fat16_contracts.c). */
const char *ktest_fat16_source(void);
void ktest_block_layer_contract(void);
void ktest_errno_string_contract(void);
void ktest_block_hda_read_contract(void);
void ktest_devfs_disk_unaligned_contract(void);
void ktest_buffer_cache_contract(void);
void ktest_vmap_contract(void);
void ktest_vmalloc_contract(void);
void ktest_pmm_buddy_contract(void);
void ktest_devfs_disk_partition_bounds(void);
void ktest_gpt_partition_table(void);
void ktest_cred_access_contract(void);
void ktest_devfs_hci_open_contract(void);
void ktest_disk_linux_name_contract(void);
void ktest_hci_socket_contract(void);
void ktest_usb_root_hub(void);
void ktest_mmap_null_placement(void);
void ktest_mmap_place_skips_blockers(void);
void ktest_usercopy_explicit_mm_range_contract(void);
void ktest_munmap_partial_preserves_vma(void);
void ktest_vma_tree_matches_list(void);
void ktest_mmap_fixed_partial_overlap_preserves_vma(void);
void ktest_mprotect_preserves_cow(void);
void ktest_cow_write_fault_drops_old_once(void);
void ktest_copy_to_user_cow_break_drops_old_once(void);
void ktest_mprotect_updates_maps(void);
void ktest_reclaim_freed_page_tables_safely(void);
void ktest_signal_segv_deliver_irq_frame(void);
void ktest_brk_post_exec(void);
void ktest_brk_linux_fail_returns_current(void);
void ktest_tty_canon_read_immediate(void);
void ktest_tty_canon_block_wake(void);
void ktest_tty_raw_icrnl_maps_cr(void);
void ktest_tty_eof_is_input(void);
void ktest_oom_reclaim_before_kill(void);
void ktest_reclaim_kstack(void);
void ktest_readlink_returns_copied_bytes(void);
void ktest_minix_root_searchable(void);
void ktest_fstat_redirected_stdio_is_file(void);
void ktest_lseek_redirected_stdio_uses_file(void);
void ktest_read_efault_keeps_offset(void);
void ktest_socket_read_efault_keeps_bytes(void);
void ktest_fsync_null_fd_table(void);
void ktest_rename_keeps_unlink_errno(void);
void ktest_pipe_read_efault_keeps_bytes(void);
void ktest_rt_sigsuspend_consumes_pending(void);
void ktest_futex_interrupted_wait_frees_slot(void);
void ktest_futex_exit_drop_frees_slot(void);
void ktest_futex_pending_signal_skips_sleep(void);
void ktest_user_root_holds_no_kernel_page(void);
void ktest_map_replaced_frame_is_released(void);
void ktest_map_fixed_aborts_when_split_fails(void);
void ktest_shmget_metadata_oom_returns_enomem(void);
void ktest_swap_header_and_area(void);
void ktest_swapoff_signal_keeps_area(void);
void ktest_fork_swap_dup_at_ref_limit_keeps_parent_ref(void);
void ktest_kernel_stack_slot_reused_after_free(void);
void ktest_fork_rollback_alloc(void);
void ktest_fork_rollback_cred(void);
void ktest_fork_rollback_cmdline(void);
void ktest_fork_rollback_session_attrs(void);
void ktest_fork_rollback_signals(void);
void ktest_fork_rollback_mm_cursor(void);
void ktest_fork_rollback_mm(void);
void ktest_fork_rollback_page_directory(void);
void ktest_fork_rollback_kstack(void);
void ktest_fork_rollback_cow(void);
void ktest_fork_rollback_mmap_clone(void);
void ktest_fork_rollback_files(void);
void ktest_fork_rollback_arch_child(void);
void ktest_fork_rollback_enqueue(void);
void ktest_fork_rollback_published(void);
void ktest_fork_rollback_copy_pte_at_swap(void);
void ktest_fork_rollback_copy_pte_after_swap(void);
void ktest_fork_rollback_kmem_alloc_sweep(void);
void ktest_lock_order_reverse_panics(void);
void ktest_pmm_owner_audit_respects_lock_order(void);
