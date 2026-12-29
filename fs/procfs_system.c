/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * File: procfs_system.c
 * Description: /proc system-wide entries (meminfo, stat, devices, irq, ...).
 */

#include <config.h>
#include "procfs_internal.h"
#include "vfs_internal.h"
#include <ir0/buffer.h>
#include <ir0/filemap.h>
#include <ir0/capability.h>
#include <ir0/inode.h>
#include <ir0/mutex.h>
#include <ir0/random.h>
#include <ir0/reclaim.h>
#include <ir0/sched.h>
#include <ir0/sysfs.h>
#include <ir0/user_namespace.h>
#include <ir0/utsname.h>
#include <ir0/dcache.h>
#include <ir0/mnt_namespace.h>
#include <ir0/nsproxy.h>
#include <ir0/path_user.h>
#include <ir0/mqueue.h>
#include <ir0/pipe.h>
#include <ir0/cpu_info.h>
#include <ir0/irq.h>
#include <ir0/percpu.h>
#include <ir0/printk_console.h>
#include <ir0/cpu.h>
#include <ir0/vmstat.h>
#include <stdarg.h>


/*
 * Append to the text of @count bytes at *@off. Without room for it, returns
 * -1 and *@off is @count, which a reader returns to be given a larger buffer.
 */
int proc_append(char *buf, size_t count, size_t *off, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (*off >= count)
		return -1;
	va_start(ap, fmt);
	n = vsnprintf(buf + *off, count - *off, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= count - *off)
	{
		*off = count;
		return -1;
	}
	*off += (size_t)n;
	return 0;
}

int proc_drivers_read(char *buf, size_t count)
{
    return ir0_driver_list_to_buffer(buf, count);
}

/*
 * /proc/meminfo — the Linux keys, in kB, from the PMM frames (sysinfo(2)
 * reads the same figures) and the swap areas (/proc/swaps). IR0-only
 * counters (heap, kernel stack headroom) are in /sys/kernel/mm.
 */
