/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: pseudo_fs_nodes.c
 * Description: Registered /proc endpoints using pseudo_fs_ops_t.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/net_namespace.h>
#include <ir0/blockdev.h>
#include <ir0/pseudo_fs.h>
#include <ir0/procfs.h>
#include <ir0/process.h>
#include <config.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/stat.h>
#include <string.h>
#include "procfs_internal.h"
#include <ir0/coredump.h>

#include <ir0/bluetooth.h>


static int g_pseudo_fs_nodes_ready;
static int g_proc_dynamic_registered;

static int64_t pseudo_read_wrap_int(void *ctx, char *buf, size_t count, off_t *offset)
{
    int (*fn)(char *, size_t);

    (void)offset;
    fn = (int (*)(char *, size_t))ctx;
    if (!fn)
        return -EINVAL;
    return fn(buf, count);
}


static int pseudo_default_stat(void *ctx, stat_t *st)
{
    (void)ctx;
    if (!st)
        return -EINVAL;
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    st->st_nlink = 1;
    st->st_size = 0;
    pseudo_fs_stat_now(st);
    return 0;
}


static const pseudo_fs_ops_t proc_mounts_ops = {
    .read = pseudo_read_wrap_int,
    .stat = pseudo_default_stat,
};

static const pseudo_fs_ops_t proc_static_read_ops = {
    .read = pseudo_read_wrap_int,
    .stat = pseudo_default_stat,
};

/* A read/write /proc/sys value: @ctx is its struct proc_sysctl. */
struct proc_sysctl
{
    int (*read)(char *buf, size_t count);
    int (*write)(const char *buf, size_t count);
};

static int64_t proc_sysctl_read(void *ctx, char *buf, size_t count, off_t *offset)
{
    (void)offset;
    return ((const struct proc_sysctl *)ctx)->read(buf, count);
}

static int64_t proc_sysctl_write(void *ctx, const char *buf, size_t count)
{
    return ((const struct proc_sysctl *)ctx)->write(buf, count);
}

static int proc_sysctl_stat(void *ctx, stat_t *st)
{
    int ret = pseudo_default_stat(ctx, st);

    if (ret == 0)
        st->st_mode = S_IFREG | 0644;
    return ret;
}

static const pseudo_fs_ops_t proc_sysctl_ops = {
    .read = proc_sysctl_read,
    .write = proc_sysctl_write,
    .stat = proc_sysctl_stat,
};

static const pseudo_fs_ops_t proc_sys_net_ipv4_tcp_ops = {
    .read = proc_sys_net_ipv4_tcp_read,
    .write = proc_sys_net_ipv4_tcp_write,
    .stat = proc_sysctl_stat,
};

static const struct proc_sysctl proc_sys_fs_nr_open = {
    proc_sys_fs_nr_open_read, proc_sys_fs_nr_open_write,
};

static const struct proc_sysctl proc_sys_fs_file_max = {
    proc_sys_fs_file_max_read, proc_sys_fs_file_max_write,
};

static const struct proc_sysctl proc_sys_fs_protected_hardlinks = {
    proc_sys_fs_protected_hardlinks_read, proc_sys_fs_protected_hardlinks_write,
};

static const struct proc_sysctl proc_sys_fs_pipe[] = {
    { proc_sys_fs_pipe_max_size_read, proc_sys_fs_pipe_max_size_write },
    { proc_sys_fs_pipe_user_pages_soft_read,
      proc_sys_fs_pipe_user_pages_soft_write },
    { proc_sys_fs_pipe_user_pages_hard_read,
      proc_sys_fs_pipe_user_pages_hard_write },
};

static const struct proc_sysctl proc_sys_fs_mqueue[] = {
    { proc_sys_fs_mqueue_queues_max_read, proc_sys_fs_mqueue_queues_max_write },
    { proc_sys_fs_mqueue_msg_max_read, proc_sys_fs_mqueue_msg_max_write },
    { proc_sys_fs_mqueue_msgsize_max_read, proc_sys_fs_mqueue_msgsize_max_write },
    { proc_sys_fs_mqueue_msg_default_read, proc_sys_fs_mqueue_msg_default_write },
    { proc_sys_fs_mqueue_msgsize_default_read, proc_sys_fs_mqueue_msgsize_default_write },
};

static const struct proc_sysctl proc_sys_kernel_sched[] = {
    { proc_sys_kernel_sched_rt_period_us_read,
      proc_sys_kernel_sched_rt_period_us_write },
    { proc_sys_kernel_sched_rt_runtime_us_read,
      proc_sys_kernel_sched_rt_runtime_us_write },
    { proc_sys_kernel_sched_rr_timeslice_ms_read,
      proc_sys_kernel_sched_rr_timeslice_ms_write },
};

