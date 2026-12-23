/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sysfs.c
 * Description: IR0 kernel source/header file
 */

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - SYSFS (System Filesystem)
 * Copyright (C) 2025  Iván Rodriguez
 *
 * Simple /sys filesystem similar to Linux sysfs
 * Exposes kernel configuration and device information
 * 
 * Linux sysfs design principles we follow:
 * - Hierarchical device/driver representation
 * - Kernel parameters as writable files
 * - Standard file operations (read/write) for configuration
 * - Clean separation: /proc = stats, /sys = configuration
 * 
 * Implementation Notes:
 * - Uses FD range 3000-3999 for /sys file descriptors
 * - Reuses procfs offset tracking mechanism
 * - Files are dynamically generated on access
 * - Supports both read and write operations
 */

#include "procfs.h"
#include "sysfs_internal.h"
#include <ir0/process.h>
#include <ir0/process_limits.h>
#include <ir0/stat.h>
#include <ir0/kmem.h>
#include <ir0/version.h>
#include <ir0/console_backend.h>
#include <string.h>
#include <ir0/errno.h>
#include <config.h>
#include <ir0/fb.h>
#include <ir0/oops.h>
#include <ir0/cpu_info.h>
#include <ir0/cpu.h>
#include <ir0/mm_port.h>
#include <ir0/ktm/stack_watch.h>
#include <ir0/spinlock.h>

#define SYS_BUFFER_SIZE 4096
#define SYS_FD_BASE 3000  /* sysfs uses FD range 3000-3999 */
#define SYS_DEFAULT_FILE_SIZE 256

static char sys_kernel_hostname[64] = "unix";
static ir0_spinlock_t hostname_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

/**
 * Offset tracking for /sys files
 * 
 * Reuses procfs offset tracking mechanism.
 * sysfs uses FD range 3000-3999, procfs uses 1000-1999,
 * but both can use the same tracking mechanism.
 */

/**
 * sys_kernel_version_read - Read kernel version from /sys/kernel/version
 * @buf: Buffer to write version string
 * @count: Size of buffer
 * 
 * Returns: Number of bytes written on success, negative error on failure
 */
int sys_kernel_version_read_reg(char *buf, size_t count)
{
    if (!buf || count == 0)
        return -EINVAL;
    
    memset(buf, 0, count);
    
    int len = snprintf(buf, count, "%s\n", IR0_VERSION_STRING ? IR0_VERSION_STRING : "unknown");
    
    if (len < 0)
        return -1;
    if (len >= (int)count)
    {
        buf[count - 1] = '\0';
        return (int)(count - 1);
    }
    
    return len;
}

/* /sys/kernel/osrelease — Linux-shaped single-field release string. */
int sys_kernel_osrelease_read_reg(char *buf, size_t count)
{
    int len;

    if (!buf || count == 0)
        return -EINVAL;
    len = snprintf(buf, count, "%s\n", IR0_UTS_RELEASE);
    if (len < 0)
        return -1;
    return len >= (int)count ? (int)count - 1 : len;
}

/**
 * sys_kernel_hostname_read_reg - Hostname read for sysfs and pseudo_fs hooks.
 */
int sys_kernel_hostname_read_reg(char *buf, size_t count)
{
    if (!buf || count == 0)
        return -EINVAL;
    
    char name[sizeof(sys_kernel_hostname)];
    unsigned long flags = ir0_spin_lock_irqsave(&hostname_lock);

    memcpy(name, sys_kernel_hostname, sizeof(name));
    ir0_spin_unlock_irqrestore(&hostname_lock, flags);
    memset(buf, 0, count);

    int len = snprintf(buf, count, "%s\n", name);
    
    if (len < 0)
        return -1;
    if (len >= (int)count)
    {
        buf[count - 1] = '\0';
        return (int)(count - 1);
    }
    
    return len;
}

/**
 * sys_kernel_hostname_write_reg - Hostname write for sysfs and pseudo_fs hooks.
 */
int sys_kernel_hostname_write_reg(const char *buf, size_t count)
{
    if (!buf || count == 0)
        return 0;

    char name[sizeof(sys_kernel_hostname)] = "";
    size_t copy_len = (count < sizeof(name) - 1) ? count : (sizeof(name) - 1);
    unsigned long flags;

    memcpy(name, buf, copy_len);
    while (copy_len > 0 &&
           (name[copy_len - 1] == '\n' || name[copy_len - 1] == '\r' ||
            name[copy_len - 1] == ' ' || name[copy_len - 1] == '\t'))
        name[--copy_len] = '\0';
    if (copy_len == 0)
        return -EINVAL;

    flags = ir0_spin_lock_irqsave(&hostname_lock);
    memcpy(sys_kernel_hostname, name, sizeof(name));
    ir0_spin_unlock_irqrestore(&hostname_lock, flags);
    return (int)count;
}

