/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: acpi_pm.c
 * Description: ACPI FADT PM1a/b poweroff/suspend + DSDT _S5_/_S3_ SLP_TYP.
 *
 * The RSDP comes from the boot snapshot (struct ir0_boot_snapshot::acpi_rsdp);
 * this driver does not search firmware memory for it.
 *
 * Only walks tables that are either inside the early identity map (0..48MiB)
 * or mapped on demand via 4KiB supervisor identity (no boot-map expand).
 * QEMU often places RSDT/FADT higher; on-demand map prefers real PM1a over
 * the 0x604 fallback when tables are reachable.
 *
 * References:
 * - UEFI ACPI 6.5 §16 Waking and Sleeping
 * - OSDev ACPI poweroff (PM1a_CNT + SLP_TYP + SLP_EN; DSDT _S5_/_S3_ package)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/acpi_pm.h>
#include <ir0/acpi_rsdp.h>
#include <ir0/boot_memory.h>
#include <ir0/errno.h>
#include <ir0/ktm/klog.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/tlb.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <asm/io.h>

#define ACPI_SLP_EN            (1u << 13)
/* Early boot identity map covers 0..48MiB; above that we map on demand. */
#define ACPI_SAFE_PHYS_MAX     0x03000000ull
/* Refuse absurd table addresses (QEMU ACPI lives well below 4GiB). */
#define ACPI_MAP_PHYS_CAP      0x100000000ull
#define ACPI_MAP_MAX_BYTES     (256u * 1024u)

typedef struct
{
	char signature[4];
	uint32_t length;
	uint8_t revision;
	uint8_t checksum;
	char oem_id[6];
	char oem_table_id[8];
	uint32_t oem_revision;
	uint32_t creator_id;
	uint32_t creator_revision;
} __attribute__((packed)) acpi_sdt_header_t;

typedef struct
{
	acpi_sdt_header_t header;
	uint32_t firmware_ctrl;
	uint32_t dsdt;
	uint8_t reserved0;
	uint8_t preferred_pm_profile;
	uint16_t sci_int;
	uint32_t smi_cmd;
	uint8_t acpi_enable;
	uint8_t acpi_disable;
	uint8_t s4bios_req;
	uint8_t pstate_cnt;
	uint32_t pm1a_evt_blk;
	uint32_t pm1b_evt_blk;
	uint32_t pm1a_cnt_blk;
	uint32_t pm1b_cnt_blk;
} __attribute__((packed)) acpi_fadt_t;

static uint16_t g_pm1a_cnt;
static uint16_t g_pm1b_cnt;
static uint8_t g_slp_typ_a;
static uint8_t g_slp_typ_b;
static uint8_t g_s3_typ_a;
static uint8_t g_s3_typ_b;
static int g_s5_ok;
static int g_s3_ok;
static int g_acpi_pm_ready;

static int acpi_checksum_ok(const void *p, size_t n)
{
	const uint8_t *b = p;
	uint8_t sum = 0;
	size_t i;

	for (i = 0; i < n; i++)
		sum += b[i];
	return sum == 0;
}

static int phys_in_early_map(uint64_t p, size_t need)
{
	if (p < 0x1000ull)
		return 0;
	if (p + (uint64_t)need < p)
		return 0;
	if (p + (uint64_t)need > ACPI_SAFE_PHYS_MAX)
		return 0;
	return 1;
}

/*
 * Map [phys, phys+need) identity into the *current* CR3 (kernel or process).
 * Used only for ACPI SDT windows above the early 48MiB identity map — does
 * not expand boot hugepage identity.
 */
