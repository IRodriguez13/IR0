/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: probe.c
 * Description: The PCI devices in /sys (Linux drivers/pci/probe.c and
 * pci-sysfs.c). The buses are scanned once, before the drivers start, as
 * Linux does: functions behind a bridge sit below it, BARs are sized
 * while nothing decodes them, and each function gets the attributes and
 * uevent lspci, libdrm and Mesa read.
 */

#include <ir0/device.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/pci.h>
#include <string.h>

#define PCI_VENDOR_ID		0x00
#define PCI_COMMAND		0x04
#define PCI_CLASS_REVISION	0x08
#define PCI_HEADER_TYPE		0x0e
#define PCI_BASE_ADDRESS_0	0x10
#define PCI_SECONDARY_BUS	0x19
#define PCI_SUBSYSTEM_VENDOR_ID	0x2c
#define PCI_ROM_ADDRESS		0x30
#define PCI_ROM_ADDRESS1	0x38
#define PCI_INTERRUPT_LINE	0x3c
#define PCI_CONFIG_SIZE		256
#define PCI_COMMAND_DECODE	0x3u		/* I/O and memory space */
#define PCI_COMMAND_INTX_DISABLE 0x400u
#define PCI_COMMAND_MASK	0xffffu		/* the status half clears on ones */
#define PCI_HEADER_BRIDGE	1
#define PCI_HEADER_MULTI	0x80u
#define PCI_BAR_IO		0x1u
#define PCI_BAR_MEM_64		0x4u
#define PCI_BAR_PREFETCH	0x8u
#define PCI_NUM_BARS		6
#define PCI_ROM_RESOURCE	6
/* Lines of the resource attribute: up to the bridge windows (Linux PCI_BRIDGE_RESOURCES). */
#define PCI_RESOURCE_LINES	13
/* Linux IORESOURCE_* flags, which libpci reads back. */
#define IORESOURCE_IO		0x00000100u
#define IORESOURCE_MEM		0x00000200u
#define IORESOURCE_PREFETCH	0x00002000u
#define IORESOURCE_SIZEALIGN	0x00040000u
#define IORESOURCE_MEM_64	0x00100000u
#define IORESOURCE_READONLY	0x00004000u

struct pci_resource
{
	uint64_t start;
	uint64_t end;
	uint32_t flags;
};

struct pci_dev
{
	struct device dev;
	char name[16];			/* 0000:BB:SS.F */
	uint8_t bus;
	uint8_t slot;
	uint8_t func;
	uint8_t secondary;		/* a bridge's; 0 otherwise */
	struct pci_resource resource[PCI_ROM_RESOURCE + 1];
	struct pci_dev *next;
};

static struct pci_dev *pci_devices;
static struct bus_type pci_bus_type;
static struct device pci_root = { .init_name = "pci0000:00" };

static struct pci_dev *to_pci_dev(struct device *dev)
{
	return (struct pci_dev *)((char *)dev - offsetof(struct pci_dev, dev));
}

static uint32_t cfg(const struct pci_dev *p, uint8_t offset)
{
	return pci_config_read(p->bus, p->slot, p->func, offset);
}

static uint16_t cfg16(const struct pci_dev *p, uint8_t offset)
{
	return (uint16_t)(cfg(p, offset) >> ((offset & 2) * 8));
}

static uint8_t cfg8(const struct pci_dev *p, uint8_t offset)
{
	return (uint8_t)(cfg(p, offset) >> ((offset & 3) * 8));
}

/* The size a BAR decodes: write all ones, read the mask back, restore. */
static uint32_t bar_probe(const struct pci_dev *p, uint8_t offset, uint32_t ones)
{
	uint32_t old = cfg(p, offset);
	uint32_t mask;

	pci_config_write(p->bus, p->slot, p->func, offset, ones);
	mask = cfg(p, offset);
	pci_config_write(p->bus, p->slot, p->func, offset, old);
	return mask;
}

