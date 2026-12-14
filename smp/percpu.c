/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Per-CPU areas: one struct ir0_cpu_local per possible CPU, the same code
 * on UP (NR_CPUS == 1) and SMP. The ISA hooks cpu_local() and
 * cpu_local_install() reach the running CPU's area through its per-CPU
 * register; this file owns the storage and the generic accessors.
 */

#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/percpu.h>
#include <ir0/spinlock.h>
#include <config.h>

static struct ir0_cpu_local cpu_areas[NR_CPUS];

struct ir0_cpu_local *cpu_local_by_id(unsigned int cpu)
{
	if (cpu >= NR_CPUS || !cpu_is_possible(cpu))
		return NULL;
	return &cpu_areas[cpu];
}

void percpu_init_boot(void)
{
	struct ir0_cpu_local *cpu = &cpu_areas[0];

	cpu->self = cpu;
	cpu->logical_id = 0;
	cpu_local_install(cpu);
}

void percpu_init_secondary(unsigned int cpu)
{
	struct ir0_cpu_local *area = &cpu_areas[cpu < NR_CPUS ? cpu : 0];

	area->self = area;
	area->logical_id = cpu;
	cpu_local_install(area);
}

unsigned int cpu_id(void)
{
	return cpu_local()->logical_id;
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
