/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — C entry points the Rust abstractions call.
 *
 * These exist because the public headers expose them as macros or as
 * static inline functions, which bindgen does not emit. The bodies live
 * in rust/helpers/.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

void ir0_rust_kfree(void *ptr);
void ir0_rust_panic(const char *msg);
void ir0_rust_klog_info(const char *component, const char *msg);
void ir0_rust_klog_error(const char *component, const char *msg);
void ir0_rust_klog_smoke(const char *tag);
int ir0_rust_snprintf_u(char *buf, size_t len, const char *fmt,
			unsigned long a, unsigned long b, unsigned long c,
			unsigned long d, unsigned long e, unsigned long f,
			unsigned long g);
uintptr_t ir0_rust_virt_to_phys(const void *addr);
