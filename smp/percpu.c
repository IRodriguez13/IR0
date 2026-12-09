/* SPDX-License-Identifier: GPL-3.0-only */
/** IR0 UP per-CPU storage; SMP allocation and ISA lookup land later. */

#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/percpu.h>
#include <ir0/spinlock.h>
#include <config.h>

#if defined(CONFIG_SMP) && CONFIG_SMP
#error "percpu: SMP storage backend not implemented"
#endif

static struct ir0_cpu_local boot_cpu;

struct ir0_cpu_local *cpu_local_by_id(unsigned int cpu)
{
	if (!cpu_is_possible(cpu))
		return NULL;
	boot_cpu.logical_id = 0;
	return &boot_cpu;
}

struct ir0_cpu_local *cpu_local(void)
{
	return cpu_local_by_id(cpu_id());
}

void cpu_local_set_current_task(struct task *task)
{
	cpu_local()->current_task = task;
}

void cpu_local_set_kernel_stack(uintptr_t stack_top)
{
	cpu_local()->kernel_stack_top = stack_top;
}

void cpu_local_irq_enter(void)
{
	struct ir0_cpu_local *cpu = cpu_local();
	cpu->irq_depth++;
	cpu->interrupts++;
}

int cpu_local_irq_leave(void)
{
	struct ir0_cpu_local *cpu = cpu_local();

	if (cpu->irq_depth == 0)
		return -EINVAL;
	cpu->irq_depth--;
	return 0;
}

/*
 * The IRQ entry publishes the interrupted frame around irq_dispatch() so a
 * handler that needs it (the tick saving user context) can read it. Returns
 * the previous frame; nested entries restore it on the way out.
 */
void *cpu_local_set_irq_frame(void *frame)
{
	struct ir0_cpu_local *cpu = cpu_local();
	void *old = cpu->irq_frame;

	cpu->irq_frame = frame;
	return old;
}

void *cpu_local_irq_frame(void)
{
	return cpu_local()->irq_frame;
}

/*
 * Every switch passes here with only the rq lock (D1) held: Linux
 * schedule_debug() makes a spinlock held across the switch fatal.
 */
void cpu_local_note_context_switch(void)
{
	ir0_spin_assert_none_held();
	cpu_local()->context_switches++;
}
