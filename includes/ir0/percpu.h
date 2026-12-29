/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <ir0/atomic.h>
#include <asm/percpu.h>

struct task;
struct process;
struct ir0_spinlock;

/* Locks held on one CPU, outermost first (lock-order checker). */
#define IR0_LOCK_STACK_DEPTH 16U

struct ir0_held_locks
{
	unsigned int depth;
	const struct ir0_spinlock *lock[IR0_LOCK_STACK_DEPTH];
};

/* CPU time buckets of one CPU, in ticks (Linux enum cpu_usage_stat). */
enum cpu_usage_stat
{
	CPUTIME_USER,
	CPUTIME_SYSTEM,
	CPUTIME_IDLE,
	NR_STATS,
};

struct ir0_cpu_local
{
	/* First member: an ISA may find the area with one register-relative load. */
	struct ir0_cpu_local *self;
	/*
	 * Fixed offsets too: the syscall entry loads the running task's kernel
	 * stack and keeps the user stack pointer before it has a stack.
	 */
	uintptr_t kernel_stack_top;
	uintptr_t entry_scratch;
	unsigned int logical_id;
	struct task *current_task;
	/* This CPU's idle task (Linux rq->idle per CPU), set by fork_idle(). */
	struct process *idle;
	/* Local timer interrupts taken on this CPU (Linux irq_stat LOC). */
	uint64_t local_timer_ticks;
	/* IPIs taken on this CPU (Linux irq_stat RES and CAL). */
	uint64_t resched_ipis;
	uint64_t call_function_ipis;
	unsigned int irq_depth;
	uint64_t context_switches;
	/* Every interrupt taken on this CPU, local timer included. */
	uint64_t interrupts;
	/* Ticks charged by mode (Linux kcpustat_cpu()); see account_process_tick(). */
	uint64_t cpustat[NR_STATS];
	/* ktime up to which its ticks are counted; see tick_elapsed(). */
	uint64_t tick_counted_ns;
	/* Ticks into the running task's quantum. */
	unsigned int quantum_ticks;
	/*
	 * ktime the local timer is set for; see tick_program(). Other CPUs
	 * read it to know whether to interrupt this one.
	 */
	atomic64_t next_event_ns;
	void *irq_frame;	/* opaque ISA frame of the IRQ being handled */
	/* Set by sched_start_cpu(): what runs here is a task (Linux init_task). */
	int sched_has_running_context;
	/*
	 * Switch in flight on this CPU: prepare_task_switch() records the task
	 * switching out, finish_task_switch() on the resumed side checks it
	 * against switch_to()'s "last" and clears it.
	 */
	atomic_t switch_pending;
	/* Root loaded here, for TLB shootdowns (mm/paging/tlb_sync.c). */
	atomic64_t active_root;
	struct task *switch_prev;
	/* The readers of <ir0/rcupdate.h> open here; tasks do not leave in one. */
	unsigned int rcu_nesting;
	struct ir0_held_locks held_locks;
};

/*
 * One area per possible CPU (NR_CPUS, 1 on UP), reached through the ISA's
 * per-CPU register: cpu_local() and cpu_local_install() are the ISA hooks
 * (<asm/percpu.h>). percpu_init_boot() installs the boot
 * CPU's area; kmain() calls it first, before anything takes a lock.
 */
void cpu_local_install(struct ir0_cpu_local *cpu);
void percpu_init_boot(void);
/* On an AP, before anything touches cpu_local(): install area @cpu. */
void percpu_init_secondary(unsigned int cpu);
struct ir0_cpu_local *cpu_local_by_id(unsigned int cpu);
void cpu_local_set_current_task(struct task *task);
void cpu_local_set_kernel_stack(uintptr_t stack_top);
void cpu_local_irq_enter(void);
int cpu_local_irq_leave(void);
void *cpu_local_set_irq_frame(void *frame);
void *cpu_local_irq_frame(void);
void cpu_local_note_context_switch(void);

/* The logical id of this CPU. */
static inline unsigned int cpu_id(void)
{
	return cpu_local()->logical_id;
}
