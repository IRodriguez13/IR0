/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Rust helpers for the klog macros.
 */

#include <ir0/ktm/klog.h>
#include <ir0/rust_helpers.h>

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
