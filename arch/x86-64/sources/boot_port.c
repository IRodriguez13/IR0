/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: boot_port.c
 * Description: x86_64 boot hooks — serial after driver registry; kmain handle passthrough.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/paging.h>
#include <ir0/acpi_rsdp.h>
#include <ir0/boot_params.h>
#include <ir0/boot_port.h>
#include <ir0/boot_memory.h>
#include <ir0/errno.h>
#include <ir0/multiboot.h>
#include <ir0/page.h>
#include <ir0/pmm.h>
#include <ir0/serial_io.h>
#include <string.h>

#include <config.h>
#include <stddef.h>
#include <stdint.h>

#define X86_BOOT_IDENTITY_LIMIT 0x20000000ULL
/* RAM assumed when the loader gives no memory map. */
#define X86_FALLBACK_RAM_BASE   0x02000000ULL
#define X86_FALLBACK_RAM_SIZE   0x1E000000ULL
#define X86_PHYS_LIMIT          (1ULL << 52)
#define X86_MULTIBOOT_MMAP_MAX  (1024U * 1024U)
#define X86_MULTIBOOT_MODULE_MAX 32U

/* Legacy BIOS RSDP search areas (ACPI 6.5 §5.2.5.1). */
#define X86_BDA_EBDA_SEGMENT    0x40EU
#define X86_EBDA_SEARCH_BYTES   1024U
#define X86_BIOS_ROM_START      0x000E0000U
#define X86_BIOS_ROM_END        0x00100000U
#define X86_SMBIOS_START        0x000F0000U

struct x86_multiboot_mmap_entry
{
	uint32_t size;
	uint64_t address;
	uint64_t length;
	uint32_t type;
} __attribute__((packed));

struct x86_multiboot_module
{
	uint32_t start;
	uint32_t end;
	uint32_t string;
	uint32_t reserved;
};

extern char _end[];

static int x86_boot_pointer_range(uint64_t address, uint64_t size)
{
	return address != 0 && size != 0 &&
	       address < X86_BOOT_IDENTITY_LIMIT &&
	       size <= X86_BOOT_IDENTITY_LIMIT - address;
}

static int x86_snapshot_add_range(struct ir0_phys_range *ranges,
				  size_t *count, size_t capacity,
				  uint64_t base, uint64_t size)
{
	if (size == 0 || base > UINT64_MAX - size || *count >= capacity)
		return -EINVAL;
	ranges[*count].base = base;
	ranges[*count].size = size;
	(*count)++;
	return 0;
}

static int x86_snapshot_add_usable(struct ir0_boot_snapshot *snapshot,
				   uint64_t base, uint64_t size)
{
	return x86_snapshot_add_range(snapshot->usable,
				      &snapshot->usable_count,
				      IR0_BOOT_MEMORY_MAX_BANKS,
				      base, size);
}

static int x86_snapshot_add_reserved(struct ir0_boot_snapshot *snapshot,
				     uint64_t base, uint64_t size)
{
	return x86_snapshot_add_range(snapshot->reserved,
				      &snapshot->reserved_count,
				      IR0_BOOT_MEMORY_MAX_RESERVATIONS,
				      base, size);
}

static int x86_snapshot_copy_cmdline(struct ir0_boot_snapshot *snapshot,
				     uint32_t address)
{
	const char *source;
	size_t i;

	if (!x86_boot_pointer_range(address, IR0_BOOT_CMDLINE_MAX))
		return -EINVAL;
	source = (const char *)(uintptr_t)address;
	for (i = 0; i < IR0_BOOT_CMDLINE_MAX - 1U && source[i] != '\0'; i++)
		snapshot->cmdline[i] = source[i];
	if (source[i] != '\0')
		return -EINVAL;
	snapshot->cmdline[i] = '\0';
	return x86_snapshot_add_reserved(snapshot, address, i + 1U);
}

static int x86_snapshot_parse_mmap(struct ir0_boot_snapshot *snapshot,
				   const struct multiboot_info *info)
{
	uint32_t offset = 0;

	if (info->mmap_length == 0 ||
	    info->mmap_length > X86_MULTIBOOT_MMAP_MAX ||
	    !x86_boot_pointer_range(info->mmap_addr, info->mmap_length))
		return -EINVAL;
	while (offset < info->mmap_length)
	{
		const struct x86_multiboot_mmap_entry *entry;
		uint32_t step;

		if (info->mmap_length - offset < sizeof(uint32_t))
			return -EINVAL;
		entry = (const struct x86_multiboot_mmap_entry *)(uintptr_t)
			(info->mmap_addr + offset);
		if (entry->size < 20U || entry->size > UINT32_MAX - 4U)
			return -EINVAL;
		step = entry->size + 4U;
		if (step > info->mmap_length - offset)
			return -EINVAL;
		if (entry->type == 1U &&
		    x86_snapshot_add_usable(snapshot, entry->address,
					    entry->length) != 0)
			return -EINVAL;
		offset += step;
	}
	return x86_snapshot_add_reserved(snapshot, info->mmap_addr,
					 info->mmap_length);
}