int proc_meminfo_read(char *buf, size_t count)
{
	size_t total_frames = 0;
	size_t used_frames = 0;
	size_t free_frames = 0;
	size_t heap_total = 0;
	size_t heap_used = 0;
	size_t heap_allocs = 0;
	struct ir0_swap_stats swap;
	uint64_t page_kb = (uint64_t)IR0_MM_PAGE_SIZE / BYTES_PER_KB;
	int len;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	ir0_mm_pmm_stats(&total_frames, &used_frames, &free_frames);
	ir0_mm_alloc_stats(&heap_total, &heap_used, &heap_allocs);
	ir0_swap_get_stats(&swap);

	/*
	 * Linux field order (proc(5)). Buffers is the cache of the disks, files
	 * included: what of it is clean counts as available. Slab is the kernel
	 * heap, Linux's field for kernel data.
	 */
	len = snprintf(buf, count,
		       "MemTotal:       %llu kB\n"
		       "MemFree:        %llu kB\n"
		       "MemAvailable:   %llu kB\n"
		       "Buffers:        %llu kB\n"
		       "Cached:         %llu kB\n"
		       "SwapCached:     0 kB\n"
		       "SwapTotal:      %llu kB\n"
		       "SwapFree:       %llu kB\n"
		       "Dirty:          %llu kB\n"
		       "Shmem:          %llu kB\n"
		       "Slab:           %llu kB\n",
		       (unsigned long long)(total_frames * page_kb),
		       (unsigned long long)(free_frames * page_kb),
		       (unsigned long long)((free_frames + nr_clean_buffer_pages() +
					     nr_idle_file_pages()) *
					    page_kb),
		       (unsigned long long)(nr_buffer_pages() * page_kb),
		       (unsigned long long)(global_node_page_state(NR_FILE_PAGES) * page_kb),
		       (unsigned long long)(swap.totalswap_pages * page_kb),
		       (unsigned long long)(swap.freeswap_pages * page_kb),
		       (unsigned long long)((nr_dirty_buffer_pages() + nr_dirty_file_pages()) *
					    page_kb),
		       (unsigned long long)(global_node_page_state(NR_SHMEM) * page_kb),
		       (unsigned long long)((uint64_t)heap_used / BYTES_PER_KB));
	if (len < 0)
		return -1;
	if (len >= (int)count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	buf[len] = '\0';
	return len;
}

/*
 * /proc/uptime — "<seconds_uptime> <seconds_idle>\n" (proc(5)).
 * Values are real seconds from the monotonic clock / idle tick counter.
 */
int proc_uptime_read(char *buf, size_t count)
{
	uint64_t up_ms;
	uint64_t idle_ms;
	uint64_t up_sec;
	uint64_t idle_sec;
	unsigned up_frac;
	unsigned idle_frac;
	int len;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	up_ms = clock_get_uptime_milliseconds();
	idle_ms = clock_get_idle_milliseconds();
	up_sec = up_ms / 1000;
	idle_sec = idle_ms / 1000;
	up_frac = (unsigned)((up_ms % 1000) / 10);     /* hundredths */
	idle_frac = (unsigned)((idle_ms % 1000) / 10);

	len = snprintf(buf, count, "%llu.%02u %llu.%02u\n",
		       (unsigned long long)up_sec, up_frac,
		       (unsigned long long)idle_sec, idle_frac);
	if (len < 0)
		return -1;
	if (len >= (int)count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	buf[len] = '\0';
	return len;
}

/*
 * /proc/stat — Linux proc(5) contract.
 *
 * The aggregate "cpu" line, then one "cpuN" line per online CPU, in USER_HZ
 * as times(2) counts. Jiffies from clock_get_cpu_accounting(); nice,
 * iowait, irq, softirq and steal are 0 until IR0 tracks those buckets
 * (honest zeros, not invented). Eight fields after each label, as Linux
 * prints them: readers parse the aggregate line and each cpuN the same way.
 * Source: man7.org/linux/man-pages/man5/proc_stat.5.html
 */
static int proc_stat_cpu_line(char *buf, size_t count, const char *label,
			      uint64_t user, uint64_t system, uint64_t idle)
{
	int n = snprintf(buf, count, "%s %llu 0 %llu %llu 0 0 0 0\n", label,
			 (unsigned long long)jiffies_to_clock_t(user),
			 (unsigned long long)jiffies_to_clock_t(system),
			 (unsigned long long)jiffies_to_clock_t(idle));

	return (n < 0 || (size_t)n >= count) ? -1 : n;
}

int proc_stat_read(char *buf, size_t count)
{
	uint64_t online = cpu_online_mask();
	uint64_t user = 0;
	uint64_t system = 0;
	uint64_t idle = 0;
	size_t off;
	unsigned cpu;
	char label[8];
	int len;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	for (cpu = 0; cpu < 64; cpu++)
	{
		uint64_t u, s, i;

		if (!(online & ((uint64_t)1 << cpu)))
			continue;
		clock_get_cpu_accounting(cpu, &u, &s, &i);
		user += u;
		system += s;
		idle += i;
	}
	len = proc_stat_cpu_line(buf, count, "cpu ", user, system, idle);
	if (len < 0)
		return -1;
	off = (size_t)len;
	for (cpu = 0; cpu < 64; cpu++)
	{
		uint64_t u, s, i;

		if (!(online & ((uint64_t)1 << cpu)))
			continue;
		clock_get_cpu_accounting(cpu, &u, &s, &i);
		snprintf(label, sizeof(label), "cpu%u", cpu);
		len = proc_stat_cpu_line(buf + off, count - off, label, u, s, i);
		if (len < 0)
			return -1;
		off += (size_t)len;
	}

	/*
	 * intr: every interrupt taken, then each line's count, one per IRQ
	 * number as Linux prints nr_irqs of them, requested or not. The
	 * lines are read before the total: irq_enter() counts the total
	 * before irq_dispatch() counts the line, so the total read last is
	 * never below their sum.
	 */
	{
		uint32_t lines[IR0_NR_IRQS];
		uint32_t irq;
		uint32_t top = IR0_NR_IRQS;

		for (irq = 0; irq < top; irq++)
		{
			lines[irq] = 0;
			for (cpu = 0; cpu < NR_CPUS; cpu++)
				if (online & ((uint64_t)1 << cpu))
					lines[irq] += irq_count_cpu(irq, cpu);
		}
		if (proc_append(buf, count, &off, "intr %llu",
				(unsigned long long)clock_get_irq_count()) < 0)
			return (int)off;
		for (irq = 0; irq < top; irq++)
			if (proc_append(buf, count, &off, " %u", lines[irq]) < 0)
				return (int)off;
		if (proc_append(buf, count, &off, "\n") < 0)
			return (int)off;
	}
	len = snprintf(buf + off, count - off,
		       "ctxt %llu\n"
		       "btime %lld\n"
		       "processes %lu\n"
		       "procs_running %u\n"
		       "procs_blocked 0\n",
		       (unsigned long long)clock_get_context_switch_count(),
		       (long long)clock_get_boot_time(),
		       process_total_forks(),
		       nr_running());
	if (len < 0)
		return -1;
	if ((size_t)len >= count - off)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	off += (size_t)len;
	buf[off] = '\0';
	return (int)off;
}


/* /proc/version: Linux's line, "Linux version <release> (<user>@<host>) (<cc>) <uname -v>". */
int proc_version_read(char *buf, size_t count)
{
    char uname_ver[64];

    if (!buf || count == 0)
        return -1;
    memset(buf, 0, count);
    ir0_utsname_fill_version(uname_ver, sizeof(uname_ver));
    /* Human line aligned with uname(2), including the immutable build id. */
    int len = snprintf(buf, count, "Linux version %s (%s@%s) (%s) %s\n",
                       IR0_UTS_RELEASE, IR0_BUILD_USER, IR0_BUILD_HOST,
                       IR0_BUILD_CC, uname_ver);
    if (len < 0) return -1;
    if (len >= (int)count) { buf[count - 1] = '\0'; return (int)(count - 1); }
    buf[len] = '\0';
    return len;
}

/* /proc/cmdline: portable boot snapshot (Multiboot or DTB bootargs). */
int proc_boot_cmdline_read(char *buf, size_t count)
{
    const char *cmdline;
    size_t n;
    size_t i;

    if (!buf || count == 0)
        return -1;

    cmdline = boot_memory_cmdline();
    if (!cmdline || cmdline[0] == '\0')
    {
        buf[0] = '\0';
        return 0;
    }

    n = 0;
    while (cmdline[n] && n + 1 < count)
        n++;
    for (i = 0; i < n; i++)
        buf[i] = cmdline[i];
    if (n + 1 < count)
        buf[n++] = '\n';
    buf[n] = '\0';
    return (int)n;
}

/*
 * IR0's hypervisor_kind line (the "hypervisor" flag says only that there
 * is one); ir0-selftest hypervisor_kind reads it.
 */
static int proc_cpuinfo_hypervisor(char *buf, size_t count)
{
	enum ir0_hv_kind kind;
	static const char *const names[] = { "none", "kvm", "xen", "other" };
	int n;

	if (hypervisor_kind(&kind) != 0 || (unsigned)kind > IR0_HV_OTHER)
		return 0;
	n = snprintf(buf, count, "hypervisor_kind\t: %s\n", names[kind]);
	return (n < 0 || (size_t)n >= count) ? 0 : n;
}

/*
 * /proc/cpuinfo: one block per online CPU, each ended by a blank line;
 * the architecture prints the "key\t: value" lines (Linux show_cpuinfo).
 */
int proc_cpuinfo_read(char *buf, size_t count)
{
	uint64_t online = cpu_online_mask();
	size_t off = 0;
	unsigned cpu;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);
	for (cpu = 0; cpu < 64; cpu++)
	{
		int n;

		if (!(online & ((uint64_t)1 << cpu)))
			continue;
		n = show_cpuinfo(cpu, buf + off, count - off);
		if (n < 0)
			return n;
		off += (size_t)n;
		n = proc_cpuinfo_hypervisor(buf + off, count - off);
		off += (size_t)(n > 0 ? n : 0);
		if (off + 1 < count)
			buf[off++] = '\n';
	}
	if (off < count)
		buf[off] = '\0';
	return (int)off;
}

/*
 * /proc/loadavg — "0.03 0.01 0.00 1/7 123\n": the averages rounded to
 * hundredths as Linux prints them, runnable/total tasks and the last pid.
 */
int proc_loadavg_read(char *buf, size_t count)
{
	unsigned long avnrun[3];
	int len;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	get_avenrun(avnrun, FIXED_1 / 200, 0);
	len = snprintf(buf, count, "%lu.%02lu %lu.%02lu %lu.%02lu %u/%u %d\n",
		       LOAD_INT(avnrun[0]), LOAD_FRAC(avnrun[0]),
		       LOAD_INT(avnrun[1]), LOAD_FRAC(avnrun[1]),
		       LOAD_INT(avnrun[2]), LOAD_FRAC(avnrun[2]),
		       nr_running(), nr_threads(),
		       (int)process_last_assigned_pid());
	if (len < 0)
		return -1;
	if (len >= (int)count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	buf[len] = '\0';
	return len;
}

void proc_u64_to_dec(uint64_t value, char *out, size_t out_len)
{
    char rev[24];
    size_t idx = 0;
    size_t pos = 0;

    if (!out || out_len == 0)
        return;

    if (value == 0)
    {
        if (out_len >= 2)
        {
            out[0] = '0';
            out[1] = '\0';
        }
        else
        {
            out[0] = '\0';
        }
        return;
    }

    while (value > 0 && idx < sizeof(rev))
    {
        rev[idx++] = (char)('0' + (value % 10));
        value /= 10;
    }

    while (idx > 0 && pos + 1 < out_len)
    {
        out[pos++] = rev[--idx];
    }
    out[pos] = '\0';
}

/*
 * Format size in sectors (512B) to string in G or M; *len receives length.
 */
static void proc_format_size(uint64_t sectors, char *out, size_t out_size, int *len)
{
    (void)out_size;
    uint64_t bytes = sectors * 512;
    uint64_t mb = bytes / (BYTES_PER_KB * BYTES_PER_KB);
    uint64_t gb = mb / 1024;
    uint64_t val = (gb > 0) ? gb : mb;
    char *p = out;
    if (val == 0)
        *p++ = '0';
    else
    {
        char rev[24];
        int idx = 0;
        while (val > 0) { rev[idx++] = '0' + (val % 10); val /= 10; }
        while (idx > 0) *p++ = rev[--idx];
    }
    *p++ = (gb > 0) ? 'G' : 'M';
    *p = '\0';
    *len = (int)(p - out);
}

static uint64_t proc_block_sectors(dev_t dev)
{
    struct ir0_block_info info;

    if (ir0_block_get_info(dev, &info) != 0)
        return 0;
    return info.sector_count;
}

/*
 * /proc/blockdevices — tab-separated; sectors are 512-byte units.
 * Header documents the contract; size_human uses MiB/GiB from those sectors.
 * Columns: type name maj min sectors_512 size_human model serial
 */
int proc_blockdevices_read(char *buf, size_t count)
{
    if (!buf || count == 0)
        return -1;
    memset(buf, 0, count);
    size_t off = 0;
    {
	int nh = snprintf(buf, count,
			  "# type\tname\tmaj\tmin\tsectors_512\tsize\tmodel\tserial\n");
	if (nh < 0)
		return -1;
	if ((size_t)nh >= count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	off = (size_t)nh;
    }
    for (uint8_t i = 0; i < MAX_DISKS; i++)
    {
        const char *disk_name = ir0_block_disk_name(i);
        dev_t dev = disk_name ? ir0_block_lookup_by_name(disk_name) : 0;

        if (!disk_name || !ir0_block_is_present(dev))
            continue;
        uint64_t size = proc_block_sectors(dev);
        const char *model = "-";
        const char *serial = "-";
        char name_buf[8];
        char size_human[16];
        int sh_len;
        proc_format_size(size, size_human, sizeof(size_human), &sh_len);
        snprintf(name_buf, sizeof(name_buf), "%s", disk_name);
        char sectors_str[24];
        proc_u64_to_dec(size, sectors_str, sizeof(sectors_str));
        int n = snprintf(buf + off, (off < count) ? (count - off) : 0,
                         "disk\t%s\t%u\t%u\t%s\t%s\t%s\t%s\n",
                         name_buf, (unsigned)i, 0u, sectors_str,
                         size_human, model, serial);
        if (n < 0) return -1;
        if (n >= (int)(count - off)) return (int)count;
        off += (size_t)n;
        int part_count = get_partition_count(i);
        for (int part_idx = 0; part_idx < part_count && off < count; part_idx++)
        {
            partition_info_t part_info;
            if (partition_nth_on_disk(i, (unsigned)part_idx, &part_info) != 0)
                continue;
            char part_name[12];
            char part_size_human[16];
            int psh_len;
            proc_format_size(part_info.total_sectors, part_size_human, sizeof(part_size_human), &psh_len);
            ir0_block_partition_name(part_name, sizeof(part_name), disk_name,
                                     (unsigned)part_info.partition_number + 1u);
            char part_sectors_str[24];
            proc_u64_to_dec(part_info.total_sectors, part_sectors_str, sizeof(part_sectors_str));
            n = snprintf(buf + off, (off < count) ? (count - off) : 0,
                         "part\t%s\t%u\t%u\t%s\t%s\t-\t-\n",
                         part_name, (unsigned)i, (unsigned)(part_info.partition_number + 1),
                         part_sectors_str, part_size_human);
            if (n < 0) break;
            if (n >= (int)(count - off)) return (int)count;
            off += (size_t)n;
        }
    }
    if (off < count) buf[off] = '\0';
    return (int)off;
}

/*
 * /proc/filesystems: one line per registered type, in registration order,
 * "nodev" unless it mounts a block device; an alias gets its own line.
 */
static int proc_filesystems_line(char *buf, size_t count, size_t *off,
				 const struct file_system_type *t, const char *name)
{
    return proc_append(buf, count, off, "%s\t%s\n",
                       (t->fs_flags & FS_REQUIRES_DEV) ? "" : "nodev", name);
}

int proc_filesystems_read(char *buf, size_t count)
{
    size_t off = 0;

    if (!buf || count == 0)
        return -1;
    memset(buf, 0, count);
    for (const struct file_system_type *t = vfs_get_fstypes(); t; t = t->next) {
        if (proc_filesystems_line(buf, count, &off, t, t->name) != 0)
            break;
        if (t->alias && proc_filesystems_line(buf, count, &off, t, t->alias) != 0)
            break;
    }
    return (int)off;
}

/* /proc/partitions, in the format of Linux show_partition(). */
int proc_partitions_read(char *buf, size_t count)
{
    if (!buf || count == 0)
        return -1;
    memset(buf, 0, count);
    size_t off = (size_t)snprintf(buf, count,
                                  "major minor  #blocks  name\n\n");

    if (off >= count)
        return (int)count - 1;
    for (uint8_t disk_id = 0; disk_id < MAX_DISKS; disk_id++)
    {
        const char *disk_name = ir0_block_disk_name(disk_id);
        dev_t dev = disk_name ? ir0_block_lookup_by_name(disk_name) : 0;

        if (!disk_name || !ir0_block_is_present(dev))
            continue;
        uint64_t disk_blocks_1k = proc_block_sectors(dev) / 2;
        char name_buf[16];
        snprintf(name_buf, sizeof(name_buf), "%s", disk_name);
        char disk_blocks_str[24];
        proc_u64_to_dec(disk_blocks_1k, disk_blocks_str, sizeof(disk_blocks_str));
        int n = snprintf(buf + off, (off < count) ? (count - off) : 0,
                         "%4u  %7u %10s %s\n",
                         IR0_MAJOR(ir0_block_disk_rdev(disk_id, 0)),
                         IR0_MINOR(ir0_block_disk_rdev(disk_id, 0)),
                         disk_blocks_str, name_buf);
        if (n < 0) break;
        if (n >= (int)(count - off)) return (int)count;
        off += (size_t)n;
        int part_count = get_partition_count(disk_id);
        for (int part_idx = 0; part_idx < part_count; part_idx++)
        {
            partition_info_t part_info;
            if (partition_nth_on_disk(disk_id, (unsigned)part_idx, &part_info) != 0)
                continue;
            dev_t part_rdev = ir0_block_disk_rdev(
                disk_id, (unsigned)part_info.partition_number + 1u);
            uint64_t part_blocks_1k = part_info.total_sectors / 2;
            ir0_block_partition_name(name_buf, sizeof(name_buf), disk_name,
                                     (unsigned)part_info.partition_number + 1u);
            char part_blocks_str[24];
            proc_u64_to_dec(part_blocks_1k, part_blocks_str, sizeof(part_blocks_str));
            n = snprintf(buf + off, (off < count) ? (count - off) : 0,
                         "%4u  %7u %10s %s\n",
                         IR0_MAJOR(part_rdev), IR0_MINOR(part_rdev),
                         part_blocks_str, name_buf);
            if (n < 0) break;
            if (n >= (int)(count - off)) return (int)count;
            off += (size_t)n;
        }
    }
    if (off < count) buf[off] = '\0';
    return (int)off;
}

/* A name that may hold what separates the fields: that is \ooo (Linux mangle()). */
static void proc_append_name(char *buf, size_t count, size_t *off,
			     const char *name)
{
	for (; *name; name++)
	{
		int apart = *name == ' ' || *name == '\t' || *name == '\n' ||
			    *name == '\\';

		(void)proc_append(buf, count, off, apart ? "\\%03o" : "%c",
				  (unsigned char)*name);
	}
}

static const char *proc_mount_type(const struct vfs_mount *m)
{
	return m->fs && m->fs->name ? m->fs->name : "unknown";
}

static const char *proc_mount_options(const struct vfs_mount *m)
{
	if (m->flags & IR0_MS_NOSUID)
		return vfs_mnt_is_readonly(m) ? "ro,nosuid" : "rw,nosuid";
	return vfs_mnt_is_readonly(m) ? "ro" : "rw";
}

/*
 * The mounts of the table @mounts (newest first) in the order they were
 * made, as Linux lists them: where two are on one place, readers take the
 * last. An array of *@n to kfree(), or NULL with *@n 0.
 */
static const struct vfs_mount **proc_mounts_ordered(const struct vfs_mount *mounts,
						    size_t *n)
{
	const struct vfs_mount **list;
	const struct vfs_mount *m;
	size_t i = 0;

	for (m = mounts; m; m = m->next)
		i++;
	list = i ? kmalloc(i * sizeof(*list)) : NULL;
	*n = list ? i : 0;
	for (m = mounts; list && m; m = m->next)
		list[--i] = m;
	return list;
}

/* Where @m is, into @buf of VFS_PATH_MAX bytes: the name, inside @buf. */
static const char *proc_mount_point(const struct vfs_mount *m, char *buf)
{
	int pos = VFS_PATH_MAX - 1;

	buf[pos] = '\0';
	pos = mnt_path_prepend(m, buf, (size_t)pos);
	return pos >= 0 && buf[pos] ? buf + pos : "/";
}

/* The same for what @m shows of its filesystem (Linux s_op->show_path()). */
static const char *proc_mount_root(const struct vfs_mount *m, char *buf)
{
	const struct ns_common *ns = ns_of_inode(m->mnt_root->d_inode);
	int pos = VFS_PATH_MAX - 1;

	if (ns)
	{
		(void)ns_name(buf, VFS_PATH_MAX, ns);
		return buf;
	}
	buf[pos] = '\0';
	pos = dentry_path(m->mnt_root, NULL, buf, (size_t)pos);
	return pos >= 0 && buf[pos] ? buf + pos : "/";
}

/* "SOURCE POINT TYPE OPTIONS 0 0" for each mount of @mounts. */
static int proc_mounts_show(const struct vfs_mount *mounts, char *buf,
			    size_t count)
{
	size_t n;
	const struct vfs_mount **list __free(kfree) = proc_mounts_ordered(mounts, &n);
	char *name __free(putname) = __getname();
	size_t off = 0;
	size_t i;

	if (!list || !name)
		return mounts ? -ENOMEM : 0;
	for (i = 0; i < n; i++)
	{
		const struct vfs_mount *m = list[i];

		proc_append_name(buf, count, &off, m->dev[0] ? m->dev : "none");
		(void)proc_append(buf, count, &off, " ");
		proc_append_name(buf, count, &off, proc_mount_point(m, name));
		(void)proc_append(buf, count, &off, " %s %s 0 0\n",
				  proc_mount_type(m), proc_mount_options(m));
	}
	return (int)off;
}

/* /proc/mounts: the caller's mount table. */
int proc_mounts_read(char *buf, size_t count)
{
	namespace_t ns_held __free(namespace) = namespace_begin();

	return proc_mounts_show(vfs_get_mounts(), buf, count);
}

/* Linux show_mountinfo(): the optional fields of @m's propagation. */
static void proc_mount_propagation(const struct vfs_mount *m, char *buf,
				   size_t count, size_t *off)
{
	if (m->mnt_group_id)
		(void)proc_append(buf, count, off, " shared:%d", m->mnt_group_id);
	if (m->mnt_master)
		(void)proc_append(buf, count, off, " master:%d", m->mnt_master);
	if (m->mnt_unbindable)
		(void)proc_append(buf, count, off, " unbindable");
}

/* The mount namespace of task @pid (0: the caller), referenced, or NULL. */
static struct mnt_namespace *proc_task_mnt_ns(pid_t pid)
{
	process_t *p __free(put_task) = pid > 0 ? find_get_task_by_pid(pid)
						: NULL;

	if (pid > 0)
		return p ? task_get_mnt_ns(p) : NULL;
	return task_get_mnt_ns(process_get_current());
}

/* /proc/[pid]/mountinfo (Linux show_mountinfo()) of @pid's namespace. */
int proc_pid_mountinfo_read(char *buf, size_t count, pid_t pid)
{
	struct mnt_namespace *ns = proc_task_mnt_ns(pid);
	size_t off = 0;
	int ret = 0;

	if (!ns)
		return 0;
	{
		namespace_t ns_held __free(namespace) = namespace_begin();
		size_t n;
		size_t i;
		const struct vfs_mount **list __free(kfree) =
			proc_mounts_ordered(ns->mounts, &n);
		char *name __free(putname) = __getname();

		if ((!list && ns->mounts) || !name)
		{
			ret = -ENOMEM;
			n = 0;
		}
		for (i = 0; i < n; i++)
		{
			const struct vfs_mount *m = list[i];
			dev_t dev = m->sb ? m->sb->s_dev : 0;

			(void)proc_append(buf, count, &off, "%d %d %u:%u ",
					  m->mnt_id,
					  /* 1 is above the root, and nobody's. */
					  m->mnt_parent ? m->mnt_parent->mnt_id : 1,
					  IR0_MAJOR(dev), IR0_MINOR(dev));
			proc_append_name(buf, count, &off,
					 proc_mount_root(m, name));
			(void)proc_append(buf, count, &off, " ");
			proc_append_name(buf, count, &off,
					 proc_mount_point(m, name));
			(void)proc_append(buf, count, &off, " %s",
					  proc_mount_options(m));
			proc_mount_propagation(m, buf, count, &off);
			(void)proc_append(buf, count, &off, " - %s ",
					  proc_mount_type(m));
			proc_append_name(buf, count, &off,
					 m->dev[0] ? m->dev : "none");
			(void)proc_append(buf, count, &off, " %s\n",
					  vfs_mnt_is_readonly(m) ? "ro" : "rw");
		}
	}
	put_mnt_ns(ns);
	return ret < 0 ? ret : (int)off;
}

/* /proc/[pid]/mounts: the mount table of @pid's namespace. */
int proc_pid_mounts_read(char *buf, size_t count, pid_t pid)
{
	struct mnt_namespace *ns = proc_task_mnt_ns(pid);
	int ret;

	if (!ns)
		return 0;
	{
		namespace_t ns_held __free(namespace) = namespace_begin();

		ret = proc_mounts_show(ns->mounts, buf, count);
	}
	put_mnt_ns(ns);
	return ret;
}

/*
 * /proc/interrupts (Linux show_interrupts()): a CPUn header per online CPU,
 * then one row per requested line with its count on each CPU, the
 * controller and the name it was requested with; the ISA adds its own
 * rows (irq_show_cpu_rows(): local timer, IPIs).
 */
int proc_interrupts_read(char *buf, size_t count)
{
    uint64_t online = cpu_online_mask();
    size_t off = 0;
    unsigned int cpu;
    uint32_t irq;

    if (!buf || count == 0)
        return -1;
    memset(buf, 0, count);
    if (proc_append(buf, count, &off, "%*s", 4, "") < 0)
        return (int)off;
    for (cpu = 0; cpu < NR_CPUS; cpu++)
        if ((online & ((uint64_t)1 << cpu)) &&
            proc_append(buf, count, &off, "       CPU%u", cpu) < 0)
            return (int)off;
    if (proc_append(buf, count, &off, "\n") < 0)
        return (int)off;
    for (irq = 0; irq < IR0_NR_IRQS; irq++)
    {
        const char *name = irq_name(irq, 0);
        unsigned int n;

        if (!name)
            continue;
        if (proc_append(buf, count, &off, "%3u:", irq) < 0)
            return (int)off;
        for (cpu = 0; cpu < NR_CPUS; cpu++)
            if ((online & ((uint64_t)1 << cpu)) &&
                proc_append(buf, count, &off, " %10u",
                            irq_count_cpu(irq, cpu)) < 0)
                return (int)off;
        if (proc_append(buf, count, &off, "  %8s  %s", irq_chip_name(),
                        name) < 0)
            return (int)off;
        for (n = 1; (name = irq_name(irq, n)) != NULL; n++)
            if (proc_append(buf, count, &off, ", %s", name) < 0)
                return (int)off;
        if (proc_append(buf, count, &off, "\n") < 0)
            return (int)off;
    }
    off += (size_t)irq_show_cpu_rows(buf + off, count - off);
    if (off < count)
        buf[off] = '\0';
    return (int)off;
}

/*
 * Generate /proc/iomem content (physical memory map).
 * System RAM from PMM; MMIO ranges from resource registry (driver-registered).
 */
struct iomem_ctx {
    char *buf;
    size_t count;
    size_t off;
};

static int iomem_mmio_cb(uint64_t start, uint64_t end, const char *name, void *ctx)
{
	struct iomem_ctx *c = (struct iomem_ctx *)ctx;

	/* Registry stores inclusive end (see resource_register_mmio callers). */
	return proc_append(c->buf, c->count, &c->off, "%016llx-%016llx : %s\n",
			   (unsigned long long)start, (unsigned long long)end,
			   name ? name : "MMIO") != 0;
}

/*
 * /proc/iomem — inclusive hex ranges from the real PMM window + MMIO registry.
 * "System RAM" is only the region pmm_init manages (not a hardcoded 16 MiB).
 */
int proc_iomem_read(char *buf, size_t count)
{
	size_t off = 0;
	uintptr_t ram_start;
	uintptr_t ram_end_excl;
	uint64_t ram_end_incl;
	int n;

	if (!buf || count == 0)
		return -1;
	memset(buf, 0, count);

	ram_start = ir0_mm_pmm_start();
	ram_end_excl = ir0_mm_pmm_end();
	if (ram_end_excl > ram_start)
	{
		ram_end_incl = (uint64_t)ram_end_excl - 1ULL;
		n = snprintf(buf, count,
			     "%016llx-%016llx : System RAM (PMM-managed)\n",
			     (unsigned long long)ram_start,
			     (unsigned long long)ram_end_incl);
		if (n < 0)
			return -1;
		if ((size_t)n >= count)
		{
			buf[count - 1] = '\0';
			return (int)(count - 1);
		}
		off = (size_t)n;
	}

	{
		struct iomem_ctx ctx = { .buf = buf, .count = count, .off = off };

		resource_foreach_mmio(iomem_mmio_cb, &ctx);
		off = ctx.off;
	}

	if (off < count)
		buf[off] = '\0';
	return (int)off;
}

/* /proc/kmsg: kernel log ring buffer (read-only, no serial side effects). */
int proc_kmsg_read(char *buf, size_t count)
{
    int n;

    if (!buf || count == 0)
        return -1;
    memset(buf, 0, count);
    n = klog_read_records(buf, count);
    if (n < 0)
        return -1;
    if (n >= (int)count)
    {
        buf[count - 1] = '\0';
        return (int)(count - 1);
    }
    return n;
}

/* /proc/swaps: Linux-style header; empty table when no swap devices. */
/* /proc/sys/kernel/osrelease: the release uname(2) reports. */
int proc_sys_kernel_osrelease_read(char *buf, size_t count)
{
	int len = snprintf(buf, count, "%s\n", IR0_UTS_RELEASE);

	if (len < 0)
		return -EIO;
	return len >= (int)count ? (int)count - 1 : len;
}

/* /proc/sys/kernel/ostype: the sysname uname(2) reports. */
int proc_sys_kernel_ostype_read(char *buf, size_t count)
{
	int len = snprintf(buf, count, "%s\n", IR0_UTS_SYSNAME);

	if (len < 0)
		return -EIO;
	return len >= (int)count ? (int)count - 1 : len;
}

/* /proc/sys/kernel/version: the version uname(2) reports. */
int proc_sys_kernel_version_read(char *buf, size_t count)
{
	char version[_UTSNAME_LENGTH];
	int len;

	ir0_utsname_fill_version(version, sizeof(version));
	len = snprintf(buf, count, "%s\n", version);
	if (len < 0)
		return -EIO;
	return len >= (int)count ? (int)count - 1 : len;
}

static int proc_sys_print_ulong(char *buf, size_t count, unsigned long v)
{
	int len = snprintf(buf, count, "%lu\n", v);

	if (len < 0)
		return -EIO;
	return len >= (int)count ? (int)count - 1 : len;
}

/*
 * /proc/sys/kernel/tainted: the Linux taint bitmask. IR0 has no module
 * loading, forced unloads or proprietary code, so nothing ever taints it.
 */
int proc_sys_kernel_tainted_read(char *buf, size_t count)
{
	int len = snprintf(buf, count, "0\n");

	if (len < 0)
		return -EIO;
	return len >= (int)count ? (int)count - 1 : len;
}

int proc_sys_kernel_hostname_read(char *buf, size_t count)
{
	return uts_proc_read(UTS_NODENAME, buf, count);
}

int proc_sys_kernel_hostname_write(const char *buf, size_t count)
{
	return uts_proc_write(UTS_NODENAME, buf, count);
}

int proc_sys_kernel_domainname_read(char *buf, size_t count)
{
	return uts_proc_read(UTS_DOMAINNAME, buf, count);
}

int proc_sys_kernel_domainname_write(const char *buf, size_t count)
{
	return uts_proc_write(UTS_DOMAINNAME, buf, count);
}

int proc_sys_kernel_cap_last_cap_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, CAP_LAST_CAP);
}

/*
 * /proc/sys/kernel/overflowuid and overflowgid: the id that programs get for
 * one that their user namespace has not.
 */
int proc_sys_kernel_overflow_id_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, OVERFLOW_ID);
}

