/* SPDX-License-Identifier: GPL-3.0-only */
#include "test_harness.h"
#include <ir0/errno.h>
#include <ir0/percpu.h>

void test_percpu_up_contract(void)
{
	struct ir0_cpu_local *cpu = cpu_local();
	struct task *saved_task;
	int task_marker;

	TEST_BEGIN("percpu UP storage and nesting contract");
	ASSERT(cpu != NULL);
	ASSERT(cpu == cpu_local_by_id(0));
	ASSERT(cpu_local_by_id(1) == NULL);
	saved_task = cpu->current_task;
	cpu_local_set_current_task((struct task *)&task_marker);
	ASSERT(cpu->current_task == (struct task *)&task_marker);
	/* The marker lives on this stack: later tests must not see it. */
	cpu_local_set_current_task(saved_task);
	cpu_local_set_kernel_stack(0x12345000U);
	ASSERT(cpu->kernel_stack_top == 0x12345000U);
	ASSERT(cpu_local_irq_leave() == -EINVAL);
	cpu_local_irq_enter();
	ASSERT(cpu->irq_depth == 1);
	cpu_local_irq_enter();
	ASSERT(cpu->irq_depth == 2);
	ASSERT(cpu->interrupts == 2);
	ASSERT(cpu_local_irq_leave() == 0);
	ASSERT(cpu->irq_depth == 1);
	ASSERT(cpu_local_irq_leave() == 0);
	ASSERT(cpu->irq_depth == 0);
	cpu_local_note_context_switch();
	ASSERT(cpu->context_switches == 1);
	TEST_END();

	TEST_BEGIN("percpu IRQ frame nests");
	{
		int outer;
		int inner;

		ASSERT(cpu_local_irq_frame() == NULL);
		ASSERT(cpu_local_set_irq_frame(&outer) == NULL);
		ASSERT(cpu_local_set_irq_frame(&inner) == &outer);
		ASSERT(cpu_local_irq_frame() == &inner);
		ASSERT(cpu_local_set_irq_frame(&outer) == &inner);
		ASSERT(cpu_local_set_irq_frame(NULL) == &outer);
		ASSERT(cpu_local_irq_frame() == NULL);
	}
	TEST_END();
}
