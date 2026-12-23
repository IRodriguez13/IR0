/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fdt.c
 * Description: The device tree the firmware handed over, in /sys as Linux
 * has it (drivers/of/fdt.c and kobj.c): the blob itself in
 * /sys/firmware/fdt, and each node a directory of
 * /sys/firmware/devicetree/base whose files are its properties, byte for
 * byte; /proc/device-tree leads there. Nothing here knows an ISA: any
 * platform that boots from a device tree records it in the boot snapshot.
 */

#include <ir0/boot_memory.h>
#include <ir0/errno.h>
#include <ir0/io.h>
#include <ir0/kmem.h>
#include <ir0/kobject.h>
#include <ir0/ktm/klog.h>
#include <ir0/of.h>
#include <ir0/procfs.h>
#include <stdbool.h>
#include <string.h>

#define FDT_MAGIC		0xd00dfeedu
#define FDT_BEGIN_NODE		1u
#define FDT_END_NODE		2u
#define FDT_PROP		3u
#define FDT_NOP			4u
#define FDT_END			9u
#define FDT_HEADER_SIZE		40u
#define FDT_MAX_DEPTH		32
#define FDT_MAX_SIZE		(4u << 20)

/* A property: its file; its name and bytes follow it. */
struct of_property
{
	struct bin_attribute attr;
};

static uint8_t *fdt_blob;
static uint32_t fdt_size;

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static ssize_t of_bin_read(struct kobject *kobj, const struct bin_attribute *attr, char *buf,
			   off_t offset, size_t count)
{
	const uint8_t *data = attr->private;

	(void)kobj;
	if ((size_t)offset >= attr->size)
		return 0;
	if (count > attr->size - (size_t)offset)
		count = attr->size - (size_t)offset;
	memcpy(buf, data + offset, count);
	return (ssize_t)count;
}

static struct bin_attribute fdt_attr = { .name = "fdt", .mode = 0400, .read = of_bin_read };

/*
 * A file @name in @node with a copy of @len bytes at @value. Properties
 * named security-* are root's only, as Linux keeps them.
 */
static int of_add_property(struct kobject *node, const char *name, const uint8_t *value,
			   uint32_t len)
{
	size_t name_len = strlen(name) + 1;
	struct of_property *p = kmalloc(sizeof(*p) + name_len + len);
	char *copy;

	if (!p)
		return -ENOMEM;
	copy = (char *)(p + 1);
	memcpy(copy, name, name_len);
	if (len)
		memcpy(copy + name_len, value, len);
	memset(&p->attr, 0, sizeof(p->attr));
	p->attr.name = copy;
	p->attr.mode = strncmp(name, "security-", 9) == 0 ? 0400 : 0444;
	p->attr.size = len;
	p->attr.read = of_bin_read;
	p->attr.private = copy + name_len;
	return sysfs_create_bin_file(node, &p->attr);
}

/*
 * The "name" property of a node that has none: its name without the unit
 * address, as Linux recreates it for version 16 and later blobs.
 */
static int of_add_name(struct kobject *node, const char *nodename)
{
	const char *at = strchr(nodename, '@');
	size_t len = at ? (size_t)(at - nodename) : strlen(nodename);
	char value[64];

	if (len >= sizeof(value))
		len = sizeof(value) - 1;
	memcpy(value, nodename, len);
	value[len] = '\0';
	return of_add_property(node, "name", (const uint8_t *)value, (uint32_t)len + 1);
}