int proc_sys_kernel_ngroups_max_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, IR0_NGROUPS_MAX);
}

/* A task needs a kernel stack, and there are these many. */
int proc_sys_kernel_threads_max_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, IR0_KSTACK_MAX_SLOTS);
}

int proc_sys_fs_nr_open_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, sysctl_nr_open);
}

int proc_sys_fs_nr_open_write(const char *buf, size_t count)
{
	unsigned long v;
	int err = proc_sys_parse_ulong(buf, count, &v);

	if (err)
		return err;
	if (v < NR_OPEN_MIN || v > NR_OPEN_MAX)
		return -EINVAL;
	WRITE_ONCE(sysctl_nr_open, (unsigned int)v);
	return (int)count;
}

int proc_sys_fs_protected_hardlinks_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count,
				    (unsigned long)sysctl_protected_hardlinks);
}

int proc_sys_fs_protected_hardlinks_write(const char *buf, size_t count)
{
	unsigned long v;
	int err = proc_sys_parse_ulong(buf, count, &v);

	if (err)
		return err;
	if (v > 1)
		return -EINVAL;
	WRITE_ONCE(sysctl_protected_hardlinks, (int)v);
	return (int)count;
}

int proc_sys_fs_file_max_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, sysctl_max_files);
}

int proc_sys_fs_file_max_write(const char *buf, size_t count)
{
	unsigned long v;
	int err = proc_sys_parse_ulong(buf, count, &v);

	if (err)
		return err;
	if (v > INT64_MAX)
		return -EINVAL;
	WRITE_ONCE(sysctl_max_files, v);
	return (int)count;
}

