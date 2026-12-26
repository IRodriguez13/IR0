/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include "host.h"

#include <asm/sysreg.h>
#include <config.h>
#include <kw_emu.h>
#include <stdint.h>

/* What the files of arch/wasm share. */

struct ir0_cpu_local;

/*
 * One CPU: a worker, with an instance of the module of its own on the memory
 * all of them share. The emulator's registers are the machine's: the vector
 * ones hold those of the current task while it is in the kernel too.
 */
struct wasm_cpu
{
	struct wasm_cpu_shared shared;
	int32_t irqs_on;
	struct ir0_cpu_local *local;
	struct wasm_sysregs sysregs;
	struct kw_regs regs;
	struct kw_cpu *emulator;
	uintptr_t root;		/* of the tables it walks */
};

struct wasm_cpu *this_wasm_cpu(void);

/* mm.c: the emulator of this CPU, on the kernel's root. */
void wasm_emulator_init(void);
/* disk.c: register the disks the host has. */
int wasm_disks_init(void);

/* irq.c: is there an interrupt for this CPU; take them, with a program's
 * @frame or, of the kernel, NULL. Interrupts are off. */
int wasm_irq_pending(void);
void wasm_irq_run(void *frame);
/* Take what is pending, if interrupts are on. */
void wasm_irq_poll(void);
