/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include "host.h"

#include <asm/sysreg.h>
#include <config.h>
#include <ir0/boot_memory.h>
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
/* share.c: start the 9P client when the host has a folder. */
int wasm_share_init(void);
/* console.c: typed bytes, from the host to the tty. */
void wasm_console_poll(void);
/* display.c: the linear screen the host shows. */
void wasm_fb_fill_snapshot(struct ir0_boot_framebuffer *fb);
/* input.c: keyboard and pointer, after the input handlers. */
int wasm_input_init(void);
void wasm_input_poll(void);

/* irq.c: is there an interrupt for this CPU; take them, with a program's
 * @frame or, of the kernel, NULL. Interrupts are off. */
int wasm_irq_pending(void);
void wasm_irq_run(void *frame);
/* Take what is pending, if interrupts are on. */
void wasm_irq_poll(void);
