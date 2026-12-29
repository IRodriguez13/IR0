/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: klog.c
 * Description: KTM kernel logging hub — the levelled human channel.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <ir0/atomic.h>
#include <ir0/cpu.h>
#include <ir0/early_clock.h>
#include <ir0/clock.h>
#include <ir0/ktm/klog.h>
#include <ir0/klog_event.h>
#include <ir0/kmem.h>
#include <ir0/poll.h>
#include <ir0/printk.h>
#include <ir0/printk_console.h>
#include <ir0/spinlock.h>
#include <ir0/timekeeping.h>
#include <ir0/version.h>

static klog_level_t g_klog_level = KLOG_LEVEL_INFO;
static klog_profile_t g_klog_profile = KLOG_PROFILE_NORMAL;
static uint32_t g_klog_trace_mask;
static klog_protocol_mirror_fn g_protocol_mirror;
/* Screen mirror held until the BOOT banner (klog_boot_banner()). */
static int g_boot_hold = 1;

#define KLOG_EARLY_RECORDS 256
#define KLOG_NORMAL_RECORDS 1024
static klog_record_t g_records[KLOG_EARLY_RECORDS];
static klog_record_t *g_record_ring = g_records;
static size_t g_record_capacity = KLOG_EARLY_RECORDS;
/*
 * Records written: the last one's number. Record N is in slot
 * (N - 1) % capacity, and the ring keeps the last g_record_count.
 * klog_console_lock.
 */
static uint64_t g_record_sequence;
static size_t g_record_count;
/* Records were written since the last tick: their readers wait. */
static atomic_t g_wake_readers;
wait_queue_head_t klog_wait = WAIT_QUEUE_HEAD_INIT;
static klog_boot_phase_t g_boot_phase = KLOG_BOOT_EARLY_ARCH;

void klog_boot_banner(void)
{
	if (!g_boot_hold)
		return;
	g_boot_hold = 0;
	klog_event(KLOG_EVENT_BOOT_BANNER, 0, KLOG_LEVEL_INFO, "BOOT",
		   "IR0 kernel " IR0_VERSION_STRING);
}

void klog_set_boot_phase(klog_boot_phase_t phase)
{
	if (phase <= KLOG_BOOT_READY)
		g_boot_phase = phase;
}

static const char *klog_boot_phase_string(klog_boot_phase_t phase)
{
	switch (phase)
	{
	case KLOG_BOOT_EARLY_ARCH:
		return "EARLY_ARCH";
	case KLOG_BOOT_MEMORY:
		return "MEMORY";
	case KLOG_BOOT_PLATFORM:
		return "PLATFORM";
	case KLOG_BOOT_TIME:
		return "TIME";
	case KLOG_BOOT_INTERRUPTS:
		return "INTERRUPTS";
	case KLOG_BOOT_BUS_ENUMERATION:
		return "BUS_ENUM";
	case KLOG_BOOT_DRIVERS:
		return "DRIVERS";
	case KLOG_BOOT_STORAGE:
		return "STORAGE";
	case KLOG_BOOT_ROOTFS:
		return "ROOTFS";
	case KLOG_BOOT_USERSPACE:
		return "USERSPACE";
	case KLOG_BOOT_READY:
		return "READY";
	default:
		return "UNKNOWN";
	}
}

static const char *klog_level_string(klog_level_t level)
{
	switch (level)
	{
	case KLOG_LEVEL_TRACE:
		return "TRACE";
	case KLOG_LEVEL_DEBUG:
		return "DEBUG";
	case KLOG_LEVEL_INFO:
		return "INFO";
	case KLOG_LEVEL_NOTICE:
		return "NOTICE";
	case KLOG_LEVEL_WARN:
		return "WARN";
	case KLOG_LEVEL_ERROR:
		return "ERROR";
	case KLOG_LEVEL_FATAL:
		return "FATAL";
	default:
		return "UNKNOWN";
	}
}

/*
 * Every line goes to CON_RECORDS consoles (serial). Screens take only the
 * CON_MIRROR subset from klog_event(): mirroring every record through UI paths
 * duplicated lines on -serial stdio smokes.
 */