/**
 * sys_kernel_panic_read_reg - help text for /sys/kernel/panic.
 *
 * cat shows how to use it; the actual crash happens on write. Modeled on
 * Linux /proc/sysrq-trigger (echo c) but exposed under /sys as requested.
 */
int sys_kernel_panic_read_reg(char *buf, size_t count)
{
    int len;

    if (!buf || count == 0)
        return -EINVAL;
    len = snprintf(buf, count,
                   "write any byte to force a kernel panic (test/debug)\n");
    if (len < 0)
        return -1;
    if (len >= (int)count)
    {
        buf[count - 1] = '\0';
        return (int)(count - 1);
    }
    return len;
}

/**
 * sys_kernel_panic_write_reg - force a kernel panic on demand.
 *
 * Any non-empty write triggers panicex() at TESTING level; "nested" also
 * faults inside the panic path. This is the only
 * on-demand panic path (no NMI handler, no boot self-test), so it also lets
 * smokes exercise the panic banner / FB screen path. Never returns.
 */
int sys_kernel_panic_write_reg(const char *buf, size_t count)
{
    if (!buf || count == 0)
        return -EINVAL;

    /* "nested": also fault inside the panic path (nested-fault selftest). */
    if (count >= 6 && memcmp(buf, "nested", 6) == 0)
        panicex("forced nested-fault panic via /sys/kernel/panic",
                PANIC_TEST_NESTED_FAULT, __FILE__, __LINE__, __func__);
    panicex("forced panic via /sys/kernel/panic", TESTING,
            __FILE__, __LINE__, __func__);
    return (int)count; /* not reached */
}

/**
 * sys_max_processes - Maximum number of processes allowed
 * 
 * Default value is 1024. Can be modified via /sys/kernel/max_processes
 */
/**
 * sys_kernel_max_processes_read - Read maximum processes from /sys/kernel/max_processes
 * @buf: Buffer to write value
 * @count: Size of buffer
 * 
 * Returns: Number of bytes written on success, negative error on failure
 */
int sys_kernel_max_processes_read_reg(char *buf, size_t count)
{
    if (!buf || count == 0)
        return -EINVAL;
    
    memset(buf, 0, count);
    
    int len = snprintf(buf, count, "%u\n", (unsigned)process_limit_get());
    
    if (len < 0)
        return -1;
    if (len >= (int)count)
    {
        buf[count - 1] = '\0';
        return (int)(count - 1);
    }
    
    return len;
}

uint32_t sys_kernel_max_processes_limit(void)
{
    return process_limit_get();
}

/**
 * sys_kernel_max_processes_write - Write maximum processes to /sys/kernel/max_processes
 * @buf: Buffer containing new value
 * @count: Size of buffer
 * 
 * Validates and sets new maximum process limit.
 * 
 * Returns: Number of bytes written on success, negative error on failure
 */
int sys_kernel_max_processes_write_reg(const char *buf, size_t count)
{
    char value_buf[32];
    uint32_t new_value = 0;
    size_t copy_len;

    if (!buf || count == 0)
        return -EINVAL;
    
    /* Parse number from buffer */
    if (count >= sizeof(value_buf))
        return -EINVAL;
    copy_len = count;
    memcpy(value_buf, buf, copy_len);
    value_buf[copy_len] = '\0';
    
    /* Remove trailing whitespace */
    while (copy_len > 0 && (value_buf[copy_len - 1] == '\n' || value_buf[copy_len - 1] == '\r' || value_buf[copy_len - 1] == ' '))
    {
        copy_len--;
        value_buf[copy_len] = '\0';
    }
    
    if (copy_len == 0)
        return -EINVAL;
    for (size_t i = 0; i < copy_len; i++)
    {
        if (value_buf[i] >= '0' && value_buf[i] <= '9')
        {
            uint32_t digit = (uint32_t)(value_buf[i] - '0');

            if (new_value > (UINT32_MAX - digit) / 10U)
                return -EINVAL;
            new_value = new_value * 10U + digit;
        }
        else
        {
            return -EINVAL;  /* Invalid character */
        }
    }
    
    if (process_limit_set(new_value) != 0)
        return -EINVAL;
    return (int)count;
}

/**
 * sys_console_mode_read - Read console backend from /sys/console/mode
 * Returns "framebuffer WxH" or "vga" for verification
 */