/* The open files, those free (none since Linux 2.6), and the most. */
int proc_sys_fs_file_nr_read(char *buf, size_t count)
{
	size_t off = 0;

	(void)proc_append(buf, count, &off, "%lu\t0\t%lu\n",
			  (unsigned long)get_nr_files(), sysctl_max_files);
	return (int)off;
}

/* RFC 4122 version 4, as text. */
static int proc_print_uuid(char *buf, size_t count, const uint8_t id[16])
{
	size_t off = 0;
	int i;

	for (i = 0; i < 16; i++)
		(void)proc_append(buf, count, &off, "%s%02x",
				  i == 4 || i == 6 || i == 8 || i == 10 ? "-" : "",
				  id[i]);
	(void)proc_append(buf, count, &off, "\n");
	return (int)off;
}

static void proc_new_uuid(uint8_t id[16])
{
	get_random_bytes(id, 16);
	id[6] = (uint8_t)((id[6] & 0x0f) | 0x40);
	id[8] = (uint8_t)((id[8] & 0x3f) | 0x80);
}

int proc_sys_kernel_random_uuid_read(char *buf, size_t count)
{
	uint8_t id[16];

	proc_new_uuid(id);
	return proc_print_uuid(buf, count, id);
}

/* One for this boot, made when it is first asked for. */
int proc_sys_kernel_random_boot_id_read(char *buf, size_t count)
{
	static struct mutex lock = MUTEX_INIT;
	static uint8_t boot_id[16];

	mutex_lock(&lock);
	if (boot_id[8] == 0)
		proc_new_uuid(boot_id);
	mutex_unlock(&lock);
	return proc_print_uuid(buf, count, boot_id);
}

