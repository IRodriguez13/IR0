/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: event_ring.c
 * Description: Typed KTM event ring + legacy string wrappers + consumer.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ktm_internal.h>
#include <ktm.h>
#include <config.h>
#include <ir0/atomic.h>
#include <ir0/cpu.h>
#include <ir0/process_introspect.h>
#include <ir0/timekeeping.h>
#include <ir0/ktm/klog.h>
#include <ir0/ktm/deferred.h>
#include <string.h>

/*
 * 64 KiB of static ring (64 B/event). Sized against the observed worst case:
 * an idle shell ping-pongs BLOCK/WAKE once per tick, which flushed a
 * 256-entry ring in well under a second and left a failure dump showing only
 * scheduler churn — the pipe history that explains the failure was already
 * overwritten.
 */
#define KTM_EVENT_RING_CAP 1024

/* Widest event type + slack; the last slot absorbs anything beyond it. */
#define KTM_DUMP_TYPE_MAX 64

#define KTM_SLOT_BUSY 1U
#define KTM_SLOT_TAG(index) (((uint32_t)(index) + 1U) << 1)

static ktm_event_t g_ring[KTM_EVENT_RING_CAP];
/* Static, not on the stack: dumps run from crash paths with little headroom. */
static uint8_t g_dump_selected[KTM_EVENT_RING_CAP / 8];
static uint16_t g_dump_type_count[KTM_DUMP_TYPE_MAX];
/*
 * Next write index. Events come from any context, some with a runqueue
 * locked, so a writer claims its slot with the increment and takes no lock.
 */
static atomic_t g_head;
/*
 * What each slot holds, as KTM_SLOT_TAG(index) of its event: the index plus
 * one, shifted, with KTM_SLOT_BUSY set while a writer fills it. A writer
 * takes the slot only from an older event that nobody writes; a writer the
 * ring has overtaken by a whole turn drops its event, as the ring would have
 * written over it anyway. A reader copies the event and looks again: the
 * same tag, not busy, before and after means the copy is whole and is the
 * event it wanted (a seqcount per slot).
 */
static atomic_t g_published[KTM_EVENT_RING_CAP];
static uint32_t g_tail; /* next read index, for the one reader */
static ktm_context_t *g_ctx;

ktm_context_t *ktm_current_context(void)
{
	return g_ctx;
}

void ktm_set_current_context(ktm_context_t *ctx)
{
	g_ctx = ctx;
}

#if defined(CONFIG_KTM_EVENTS) && CONFIG_KTM_EVENTS

/* The tag of the slot of event @index, busy bit included. */
static uint32_t ktm_slot_published(uint32_t index)
{
	return (uint32_t)atomic_read_acquire(
		&g_published[index % KTM_EVENT_RING_CAP]);
}

/* Copy event @index to @dst. False: not written yet, or written over. */
static bool ktm_event_get(uint32_t index, ktm_event_t *dst)
{
	if (ktm_slot_published(index) != KTM_SLOT_TAG(index))
		return false;
	*dst = g_ring[index % KTM_EVENT_RING_CAP];
	smp_rmb();
	return ktm_slot_published(index) == KTM_SLOT_TAG(index);
}

/*
 * Mark the slot of event @head busy. False when another writer fills it or
 * it already holds a newer event: this one is lost to the ring.
 */
static bool ktm_slot_claim(atomic_t *published, uint32_t head)
{
	uint32_t want = KTM_SLOT_TAG(head);
	uint32_t old = (uint32_t)atomic_read(published);

	for (;;)
	{
		uint32_t seen;

		if (old & KTM_SLOT_BUSY)
			return false;
		if (old != 0 && (int32_t)(want - old) <= 0)
			return false;
		seen = (uint32_t)atomic_cmpxchg(published, (int)old,
						(int)(want | KTM_SLOT_BUSY));
		if (seen == old)
			return true;
		old = seen;
	}
}

#endif

static int32_t ktm_current_pid(void)
{
	return ir0_proc_current_pid();
}