static int x86_snapshot_parse_modules(struct ir0_boot_snapshot *snapshot,
				      const struct multiboot_info *info)
{
	const struct x86_multiboot_module *modules;
	uint64_t array_bytes;
	uint32_t i;

	if (info->mods_count == 0)
		return 0;
	if (info->mods_count > X86_MULTIBOOT_MODULE_MAX)
		return -EINVAL;
	array_bytes = (uint64_t)info->mods_count * sizeof(*modules);
	if (!x86_boot_pointer_range(info->mods_addr, array_bytes) ||
	    x86_snapshot_add_reserved(snapshot, info->mods_addr,
				      array_bytes) != 0)
		return -EINVAL;
	modules = (const struct x86_multiboot_module *)(uintptr_t)info->mods_addr;
	for (i = 0; i < info->mods_count; i++)
	{
		uint64_t size;

		if (modules[i].end <= modules[i].start)
			return -EINVAL;
		size = (uint64_t)modules[i].end - modules[i].start;
		if (x86_snapshot_add_reserved(snapshot, modules[i].start,
					      size) != 0)
			return -EINVAL;
		if (i == 0)
		{
			snapshot->initrd.base = modules[i].start;
			snapshot->initrd.size = size;
		}
	}
	return 0;
}

static uint64_t x86_acpi_rsdp_scan_area(uint64_t start, uint64_t end)
{
	uint64_t address;

	for (address = start; address + ACPI_RSDP_V1_SIZE <= end; address += 16U)
	{
		if (acpi_rsdp_valid((const struct acpi_rsdp *)(uintptr_t)address))
			return address;
	}
	return 0;
}

/*
 * Multiboot 1 carries no RSDP, so this backend falls back to the legacy BIOS
 * search: the first KiB of the EBDA, then the BIOS ROM area below 1 MiB.
 * Both lie inside the low identity map that is live during the snapshot.
 * A boot protocol that hands over the RSDP (Multiboot 2 ACPI tag, UEFI
 * configuration table) must fill snapshot->acpi_rsdp from it instead.
 */
static uint64_t x86_acpi_rsdp_legacy_bios(void)
{
	const volatile uint16_t *ebda_segment;
	uint64_t ebda;
	uint64_t rsdp;

	/*
	 * The BDA lives at physical page 0. Hide the constant address from the
	 * compiler, which otherwise treats it as a null-page access.
	 */
	ebda_segment = (const volatile uint16_t *)(uintptr_t)X86_BDA_EBDA_SEGMENT;
	__asm__("" : "+r"(ebda_segment));
	ebda = (uint64_t)*ebda_segment << 4;
	if (ebda >= 0x400U && ebda < X86_BIOS_ROM_START)
	{
		rsdp = x86_acpi_rsdp_scan_area(ebda,
					       ebda + X86_EBDA_SEARCH_BYTES);
		if (rsdp != 0)
			return rsdp;
	}
	return x86_acpi_rsdp_scan_area(X86_BIOS_ROM_START, X86_BIOS_ROM_END);
}

/*
 * SMBIOS on a legacy BIOS (Linux dmi_scan_machine()): an anchor on a
 * 16-byte boundary in 0xF0000-0xFFFFF, the 64-bit "_SM3_" preferred to
 * "_SM_". The tables it points at are read later, through ioremap().
 */
static uint64_t x86_smbios_legacy_bios(void)
{
	uint64_t address;
	uint64_t legacy = 0;

	for (address = X86_SMBIOS_START; address + 32 <= X86_BIOS_ROM_END; address += 16U)
	{
		const char *p = (const char *)(uintptr_t)address;

		if (memcmp(p, "_SM3_", 5) == 0)
			return address;
		if (!legacy && memcmp(p, "_SM_", 4) == 0)
			legacy = address;
	}
	return legacy;
}

/* boot_x64.asm passes the Multiboot 1 info pointer (EBX) as the argument. */
void ir0_boot_port_params(uintptr_t firmware_handle,
			  struct ir0_boot_params *params)
{
	params->protocol = IR0_BOOT_PROTOCOL_MULTIBOOT1;
	params->info = firmware_handle;
}