/* BARs and ROM, sized with decoding off (Linux __pci_read_base()). */
static void pci_read_bases(struct pci_dev *p, unsigned int count, uint8_t rom)
{
	uint32_t command = cfg(p, PCI_COMMAND);
	unsigned int i;

	pci_config_write(p->bus, p->slot, p->func, PCI_COMMAND, command & ~PCI_COMMAND_DECODE);
	for (i = 0; i < count; i++)
	{
		uint8_t offset = (uint8_t)(PCI_BASE_ADDRESS_0 + i * 4);
		uint32_t low = cfg(p, offset);
		struct pci_resource *r = &p->resource[i];
		uint64_t base;
		uint64_t mask;

		/* The bits that stay clear give the size: last byte = base + ~mask. */
		if (low & PCI_BAR_IO)
		{
			mask = (bar_probe(p, offset, ~0u) & ~0x3u) | ~UINT64_C(0xffff);
			base = low & ~0x3u;
			r->flags = IORESOURCE_IO;
		}
		else if ((low & 0x6u) == PCI_BAR_MEM_64 && i + 1 < count)
		{
			mask = (bar_probe(p, offset, ~0u) & ~0xfu) |
			       (uint64_t)bar_probe(p, (uint8_t)(offset + 4), ~0u) << 32;
			base = (low & ~0xfu) | (uint64_t)cfg(p, (uint8_t)(offset + 4)) << 32;
			r->flags = IORESOURCE_MEM | IORESOURCE_MEM_64;
			i++;
		}
		else
		{
			mask = (bar_probe(p, offset, ~0u) & ~0xfu) | ~UINT64_C(0xffffffff);
			base = low & ~0xfu;
			r->flags = IORESOURCE_MEM;
		}
		if (!(low & PCI_BAR_IO) && (low & PCI_BAR_PREFETCH))
			r->flags |= IORESOURCE_PREFETCH;
		/* An unimplemented BAR keeps every bit clear. */
		if (r->flags & IORESOURCE_IO ? (mask & 0xffffu) == 0 :
		    r->flags & IORESOURCE_MEM_64 ? mask == 0 : (uint32_t)mask == 0)
		{
			r->flags = 0;
			continue;
		}
		r->start = base;
		r->end = base + ~mask;
		r->flags |= IORESOURCE_SIZEALIGN;
	}
	if (rom)
	{
		uint32_t old = cfg(p, rom);
		uint32_t mask = bar_probe(p, rom, ~1u) & ~0x7ffu;

		if (mask)
		{
			struct pci_resource *r = &p->resource[PCI_ROM_RESOURCE];

			r->start = old & ~0x7ffu;
			r->end = r->start + (uint32_t)~mask;
			r->flags = IORESOURCE_MEM | IORESOURCE_READONLY | IORESOURCE_SIZEALIGN;
		}
	}
	pci_config_write(p->bus, p->slot, p->func, PCI_COMMAND, command);
}