void ktm_event_emit4(uint16_t type, uint16_t subsystem,
		     uint64_t arg0, uint64_t arg1, uint64_t arg2, uint64_t arg3)
{
	ktm_event_t *slot;
	atomic_t *published;
	uint32_t head;

#if !(defined(CONFIG_KTM_EVENTS) && CONFIG_KTM_EVENTS)
	(void)type;
	(void)subsystem;
	(void)arg0;
	(void)arg1;
	(void)arg2;
	(void)arg3;
	(void)slot;
	(void)published;
	(void)head;
#else
	/* The flight recorder keeps every event, even one the ring loses. */
	KTM_FLIGHT((uint16_t)type, (uint32_t)arg0, (uint32_t)arg1,
		   (uint32_t)arg2, (uint32_t)arg3);
	head = (uint32_t)atomic_fetch_add(1, &g_head);
	slot = &g_ring[head % KTM_EVENT_RING_CAP];
	published = &g_published[head % KTM_EVENT_RING_CAP];
	if (!ktm_slot_claim(published, head))
		return;
	smp_wmb();
	slot->sequence = (uint64_t)head + 1U;
	slot->timestamp = ktime_get_ns();
	slot->cpu = cpu_id();
	slot->pid = ktm_current_pid();
	slot->type = type;
	slot->subsystem = subsystem;
	slot->arg0 = arg0;
	slot->arg1 = arg1;
	slot->arg2 = arg2;
	slot->arg3 = arg3;
	atomic_set_release(published, (int)KTM_SLOT_TAG(head));
#endif
}

int ktm_event_pending(void)
{
#if defined(CONFIG_KTM_EVENTS) && CONFIG_KTM_EVENTS
	return (uint32_t)atomic_read(&g_head) != g_tail;
#else
	return 0;
#endif
}

void ktm_event_ring_reset_cursor(void)
{
	g_tail = (uint32_t)atomic_read(&g_head);
}

void ktm_event_ring_dump(size_t max_events, uint32_t subsys_mask)
{
#if !(defined(CONFIG_KTM_EVENTS) && CONFIG_KTM_EVENTS)
	(void)max_events;
	(void)subsys_mask;
#else
	uint32_t stored;
	uint32_t first;
	uint32_t i;
	uint32_t matched = 0;
	uint32_t selected = 0;
	uint32_t quota;
	ktm_event_t ev;
	const ktm_event_t *e = &ev;

	/*
	 * Turn rows recorded from paths too hot to emit into real events
	 * before walking the ring, so a dump shows both in one timeline.
	 */
	ktm_deferred_flush();

	/*
	 * Walks backwards from the write head instead of the consumer cursor:
	 * the point of a dump is the history leading up to a failure, which is
	 * usually already consumed (or never was, on a path with no consumer).
	 * Ordering bugs across two tasks — a wake published before the sleeper
	 * blocks, a pipe end released while a reader waits — are invisible in
	 * interleaved printf logs but obvious in sequence order here.
	 */
	first = (uint32_t)atomic_read(&g_head);
	stored = first < KTM_EVENT_RING_CAP ? first : KTM_EVENT_RING_CAP;
	first -= stored;

	for (i = 0; i < stored; i++)
	{
		if (!ktm_event_get(first + i, &ev))
			continue;
		if (!subsys_mask || (subsys_mask & (1u << e->subsystem)))
			matched++;
	}

	/*
	 * Select newest-first under a per-type quota.
	 *
	 * Taking the newest N outright makes the dump useless whenever one
	 * type dominates (ktm_deferred_flush() above replays its backlog at the
	 * head), pushing out the page faults and pipe transitions that explain
	 * a crash.
	 * Capping each type keeps room for the rare events, which are the
	 * informative ones. A second pass backfills from whatever is left so a
	 * quiet ring still fills the budget.
	 */
	if (max_events == 0 || max_events > KTM_EVENT_RING_CAP)
		max_events = KTM_EVENT_RING_CAP;
	quota = (uint32_t)max_events / 4;
	if (quota < 2)
		quota = 2;

	memset(g_dump_selected, 0, sizeof(g_dump_selected));
	memset(g_dump_type_count, 0, sizeof(g_dump_type_count));

	for (i = stored; i-- > 0 && selected < max_events;)
	{
		uint16_t t;

		if (!ktm_event_get(first + i, &ev))
			continue;
		t = e->type;
		if (subsys_mask && !(subsys_mask & (1u << e->subsystem)))
			continue;
		if (t >= KTM_DUMP_TYPE_MAX)
			t = KTM_DUMP_TYPE_MAX - 1;
		if (g_dump_type_count[t] >= quota)
			continue;
		g_dump_type_count[t]++;
		g_dump_selected[i >> 3] |= (uint8_t)(1u << (i & 7));
		selected++;
	}

	for (i = stored; i-- > 0 && selected < max_events;)
	{
		if (!ktm_event_get(first + i, &ev))
			continue;
		if (subsys_mask && !(subsys_mask & (1u << e->subsystem)))
			continue;
		if (g_dump_selected[i >> 3] & (1u << (i & 7)))
			continue;
		g_dump_selected[i >> 3] |= (uint8_t)(1u << (i & 7));
		selected++;
	}

	klog_notice_fmt("KTM",
			"KTM_RING_BEGIN stored=%x match=%x shown=%x mask=%x\n",
			(unsigned)stored, (unsigned)matched,
			(unsigned)selected, (unsigned)subsys_mask);
	for (i = 0; i < stored; i++)
	{
		if (!(g_dump_selected[i >> 3] & (1u << (i & 7))) ||
		    !ktm_event_get(first + i, &ev))
			continue;

		klog_notice_fmt("KTM",
			       "KTM_EV seq=%x ns=%llx cpu=%x pid=%x t=%x sub=%x a0=%llx a1=%llx a2=%llx a3=%llx\n",
			       (unsigned)e->sequence,
			       (unsigned long long)e->timestamp,
			       (unsigned)e->cpu, (unsigned)e->pid,
			       (unsigned)e->type, (unsigned)e->subsystem,
			       (unsigned long long)e->arg0,
			       (unsigned long long)e->arg1,
			       (unsigned long long)e->arg2,
			       (unsigned long long)e->arg3);
	}
	klog_notice_fmt("KTM", "KTM_RING_END\n");
#endif
}

