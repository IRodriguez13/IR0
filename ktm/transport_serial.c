/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: transport_serial.c
 * Description: KTM serial protocol — KTM|seq|KIND|name|status
 * Product builds omit CHECKPOINT/PROBE noise unless CONFIG_KTM_SERIAL_VERBOSE.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ktm_internal.h>
#include <config.h>
#include <stdint.h>
#include <string.h>
#include <ir0/atomic.h>
#include <ir0/ktm/klog.h>

static atomic64_t g_tx_seq;

static int ktm_transport_kind_always(const char *kind)
{
	if (!kind)
		return 0;
	if (strcmp(kind, "SUITE_END") == 0)
		return 1;
	if (strcmp(kind, "FAIL") == 0)
		return 1;
	if (strcmp(kind, "ASSERT") == 0)
		return 1;
	if (strcmp(kind, "RESULT") == 0)
		return 1;
	return 0;
}

static int ktm_transport_should_emit(const char *kind)
{
#if defined(CONFIG_KTM_SERIAL_VERBOSE) && CONFIG_KTM_SERIAL_VERBOSE
	(void)kind;
	return 1;
#else
	/* Quiet product serial: skip lifecycle CHECKPOINT / PROBE spam. */
	if (!kind)
		return 0;
	if (strcmp(kind, "CHECKPOINT") == 0)
		return 0;
	if (strcmp(kind, "PROBE") == 0)
		return 0;
	if (strcmp(kind, "LOG") == 0)
		return 0;
	return 1;
#endif
}

/* KTM lines are framed here and written whole by klog_write_line(). */
#define KTM_LINE_MAX 192

static uint64_t ktm_next_seq(void)
{
	return (uint64_t)atomic64_add_return(1, &g_tx_seq);
}

void ktm_transport_emit(const char *kind, const char *name, const char *status)
{
	char line[KTM_LINE_MAX];
	int has_status = status && status[0];

	if (!ktm_transport_should_emit(kind) && !ktm_transport_kind_always(kind))
		return;
	snprintf(line, sizeof(line), "KTM|%llu|%s|%s%s%s\n",
		 (unsigned long long)ktm_next_seq(), kind ? kind : "?",
		 name ? name : "?", has_status ? "|" : "",
		 has_status ? status : "");
	klog_write_line(line);
}

void ktm_transport_emit_u64(const char *kind, const char *name, uint64_t value)
{
	char line[KTM_LINE_MAX];
	char hex[17];
	int i;

	if (!ktm_transport_should_emit(kind) && !ktm_transport_kind_always(kind))
		return;
	for (i = 15; i >= 0; i--)
	{
		unsigned nibble = (unsigned)((value >> (i * 4)) & 0xF);

		hex[15 - i] = (char)(nibble < 10 ? '0' + nibble : 'a' + nibble - 10);
	}
	hex[16] = '\0';
	snprintf(line, sizeof(line), "KTM|%llu|%s|%s|0x%s\n",
		 (unsigned long long)ktm_next_seq(), kind ? kind : "?",
		 name ? name : "?", hex);
	klog_write_line(line);
}

void ktm_transport_suite_end(unsigned pass, unsigned fail)
{
	char line[KTM_LINE_MAX];

	snprintf(line, sizeof(line), "KTM|%llu|SUITE_END|pass=%u|fail=%u\n",
		 (unsigned long long)ktm_next_seq(), pass, fail);
	klog_write_line(line);
	/* Autokill-friendly single tag. */
	if (fail == 0)
		klog_smoke("KTM_SUITE_OK");
	else
		klog_smoke("KTM_SUITE_FAIL");
}