static ssize_t pci_attr_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	struct pci_dev *p = to_pci_dev(kobj_to_dev(kobj));
	const char *n = attr->name;

	if (!strcmp(n, "vendor"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "0x%04x\n", cfg16(p, PCI_VENDOR_ID));
	if (!strcmp(n, "device"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "0x%04x\n", cfg16(p, PCI_VENDOR_ID + 2));
	if (!strcmp(n, "subsystem_vendor"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "0x%04x\n",
				p->secondary ? 0 : cfg16(p, PCI_SUBSYSTEM_VENDOR_ID));
	if (!strcmp(n, "subsystem_device"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "0x%04x\n",
				p->secondary ? 0 : cfg16(p, PCI_SUBSYSTEM_VENDOR_ID + 2));
	if (!strcmp(n, "class"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "0x%06x\n", cfg(p, PCI_CLASS_REVISION) >> 8);
	if (!strcmp(n, "revision"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "0x%02x\n", cfg8(p, PCI_CLASS_REVISION));
	if (!strcmp(n, "irq"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", cfg8(p, PCI_INTERRUPT_LINE));
	if (!strcmp(n, "enable"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n",
				cfg16(p, PCI_COMMAND) & PCI_COMMAND_DECODE ? 1u : 0u);
	if (!strcmp(n, "numa_node"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "-1\n");
	return -EIO;
}

/* Linux resource_show(): start, end and flags of each region. */
static ssize_t pci_resource_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	struct pci_dev *p = to_pci_dev(kobj_to_dev(kobj));
	size_t off = 0;
	unsigned int i;

	(void)attr;
	for (i = 0; i < PCI_RESOURCE_LINES; i++)
	{
		struct pci_resource r = { 0 };

		if (i <= PCI_ROM_RESOURCE)
			r = p->resource[i];
		off += (size_t)snprintf(buf + off, SYSFS_ATTR_SIZE - off,
					"0x%016llx 0x%016llx 0x%016llx\n",
					(unsigned long long)r.start,
					(unsigned long long)(r.flags ? r.end : 0),
					(unsigned long long)r.flags);
	}
	return (ssize_t)off;
}

#define PCI_ATTR(_name) \
	static const struct attribute pci_attr_##_name = { .name = #_name, .mode = 0444, .show = pci_attr_show }

PCI_ATTR(vendor);
PCI_ATTR(device);
PCI_ATTR(subsystem_vendor);
PCI_ATTR(subsystem_device);
PCI_ATTR(class);
PCI_ATTR(revision);
PCI_ATTR(irq);
PCI_ATTR(enable);
PCI_ATTR(numa_node);
static const struct attribute pci_attr_resource = {
	.name = "resource", .mode = 0444, .show = pci_resource_show,
};

static const struct attribute *const pci_attrs[] = {
	&pci_attr_vendor, &pci_attr_device, &pci_attr_subsystem_vendor,
	&pci_attr_subsystem_device, &pci_attr_class, &pci_attr_revision, &pci_attr_irq,
	&pci_attr_enable, &pci_attr_numa_node, &pci_attr_resource, NULL,
};

/* The configuration header, dword by dword (Linux pci_read_config()). */
static ssize_t pci_config_show(struct kobject *kobj, const struct bin_attribute *attr, char *buf,
			       off_t offset, size_t count)
{
	struct pci_dev *p = to_pci_dev(kobj_to_dev(kobj));
	size_t done = 0;

	(void)attr;
	if (offset >= PCI_CONFIG_SIZE)
		return 0;
	if (count > PCI_CONFIG_SIZE - (size_t)offset)
		count = PCI_CONFIG_SIZE - (size_t)offset;
	while (done < count)
	{
		size_t at = (size_t)offset + done;
		uint32_t word = cfg(p, (uint8_t)(at & ~3u));

		buf[done++] = (char)(word >> ((at & 3) * 8));
	}
	return (ssize_t)done;
}

static const struct bin_attribute pci_config_attr = {
	.name = "config", .mode = 0644, .size = PCI_CONFIG_SIZE, .read = pci_config_show,
};

static const struct bin_attribute *const pci_bin_attrs[] = { &pci_config_attr, NULL };
static const struct attribute_group pci_group = { .attrs = pci_attrs, .bin_attrs = pci_bin_attrs };
static const struct attribute_group *const pci_groups[] = { &pci_group, NULL };

/* Linux pci_uevent(). */
static ssize_t pci_uevent(struct device *dev, char *buf, size_t size)
{
	struct pci_dev *p = to_pci_dev(dev);
	uint32_t class = cfg(p, PCI_CLASS_REVISION) >> 8;
	uint16_t vendor = cfg16(p, PCI_VENDOR_ID);
	uint16_t device = cfg16(p, PCI_VENDOR_ID + 2);
	uint16_t sv = p->secondary ? 0 : cfg16(p, PCI_SUBSYSTEM_VENDOR_ID);
	uint16_t sd = p->secondary ? 0 : cfg16(p, PCI_SUBSYSTEM_VENDOR_ID + 2);

	return snprintf(buf, size,
			"PCI_CLASS=%X\nPCI_ID=%04X:%04X\nPCI_SUBSYS_ID=%04X:%04X\n"
			"PCI_SLOT_NAME=%s\nMODALIAS=pci:v%08Xd%08Xsv%08Xsd%08Xbc%02Xsc%02Xi%02X\n",
			class, vendor, device, sv, sd, p->name, vendor, device, sv, sd,
			class >> 16, (class >> 8) & 0xffu, class & 0xffu);
}

static struct bus_type pci_bus_type = { .name = "pci", .uevent = pci_uevent };

/* The bridge whose secondary bus is @bus: the parent of what is on it. */
static struct device *pci_bus_parent(uint8_t bus)
{
	struct pci_dev *p;

	for (p = pci_devices; p && bus; p = p->next)
	{
		if (p->secondary == bus)
			return &p->dev;
	}
	return &pci_root;
}

void pci_intx(uint8_t bus, uint8_t slot, uint8_t func, int enable)
{
	uint32_t command = pci_config_read(bus, slot, func, PCI_COMMAND) & PCI_COMMAND_MASK;

	if (enable)
		command &= ~PCI_COMMAND_INTX_DISABLE;
	else
		command |= PCI_COMMAND_INTX_DISABLE;
	pci_config_write(bus, slot, func, PCI_COMMAND, command);
}

static void pci_scan_function(uint8_t bus, uint8_t slot, uint8_t func)
{
	struct pci_dev *p = kmalloc(sizeof(*p));
	uint8_t header;

	if (!p)
		return;
	memset(p, 0, sizeof(*p));
	p->bus = bus;
	p->slot = slot;
	p->func = func;
	header = cfg8(p, PCI_HEADER_TYPE) & 0x7fu;
	if (header == PCI_HEADER_BRIDGE)
	{
		p->secondary = cfg8(p, PCI_SECONDARY_BUS);
		pci_read_bases(p, 2, PCI_ROM_ADDRESS1);
	}
	else
		pci_read_bases(p, PCI_NUM_BARS, PCI_ROM_ADDRESS);
	snprintf(p->name, sizeof(p->name), "0000:%02x:%02x.%u", bus, slot, func);
	p->dev.init_name = p->name;
	p->dev.parent = pci_bus_parent(bus);
	p->dev.bus = &pci_bus_type;
	p->dev.groups = pci_groups;
	if (device_register(&p->dev))
	{
		kfree(p);
		return;
	}
	p->next = pci_devices;
	pci_devices = p;
}

int pci_init(void)
{
	unsigned int bus;
	unsigned int slot;
	unsigned int func;
	int found = 0;

	for (bus = 0; bus < 256; bus++)
	{
		for (slot = 0; slot < 32; slot++)
		{
			uint32_t id = pci_config_read((uint8_t)bus, (uint8_t)slot, 0, PCI_VENDOR_ID);
			unsigned int funcs;

			if (id == 0xffffffffu || id == 0)
				continue;
			if (!found++ && device_register(&pci_root))
				return -ENOMEM;
			/* The header type byte sits in bits 16..23 of its dword. */
			funcs = (pci_config_read((uint8_t)bus, (uint8_t)slot, 0, PCI_HEADER_TYPE & ~3u) >>
				 16) & PCI_HEADER_MULTI ? 8 : 1;
			for (func = 0; func < funcs; func++)
			{
				id = pci_config_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
						     PCI_VENDOR_ID);
				if (id != 0xffffffffu && id != 0)
					pci_scan_function((uint8_t)bus, (uint8_t)slot, (uint8_t)func);
			}
		}
	}
	return 0;
}

struct device *pci_get_device(uint8_t bus, uint8_t slot, uint8_t func)
{
	struct pci_dev *p;

	for (p = pci_devices; p; p = p->next)
	{
		if (p->bus == bus && p->slot == slot && p->func == func)
			return &p->dev;
	}
	return NULL;
}

struct device *pci_get_class(uint32_t class, struct device *from, uint8_t *bus,
			     uint8_t *slot, uint8_t *func)
{
	struct pci_dev *p = from ? to_pci_dev(from)->next : pci_devices;

	for (; p; p = p->next)
	{
		if (cfg(p, PCI_CLASS_REVISION) >> 8 != class)
			continue;
		*bus = p->bus;
		*slot = p->slot;
		*func = p->func;
		return &p->dev;
	}
	return NULL;
}