int ktm_event_copy_out(ktm_event_t *dst, size_t max_events)
{
	size_t n = 0;

	if (!dst || max_events == 0)
		return 0;
#if !(defined(CONFIG_KTM_EVENTS) && CONFIG_KTM_EVENTS)
	(void)dst;
	(void)max_events;
	return 0;
#else
	uint32_t head;

	head = (uint32_t)atomic_read(&g_head);
	/* The oldest ones were written over. */
	if (head - g_tail > KTM_EVENT_RING_CAP)
		g_tail = head - KTM_EVENT_RING_CAP;
	while (n < max_events && g_tail != head)
	{
		if (ktm_event_get(g_tail, &dst[n]))
			n++;
		else if ((uint32_t)atomic_read(&g_head) - g_tail <=
			 KTM_EVENT_RING_CAP)
			break; /* Its writer has not finished: next time. */
		g_tail++;
	}
	return (int)n;
#endif
}

#if defined(CONFIG_KTM_EVENTS) && CONFIG_KTM_EVENTS

void ktm_event_emit(const char *tag)
{
	klog_debug_fmt("KTM", "[KTM][EV] %s", tag ? tag : "(null)");
	ktm_event_emit4(KTM_EVENT_INFO, KTM_SUBSYS_CORE, 0, 0, 0, 0);
	ktm_transport_emit("EV", tag ? tag : "(null)", NULL);
}

void ktm_event_emit_pid(const char *tag, uint32_t pid)
{
	klog_debug_fmt("KTM", "[KTM][EV] %s pid=%x", tag ? tag : "(null)",
		       (unsigned)pid);
	ktm_event_emit4(KTM_EVENT_INFO, KTM_SUBSYS_CORE, pid, 0, 0, 0);
	ktm_transport_emit("EV", tag ? tag : "(null)", NULL);
}

#endif /* CONFIG_KTM_EVENTS */