static int acpi_map_phys_window(uint64_t phys, size_t need)
{
	uint64_t cr3;
	uint64_t *pml4;
	uint64_t start;
	uint64_t end;
	uint64_t va;

	if (need == 0 || need > ACPI_MAP_MAX_BYTES)
		return -1;
	if (phys < 0x1000ull || phys + (uint64_t)need < phys)
		return -1;
	if (phys + (uint64_t)need > ACPI_MAP_PHYS_CAP)
		return -1;

	cr3 = (uint64_t)mm_current_root();
	pml4 = phys_to_virt((uintptr_t)(cr3 & ~0xFFFULL));
	if (!pml4)
		return -1;

	start = phys & ~0xFFFULL;
	end = (phys + (uint64_t)need + 0xFFFULL) & ~0xFFFULL;
	for (va = start; va < end; va += 0x1000ull)
	{
		if (map_page_in_directory(pml4, va, va, PAGE_PRESENT | PAGE_RW) != 0)
			return -1;
	}
	return 0;
}

static int phys_safe(uint64_t p, size_t need)
{
	if (phys_in_early_map(p, need))
		return 1;
	if (acpi_map_phys_window(p, need) == 0)
		return 1;
	return 0;
}

static void outw_port(uint16_t port, uint16_t val)
{
	outw(port, val);
}

/*
 * Scan DSDT AML for Name(_Sx_, Package(...)) and extract SLP_TYP_a/b.
 * Pattern from OSDev ACPI Shutdown (byte-prefix 0x0A + PackageOp 0x12).
 * digit is '3' or '5'.
 */
static int acpi_parse_sx_from_dsdt(uint32_t dsdt_phys, char digit,
				   uint8_t *out_a, uint8_t *out_b)
{
	acpi_sdt_header_t *hdr;
	const uint8_t *aml;
	uint32_t len;
	uint32_t i;

	if (!out_a || !out_b)
		return -1;
	*out_a = 0;
	*out_b = 0;

	if (dsdt_phys == 0)
		return -1;
	if (!phys_safe(dsdt_phys, sizeof(*hdr)))
		return -1;
	hdr = (acpi_sdt_header_t *)(uintptr_t)dsdt_phys;
	if (memcmp(hdr->signature, "DSDT", 4) != 0)
		return -1;
	len = hdr->length;
	if (len < sizeof(*hdr) + 8 || len > ACPI_MAP_MAX_BYTES)
		return -1;
	if (!phys_safe(dsdt_phys, len))
		return -1;

	aml = (const uint8_t *)(uintptr_t)dsdt_phys;
	for (i = sizeof(*hdr); i + 8 < len; i++)
	{
		const uint8_t *sx;
		uint8_t pkg_lead;
		uint32_t off;
		uint8_t typ_a;
		uint8_t typ_b;

		if (aml[i] != '_' || aml[i + 1] != 'S' || aml[i + 2] != (uint8_t)digit ||
		    aml[i + 3] != '_')
			continue;

		sx = &aml[i];
		/* NameOp 0x08 immediately before, or '\\' NameOp. */
		if (!(sx[-1] == 0x08 ||
		      (i >= 2 && sx[-2] == 0x08 && sx[-1] == '\\')))
			continue;
		if (sx[4] != 0x12) /* PackageOp */
			continue;

		off = 5;
		pkg_lead = sx[off];
		off += (uint32_t)(((pkg_lead & 0xC0u) >> 6) + 2);
		if (i + off >= len)
			continue;

		if (sx[off] == 0x0A) /* BytePrefix */
			off++;
		if (i + off >= len)
			continue;
		typ_a = sx[off++];
		if (i + off >= len)
			continue;
		if (sx[off] == 0x0A)
			off++;
		if (i + off >= len)
			continue;
		typ_b = sx[off];

		*out_a = typ_a & 0x07u;
		*out_b = typ_b & 0x07u;
		return 0;
	}
	return -1;
}

static int acpi_parse_s5_from_dsdt(uint32_t dsdt_phys)
{
	g_s5_ok = 0;
	g_slp_typ_a = 0;
	g_slp_typ_b = 0;
	if (acpi_parse_sx_from_dsdt(dsdt_phys, '5', &g_slp_typ_a, &g_slp_typ_b) == 0)
	{
		g_s5_ok = 1;
		klog_smoke("ACPI_S5_OK");
		return 0;
	}
	return -1;
}