/*
 * One decimal value written to a /proc/sys file, as Linux
 * proc_doulongvec_minmax(), trailing blanks allowed. Its test_perm() asks
 * for euid 0, not for a capability.
 */
int proc_sys_parse_ulong(const char *buf, size_t count, unsigned long *out)
{
	char text[24];
	char *end;

	if (ir0_current_cred()->euid != ROOT_UID)
		return -EACCES;
	if (!buf || count == 0 || count >= sizeof(text))
		return -EINVAL;
	memcpy(text, buf, count);
	text[count] = '\0';
	*out = strtoul(text, &end, 10);
	if (end == text)
		return -EINVAL;
	while (*end == '\n' || *end == ' ' || *end == '\t')
		end++;
	return *end == '\0' ? 0 : -EINVAL;
}

/*
 * /proc/sys/kernel/pid_max: one more than the largest pid the allocator
 * hands out. Linux pid_table: proc_dointvec_minmax() between
 * RESERVED_PIDS + 1 and PID_MAX_LIMIT.
 */
int proc_sys_kernel_pid_max_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, (unsigned long)pid_max);
}

int proc_sys_kernel_pid_max_write(const char *buf, size_t count)
{
	unsigned long v;
	int err = proc_sys_parse_ulong(buf, count, &v);

	if (err)
		return err;
	if (v < RESERVED_PIDS + 1 || v > PID_MAX_LIMIT)
		return -EINVAL;
	pid_max = (int)v;
	return (int)count;
}