int ir0_boot_port_snapshot_fill(const struct ir0_boot_params *params,
				struct ir0_boot_snapshot *snapshot)
{
	const struct multiboot_info *info;
	uint64_t kernel_end = (uint64_t)(uintptr_t)_end;
	uintptr_t firmware_handle;

	if (!snapshot || !params ||
	    params->protocol != IR0_BOOT_PROTOCOL_MULTIBOOT1)
		return -EINVAL;
	firmware_handle = (uintptr_t)params->info;
	if (!x86_boot_pointer_range(firmware_handle, sizeof(*info)))
		return -EINVAL;
	info = (const struct multiboot_info *)firmware_handle;
	snapshot->firmware.base = firmware_handle;
	snapshot->firmware.size = sizeof(*info);
	if (x86_snapshot_add_reserved(snapshot, firmware_handle,
				      sizeof(*info)) != 0 ||
	    x86_snapshot_add_reserved(snapshot, 0, 0x100000U) != 0 ||
	    kernel_end <= 0x100000U ||
	    x86_snapshot_add_reserved(snapshot, 0x100000U,
				      kernel_end - 0x100000U) != 0)
		return -EINVAL;

	if (info->flags & MULTIBOOT_FLAG_MMAP)
	{
		if (x86_snapshot_parse_mmap(snapshot, info) != 0)
			return -EINVAL;
		snapshot->memory_map = IR0_BOOT_MEMORY_MAP_FIRMWARE;
	}
	else if ((info->flags & MULTIBOOT_FLAG_MEM) && info->mem_upper != 0)
	{
		if (x86_snapshot_add_usable(snapshot, 0x100000U,
					    (uint64_t)info->mem_upper * 1024U) != 0)
			return -EINVAL;
		snapshot->memory_map = IR0_BOOT_MEMORY_MAP_FIRMWARE_SIZE;
	}
	else
	{
		if (x86_snapshot_add_usable(snapshot, X86_FALLBACK_RAM_BASE,
					    X86_FALLBACK_RAM_SIZE) != 0)
			return -EINVAL;
		snapshot->memory_map = IR0_BOOT_MEMORY_MAP_BUILTIN;
	}

	if ((info->flags & MULTIBOOT_FLAG_CMDLINE) && info->cmdline != 0 &&
	    x86_snapshot_copy_cmdline(snapshot, info->cmdline) != 0)
		return -EINVAL;
	if ((info->flags & MULTIBOOT_FLAG_MODS) &&
	    x86_snapshot_parse_modules(snapshot, info) != 0)
		return -EINVAL;
	if (info->flags & MULTIBOOT_FLAG_FB)
	{
		uint64_t framebuffer_size =
			(uint64_t)info->framebuffer_pitch *
			(uint64_t)info->framebuffer_height;

		if (framebuffer_size != 0 &&
		    info->framebuffer_addr <= UINT64_MAX - framebuffer_size)
		{
			struct ir0_boot_framebuffer *fb = &snapshot->framebuffer;

			fb->base = info->framebuffer_addr;
			fb->size = framebuffer_size;
			fb->width = info->framebuffer_width;
			fb->height = info->framebuffer_height;
			fb->pitch = info->framebuffer_pitch;
			fb->bpp = info->framebuffer_bpp;
			/* Multiboot types (indexed, RGB, EGA text) map 1:1. */
			fb->type = info->framebuffer_type;
			fb->red_pos = info->color_info[0];
			fb->red_size = info->color_info[1];
			fb->green_pos = info->color_info[2];
			fb->green_size = info->color_info[3];
			fb->blue_pos = info->color_info[4];
			fb->blue_size = info->color_info[5];
			if (x86_snapshot_add_reserved(snapshot,
						      info->framebuffer_addr,
						      framebuffer_size) != 0)
				return -EINVAL;
		}
	}
	/*
	 * Low memory up to the end of the kernel heap belongs to the kernel
	 * (image, fixed rings, heap). RAM above that is allocatable: the
	 * direct map reaches it, so the PMM no longer stops at 512 MiB.
	 */
	if (x86_snapshot_add_reserved(snapshot, 0,
				      virt_to_phys((void *)mm_kernel_heap_start()) +
				      mm_kernel_heap_size()) != 0)
		return -EINVAL;
	snapshot->acpi_rsdp = x86_acpi_rsdp_legacy_bios();
	snapshot->smbios = x86_smbios_legacy_bios();
	snapshot->valid = snapshot->usable_count != 0;
	return snapshot->valid ? 0 : -ENODEV;
}

void ir0_boot_port_serial_before_logging(void)
{
}

void ir0_boot_port_serial_after_driver_registry(void)
{
	serial_init();
}