static void klog_write_raw(const char *str)
{
	if (!str || g_boot_hold)
		return;
	console_write(CON_RECORDS, str);
}

static int klog_should_mirror_screen(const klog_record_t *record)
{
	if (record->severity >= KLOG_LEVEL_NOTICE)
		return 1;
	return strcmp(record->component, "BOOT") == 0 ||
	       strcmp(record->component, "INIT") == 0 ||
	       strcmp(record->component, "CLOCK") == 0 ||
	       strcmp(record->component, "DRIVERS") == 0 ||
	       strcmp(record->component, "PLATFORM") == 0 ||
	       strcmp(record->component, "HYPERVISOR") == 0;
}

static void klog_append_u64(char *out, size_t out_sz, size_t *off,
			    uint64_t value, unsigned min_width)
{
	char rev[24];
	unsigned n = 0;

	do
	{
		rev[n++] = (char)('0' + (value % 10));
		value /= 10;
	} while (value && n < sizeof(rev));
	while (n < min_width && n < sizeof(rev))
		rev[n++] = '0';
	while (n > 0 && *off + 1 < out_sz)
		out[(*off)++] = rev[--n];
	out[*off] = '\0';
}

static void klog_append_text(char *out, size_t out_sz, size_t *off,
			     const char *text)
{
	size_t i;

	if (!text || *off >= out_sz)
		return;
	for (i = 0; text[i] && *off + 1 < out_sz; i++)
		out[(*off)++] = text[i];
	out[*off] = '\0';
}

static void klog_append_record_timestamp(const klog_record_t *record, char *out,
					 size_t out_sz, size_t *off)
{
	uint64_t uptime_ms;
	uint64_t seconds;
	uint32_t milliseconds;

	if (record->clock_state != KLOG_CLOCK_MONOTONIC)
	{
		klog_append_text(out, out_sz, off, "[    ?.???]");
		return;
	}

	uptime_ms = record->timestamp_ns / 1000000ULL;
	seconds = uptime_ms / 1000;
	milliseconds = (uint32_t)(uptime_ms % 1000);
	klog_append_text(out, out_sz, off, "[");
	klog_append_u64(out, out_sz, off, seconds, 1);
	klog_append_text(out, out_sz, off, ".");
	klog_append_u64(out, out_sz, off, milliseconds, 3);
	klog_append_text(out, out_sz, off, "]");
}

static size_t klog_render_record(const klog_record_t *record, char *line,
				 size_t line_size)
{
	size_t off = 0;
	int n;

	klog_append_text(line, line_size, &off, "[#");
	klog_append_u64(line, line_size, &off, record->sequence, 6);
	klog_append_text(line, line_size, &off, "] [");
	klog_append_text(line, line_size, &off,
			 klog_boot_phase_string((klog_boot_phase_t)record->boot_phase));
	klog_append_text(line, line_size, &off, "] ");
	klog_append_record_timestamp(record, line, line_size, &off);
	n = snprintf(line + off, line_size - off, " [%s] [%s] %s\n",
		     klog_level_string((klog_level_t)record->severity),
		     record->component, record->message);
	if (n > 0)
		off += (size_t)n;
	if (off >= line_size)
		off = line_size - 1;
	line[off] = '\0';
	return off;
}

/* Fixed-width uppercase hex, matching serial_print_hex32/64 (no 0x prefix). */
static void klog_dump_hex(uint64_t num, int nibbles)
{
	static const char hex[] = "0123456789ABCDEF";
	char buf[17];
	int i;

	if (nibbles > 16)
		nibbles = 16;
	for (i = nibbles - 1; i >= 0; i--)
	{
		buf[i] = hex[num & 0xF];
		num >>= 4;
	}
	buf[nibbles] = '\0';
	console_write(CON_DUMP, buf);
}

void klog_print(const char *str)
{
	console_write(CON_DUMP, str);
}

void klog_hex32(uint32_t num)
{
	klog_dump_hex(num, 8);
}

void klog_hex64(uint64_t num)
{
	klog_dump_hex(num, 16);
}

