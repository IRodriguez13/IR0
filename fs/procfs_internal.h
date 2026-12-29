/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * File: procfs_internal.h
 * Description: Private shared state and helpers for the split /proc backend.
 *              Not a public ABI; only fs/procfs*.c and fs/pseudo_fs_nodes.c
 *              (which binds the readers to their paths) include this header.
 */

#pragma once

#include "procfs.h"
#include <ir0/stat.h>
#include <ir0/fcntl.h>
#include <ir0/kmem.h>
#include <ir0/mm_port.h>
#include <ir0/mman.h>
#include <ir0/cred.h>
#include <string.h>
#include <ir0/errno.h>
#include <ir0/net.h>
#include <ir0/driver.h>
#include <ir0/klog.h>
#include <ir0/ktm/stack_watch.h>
#include <ir0/process.h>
#include <ir0/nsproxy.h>
#include <ir0/pid_namespace.h>
#include <ir0/mm_struct.h>
#include <ir0/oom.h>
#include <ir0/pmm.h>
#include <config.h>
#include <ir0/version.h>
#include <ir0/utsname.h>
#include <ir0/clock.h>
#include <ir0/loadavg.h>
#include <asm/setup.h>
#include <ir0/cpu.h>
#include <ir0/cpu_info.h>
#include <ir0/partition.h>
#include <ir0/blockdev.h>
#include <ir0/swap.h>
#include <ir0/boot_memory.h>
#include <fs/vfs.h>
#include <ir0/copy_user.h>
#include <ir0/resource_registry.h>
#include <ir0/pseudo_fs.h>
#include <ir0/files_struct.h>
#include <ir0/sock_proc.h>

#define PROC_BUFFER_SIZE           4096
#define PROC_LINE_MAX_LEN          256
#define PROC_ESTIMATED_ENTRY_SIZE  256
#define PROC_DEFAULT_FILE_SIZE     1024
#define BYTES_PER_KB               1024
#define BYTES_PER_SECTOR           512
#define SECTORS_PER_MB             (2 * 1024)

/*
 * The pid namespace of the proc the caller sees at /proc: the one of the
 * task that mounted it (Linux proc_pid_ns()). The caller's mount namespace,
 * which holds that mount, keeps it.
 */
struct pid_namespace *proc_pid_ns(void);

/* The task /proc/<pid> names, referenced; -1 is the caller. */
struct process *proc_get_task(pid_t pid);
const char *proc_parse_path(const char *path, pid_t *pid_out);

/* The directories a proc_pid_entry is in. */
#define PROC_IN_PID  1 /* /proc/<pid>: the process */
#define PROC_IN_TASK 2 /* /proc/<pid>/task/<tid>: the thread */
#define PROC_IN_BOTH (PROC_IN_PID | PROC_IN_TASK)

/* A file, link or directory of /proc/<pid>. */
struct net;

struct proc_pid_entry
{
	const char *name;
	const char *kind; /* what proc_parse_path() returns for it */
	uint8_t type;     /* DT_* */
	uint16_t mode;    /* permission bits */
	uint8_t ptrace_read; /* only for who may trace the task */
	uint8_t in;          /* PROC_IN_* */
	int (*read)(char *buf, size_t count, pid_t pid);
	int (*write)(pid_t pid, const char *buf, size_t count);
	/* In place of write, judged by who opened the file: 0 or an errno. */
	int (*write_opened)(pid_t pid, const struct ns_cred *opener,
			    const char *buf, size_t count, off_t offset);
	/* For the files named by a descriptor (fd/<n>, fdinfo/<n>). */
	int (*read_fd)(char *buf, size_t count, pid_t pid, int fd);
	/* For the files of net/: the network namespace of the task. */
	int (*read_net)(struct net *net, char *buf, size_t count);
};

/* The files of net/, named from the directory of the task ("net/dev"). */
extern const struct proc_pid_entry proc_net_entries[];
extern const size_t proc_net_entry_count;

/* Entry number @i, NULL after the last. */
const struct proc_pid_entry *proc_pid_entry_at(size_t i);
/* What @path names and of which task; NULL when it is not of a task. */
const struct proc_pid_entry *proc_pid_entry_of(const char *path, pid_t *pid_out);
void proc_u64_to_dec(uint64_t value, char *out, size_t out_len);