/* One int with an optional sign (Linux proc_dointvec()). */
static int proc_sys_parse_int(const char *buf, size_t count, int *out)
{
	unsigned long v;
	size_t i = 0;
	int negative;
	int err;

	while (i < count && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\n'))
		i++;
	negative = i < count && buf[i] == '-';
	i += (size_t)negative;
	if (i < count && (buf[i] < '0' || buf[i] > '9'))
		return -EINVAL;
	err = proc_sys_parse_ulong(buf + i, count - i, &v);
	if (err)
		return err;
	if (v > 0x7fffffffUL + (unsigned long)negative)
		return -EINVAL;
	*out = (int)(negative ? -(long)v : (long)v);
	return 0;
}

/* /proc/sys/kernel/sched_*: what the scheduler gives real-time tasks. */
static int proc_sys_kernel_sched_read(enum sched_sysctl which, char *buf,
				      size_t count)
{
	int len = snprintf(buf, count, "%d\n", sched_sysctl_get(which));

	return len >= (int)count ? (int)count - 1 : len;
}

static int proc_sys_kernel_sched_write(enum sched_sysctl which, const char *buf,
				       size_t count)
{
	int v;
	int err = proc_sys_parse_int(buf, count, &v);

	if (!err)
		err = sched_sysctl_set(which, v);
	return err ? err : (int)count;
}

int proc_sys_kernel_sched_rt_period_us_read(char *buf, size_t count)
{
	return proc_sys_kernel_sched_read(SCHED_RT_PERIOD_US, buf, count);
}

int proc_sys_kernel_sched_rt_period_us_write(const char *buf, size_t count)
{
	return proc_sys_kernel_sched_write(SCHED_RT_PERIOD_US, buf, count);
}

int proc_sys_kernel_sched_rt_runtime_us_read(char *buf, size_t count)
{
	return proc_sys_kernel_sched_read(SCHED_RT_RUNTIME_US, buf, count);
}

int proc_sys_kernel_sched_rt_runtime_us_write(const char *buf, size_t count)
{
	return proc_sys_kernel_sched_write(SCHED_RT_RUNTIME_US, buf, count);
}

int proc_sys_kernel_sched_rr_timeslice_ms_read(char *buf, size_t count)
{
	return proc_sys_kernel_sched_read(SCHED_RR_TIMESLICE_MS, buf, count);
}

int proc_sys_kernel_sched_rr_timeslice_ms_write(const char *buf, size_t count)
{
	return proc_sys_kernel_sched_write(SCHED_RR_TIMESLICE_MS, buf, count);
}

/*
 * /proc/sys/vm/drop_caches (Linux drop_caches_sysctl_handler()): 1 gives
 * back the clean cache of the disks, 2 what the kernel keeps for reuse, 3
 * both; 4 only silences Linux's log line. A read gives the last value.
 */
static unsigned long drop_caches_last;

int proc_sys_vm_drop_caches_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, drop_caches_last);
}