int sys_console_mode_read_reg(char *buf, size_t count)
{
    if (!buf || count == 0)
        return -EINVAL;

    memset(buf, 0, count);

    int len;
    if (console_backend_uses_framebuffer())
    {
#if CONFIG_ENABLE_VBE
        struct fb_info *fb = registered_fb(0);
        if (fb)
            len = snprintf(buf, count, "framebuffer %ux%ux%u\n",
                           (unsigned)fb->var.xres, (unsigned)fb->var.yres,
                           (unsigned)fb->var.bits_per_pixel);
        else
            len = snprintf(buf, count, "framebuffer\n");
#else
        len = snprintf(buf, count, "framebuffer\n");
#endif
    }
    else
    {
        len = snprintf(buf, count, "vga\n");
    }
    if (len < 0)
        return -1;
    if (len >= (int)count)
    {
        buf[count - 1] = '\0';
        return (int)(count - 1);
    }
    return len;
}

int sys_devices_cpu_online_count(void)
{
	return (int)cpu_online_count();
}

int sys_kernel_build_read_reg(char *buf, size_t count)
{
	int len;

	if (!buf || count == 0)
		return -EINVAL;
	len = snprintf(buf, count, "%s %s %s@%s %s\n",
		       IR0_BUILD_DATE, IR0_BUILD_TIME, IR0_BUILD_USER,
		       IR0_BUILD_HOST, IR0_BUILD_CC);
	if (len < 0)
		return -1;
	if (len >= (int)count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	return len;
}

int sys_kernel_features_read_reg(char *buf, size_t count)
{
	int len;

	if (!buf || count == 0)
		return -EINVAL;
	/* Honest compile-time feature list — not aspirational. */
	len = snprintf(buf, count,
		       "procfs\nsysfs\nheartfs\n"
#if CONFIG_ENABLE_NETWORKING
		       "networking\n"
#endif
		       "minix\ntmpfs\n");
	if (len < 0)
		return -1;
	if (len >= (int)count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	return len;
}

/*
 * /sys/kernel/mm — subset of /proc/meminfo (same PMM + heap sources).
 */
int sys_kernel_mm_read_reg(char *buf, size_t count)
{
	size_t total_frames = 0;
	size_t used_frames = 0;
	size_t free_frames = 0;
	size_t heap_total = 0;
	size_t heap_used = 0;
	size_t heap_allocs = 0;
	uint64_t total_kb;
	uint64_t used_kb;
	uint64_t free_kb;
	int len;

	if (!buf || count == 0)
		return -EINVAL;

	ir0_mm_pmm_stats(&total_frames, &used_frames, &free_frames);
	total_kb = ((uint64_t)total_frames * (uint64_t)IR0_MM_PAGE_SIZE) / 1024ULL;
	used_kb = ((uint64_t)used_frames * (uint64_t)IR0_MM_PAGE_SIZE) / 1024ULL;
	free_kb = ((uint64_t)free_frames * (uint64_t)IR0_MM_PAGE_SIZE) / 1024ULL;
	ir0_mm_alloc_stats(&heap_total, &heap_used, &heap_allocs);

	len = snprintf(buf, count,
		       "MemTotal:       %llu kB\n"
		       "MemFree:        %llu kB\n"
		       "MemAvailable:   %llu kB\n"
		       "MemUsed:        %llu kB\n"
		       "PmmTotalFrames: %llu\n"
		       "PmmUsedFrames:  %llu\n"
		       "PmmFreeFrames:  %llu\n"
		       "Slab:           %llu kB\n"
		       "SlabTotal:      %llu kB\n"
		       "SlabAllocs:     %llu\n"
		       "PageSize:       %u kB\n"
		       "KStackMinFree:  %llu\n"
		       "IrqNestMax:     %u\n"
		       "KStackPeak:     %llu\n",
		       (unsigned long long)total_kb,
		       (unsigned long long)free_kb,
		       (unsigned long long)free_kb,
		       (unsigned long long)used_kb,
		       (unsigned long long)(uint64_t)total_frames,
		       (unsigned long long)(uint64_t)used_frames,
		       (unsigned long long)(uint64_t)free_frames,
		       (unsigned long long)((uint64_t)heap_used / 1024ULL),
		       (unsigned long long)((uint64_t)heap_total / 1024ULL),
		       (unsigned long long)(uint64_t)heap_allocs,
		       (unsigned)(IR0_MM_PAGE_SIZE / 1024U),
		       (unsigned long long)ktm_stack_min_headroom_get(),
		       ktm_irq_nest_max_get(),
		       (unsigned long long)ktm_stack_peak_used());
	if (len < 0)
		return -1;
	if (len >= (int)count)
	{
		buf[count - 1] = '\0';
		return (int)(count - 1);
	}
	return len;
}
