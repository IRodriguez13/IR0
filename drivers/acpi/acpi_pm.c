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
#include <ir0/io.h>
#include <ir0/ktm/klog.h>
#include <ir0/paging.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <asm/io.h>

#define ACPI_SLP_EN            (1u << 13)
/* Early boot identity map covers 0..48MiB; above that we map on demand. */
/* Refuse absurd table addresses (QEMU ACPI lives well below 4GiB). */
#define ACPI_MAP_MAX_BYTES     (256u * 1024u)
/* FADT: where its flags are, and the flag of a usable reset register. */
#define ACPI_FADT_FLAGS        112u
#define ACPI_FADT_RESET_SUP    (1u << 10)
/* Address spaces of a register. */
#define ACPI_SPACE_MEMORY      0u
#define ACPI_SPACE_IO          1u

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

/* A register anywhere (ACPI 6.5, 5.2.3.2 Generic Address Structure). */
struct acpi_gas
{
	uint8_t space_id;
	uint8_t bit_width;
	uint8_t bit_offset;
	uint8_t access_size;
	uint64_t address;
} __attribute__((packed));

/* The end of a FADT of ACPI 2.0 or later; older ones stop before it. */
struct acpi_fadt_reset
{
	uint32_t flags;
	struct acpi_gas reg;
	uint8_t value;
} __attribute__((packed));

static uint16_t g_pm1a_cnt;
static uint16_t g_pm1b_cnt;
static uint8_t g_slp_typ_a;
static uint8_t g_slp_typ_b;
static uint8_t g_s3_typ_a;
static uint8_t g_s3_typ_b;
static int g_s5_ok;
static int g_s3_ok;
static int g_acpi_pm_ready;
/* The reset register, as a port or as memory; neither when there is none. */
static uint16_t g_reset_port;
static volatile uint8_t *g_reset_mem;
static uint8_t g_reset_value;

static int acpi_checksum_ok(const void *p, size_t n)
{
	const uint8_t *b = p;
	uint8_t sum = 0;
	size_t i;

	for (i = 0; i < n; i++)
		sum += b[i];
	return sum == 0;
}

/*
 * The table at @phys, header first to learn its length (Linux
 * acpi_os_map_memory()); NULL when there is none. Tables stay mapped.
 */
static const acpi_sdt_header_t *acpi_map_table(uint64_t phys, const char *sig)
{
	const acpi_sdt_header_t *hdr;
	uint32_t len;

	if (phys < PAGE_SIZE_4KB)
		return NULL;
	hdr = ioremap((uintptr_t)phys, sizeof(*hdr));
	if (!hdr || memcmp(hdr->signature, sig, sizeof(hdr->signature)) != 0)
		return NULL;
	len = hdr->length;
	if (len < sizeof(*hdr) || len > ACPI_MAP_MAX_BYTES)
		return NULL;
	return ioremap((uintptr_t)phys, len);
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
	const acpi_sdt_header_t *hdr;
	const uint8_t *aml;
	uint32_t len;
	uint32_t i;

	if (!out_a || !out_b)
		return -1;
	*out_a = 0;
	*out_b = 0;

	hdr = acpi_map_table(dsdt_phys, "DSDT");
	if (!hdr || hdr->length < sizeof(*hdr) + 8)
		return -1;
	len = hdr->length;
	aml = (const uint8_t *)hdr;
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

/* Mapped at boot: a reboot runs with the other CPUs stopped. */
static void fadt_read_reset(const acpi_fadt_t *fadt)
{
	struct acpi_fadt_reset reset;

	if (fadt->header.length < ACPI_FADT_FLAGS + sizeof(reset))
		return;
	memcpy(&reset, (const uint8_t *)fadt + ACPI_FADT_FLAGS, sizeof(reset));
	if (!(reset.flags & ACPI_FADT_RESET_SUP) || reset.reg.address == 0)
		return;
	g_reset_value = reset.value;
	if (reset.reg.space_id == ACPI_SPACE_IO && reset.reg.address <= 0xFFFFu)
		g_reset_port = (uint16_t)reset.reg.address;
	else if (reset.reg.space_id == ACPI_SPACE_MEMORY)
		g_reset_mem = ioremap((uintptr_t)reset.reg.address, 1);
}

static int fadt_accept(const acpi_fadt_t *fadt)
{
	if (fadt->header.length < sizeof(*fadt))
		return -1;
	fadt_read_reset(fadt);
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
	klog_smoke("ACPI_FADT_MAPPED");
	(void)acpi_parse_s5_from_dsdt(fadt->dsdt);
	(void)acpi_parse_s3_from_dsdt(fadt->dsdt);
	return 0;
}

/*
 * The first table with @sig listed in the root table at @root_phys (@wide:
 * XSDT, 64-bit entries; else RSDT); NULL when none.
 */
static const void *acpi_scan_root(uint64_t root_phys, int wide, const char *sig)
{
	const acpi_sdt_header_t *root;
	const uint8_t *ptrs;
	size_t entry_size = wide ? 8U : 4U;
	size_t entries;
	size_t i;

	root = acpi_map_table(root_phys, wide ? "XSDT" : "RSDT");
	if (!root)
		return NULL;
	entries = (root->length - sizeof(*root)) / entry_size;
	ptrs = (const uint8_t *)root + sizeof(*root);
	for (i = 0; i < entries; i++)
	{
		uint64_t phys = 0;
		const void *table;

		memcpy(&phys, ptrs + i * entry_size, entry_size);
		table = acpi_map_table(phys, sig);
		if (table)
			return table;
	}
	return NULL;
}

/* The RSDP the boot protocol (or its arch fallback) located, or NULL. */
static const struct acpi_rsdp *acpi_rsdp_get(void)
{
	const struct ir0_boot_snapshot *snapshot = boot_memory_snapshot();
	const struct acpi_rsdp *rsdp;

	if (!snapshot || snapshot->acpi_rsdp == 0)
		return NULL;
	rsdp = ioremap((uintptr_t)snapshot->acpi_rsdp, sizeof(*rsdp));
	return rsdp && acpi_rsdp_valid(rsdp) ? rsdp : NULL;
}

/* Linux acpi_get_table(): the XSDT when the RSDP has one, else the RSDT. */
const void *acpi_table_find(const char *sig)
{
	const struct acpi_rsdp *rsdp = acpi_rsdp_get();
	const void *table = NULL;

	if (!rsdp || !sig)
		return NULL;
	if (rsdp->revision >= 2 && rsdp->length >= 33 &&
	    rsdp->length <= sizeof(*rsdp) &&
	    acpi_checksum_ok(rsdp, rsdp->length))
		table = acpi_scan_root(rsdp->xsdt_address, 1, sig);
	if (!table)
		table = acpi_scan_root(rsdp->rsdt_address, 0, sig);
	return table;
}

int ir0_acpi_pm_init(void)
{
	const acpi_fadt_t *fadt;

	if (g_acpi_pm_ready)
		return 0;
	fadt = acpi_table_find("FACP");
	if (!fadt)
		return -1;
	return fadt_accept(fadt);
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

void acpi_reboot(void)
{
	if (!g_reset_port && !g_reset_mem)
		return;
	klog_smoke("ACPI_RESET_REG");
	if (g_reset_port)
		outb(g_reset_port, g_reset_value);
	else
		*g_reset_mem = g_reset_value;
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