/* /proc file readers, bound to their paths by pseudo_fs_nodes.c. */
int proc_meminfo_read(char *buf, size_t count);
int proc_ps_read(char *buf, size_t count);
int proc_status_read(char *buf, size_t count, pid_t pid);
int proc_comm_read(char *buf, size_t count, pid_t pid);
int proc_comm_write(pid_t pid, const char *buf, size_t count);
int proc_cmdline_read(char *buf, size_t count, pid_t pid);
int proc_pid_stat_read(char *buf, size_t count, pid_t pid);
int proc_task_stat_read(char *buf, size_t count, pid_t pid);
int proc_pid_limits_read(char *buf, size_t count, pid_t pid);
int proc_pid_mountinfo_read(char *buf, size_t count, pid_t pid);
int proc_pid_mounts_read(char *buf, size_t count, pid_t pid);
int proc_pid_maps_read(char *buf, size_t count, pid_t pid);
int proc_pid_statm_read(char *buf, size_t count, pid_t pid);
int proc_pid_syscall_read(char *buf, size_t count, pid_t pid);
int proc_pid_io_read(char *buf, size_t count, pid_t pid);
int proc_task_io_read(char *buf, size_t count, pid_t pid);
int proc_pid_oom_score_adj_read(char *buf, size_t count, pid_t pid);
int proc_pid_oom_score_adj_write(pid_t pid, const char *buf, size_t count);
int proc_pid_timerslack_read(char *buf, size_t count, pid_t pid);
int proc_pid_timerslack_write(pid_t pid, const char *buf, size_t count);
int proc_pid_oom_score_read(char *buf, size_t count, pid_t pid);
int proc_pid_fd_link_target_read(char *buf, size_t count, pid_t pid, int fd_num);
/* /proc/<pid>/fdinfo/<fd> (Linux proc(5)). */
int proc_pid_fdinfo_read(char *buf, size_t count, pid_t pid, int fd);
/* The entry of a file named by a descriptor (fd/<n>, fdinfo/<n>), or NULL. */
const struct proc_pid_entry *proc_fd_parse(const char *path, pid_t *pid_out,
					   int *fd_out);
int proc_uptime_read(char *buf, size_t count);
int proc_stat_read(char *buf, size_t count);
/* The target of the /proc link @path that proc_symlink() added, or NULL. */
const char *proc_link_target(const char *path);
int proc_version_read(char *buf, size_t count);
int proc_boot_cmdline_read(char *buf, size_t count);
int proc_cpuinfo_read(char *buf, size_t count);
int proc_blockdevices_read(char *buf, size_t count);
int proc_netinfo_read(char *buf, size_t count);
int proc_drivers_read(char *buf, size_t count);
int proc_loadavg_read(char *buf, size_t count);
int proc_sys_kernel_osrelease_read(char *buf, size_t count);
int proc_sys_kernel_version_read(char *buf, size_t count);
int proc_sys_kernel_ostype_read(char *buf, size_t count);
/* fs/procfs_userns.c */
int proc_pid_uid_map_read(char *buf, size_t count, pid_t pid);
int proc_pid_gid_map_read(char *buf, size_t count, pid_t pid);
int proc_pid_setgroups_read(char *buf, size_t count, pid_t pid);
int proc_pid_uid_map_write(pid_t pid, const struct ns_cred *opener,
			   const char *buf, size_t count, off_t offset);
int proc_pid_gid_map_write(pid_t pid, const struct ns_cred *opener,
			   const char *buf, size_t count, off_t offset);
int proc_pid_setgroups_write(pid_t pid, const struct ns_cred *opener,
			     const char *buf, size_t count, off_t offset);

/* The number written to a sysctl file: 0 or -EINVAL. */
int proc_sys_parse_ulong(const char *buf, size_t count, unsigned long *out);
int proc_sys_user_max_user_namespaces_read(char *buf, size_t count);
int proc_sys_user_max_user_namespaces_write(const char *buf, size_t count);