void klog_set_level(klog_level_t level)
{
	if (level > KLOG_LEVEL_FATAL)
		level = KLOG_LEVEL_INFO;
	g_klog_level = level;
}

klog_level_t klog_get_level(void)
{
	return g_klog_level;
}

void klog_apply_profile(klog_profile_t profile)
{
	g_klog_profile = profile;
	switch (profile)
	{
	case KLOG_PROFILE_QUIET:
		g_klog_level = KLOG_LEVEL_NOTICE;
		break;
	case KLOG_PROFILE_DEBUG:
		g_klog_level = KLOG_LEVEL_DEBUG;
		break;
	case KLOG_PROFILE_TRACE:
		g_klog_level = KLOG_LEVEL_TRACE;
		g_klog_trace_mask = KLOG_TRACE_ALL;
		break;
	case KLOG_PROFILE_NORMAL:
	default:
		g_klog_profile = KLOG_PROFILE_NORMAL;
		g_klog_level = KLOG_LEVEL_INFO;
		break;
	}
}

klog_profile_t klog_get_profile(void)
{
	return g_klog_profile;
}

void klog_set_trace_mask(uint32_t mask)
{
	g_klog_trace_mask = mask;
}

uint32_t klog_get_trace_mask(void)
{
	return g_klog_trace_mask;
}

int klog_trace_enabled(uint32_t category)
{
	if (g_klog_level > KLOG_LEVEL_TRACE)
		return 0;
	if (!category)
		return 1;
	return (g_klog_trace_mask & category) != 0;
}

void klog_set_protocol_mirror(klog_protocol_mirror_fn fn)
{
	g_protocol_mirror = fn;
}

/*
 * The ring and the serial line: one lock (Linux logbuf_lock / console_lock) so a record is
 * numbered, rendered and written whole. Without it an interrupt or another
 * CPU logging in the middle of a line split it ("CPU0: ... 0x[#000068] ...").
 * Innermost lock level: any path, holding any lock, may log.
 */
static ir0_spinlock_t klog_console_lock = IR0_SPINLOCK_INIT(IR0_LOCK_CONSOLE);
static int g_console_busted;

/* Unlocked once a panic took the console: the holder may never run again. */
int console_lock(unsigned long *flags)
{
	if (g_console_busted)
		return 0;
	*flags = ir0_spin_lock_irqsave(&klog_console_lock);
	return 1;
}

void console_unlock(int locked, unsigned long flags)
{
	if (locked)
		ir0_spin_unlock_irqrestore(&klog_console_lock, flags);
}

static klog_record_t *klog_slot(uint64_t seq)
{
	return &g_record_ring[(seq - 1) % g_record_capacity];
}

static unsigned int klog_syslog_level(klog_level_t level)
{
	switch (level)
	{
	case KLOG_LEVEL_TRACE:
	case KLOG_LEVEL_DEBUG:
		return 7; /* LOG_DEBUG */
	case KLOG_LEVEL_INFO:
		return 6;
	case KLOG_LEVEL_NOTICE:
		return 5;
	case KLOG_LEVEL_WARN:
		return 4;
	case KLOG_LEVEL_ERROR:
		return 3;
	default:
		return 0; /* LOG_EMERG */
	}
}

/* klog_console_lock held. */
static klog_record_t *klog_capture_record(klog_level_t level,
					  uint32_t event_id,
					  uint16_t subsystem,
					  const char *component,
					  const char *message)
{
	klog_record_t *record = klog_slot(++g_record_sequence);

	memset(record, 0, sizeof(*record));
	record->sequence = g_record_sequence;
	record->event_id = event_id;
	record->subsystem = subsystem;
	record->severity = (uint8_t)level;
	record->prio = (uint16_t)klog_syslog_level(level);
	record->boot_phase = (uint8_t)g_boot_phase;
	record->cpu_id = (uint8_t)cpu_id();
	if (clock_is_ready())
	{
		record->clock_state = KLOG_CLOCK_MONOTONIC;
		record->timestamp_ns = ktime_get_ns();
	}
	else if (early_clock_available())
	{
		record->clock_state = KLOG_CLOCK_RAW;
		record->raw_ticks = early_clock_read();
	}
	else
	{
		record->clock_state = KLOG_CLOCK_UNAVAILABLE;
	}
	strncpy(record->component, component, sizeof(record->component) - 1);
	strncpy(record->message, message, sizeof(record->message) - 1);
	if (g_record_count < g_record_capacity)
		g_record_count++;
	atomic_set(&g_wake_readers, 1);
	return record;
}

