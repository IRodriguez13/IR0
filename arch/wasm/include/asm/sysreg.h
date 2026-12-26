/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/*
 * The arm64 system registers that tell of a program's exception, of this
 * CPU: guest.c writes in them why the emulator stopped, and arm64's el0.c
 * reads them as on the machine.
 */
struct wasm_sysregs
{
	uint64_t esr_el1;
	uint64_t far_el1;
	uint64_t elr_el1;
	uint64_t spsr_el1;
	uint64_t sp_el0;
	uint64_t tpidr_el0;
	uint64_t cpacr_el1;
};

struct wasm_sysregs *wasm_sysregs(void);

#define read_sysreg(r)		(wasm_sysregs()->r)
#define write_sysreg(v, r)	((void)(wasm_sysregs()->r = (uint64_t)(v)))