int proc_sys_vm_drop_caches_write(const char *buf, size_t count)
{
	unsigned long v;
	int err = proc_sys_parse_ulong(buf, count, &v);

	if (err)
		return err;
	if (v < 1 || v > 4)
		return -EINVAL;
	drop_caches_last = v;
	(void)mm_drop_caches((unsigned int)v & (RECLAIM_DROP_PAGECACHE | RECLAIM_DROP_SLAB));
	return (int)count;
}

/* /proc/sys/fs/pipe-max-size: the largest F_SETPIPE_SZ without privilege. */
int proc_sys_fs_pipe_max_size_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, pipe_max_size);
}

/* Linux proc_dopipe_max_size(): kept as a power-of-two page count. */
int proc_sys_fs_pipe_max_size_write(const char *buf, size_t count)
{
	unsigned long v;
	unsigned long size = 4096;
	int err = proc_sys_parse_ulong(buf, count, &v);

	if (err)
		return err;
	if (v > (1UL << 31))
		return -EINVAL;
	while (size < v)
		size <<= 1;
	pipe_max_size = (unsigned int)size;
	return (int)count;
}

/* /proc/sys/fs/pipe-user-pages-{soft,hard}: per-user pipe pages, 0 none. */
int proc_sys_fs_pipe_user_pages_soft_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, pipe_user_pages_soft);
}

int proc_sys_fs_pipe_user_pages_soft_write(const char *buf, size_t count)
{
	int err = proc_sys_parse_ulong(buf, count, &pipe_user_pages_soft);

	return err ? err : (int)count;
}

int proc_sys_fs_pipe_user_pages_hard_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, pipe_user_pages_hard);
}

int proc_sys_fs_pipe_user_pages_hard_write(const char *buf, size_t count)
{
	int err = proc_sys_parse_ulong(buf, count, &pipe_user_pages_hard);

	return err ? err : (int)count;
}