int klog_promote_normal_ring(void)
{
	klog_record_t *early = g_record_ring;
	klog_record_t *normal;
	unsigned long flags = 0;
	uint64_t seq;
	int locked;

	if (g_record_capacity != KLOG_EARLY_RECORDS)
		return 0;
	normal = kcalloc(KLOG_NORMAL_RECORDS, sizeof(*normal));
	if (!normal)
		return -1;
	locked = console_lock(&flags);
	for (seq = g_record_sequence - g_record_count + 1;
	     seq <= g_record_sequence; seq++)
		normal[(seq - 1) % KLOG_NORMAL_RECORDS] =
			early[(seq - 1) % KLOG_EARLY_RECORDS];
	g_record_ring = normal;
	g_record_capacity = KLOG_NORMAL_RECORDS;
	console_unlock(locked, flags);
	return 0;
}

int klog_get_record(uint64_t seq, klog_record_t *rec)
{
	unsigned long flags = 0;
	int locked = console_lock(&flags);
	uint64_t first = g_record_sequence - g_record_count + 1;
	int found = 0;

	if (seq < first)
		seq = first;
	if (seq <= g_record_sequence)
	{
		*rec = *klog_slot(seq);
		found = 1;
	}
	console_unlock(locked, flags);
	return found;
}

uint64_t klog_first_sequence(void)
{
	unsigned long flags = 0;
	int locked = console_lock(&flags);
	uint64_t first = g_record_sequence - g_record_count + 1;

	console_unlock(locked, flags);
	return first;
}

uint64_t klog_next_sequence(void)
{
	unsigned long flags = 0;
	int locked = console_lock(&flags);
	uint64_t next = g_record_sequence + 1;

	console_unlock(locked, flags);
	return next;
}

void printk_tick(void)
{
	if (atomic_read(&g_wake_readers) &&
	    atomic_cmpxchg(&g_wake_readers, 1, 0) == 1)
	{
		wake_up(&klog_wait);
	}
}

int klog_read_records(char *buf, size_t size)
{
	uint64_t end = klog_next_sequence();
	klog_record_t rec;
	uint64_t seq;
	size_t off = 0;

	if (!buf || size == 0)
		return -1;
	/* What is written meanwhile waits for the next call. */
	for (seq = 0; off + 1 < size && klog_get_record(seq, &rec) &&
		      rec.sequence < end;
	     seq = rec.sequence + 1)
	{
		char line[256];
		size_t len = klog_render_record(&rec, line, sizeof(line));

		if (len > size - off - 1)
			len = size - off - 1;
		memcpy(buf + off, line, len);
		off += len;
	}
	buf[off] = '\0';
	return (int)off;
}

void klog_bust_console(void)
{
	g_console_busted = 1;
}

void klog_write_line(const char *line)
{
	unsigned long flags = 0;
	int locked = console_lock(&flags);

	console_write(CON_RECORDS, line);
	console_unlock(locked, flags);
}

/* Store and print a record; @record gets a copy of it. */
static void klog_output(klog_level_t level, uint32_t event_id,
			uint16_t subsystem, const char *component,
			const char *message, char *line, size_t size,
			klog_record_t *record)
{
	unsigned long flags = 0;
	int locked = console_lock(&flags);

	*record = *klog_capture_record(level, event_id, subsystem, component,
				       message);
	(void)klog_render_record(record, line, size);
	klog_write_raw(line);
	console_unlock(locked, flags);
}