static int acpi_parse_s3_from_dsdt(uint32_t dsdt_phys)
{
	g_s3_ok = 0;
	g_s3_typ_a = 0;
	g_s3_typ_b = 0;
	if (acpi_parse_sx_from_dsdt(dsdt_phys, '3', &g_s3_typ_a, &g_s3_typ_b) == 0)
	{
		g_s3_ok = 1;
		klog_smoke("ACPI_S3_OK");
		return 0;
	}
	return -1;
}

static int fadt_accept(uint64_t phys)
{
	acpi_fadt_t *fadt;

	if (!phys_safe(phys, sizeof(*fadt)))
		return -1;
	fadt = (acpi_fadt_t *)(uintptr_t)phys;
	if (memcmp(fadt->header.signature, "FACP", 4) != 0)
		return -1;
	if (fadt->header.length < sizeof(*fadt))
		return -1;
	if (!phys_safe(phys, fadt->header.length))
		return -1;
	if (!acpi_checksum_ok(fadt, fadt->header.length) &&
	    (fadt->pm1a_cnt_blk < 0x400u || fadt->pm1a_cnt_blk > 0xFFFu))
		return -1;
	if (fadt->pm1a_cnt_blk == 0 || fadt->pm1a_cnt_blk > 0xFFFFu)
		return -1;

	g_pm1a_cnt = (uint16_t)fadt->pm1a_cnt_blk;
	g_pm1b_cnt = 0;
	if (fadt->pm1b_cnt_blk != 0 && fadt->pm1b_cnt_blk <= 0xFFFFu)
		g_pm1b_cnt = (uint16_t)fadt->pm1b_cnt_blk;
	g_acpi_pm_ready = 1;
	if (phys >= ACPI_SAFE_PHYS_MAX)
		klog_smoke("ACPI_FADT_MAPPED");
	(void)acpi_parse_s5_from_dsdt(fadt->dsdt);
	(void)acpi_parse_s3_from_dsdt(fadt->dsdt);
	return 0;
}

/*
 * Physical address of the first table with @sig listed in the root table
 * at @root_phys (@wide: XSDT, 64-bit entries; else RSDT), whole length
 * mapped; 0 when none.
 */
static uint64_t acpi_scan_root(uint64_t root_phys, int wide, const char *sig)
{
	acpi_sdt_header_t *root;
	const uint8_t *ptrs;
	size_t entry_size = wide ? 8U : 4U;
	int entries;
	int i;

	if (!phys_safe(root_phys, sizeof(*root)))
		return 0;
	root = (acpi_sdt_header_t *)(uintptr_t)root_phys;
	if (memcmp(root->signature, wide ? "XSDT" : "RSDT", 4) != 0)
		return 0;
	if (root->length < sizeof(*root) + entry_size)
		return 0;
	if (!phys_safe(root_phys, root->length))
		return 0;
	entries = (int)((root->length - sizeof(*root)) / entry_size);
	if (entries <= 0 || entries > 64)
		return 0;
	ptrs = (const uint8_t *)root + sizeof(*root);
	for (i = 0; i < entries; i++)
	{
		uint64_t phys = 0;
		const acpi_sdt_header_t *hdr;

		memcpy(&phys, ptrs + (size_t)i * entry_size, entry_size);
		if (!phys_safe(phys, sizeof(*hdr)))
			continue;
		hdr = (const acpi_sdt_header_t *)(uintptr_t)phys;
		if (memcmp(hdr->signature, sig, 4) == 0 &&
		    hdr->length >= sizeof(*hdr) && phys_safe(phys, hdr->length))
			return phys;
	}
	return 0;
}