/*
 * /proc/sys/fs/mqueue: the POSIX message queue limits of the caller's IPC
 * namespace (Linux ipc/mq_sysctl.c), each within its Linux range.
 */
static int proc_sys_fs_mqueue_write(enum mq_sysctl which, const char *buf,
				    size_t count)
{
	unsigned long v;
	int err = proc_sys_parse_ulong(buf, count, &v);

	if (!err)
		err = mq_sysctl_set(which, v);
	return err ? err : (int)count;
}

int proc_sys_fs_mqueue_queues_max_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, mq_sysctl_get(MQ_QUEUES_MAX));
}

int proc_sys_fs_mqueue_queues_max_write(const char *buf, size_t count)
{
	return proc_sys_fs_mqueue_write(MQ_QUEUES_MAX, buf, count);
}

int proc_sys_fs_mqueue_msg_max_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, mq_sysctl_get(MQ_MSG_MAX));
}

int proc_sys_fs_mqueue_msg_max_write(const char *buf, size_t count)
{
	return proc_sys_fs_mqueue_write(MQ_MSG_MAX, buf, count);
}

int proc_sys_fs_mqueue_msgsize_max_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, mq_sysctl_get(MQ_MSGSIZE_MAX));
}

int proc_sys_fs_mqueue_msgsize_max_write(const char *buf, size_t count)
{
	return proc_sys_fs_mqueue_write(MQ_MSGSIZE_MAX, buf, count);
}

int proc_sys_fs_mqueue_msg_default_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, mq_sysctl_get(MQ_MSG_DEFAULT));
}

int proc_sys_fs_mqueue_msg_default_write(const char *buf, size_t count)
{
	return proc_sys_fs_mqueue_write(MQ_MSG_DEFAULT, buf, count);
}

int proc_sys_fs_mqueue_msgsize_default_read(char *buf, size_t count)
{
	return proc_sys_print_ulong(buf, count, mq_sysctl_get(MQ_MSGSIZE_DEFAULT));
}

int proc_sys_fs_mqueue_msgsize_default_write(const char *buf, size_t count)
{
	return proc_sys_fs_mqueue_write(MQ_MSGSIZE_DEFAULT, buf, count);
}

/*
 * /proc/vmstat: the Linux counters IR0 keeps. Free pages are the PMM's,
 * pswpin/pswpout the pages moved through swap since boot.
 */
int proc_vmstat_read(char *buf, size_t count)
{
	size_t total_frames = 0;
	size_t used_frames = 0;
	size_t free_frames = 0;
	struct ir0_swap_stats swap;
	int len;

	ir0_mm_pmm_stats(&total_frames, &used_frames, &free_frames);
	ir0_swap_get_stats(&swap);
	len = snprintf(buf, count,
		       "nr_free_pages %llu\n"
		       "pswpin %llu\n"
		       "pswpout %llu\n",
		       (unsigned long long)free_frames,
		       (unsigned long long)swap.pswpin,
		       (unsigned long long)swap.pswpout);
	if (len < 0)
		return -EIO;
	return len >= (int)count ? (int)count - 1 : len;
}

/*
 * /proc/consoles (Linux fs/proc/consoles.c): each console's terminal padded
 * to 20 columns, its read, write and unblank ops, its flags (E enabled, C
 * /dev/console's, then B p b a, which no IR0 console has) and its
 * terminal's number.
 */
int proc_consoles_read(char *buf, size_t count)
{
	struct console *con;
	size_t off = 0;

	for_each_console(con)
	{
		uint32_t devt = 0;
		const char *tty = con->device ? con->device(&devt) : NULL;

		if (proc_append(buf, count, &off, "%-20s -W- (E%c    )", tty ? tty : con->name,
				(con->flags & CON_CONSDEV) ? 'C' : ' ') != 0)
			return (int)off;
		if (tty && proc_append(buf, count, &off, " %4u:%u", IR0_MAJOR(devt),
				       IR0_MINOR(devt)) != 0)
			return (int)off;
		if (proc_append(buf, count, &off, "\n") != 0)
			return (int)off;
	}
	return (int)off;
}

int proc_swaps_read(char *buf, size_t count)
{
    return ir0_swap_format_proc(buf, count);
}

/*
 * Generate /proc/ioports content from resource registry only.
 * Ranges and names come from drivers that registered their ports (silicon/hardware).
 */
struct ioport_ctx {
    char *buf;
    size_t count;
    size_t off;
};

/* Raw: start\tend\tname per line */
static int ioport_cb(uint16_t start, uint16_t end, const char *name, void *ctx)
{
    struct ioport_ctx *c = (struct ioport_ctx *)ctx;

    return proc_append(c->buf, c->count, &c->off, "%u\t%u\t%s\n",
                       (unsigned)start, (unsigned)end, name) != 0;
}

int proc_ioports_read(char *buf, size_t count)
{
    if (!buf || count == 0)
        return -1;
    memset(buf, 0, count);
    struct ioport_ctx ctx = { .buf = buf, .count = count, .off = 0 };
    resource_foreach_ioport(ioport_cb, &ctx);
    if (ctx.off < count)
        buf[ctx.off] = '\0';
    return (int)ctx.off;
}

/* /proc/modules: raw data only. Same as drivers: name\tversion\tlang\tstate\tdescription */
int proc_modules_read(char *buf, size_t count)
{
    return ir0_driver_list_to_buffer(buf, count);
}

/*
 * /proc/timer_list: raw data only. One line:
 * clocksource\ttick_hz\ttick_count\tuptime_sec\tuptime_ms
 */
int proc_timer_list_read(char *buf, size_t count)
{
    clock_stats_t stats;
    char tick_count_str[24];
    char uptime_sec_str[24];
    uint64_t uptime_ms;

    if (!buf || count == 0)
        return -1;
    memset(buf, 0, count);
    clock_get_stats(&stats);
    uptime_ms = stats.uptime_ns / 1000000ULL;
    proc_u64_to_dec(stats.tick_count, tick_count_str, sizeof(tick_count_str));
    proc_u64_to_dec(uptime_ms / 1000, uptime_sec_str, sizeof(uptime_sec_str));
    int n = snprintf(buf, count, "%s\t%u\t%s\t%s\t%u\n",
                     stats.clocksource, stats.tick_hz,
                     tick_count_str,
                     uptime_sec_str,
                     (unsigned)(uptime_ms % 1000));
    if (n < 0) return -1;
    if (n >= (int)count) { buf[count - 1] = '\0'; return (int)(count - 1); }
    return n;
}