void klog_user(unsigned int prio, const char *message)
{
	static const uint8_t levels[8] = {
		KLOG_LEVEL_FATAL, KLOG_LEVEL_FATAL, KLOG_LEVEL_FATAL,
		KLOG_LEVEL_ERROR, KLOG_LEVEL_WARN, KLOG_LEVEL_NOTICE,
		KLOG_LEVEL_INFO, KLOG_LEVEL_DEBUG,
	};
	unsigned long flags = 0;
	klog_record_t *record;
	char line[256];
	int locked = console_lock(&flags);

	record = klog_capture_record((klog_level_t)levels[prio & 7U],
				     KLOG_EVENT_GENERIC, 0, "USER", message);
	record->prio = (uint16_t)prio;
	(void)klog_render_record(record, line, sizeof(line));
	klog_write_raw(line);
	console_unlock(locked, flags);
}

void klog_event(uint32_t event_id, uint16_t subsystem, uint8_t severity,
		const char *component, const char *message)
{
	char line[256];
	klog_record_t record;
	klog_level_t level = (klog_level_t)severity;

	if (level > KLOG_LEVEL_FATAL)
		level = KLOG_LEVEL_INFO;
	if (level < g_klog_level)
		return;
	if (!component)
		component = "?";
	if (!message)
		message = "";

	klog_output(level, event_id, subsystem, component, message, line,
		    sizeof(line), &record);
	if (!g_boot_hold && klog_should_mirror_screen(&record))
		console_write(CON_MIRROR, line);

	if (g_protocol_mirror)
		g_protocol_mirror(level, component, message);
}

static void klog_emit(klog_level_t level, const char *component, const char *message)
{
	klog_event(0, 0, (uint8_t)level, component, message);
}

void klog_trace(const char *component, const char *message)
{
	klog_emit(KLOG_LEVEL_TRACE, component, message);
}

void klog_debug(const char *component, const char *message)
{
	klog_emit(KLOG_LEVEL_DEBUG, component, message);
}

void klog_info(const char *component, const char *message)
{
	klog_emit(KLOG_LEVEL_INFO, component, message);
}

void klog_notice(const char *component, const char *message)
{
	klog_emit(KLOG_LEVEL_NOTICE, component, message);
}

void klog_warn(const char *component, const char *message)
{
	klog_emit(KLOG_LEVEL_WARN, component, message);
}

void klog_error(const char *component, const char *message)
{
	klog_emit(KLOG_LEVEL_ERROR, component, message);
}

void klog_fatal(const char *component, const char *message)
{
	klog_emit(KLOG_LEVEL_FATAL, component, message);
}

void klog_smoke(const char *tag)
{
	klog_record_t record;
	char line[256];

	/*
	 * Smoke/autokill tags must always reach serial regardless of profile
	 * (quiet/normal/debug/trace).
	 */
	if (!tag)
		tag = "?";
	klog_output(KLOG_LEVEL_INFO, 0, 0, "SMOKE", tag, line, sizeof(line),
		    &record);
	if (g_protocol_mirror)
		g_protocol_mirror(KLOG_LEVEL_INFO, "SMOKE", tag);
}

static void klog_vfmt(klog_level_t level, const char *component, const char *format,
		      va_list args)
{
	char message[512];

	if (level < g_klog_level)
		return;
	vsnprintf(message, sizeof(message), format, args);
	klog_emit(level, component, message);
}

void klog_trace_fmt(const char *component, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	klog_vfmt(KLOG_LEVEL_TRACE, component, format, args);
	va_end(args);
}

void klog_debug_fmt(const char *component, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	klog_vfmt(KLOG_LEVEL_DEBUG, component, format, args);
	va_end(args);
}

void klog_info_fmt(const char *component, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	klog_vfmt(KLOG_LEVEL_INFO, component, format, args);
	va_end(args);
}

void klog_notice_fmt(const char *component, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	klog_vfmt(KLOG_LEVEL_NOTICE, component, format, args);
	va_end(args);
}

void klog_warn_fmt(const char *component, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	klog_vfmt(KLOG_LEVEL_WARN, component, format, args);
	va_end(args);
}

void klog_error_fmt(const char *component, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	klog_vfmt(KLOG_LEVEL_ERROR, component, format, args);
	va_end(args);
}

void klog_fatal_fmt(const char *component, const char *format, ...)
{
	va_list args;

	va_start(args, format);
	klog_vfmt(KLOG_LEVEL_FATAL, component, format, args);
	va_end(args);
}
