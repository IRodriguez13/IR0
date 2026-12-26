/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

/*
 * WebAssembly's atomics are sequentially consistent, and the compiler
 * builtins emit them: the generic backend is the implementation. There is no
 * spin hint; the memory clobber makes the loop read again.
 */
#define __atomic_spin_hint()	__asm__ __volatile__("" ::: "memory")

#include <asm-generic/atomic.h>