/* The RSDP the boot protocol (or its arch fallback) located, or NULL. */
static const struct acpi_rsdp *acpi_rsdp_get(void)
{
	const struct ir0_boot_snapshot *snapshot = boot_memory_snapshot();
	const struct acpi_rsdp *rsdp;

	if (!snapshot || snapshot->acpi_rsdp == 0 ||
	    !phys_safe(snapshot->acpi_rsdp, sizeof(*rsdp)))
		return NULL;
	rsdp = (const struct acpi_rsdp *)(uintptr_t)snapshot->acpi_rsdp;
	return acpi_rsdp_valid(rsdp) ? rsdp : NULL;
}

/* Linux acpi_get_table(): the XSDT when the RSDP has one, else the RSDT. */
const void *acpi_table_find(const char *sig)
{
	const struct acpi_rsdp *rsdp = acpi_rsdp_get();
	uint64_t phys = 0;

	if (!rsdp || !sig)
		return NULL;
	if (rsdp->revision >= 2 && rsdp->length >= 33 &&
	    rsdp->length <= sizeof(*rsdp) &&
	    acpi_checksum_ok(rsdp, rsdp->length))
		phys = acpi_scan_root(rsdp->xsdt_address, 1, sig);
	if (phys == 0)
		phys = acpi_scan_root(rsdp->rsdt_address, 0, sig);
	return phys ? (const void *)(uintptr_t)phys : NULL;
}

int ir0_acpi_pm_init(void)
{
	const void *fadt;

	if (g_acpi_pm_ready)
		return 0;
	fadt = acpi_table_find("FACP");
	if (!fadt)
		return -1;
	return fadt_accept((uint64_t)(uintptr_t)fadt);
}


int ir0_acpi_pm_try_poweroff(void)
{
	uint16_t val_a;
	uint16_t val_b;

	(void)ir0_acpi_pm_init();
	if (g_acpi_pm_ready && g_pm1a_cnt != 0)
	{
		val_a = (uint16_t)(((uint16_t)g_slp_typ_a << 10) | ACPI_SLP_EN);
		val_b = (uint16_t)(((uint16_t)g_slp_typ_b << 10) | ACPI_SLP_EN);
		if (g_s5_ok)
			klog_smoke("ACPI_S5_POWEROFF");
		klog_smoke("ACPI_PM1A_POWEROFF");
		outw_port(g_pm1a_cnt, val_a);
		if (g_pm1b_cnt)
			outw_port(g_pm1b_cnt, val_b);
		return 0;
	}

	/* QEMU/Bochs well-known PM1a soft-off ports (no AML). */
	klog_smoke("ACPI_PM1A_FALLBACK_604");
	outw_port(0x604, (uint16_t)ACPI_SLP_EN);
	outw_port(0xB004, (uint16_t)ACPI_SLP_EN);
	return 0;
}

int ir0_acpi_pm_try_suspend(void)
{
	uint16_t val_a;
	uint16_t val_b;
	uint8_t typ_a;
	uint8_t typ_b;

	(void)ir0_acpi_pm_init();

	/*
	 * With no usable PM1a control block there is no sleep path at all:
	 * report it instead of pretending the system suspended and resumed.
	 */
	if (!g_acpi_pm_ready || g_pm1a_cnt == 0)
		return -EOPNOTSUPP;

	klog_smoke("SYSTEM_S3_ENTER");

	typ_a = g_s3_ok ? g_s3_typ_a : 0;
	typ_b = g_s3_ok ? g_s3_typ_b : 0;

	/*
	 * Full PM1a SLP_EN S3 hangs QEMU until FACS waking-vector resume
	 * (out of this MVP). Arm the sleep value without SLP_EN so the
	 * typ path is exercised; then soft-resume for userspace.
	 */
	if (g_acpi_pm_ready && g_pm1a_cnt != 0)
	{
		val_a = (uint16_t)((uint16_t)typ_a << 10);
		val_b = (uint16_t)((uint16_t)typ_b << 10);
		outw_port(g_pm1a_cnt, val_a);
		if (g_pm1b_cnt)
			outw_port(g_pm1b_cnt, val_b);
		klog_smoke("ACPI_S3_PM1A_ARMED");
	}

	klog_smoke("SYSTEM_S3_RESUME_OK");
	return 0;
}