/* Walk the structure block, one directory per node. */
static int of_unflatten(struct kobject *base)
{
	uint32_t off_struct = be32(fdt_blob + 8);
	uint32_t off_strings = be32(fdt_blob + 12);
	uint32_t size_strings = be32(fdt_blob + 32);
	uint32_t size_struct = be32(fdt_blob + 36);
	const uint8_t *p = fdt_blob + off_struct;
	const uint8_t *end = p + size_struct;
	const char *strings = (const char *)fdt_blob + off_strings;
	struct kobject *stack[FDT_MAX_DEPTH];
	const char *names[FDT_MAX_DEPTH];
	bool has_name[FDT_MAX_DEPTH];
	int depth = -1;
	int ret = 0;

	if (off_struct + size_struct > fdt_size || off_strings + size_strings > fdt_size)
		return -EINVAL;
	while (!ret && p + 4 <= end)
	{
		uint32_t token = be32(p);

		p += 4;
		if (token == FDT_BEGIN_NODE)
		{
			const char *name = (const char *)p;
			size_t len = 0;

			while (p + len < end && name[len])
				len++;

			if (++depth >= FDT_MAX_DEPTH || p + len >= end)
				return -EINVAL;
			/* The root node, unnamed in the blob, is "base". */
			stack[depth] = depth == 0 ? base : kobject_create_and_add(name, stack[depth - 1]);
			if (!stack[depth])
				return -ENOMEM;
			names[depth] = name;
			has_name[depth] = false;
			p += (len + 4) & ~3u;
		}
		else if (token == FDT_END_NODE)
		{
			if (depth < 0)
				return -EINVAL;
			if (!has_name[depth])
				ret = of_add_name(stack[depth], names[depth]);
			depth--;
		}
		else if (token == FDT_PROP)
		{
			uint32_t len;
			uint32_t nameoff;

			if (depth < 0 || p + 8 > end)
				return -EINVAL;
			len = be32(p);
			nameoff = be32(p + 4);
			p += 8;
			if (nameoff >= size_strings || p + len > end)
				return -EINVAL;
			if (strcmp(strings + nameoff, "name") == 0)
				has_name[depth] = true;
			ret = of_add_property(stack[depth], strings + nameoff, p, len);
			p += (len + 3) & ~3u;
		}
		else if (token == FDT_END)
			break;
		else if (token != FDT_NOP)
			return -EINVAL;
	}
	return ret;
}

int of_init(void)
{
	const struct ir0_boot_snapshot *snap = boot_memory_snapshot();
	struct kobject *dt;
	struct kobject *base;
	const uint8_t *src;
	int ret;

	if (!snap || !snap->dtb.base || snap->dtb.size < FDT_HEADER_SIZE)
		return 0;
	/*
	 * The firmware may leave the blob past the RAM the kernel maps (QEMU
	 * virt puts it after the end of RAM): map it, as Linux's fixmap does.
	 */
	src = ioremap((uintptr_t)snap->dtb.base,
		      snap->dtb.size < FDT_MAX_SIZE ? (size_t)snap->dtb.size : FDT_MAX_SIZE);
	if (!src)
		return -ENOMEM;
	if (be32(src) != FDT_MAGIC)
		return -EINVAL;
	fdt_size = be32(src + 4);
	if (fdt_size < FDT_HEADER_SIZE || fdt_size > snap->dtb.size || fdt_size > FDT_MAX_SIZE)
		return -EINVAL;
	/* A copy: the boot blob's memory need not stay reserved for ever. */
	fdt_blob = kmalloc(fdt_size);
	if (!fdt_blob)
		return -ENOMEM;
	memcpy(fdt_blob, src, fdt_size);
	fdt_attr.size = fdt_size;
	fdt_attr.private = fdt_blob;
	ret = sysfs_create_bin_file(firmware_kobj, &fdt_attr);
	dt = ret ? NULL : kobject_create_and_add("devicetree", firmware_kobj);
	base = dt ? kobject_create_and_add("base", dt) : NULL;
	if (!base)
		return ret ? ret : -ENOMEM;
	ret = of_unflatten(base);
	if (ret)
		return ret;
	klog_info_fmt("OF", "device tree: %u bytes in /sys/firmware/devicetree", fdt_size);
	return proc_symlink("device-tree", "/sys/firmware/devicetree/base");
}
