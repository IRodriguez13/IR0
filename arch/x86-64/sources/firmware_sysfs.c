/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: firmware_sysfs.c
 * Description: x86_64 Multiboot-only fields for the sysfs firmware ir0 nodes.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/boot_firmware_sysfs.h>
#include <ir0/boot_params.h>
#include <ir0/multiboot.h>

#include <string.h>

/* Read once, at boot: the info block is out of reach afterwards. */
static char mb_loader[IR0_BOOT_FW_SYSFS_STR];
static char mb_detail[IR0_BOOT_FW_SYSFS_DETAIL];

/*
 * Bounded copy from a Multiboot physical pointer, through the boot identity
 * map: only before x86_boot_identity_drop().
 */
static size_t copy_phys_cstr_trunc(uint32_t phys, char *dst, size_t dst_sz,
				   size_t max_read)
{
	size_t i;

	if (!dst || dst_sz == 0)
		return 0;
	dst[0] = '\0';
	if (phys == 0 || phys >= 0x20000000U ||
	    max_read > 0x20000000U - phys)
		return 0;
	for (i = 0; i + 1 < dst_sz && i < max_read; i++)
	{
		unsigned char c;

		c = *(const volatile unsigned char *)((uintptr_t)phys + i);
		if (c == 0)
			break;
		dst[i] = (char)c;
	}
	dst[i] = '\0';
	return i;
}

static void multiboot_capture(void)
{
	const struct multiboot_info *mb = NULL;
	const struct ir0_boot_params *params;

	params = get_boot_params();
	if (params->protocol == IR0_BOOT_PROTOCOL_MULTIBOOT1 && params->info)
		mb = (const struct multiboot_info *)(uintptr_t)params->info;
	if (!mb)
	{
		snprintf(mb_detail, sizeof(mb_detail),
			 "multiboot_valid=0\nreason=no_info_pointer\n");
		return;
	}

	if ((mb->flags & MULTIBOOT_FLAG_LOADER_NAME) && mb->boot_loader_name)
		copy_phys_cstr_trunc(mb->boot_loader_name, mb_loader,
				    sizeof(mb_loader), 255);

	snprintf(mb_detail, sizeof(mb_detail),
		 "multiboot_valid=1\n"
		 "multiboot_flags=0x%08x\n"
		 "mem_lower_kib=%u mem_upper_kib=%u\n"
		 "boot_device=0x%08x modules=%u\n",
		 (unsigned)mb->flags,
		 (unsigned)mb->mem_lower, (unsigned)mb->mem_upper,
		 (unsigned)mb->boot_device, (unsigned)mb->mods_count);
}

/* Multiboot 1 only fields: loader name and the raw info block summary. */
void ir0_boot_firmware_sysfs_fill_from_arch(struct ir0_boot_firmware_sysfs_snapshot *snap)
{
	if (!snap)
		return;
	if (!mb_detail[0])
		multiboot_capture();
	memcpy(snap->bootloader, mb_loader, sizeof(mb_loader));
	memcpy(snap->boot_detail, mb_detail, sizeof(mb_detail));
}
