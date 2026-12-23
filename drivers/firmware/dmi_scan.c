/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dmi_scan.c
 * Description: The firmware's SMBIOS tables (Linux drivers/firmware/
 * dmi_scan.c, dmi-sysfs and dmi-id): the raw entry point and table in
 * /sys/firmware/dmi/tables, which dmidecode reads, and the identity
 * strings in /sys/class/dmi/id. The boot snapshot says where the entry
 * point is; a platform without one has no DMI, as on Linux.
 */

#include <ir0/boot_memory.h>
#include <ir0/device.h>
#include <ir0/dmi.h>
#include <ir0/errno.h>
#include <ir0/io.h>
#include <ir0/kmem.h>
#include <ir0/ktm/klog.h>
#include <stdbool.h>
#include <string.h>

#define SMBIOS3_ENTRY_MAX	0x20
#define SMBIOS2_ENTRY_MAX	0x1f
#define DMI_TABLE_MAX		(64u * 1024)
#define DMI_END_OF_TABLE	127

/* A field of the identity: the structure type, its offset and the name. */
struct dmi_field
{
	struct attribute attr;
	uint8_t type;
	uint8_t offset;
};

static uint8_t entry[SMBIOS3_ENTRY_MAX];
static size_t entry_len;
static uint8_t *table;
static size_t table_len;
static uint16_t smbios_version;		/* major << 8 | minor */

static bool checksum_ok(const uint8_t *p, size_t len)
{
	uint8_t sum = 0;
	size_t i;

	for (i = 0; i < len; i++)
		sum += p[i];
	return sum == 0;
}

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The entry point at @phys: its table's place and length, version. */
static int dmi_parse_entry(uint64_t phys, uint64_t *table_phys)
{
	const uint8_t *p = ioremap((uintptr_t)phys, SMBIOS3_ENTRY_MAX);

	if (!p)
		return -ENOMEM;
	if (memcmp(p, "_SM3_", 5) == 0 && p[6] <= SMBIOS3_ENTRY_MAX && checksum_ok(p, p[6]))
	{
		entry_len = p[6];
		smbios_version = (uint16_t)(p[7] << 8 | p[8]);
		table_len = get32(p + 0x0c);
		*table_phys = (uint64_t)get32(p + 0x10) | (uint64_t)get32(p + 0x14) << 32;
	}
	else if (memcmp(p, "_SM_", 4) == 0 && p[5] <= SMBIOS2_ENTRY_MAX && checksum_ok(p, p[5]) &&
		 memcmp(p + 0x10, "_DMI_", 5) == 0)
	{
		entry_len = p[5];
		smbios_version = (uint16_t)(p[6] << 8 | p[7]);
		table_len = (size_t)(p[0x16] | p[0x17] << 8);
		*table_phys = get32(p + 0x18);
	}
	else
		return -EINVAL;
	memcpy(entry, p, entry_len);
	return 0;
}

/* String @index (1-based) of the structure at @s; "" if it has none. */
static const char *dmi_string(const uint8_t *s, uint8_t index)
{
	const char *str = (const char *)s + s[1];
	const char *end = (const char *)table + table_len;

	if (index == 0)
		return "";
	while (--index > 0 && str < end)
	{
		while (str < end && *str)
			str++;
		str++;
	}
	return str < end ? str : "";
}

/* The first structure of @type, or NULL. */
static const uint8_t *dmi_find(uint8_t type)
{
	const uint8_t *s = table;
	const uint8_t *end = table + table_len;

	while (s + 4 <= end && s[1] >= 4)
	{
		const uint8_t *next = s + s[1];

		if (s[0] == type)
			return s;
		if (s[0] == DMI_END_OF_TABLE)
			break;
		/* The strings end with two NULs. */
		while (next + 1 < end && (next[0] || next[1]))
			next++;
		s = next + 2;
	}
	return NULL;
}

static ssize_t dmi_field_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	const struct dmi_field *f = (const struct dmi_field *)attr;
	const uint8_t *s = dmi_find(f->type);

	(void)kobj;
	if (!s || f->offset >= s[1])
		return snprintf(buf, SYSFS_ATTR_SIZE, "\n");
	return snprintf(buf, SYSFS_ATTR_SIZE, "%s\n", dmi_string(s, s[f->offset]));
}

