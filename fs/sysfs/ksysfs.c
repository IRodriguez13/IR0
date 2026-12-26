/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: ksysfs.c
 * Description: The kernel's own /sys entries (Linux kernel/ksysfs.c):
 * /sys/kernel, /sys/console and the boot snapshot in /sys/firmware/ir0.
 */

#include <ir0/errno.h>
#include <ir0/kobject.h>
#include <ir0/power_manag.h>
#include <ir0/sysfs.h>
#include <string.h>

#include "../sysfs_internal.h"

/* An attribute served by a reader and, when writable, a writer. */
struct reg_attribute
{
	struct attribute attr;
	int (*read)(char *buf, size_t count);
	int (*write)(const char *buf, size_t count);
};

#define REG_ATTR(_var, _name, _read, _write, _mode, _store)                          \
	static const struct reg_attribute _var = {                                   \
		.attr = { .name = _name, .mode = _mode, .show = reg_show,            \
			  .store = _store },                                         \
		.read = _read,                                                       \
		.write = _write,                                                     \
	}
#define RO_ATTR(_var, _name, _read) REG_ATTR(_var, _name, _read, NULL, 0444, NULL)
#define RW_ATTR(_var, _name, _read, _write) REG_ATTR(_var, _name, _read, _write, 0644, reg_store)

/* The reboot, poweroff and halt controls. */
struct power_attribute
{
	struct attribute attr;
	enum ir0_system_action action;
};

#define POWER_ATTR(_var, _name, _action)                                              \
	static const struct power_attribute _var = {                                  \
		.attr = { .name = _name, .mode = 0644, .show = power_show,            \
			  .store = power_store },                                     \
		.action = _action,                                                    \
	}

static ssize_t reg_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	const struct reg_attribute *ra = (const struct reg_attribute *)attr;

	(void)kobj;
	return ra->read(buf, SYSFS_ATTR_SIZE);
}

static ssize_t reg_store(struct kobject *kobj, const struct attribute *attr, const char *buf,
			 size_t count)
{
	const struct reg_attribute *ra = (const struct reg_attribute *)attr;

	(void)kobj;
	return ra->write(buf, count);
}

static ssize_t power_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	(void)kobj;
	return snprintf(buf, SYSFS_ATTR_SIZE, "write '%s' to request a coordinated %s\n",
			attr->name, attr->name);
}

/* The control's own name, then only whitespace. */
static ssize_t power_store(struct kobject *kobj, const struct attribute *attr, const char *buf,
			   size_t count)
{
	const struct power_attribute *pa = (const struct power_attribute *)attr;
	size_t len = strlen(attr->name);
	size_t i;

	(void)kobj;
	if (count < len || memcmp(buf, attr->name, len) != 0)
		return -EINVAL;
	for (i = len; i < count; i++)
	{
		if (buf[i] != '\n' && buf[i] != '\r' && buf[i] != ' ' && buf[i] != '\t')
			return -EINVAL;
	}
	kernel_system_shutdown(pa->action);
	return (ssize_t)count;
}

RW_ATTR(kernel_hostname, "hostname", sys_kernel_hostname_read_reg, sys_kernel_hostname_write_reg);
RO_ATTR(kernel_version, "version", sys_kernel_version_read_reg);
RO_ATTR(kernel_osrelease, "osrelease", sys_kernel_osrelease_read_reg);
RO_ATTR(kernel_build, "build", sys_kernel_build_read_reg);
RO_ATTR(kernel_features, "features", sys_kernel_features_read_reg);
RO_ATTR(kernel_mm, "mm", sys_kernel_mm_read_reg);
RW_ATTR(kernel_max_processes, "max_processes", sys_kernel_max_processes_read_reg, sys_kernel_max_processes_write_reg);
RW_ATTR(kernel_panic, "panic", sys_kernel_panic_read_reg, sys_kernel_panic_write_reg);
POWER_ATTR(kernel_reboot, "reboot", IR0_SYSTEM_REBOOT);
POWER_ATTR(kernel_poweroff, "poweroff", IR0_SYSTEM_POWEROFF);
POWER_ATTR(kernel_halt, "halt", IR0_SYSTEM_HALT);

static const struct attribute *const kernel_attrs[] = {
	&kernel_hostname.attr, &kernel_version.attr, &kernel_osrelease.attr,
	&kernel_build.attr, &kernel_features.attr, &kernel_mm.attr,
	&kernel_max_processes.attr, &kernel_panic.attr, &kernel_reboot.attr,
	&kernel_poweroff.attr, &kernel_halt.attr, NULL,
};

RO_ATTR(console_mode, "mode", sys_console_mode_read_reg);

RO_ATTR(fw_protocol, "protocol", sys_firmware_ir0_protocol_read_reg);
RO_ATTR(fw_bootloader, "bootloader", sys_firmware_ir0_bootloader_read_reg);
RO_ATTR(fw_cmdline, "cmdline", sys_firmware_ir0_cmdline_read_reg);
RO_ATTR(fw_memory_map, "memory_map", sys_firmware_ir0_memory_map_read_reg);
RO_ATTR(fw_framebuffer, "framebuffer", sys_firmware_ir0_framebuffer_read_reg);
RO_ATTR(fw_acpi_rsdp, "acpi_rsdp", sys_firmware_ir0_acpi_rsdp_read_reg);
RO_ATTR(fw_dtb, "dtb", sys_firmware_ir0_dtb_read_reg);
RO_ATTR(fw_boot_detail, "boot_detail", sys_firmware_ir0_boot_detail_read_reg);

static const struct attribute *const firmware_attrs[] = {
	&fw_protocol.attr, &fw_bootloader.attr, &fw_cmdline.attr, &fw_memory_map.attr,
	&fw_framebuffer.attr, &fw_acpi_rsdp.attr, &fw_dtb.attr, &fw_boot_detail.attr, NULL,
};

static const struct attribute_group firmware_group = { .name = "ir0", .attrs = firmware_attrs };

static const struct attribute_group kernel_group = { .attrs = kernel_attrs };

int ksysfs_init(void)
{
	/* /sys/console is IR0's own directory. */
	static struct kobject console_kobj;
	int ret;

	ret = sysfs_create_group(kernel_kobj, &kernel_group);
	if (!ret)
		ret = sysfs_create_group(firmware_kobj, &firmware_group);
	if (!ret)
		ret = kobject_add(&console_kobj, NULL, "console");
	if (!ret)
		ret = sysfs_create_file(&console_kobj, &console_mode.attr);
	/* Where cgroup2 is mounted (Linux sysfs_create_mount_point()). */
	if (!ret && !kobject_create_and_add("cgroup", fs_kobj))
		ret = -ENOMEM;
	return ret;
}
