/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — The KTM rings with several CPUs writing
 *
 * File: ktm_ring_stress.c
 * Description: Threads of the host are the CPUs. Each event says the same in
 *              every field, so one read while it is written is seen.
 */

#include <ir0/ktm/event.h>
#include <ir0/percpu.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>

#define WRITERS 6
#define READS 400000

static _Thread_local struct ir0_cpu_local area;
static _Atomic int stop;

struct ir0_cpu_local *cpu_local(void)
{
	return &area;
}

int32_t ir0_proc_current_pid(void)
{
	return (int32_t)cpu_id();
}

uint64_t ktime_get_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void ktm_deferred_flush(void)
{
}

void ktm_flight_record(uint16_t type, uint32_t a0, uint32_t a1, uint32_t a2,
		       uint32_t a3)
{
	(void)type;
	(void)a0;
	(void)a1;
	(void)a2;
	(void)a3;
}

static void *writer(void *arg)
{
	uint64_t n;

	area.logical_id = (unsigned int)(uintptr_t)arg;
	for (n = cpu_id(); !stop; n += WRITERS + 1)
		ktm_event_emit4((uint16_t)cpu_id(), KTM_SUBSYS_CORE, n, n, n, n);
	return NULL;
}

int main(void)
{
	pthread_t threads[WRITERS];
	ktm_event_t ev[16];
	uint64_t start = ktime_get_ns();
	uint64_t last = 0;
	long torn = 0;
	long misplaced = 0;
	long bad_time = 0;
	long seen = 0;

	for (uintptr_t i = 0; i < WRITERS; i++)
		pthread_create(&threads[i], NULL, writer, (void *)(i + 1));
	while (seen < READS)
	{
		int n = ktm_event_copy_out(ev, 16);

		for (int i = 0; i < n; i++, seen++)
		{
			const ktm_event_t *e = &ev[i];

			torn += e->arg0 != e->arg1 || e->arg0 != e->arg2 ||
				e->arg0 != e->arg3 || e->cpu != e->type ||
				e->arg0 % (WRITERS + 1) != e->cpu;
			misplaced += e->sequence <= last;
			last = e->sequence;
			bad_time += e->timestamp < start ||
				    e->timestamp > ktime_get_ns();
		}
	}
	stop = 1;
	for (int i = 0; i < WRITERS; i++)
		pthread_join(threads[i], NULL);
	printf("ktm_ring_stress: %ld events, torn %ld, out of order %ld, not a time %ld\n",
	       seen, torn, misplaced, bad_time);
	return torn || misplaced || bad_time;
}