int proc_sys_kernel_pid_max_read(char *buf, size_t count);
int proc_sys_kernel_pid_max_write(const char *buf, size_t count);
int proc_sys_kernel_sched_rt_period_us_read(char *buf, size_t count);
int proc_sys_kernel_sched_rt_period_us_write(const char *buf, size_t count);
int proc_sys_kernel_sched_rt_runtime_us_read(char *buf, size_t count);
int proc_sys_kernel_sched_rt_runtime_us_write(const char *buf, size_t count);
int proc_sys_kernel_sched_rr_timeslice_ms_read(char *buf, size_t count);
int proc_sys_kernel_sched_rr_timeslice_ms_write(const char *buf, size_t count);
int proc_sys_kernel_tainted_read(char *buf, size_t count);
int proc_sys_kernel_hostname_read(char *buf, size_t count);
int proc_sys_kernel_hostname_write(const char *buf, size_t count);
int proc_sys_kernel_domainname_read(char *buf, size_t count);
int proc_sys_kernel_domainname_write(const char *buf, size_t count);
int proc_sys_kernel_cap_last_cap_read(char *buf, size_t count);
int proc_sys_kernel_overflow_id_read(char *buf, size_t count);
int proc_sys_kernel_ngroups_max_read(char *buf, size_t count);
int proc_sys_kernel_threads_max_read(char *buf, size_t count);
int proc_sys_kernel_random_boot_id_read(char *buf, size_t count);
int proc_sys_kernel_random_uuid_read(char *buf, size_t count);
int proc_sys_fs_nr_open_read(char *buf, size_t count);
int proc_sys_fs_nr_open_write(const char *buf, size_t count);
int proc_sys_fs_protected_hardlinks_read(char *buf, size_t count);
int proc_sys_fs_protected_hardlinks_write(const char *buf, size_t count);
int proc_sys_fs_file_max_read(char *buf, size_t count);
int proc_sys_fs_file_max_write(const char *buf, size_t count);
int proc_sys_fs_file_nr_read(char *buf, size_t count);
int proc_sys_vm_drop_caches_read(char *buf, size_t count);
int proc_sys_vm_drop_caches_write(const char *buf, size_t count);
int proc_sys_fs_pipe_max_size_read(char *buf, size_t count);
int proc_sys_fs_mqueue_queues_max_read(char *buf, size_t count);
int proc_sys_fs_mqueue_queues_max_write(const char *buf, size_t count);
int proc_sys_fs_mqueue_msg_max_read(char *buf, size_t count);
int proc_sys_fs_mqueue_msg_max_write(const char *buf, size_t count);
int proc_sys_fs_mqueue_msgsize_max_read(char *buf, size_t count);
int proc_sys_fs_mqueue_msgsize_max_write(const char *buf, size_t count);
int proc_sys_fs_mqueue_msg_default_read(char *buf, size_t count);
int proc_sys_fs_mqueue_msg_default_write(const char *buf, size_t count);
int proc_sys_fs_mqueue_msgsize_default_read(char *buf, size_t count);
int proc_sys_fs_mqueue_msgsize_default_write(const char *buf, size_t count);
int proc_sys_fs_pipe_max_size_write(const char *buf, size_t count);
int proc_sys_fs_pipe_user_pages_soft_read(char *buf, size_t count);
int proc_sys_fs_pipe_user_pages_soft_write(const char *buf, size_t count);
int proc_sys_fs_pipe_user_pages_hard_read(char *buf, size_t count);
int proc_sys_fs_pipe_user_pages_hard_write(const char *buf, size_t count);
int proc_vmstat_read(char *buf, size_t count);
int proc_append(char *buf, size_t count, size_t *off, const char *fmt, ...);
int proc_filesystems_read(char *buf, size_t count);
int proc_partitions_read(char *buf, size_t count);
int proc_interrupts_read(char *buf, size_t count);
int proc_iomem_read(char *buf, size_t count);
int proc_ioports_read(char *buf, size_t count);
int proc_modules_read(char *buf, size_t count);
int proc_timer_list_read(char *buf, size_t count);
int proc_sys_net_ipv4_ping_group_range_read(char *buf, size_t count);
int proc_sys_net_ipv4_ping_group_range_write(const char *buf, size_t count);
/* net.ipv4.tcp_*: @ctx is its TCP_SYSCTL_*. */
int64_t proc_sys_net_ipv4_tcp_read(void *ctx, char *buf, size_t count, off_t *offset);
int64_t proc_sys_net_ipv4_tcp_write(void *ctx, const char *buf, size_t count);
int proc_kmsg_read(char *buf, size_t count);
int proc_swaps_read(char *buf, size_t count);
int proc_consoles_read(char *buf, size_t count);
int proc_mounts_read(char *buf, size_t count);
