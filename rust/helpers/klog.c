/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Rust helpers for klog and snprintf.
 *
 * snprintf is variadic, so the Rust side passes a fixed set of unsigned
 * arguments and this helper forwards them.
 */

#include <ir0/ktm/klog.h>
#include <ir0/rust_helpers.h>
#include <string.h>

void ir0_rust_klog_info(const char *component, const char *msg)
{
	klog_info(component, msg);
}

void ir0_rust_klog_error(const char *component, const char *msg)
{
	klog_error(component, msg);
}

void ir0_rust_klog_smoke(const char *tag)
{
	klog_smoke(tag);
}

int ir0_rust_snprintf_u(char *buf, size_t len, const char *fmt,
			unsigned long a, unsigned long b, unsigned long c,
			unsigned long d, unsigned long e, unsigned long f,
			unsigned long g)
{
	return snprintf(buf, len, fmt, a, b, c, d, e, f, g);
}