/* bios_release "major.minor" and chassis_type: numbers, not strings. */
static ssize_t dmi_number_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	const struct dmi_field *f = (const struct dmi_field *)attr;
	const uint8_t *s = dmi_find(f->type);

	(void)kobj;
	if (!s || f->offset + 1u >= s[1])
		return snprintf(buf, SYSFS_ATTR_SIZE, "\n");
	if (f->type == 3)
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", s[f->offset] & 0x7fu);
	return snprintf(buf, SYSFS_ATTR_SIZE, "%u.%u\n", s[f->offset], s[f->offset + 1]);
}

/* As Linux: the first three fields little-endian from SMBIOS 2.6 on. */
static ssize_t dmi_uuid_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	static const uint8_t swapped[8] = { 3, 2, 1, 0, 5, 4, 7, 6 };
	const uint8_t *s = dmi_find(1);
	const uint8_t *u;
	uint8_t b[16];
	int i;

	(void)kobj;
	(void)attr;
	if (!s || s[1] < 0x19)
		return snprintf(buf, SYSFS_ATTR_SIZE, "\n");
	u = s + 8;
	memcpy(b, u, 16);
	for (i = 0; smbios_version >= 0x0206 && i < 8; i++)
		b[i] = u[swapped[i]];
	return snprintf(buf, SYSFS_ATTR_SIZE,
			"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n", b[0],
			b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12],
			b[13], b[14], b[15]);
}

#define DMI_FIELD(_name, _mode, _type, _offset, _show)                                   \
	static const struct dmi_field dmi_##_name = {                                    \
		.attr = { .name = #_name, .mode = _mode, .show = _show },                \
		.type = _type,                                                           \
		.offset = _offset,                                                       \
	}

DMI_FIELD(bios_vendor, 0444, 0, 0x04, dmi_field_show);
DMI_FIELD(bios_version, 0444, 0, 0x05, dmi_field_show);
DMI_FIELD(bios_date, 0444, 0, 0x08, dmi_field_show);
DMI_FIELD(bios_release, 0444, 0, 0x14, dmi_number_show);
DMI_FIELD(sys_vendor, 0444, 1, 0x04, dmi_field_show);
DMI_FIELD(product_name, 0444, 1, 0x05, dmi_field_show);
DMI_FIELD(product_version, 0444, 1, 0x06, dmi_field_show);
DMI_FIELD(product_serial, 0400, 1, 0x07, dmi_field_show);
DMI_FIELD(product_uuid, 0400, 1, 0x08, dmi_uuid_show);
DMI_FIELD(product_sku, 0444, 1, 0x19, dmi_field_show);
DMI_FIELD(product_family, 0444, 1, 0x1a, dmi_field_show);
DMI_FIELD(board_vendor, 0444, 2, 0x04, dmi_field_show);
DMI_FIELD(board_name, 0444, 2, 0x05, dmi_field_show);
DMI_FIELD(board_version, 0444, 2, 0x06, dmi_field_show);
DMI_FIELD(board_serial, 0400, 2, 0x07, dmi_field_show);
DMI_FIELD(board_asset_tag, 0444, 2, 0x08, dmi_field_show);
DMI_FIELD(chassis_vendor, 0444, 3, 0x04, dmi_field_show);
DMI_FIELD(chassis_type, 0444, 3, 0x05, dmi_number_show);
DMI_FIELD(chassis_version, 0444, 3, 0x06, dmi_field_show);
DMI_FIELD(chassis_serial, 0400, 3, 0x07, dmi_field_show);
DMI_FIELD(chassis_asset_tag, 0444, 3, 0x08, dmi_field_show);

static const struct attribute *const dmi_id_attrs[] = {
	&dmi_bios_vendor.attr, &dmi_bios_version.attr, &dmi_bios_date.attr,
	&dmi_bios_release.attr, &dmi_sys_vendor.attr, &dmi_product_name.attr,
	&dmi_product_version.attr, &dmi_product_serial.attr, &dmi_product_uuid.attr,
	&dmi_product_sku.attr, &dmi_product_family.attr, &dmi_board_vendor.attr,
	&dmi_board_name.attr, &dmi_board_version.attr, &dmi_board_serial.attr,
	&dmi_board_asset_tag.attr, &dmi_chassis_vendor.attr, &dmi_chassis_type.attr,
	&dmi_chassis_version.attr, &dmi_chassis_serial.attr, &dmi_chassis_asset_tag.attr,
	NULL,
};