static const struct proc_sysctl proc_sys_kernel_core_pattern = {
    proc_sys_kernel_core_pattern_read, proc_sys_kernel_core_pattern_write
};

static const struct proc_sysctl proc_sys_kernel_hostname = {
    proc_sys_kernel_hostname_read, proc_sys_kernel_hostname_write
};

static const struct proc_sysctl proc_sys_kernel_domainname = {
    proc_sys_kernel_domainname_read, proc_sys_kernel_domainname_write
};

static const struct proc_sysctl proc_sys_kernel_pid_max = {
    proc_sys_kernel_pid_max_read, proc_sys_kernel_pid_max_write
};

static const struct proc_sysctl proc_sys_user_max_user_namespaces = {
    proc_sys_user_max_user_namespaces_read,
    proc_sys_user_max_user_namespaces_write
};

static const struct proc_sysctl proc_sys_vm_drop_caches = {
    proc_sys_vm_drop_caches_read, proc_sys_vm_drop_caches_write
};

static const struct proc_sysctl proc_sys_net_ipv4_ping_group_range = {
    proc_sys_net_ipv4_ping_group_range_read,
    proc_sys_net_ipv4_ping_group_range_write
};

#if CONFIG_ENABLE_BLUETOOTH
static const pseudo_fs_ops_t proc_bt_ops = {
    .read = pseudo_read_wrap_int,
    .stat = pseudo_default_stat,
};
#endif


typedef struct proc_pid_file_ctx
{
	pid_t pid;
	const struct proc_pid_entry *entry;
	int fd_num; /* of a file in fd/ or fdinfo/ */
} proc_pid_file_ctx_t;

static int proc_pid_file_match(const char *path, void **out_ctx)
{
	const struct proc_pid_entry *entry;
	proc_pid_file_ctx_t *ctx;
	pid_t pid;
	int fd_num = -1;

	if (!out_ctx)
		return -EINVAL;

	entry = proc_pid_entry_of(path, &pid);
	if (!entry)
		return -ENOENT;
	if (entry->read_fd)
	{
		if (!proc_fd_parse(path, &pid, &fd_num))
			return -ENOENT;
	}
	else if (!entry->read && !entry->read_net)
	{
		return -ENOENT;
	}
	if (pid > 0 && !process_find_by_pid(pid))
		return -ENOENT;

	ctx = kmalloc(sizeof(*ctx));
	if (!ctx)
		return -ENOMEM;
	ctx->pid = pid;
	ctx->entry = entry;
	ctx->fd_num = fd_num;
	*out_ctx = ctx;
	return 0;
}

/* A file of net/: what @pid's network namespace has. */
static int64_t proc_pid_net_read(const struct proc_pid_entry *entry, char *buf,
				 size_t count, pid_t pid)
{
	process_t *proc __free(put_task) = proc_get_task(pid);
	struct net *net = proc ? task_get_net(proc) : NULL;
	int64_t ret;

	if (!net)
		return -EINVAL;
	ret = entry->read_net(net, buf, count);
	put_net(net);
	return ret;
}

static int64_t proc_pid_file_read(void *ctx, char *buf, size_t count, off_t *offset)
{
	proc_pid_file_ctx_t *file = ctx;

	(void)offset;
	if (!file || !buf)
		return -EINVAL;
	if (file->entry->read_fd)
		return file->entry->read_fd(buf, count, file->pid, file->fd_num);
	if (file->entry->read_net)
		return proc_pid_net_read(file->entry, buf, count, file->pid);
	return file->entry->read(buf, count, file->pid);
}

static int64_t proc_pid_file_write(void *ctx, const char *buf, size_t count)
{
	proc_pid_file_ctx_t *file = ctx;

	if (!file || !buf)
		return -EINVAL;
	if (!file->entry->write)
		return -EACCES;
	return file->entry->write(file->pid, buf, count);
}

static int proc_pid_file_stat(void *ctx, stat_t *st)
{
	proc_pid_file_ctx_t *file = ctx;
	uid_t uid;
	gid_t gid;
	int rc;

	if (!file || !st)
		return -EINVAL;
	rc = proc_pid_get_owner(file->pid, &uid, &gid);
	if (rc != 0)
		return rc;

	memset(st, 0, sizeof(*st));
	st->st_mode = file->entry->mode |
		      (file->entry->type == DT_LNK ? S_IFLNK : S_IFREG);
	st->st_nlink = 1;
	/* The files of net/ are its namespace's, not the task's. */
	st->st_uid = file->entry->read_net ? 0 : uid;
	st->st_gid = file->entry->read_net ? 0 : gid;
	pseudo_fs_stat_now(st);
	return 0;
}

static const pseudo_fs_ops_t proc_pid_file_ops = {
    .read = proc_pid_file_read,
    .write = proc_pid_file_write,
    .stat = proc_pid_file_stat,
};