/*
 * Only what the tables hold, as Linux saves it (dmi_save_ident() and
 * friends): no file for a structure that is absent or too short, for a
 * release the firmware leaves unset (0xff.0xff), or for a UUID of all
 * zeros or all ones.
 */
static uint16_t dmi_id_is_visible(struct kobject *kobj, const struct attribute *attr)
{
	const struct dmi_field *f = (const struct dmi_field *)attr;
	const uint8_t *s = dmi_find(f->type);
	unsigned int i;
	bool zeros = true;
	bool ones = true;

	(void)kobj;
	if (!s || f->offset >= s[1])
		return 0;
	if (f->attr.show == dmi_number_show && f->type == 0)
	{
		if (f->offset + 1u >= s[1] || (s[f->offset] == 0xff && s[f->offset + 1] == 0xff))
			return 0;
	}
	if (f->attr.show == dmi_uuid_show)
	{
		if (s[1] < f->offset + 16u)
			return 0;
		for (i = 0; i < 16; i++)
		{
			zeros = zeros && s[f->offset + i] == 0x00;
			ones = ones && s[f->offset + i] == 0xff;
		}
		if (zeros || ones)
			return 0;
	}
	return attr->mode;
}

static const struct attribute_group dmi_id_group = {
	.attrs = dmi_id_attrs,
	.is_visible = dmi_id_is_visible,
};
static const struct attribute_group *const dmi_id_groups[] = { &dmi_id_group, NULL };
static struct class dmi_class = { .name = "dmi" };
static struct device dmi_id_dev = { .init_name = "id", .class = &dmi_class, .groups = dmi_id_groups };

static ssize_t dmi_table_read(struct kobject *kobj, const struct bin_attribute *attr, char *buf,
			      off_t offset, size_t count)
{
	const uint8_t *data = attr->private;
	size_t len = attr->size;

	(void)kobj;
	if ((size_t)offset >= len)
		return 0;
	if (count > len - (size_t)offset)
		count = len - (size_t)offset;
	memcpy(buf, data + offset, count);
	return (ssize_t)count;
}

static struct bin_attribute dmi_entry_attr = {
	.name = "smbios_entry_point", .mode = 0400, .read = dmi_table_read, .private = entry,
};
static struct bin_attribute dmi_table_attr = { .name = "DMI", .mode = 0400, .read = dmi_table_read };

static const struct bin_attribute *const dmi_table_attrs[] = { &dmi_entry_attr, &dmi_table_attr, NULL };
static const struct attribute_group dmi_tables_group = { .name = "tables", .bin_attrs = dmi_table_attrs };

int dmi_init(void)
{
	const struct ir0_boot_snapshot *snap = boot_memory_snapshot();
	struct kobject *dmi_kobj;
	uint64_t table_phys;
	const void *mapped;
	int ret;

	if (!snap || !snap->smbios)
		return 0;
	ret = dmi_parse_entry(snap->smbios, &table_phys);
	if (ret)
		return ret;
	if (table_len == 0 || table_len > DMI_TABLE_MAX)
		return -EINVAL;
	mapped = ioremap((uintptr_t)table_phys, table_len);
	table = kmalloc(table_len);
	if (!mapped || !table)
		return -ENOMEM;
	memcpy(table, mapped, table_len);
	dmi_entry_attr.size = entry_len;
	dmi_table_attr.size = table_len;
	dmi_table_attr.private = table;
	klog_info_fmt("DMI", "SMBIOS %u.%u, %u bytes of tables", smbios_version >> 8,
		      smbios_version & 0xffu, (unsigned int)table_len);
	dmi_kobj = kobject_create_and_add("dmi", firmware_kobj);
	if (!dmi_kobj)
		return -ENOMEM;
	ret = sysfs_create_group(dmi_kobj, &dmi_tables_group);
	return ret ? ret : device_register(&dmi_id_dev);
}