static void pseudo_fs_register_proc_dynamic(void)
{
    int rc;

    if (g_proc_dynamic_registered)
        return;

    rc = pseudo_fs_register_dynamic("/proc", proc_pid_file_match, &proc_pid_file_ops);
    if (rc == 0)
        g_proc_dynamic_registered = 1;
}


void pseudo_fs_nodes_register_all(void)
{
    if (g_pseudo_fs_nodes_ready)
        return;

    pseudo_fs_register_proc_dynamic();

    pseudo_fs_register("/proc", "mounts", &proc_mounts_ops,
                       (void *)(uintptr_t)proc_mounts_read);
    pseudo_fs_register("/proc", "cpuinfo", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_cpuinfo_read);
    pseudo_fs_register("/proc", "blockdevices", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_blockdevices_read);
    pseudo_fs_register("/proc", "netinfo", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_netinfo_read);
    pseudo_fs_register("/proc", "version", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_version_read);
    pseudo_fs_register("/proc", "cmdline", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_boot_cmdline_read);
    pseudo_fs_register("/proc", "uptime", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_uptime_read);
    pseudo_fs_register("/proc", "stat", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_stat_read);
    pseudo_fs_register("/proc", "meminfo", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_meminfo_read);
    pseudo_fs_register("/proc", "ps", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_ps_read);
    pseudo_fs_register("/proc", "drivers", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_drivers_read);
    pseudo_fs_register("/proc", "loadavg", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_loadavg_read);
    pseudo_fs_register("/proc", "filesystems", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_filesystems_read);
    pseudo_fs_register("/proc", "partitions", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_partitions_read);
    pseudo_fs_register("/proc", "diskstats", &proc_static_read_ops,
                       (void *)(uintptr_t)blk_diskstats_read);
    pseudo_fs_register("/proc", "interrupts", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_interrupts_read);
    pseudo_fs_register("/proc", "iomem", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_iomem_read);
    pseudo_fs_register("/proc", "ioports", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_ioports_read);
    pseudo_fs_register("/proc", "modules", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_modules_read);
    pseudo_fs_register("/proc", "timer_list", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_timer_list_read);
    pseudo_fs_register("/proc", "kmsg", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_kmsg_read);
    pseudo_fs_register("/proc", "consoles", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_consoles_read);
    pseudo_fs_register("/proc", "swaps", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_swaps_read);
    pseudo_fs_register("/proc", "vmstat", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_vmstat_read);
    pseudo_fs_register("/proc", "sys/kernel/osrelease", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_sys_kernel_osrelease_read);
    pseudo_fs_register("/proc", "sys/kernel/version", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_sys_kernel_version_read);
    pseudo_fs_register("/proc", "sys/kernel/ostype", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_sys_kernel_ostype_read);
    pseudo_fs_register("/proc", "sys/kernel/pid_max", &proc_sysctl_ops,
                       (void *)&proc_sys_kernel_pid_max);
    pseudo_fs_register("/proc", "sys/kernel/sched_rt_period_us", &proc_sysctl_ops,
                       (void *)&proc_sys_kernel_sched[0]);
    pseudo_fs_register("/proc", "sys/kernel/sched_rt_runtime_us", &proc_sysctl_ops,
                       (void *)&proc_sys_kernel_sched[1]);
    pseudo_fs_register("/proc", "sys/kernel/sched_rr_timeslice_ms", &proc_sysctl_ops,
                       (void *)&proc_sys_kernel_sched[2]);
    pseudo_fs_register("/proc", "sys/user/max_user_namespaces", &proc_sysctl_ops,
                       (void *)&proc_sys_user_max_user_namespaces);
    pseudo_fs_register("/proc", "sys/vm/drop_caches", &proc_sysctl_ops,
                       (void *)&proc_sys_vm_drop_caches);
    pseudo_fs_register("/proc", "sys/kernel/core_pattern", &proc_sysctl_ops,
                       (void *)&proc_sys_kernel_core_pattern);
    pseudo_fs_register("/proc", "sys/kernel/tainted", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_sys_kernel_tainted_read);
    pseudo_fs_register("/proc", "sys/kernel/hostname", &proc_sysctl_ops,
                       (void *)&proc_sys_kernel_hostname);
    pseudo_fs_register("/proc", "sys/kernel/domainname", &proc_sysctl_ops,
                       (void *)&proc_sys_kernel_domainname);
    pseudo_fs_register("/proc", "sys/kernel/cap_last_cap", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_sys_kernel_cap_last_cap_read);
    pseudo_fs_register("/proc", "sys/kernel/overflowuid", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_sys_kernel_overflow_id_read);
    pseudo_fs_register("/proc", "sys/kernel/overflowgid", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_sys_kernel_overflow_id_read);
    pseudo_fs_register("/proc", "sys/kernel/ngroups_max", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_sys_kernel_ngroups_max_read);
    pseudo_fs_register("/proc", "sys/kernel/threads-max", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_sys_kernel_threads_max_read);
    pseudo_fs_register("/proc", "sys/kernel/random/boot_id", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_sys_kernel_random_boot_id_read);
    pseudo_fs_register("/proc", "sys/kernel/random/uuid", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_sys_kernel_random_uuid_read);
    pseudo_fs_register("/proc", "sys/fs/nr_open", &proc_sysctl_ops,
                       (void *)&proc_sys_fs_nr_open);
    pseudo_fs_register("/proc", "sys/fs/protected_hardlinks", &proc_sysctl_ops,
                       (void *)&proc_sys_fs_protected_hardlinks);
    pseudo_fs_register("/proc", "sys/fs/file-max", &proc_sysctl_ops,
                       (void *)&proc_sys_fs_file_max);
    pseudo_fs_register("/proc", "sys/fs/file-nr", &proc_static_read_ops,
                       (void *)(uintptr_t)proc_sys_fs_file_nr_read);
    pseudo_fs_register("/proc", "sys/fs/pipe-max-size", &proc_sysctl_ops,
                       (void *)&proc_sys_fs_pipe[0]);
    pseudo_fs_register("/proc", "sys/fs/pipe-user-pages-soft", &proc_sysctl_ops,
                       (void *)&proc_sys_fs_pipe[1]);
    pseudo_fs_register("/proc", "sys/fs/pipe-user-pages-hard", &proc_sysctl_ops,
                       (void *)&proc_sys_fs_pipe[2]);
    pseudo_fs_register("/proc", "sys/net/ipv4/ping_group_range", &proc_sysctl_ops,
                       (void *)&proc_sys_net_ipv4_ping_group_range);
    pseudo_fs_register("/proc", "sys/net/ipv4/tcp_keepalive_time", &proc_sys_net_ipv4_tcp_ops,
                       (void *)(uintptr_t)TCP_SYSCTL_KEEPALIVE_TIME);
    pseudo_fs_register("/proc", "sys/net/ipv4/tcp_keepalive_intvl", &proc_sys_net_ipv4_tcp_ops,
                       (void *)(uintptr_t)TCP_SYSCTL_KEEPALIVE_INTVL);
    pseudo_fs_register("/proc", "sys/net/ipv4/tcp_keepalive_probes", &proc_sys_net_ipv4_tcp_ops,
                       (void *)(uintptr_t)TCP_SYSCTL_KEEPALIVE_PROBES);
    pseudo_fs_register("/proc", "sys/net/ipv4/tcp_retries2", &proc_sys_net_ipv4_tcp_ops,
                       (void *)(uintptr_t)TCP_SYSCTL_RETRIES2);
    pseudo_fs_register("/proc", "sys/net/ipv4/tcp_syn_retries", &proc_sys_net_ipv4_tcp_ops,
                       (void *)(uintptr_t)TCP_SYSCTL_SYN_RETRIES);
    pseudo_fs_register("/proc", "sys/net/ipv4/tcp_orphan_retries", &proc_sys_net_ipv4_tcp_ops,
                       (void *)(uintptr_t)TCP_SYSCTL_ORPHAN_RETRIES);
    pseudo_fs_register("/proc", "sys/fs/mqueue/queues_max", &proc_sysctl_ops,
                       (void *)&proc_sys_fs_mqueue[0]);
    pseudo_fs_register("/proc", "sys/fs/mqueue/msg_max", &proc_sysctl_ops,
                       (void *)&proc_sys_fs_mqueue[1]);
    pseudo_fs_register("/proc", "sys/fs/mqueue/msgsize_max", &proc_sysctl_ops,
                       (void *)&proc_sys_fs_mqueue[2]);
    pseudo_fs_register("/proc", "sys/fs/mqueue/msg_default", &proc_sysctl_ops,
                       (void *)&proc_sys_fs_mqueue[3]);
    pseudo_fs_register("/proc", "sys/fs/mqueue/msgsize_default", &proc_sysctl_ops,
                       (void *)&proc_sys_fs_mqueue[4]);
    /* Linux proc_net_init(): the network namespace of who looks. */
    (void)proc_symlink("net", "self/net");

#if CONFIG_ENABLE_BLUETOOTH
    pseudo_fs_register("/proc", "bluetooth/devices", &proc_bt_ops,
                       (void *)(uintptr_t)ir0_bt_proc_devices_read);
    pseudo_fs_register("/proc", "bluetooth/scan", &proc_bt_ops,
                       (void *)(uintptr_t)ir0_bt_proc_scan_read);
#endif


    g_pseudo_fs_nodes_ready = 1;
}
