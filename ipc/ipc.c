/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: ipc.c
 * Description: Portable IPC channels, wait queues, and ring buffers.
 */

/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - IPC Implementation
 * Copyright (C) 2025 Iván Rodriguez
 */

#include <ir0/ipc.h>
#include <ir0/process.h>
#include <ir0/kmem.h>
#include <ir0/oops.h>
#include <ir0/ktm/klog.h>
#include <string.h>
#include <ir0/clock.h>
#include <ir0/sched.h>
#include <ir0/spinlock.h>

/* Guards the channel table and message queues. */
static ir0_spinlock_t ipc_lock;

static ipc_channel_t *ipc_channels = NULL;  /* Linked list of all channels */
static uint32_t next_channel_id = 1;
static ipc_channel_t *ipc_channel_find_locked(uint32_t id)
{
    ipc_channel_t *channel = ipc_channels;

    while (channel) {
        if (channel->id == id)
            return channel;
        channel = channel->next;
    }
    return NULL;
}


static bool wait_queue_contains(wait_queue_t *wq, process_t *proc)
{
    wait_queue_node_t *curr;

    if (!wq || !proc)
        return false;

    curr = wq->head;
    while (curr) {
        if (curr->process == proc)
            return true;
        curr = curr->next;
    }
    return false;
}



static void wait_queue_init(wait_queue_t *wq)
{
    wq->head = NULL;
    wq->tail = NULL;
}

void wait_queue_add(wait_queue_t *wq, process_t *proc)
{
    unsigned long irq_flags;

    if (!wq || !proc)
        return;

    wait_queue_node_t *node = kmalloc(sizeof(wait_queue_node_t));
    if (!node)
        return;

    node->process = proc;
    node->next = NULL;

    irq_flags = ir0_spin_lock_irqsave(&ipc_lock);
    if (wait_queue_contains(wq, proc)) {
        /* Still queued from an earlier pass (e.g. a signal woke it). */
        process_set_sched_state(proc, PROCESS_BLOCKED);
        ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
        kfree(node);
        return;
    }

    if (!wq->head) {
        wq->head = node;
        wq->tail = node;
    } else {
        wq->tail->next = node;
        wq->tail = node;
    }

    /* Mark process as blocked */
    process_set_sched_state(proc, PROCESS_BLOCKED);
    ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
}

static process_t *wait_queue_wake_one(wait_queue_t *wq)
{
    unsigned long irq_flags;
    wait_queue_node_t *node;
    process_t *proc;

    if (!wq || !wq->head)
        return NULL;

    irq_flags = ir0_spin_lock_irqsave(&ipc_lock);
    node = wq->head;
    wq->head = node->next;
    
    if (!wq->head)
        wq->tail = NULL;

    ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
    proc = node->process;
    kfree(node);

    /* Ready outside the IRQ-off section. Exit consumes the flag. */
    if (proc)
    {
        process_set_sched_state(proc, PROCESS_READY);
        sched_add(proc);
        sched_promote(proc);
        clock_request_sched_resched();
    }

    return proc;
}

void wait_queue_wake_all(wait_queue_t *wq)
{
    unsigned long irq_flags;
    wait_queue_node_t *node;
    wait_queue_node_t *pending;

    if (!wq)
        return;

    irq_flags = ir0_spin_lock_irqsave(&ipc_lock);
    pending = wq->head;
    wq->head = NULL;
    wq->tail = NULL;
    ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);

    node = pending;
    while (node)
    {
        wait_queue_node_t *next = node->next;

        if (node->process)
        {
            process_set_sched_state(node->process, PROCESS_READY);
            sched_add(node->process);
            sched_promote(node->process);
            clock_request_sched_resched();
        }
        kfree(node);
        node = next;
    }
}

/*
 * Unlink @proc's node from @wq and return it, or NULL. Caller holds ipc_lock
 * and frees the node after dropping it.
 */
static wait_queue_node_t *wait_queue_unlink_process(wait_queue_t *wq,
                                                    process_t *proc)
{
    wait_queue_node_t *prev;
    wait_queue_node_t *cur;

    prev = NULL;
    cur = wq->head;
    while (cur)
    {
        if (cur->process == proc)
        {
            if (prev)
                prev->next = cur->next;
            else
                wq->head = cur->next;
            /* Removing the tail from a non-empty queue must retain its
             * predecessor.  Clearing it made the next enqueue dereference
             * NULL even though head still held a waiter. */
            if (wq->tail == cur)
                wq->tail = prev;
            cur->next = NULL;
            return cur;
        }
        prev = cur;
        cur = cur->next;
    }
    return NULL;
}

static void wait_queue_remove_process(wait_queue_t *wq, process_t *proc)
{
    unsigned long irq_flags;
    wait_queue_node_t *node;

    if (!wq || !proc)
        return;

    irq_flags = ir0_spin_lock_irqsave(&ipc_lock);
    node = wait_queue_unlink_process(wq, proc);
    ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
    if (node)
        kfree(node);
}

void ipc_purge_waiters_for_process(process_t *proc)
{
    unsigned long irq_flags;
    ipc_channel_t *channel;
    wait_queue_node_t *dead = NULL;
    wait_queue_node_t *node;

    if (!proc)
        return;

    /* One ipc_lock section; the unlinked nodes are freed after it. */
    irq_flags = ir0_spin_lock_irqsave(&ipc_lock);
    channel = ipc_channels;
    while (channel)
    {
        node = wait_queue_unlink_process(&channel->read_queue, proc);
        if (node)
        {
            node->next = dead;
            dead = node;
        }
        node = wait_queue_unlink_process(&channel->write_queue, proc);
        if (node)
        {
            node->next = dead;
            dead = node;
        }
        channel = channel->next;
    }
    ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
    while (dead)
    {
        node = dead->next;
        kfree(dead);
        dead = node;
    }
}

static void semaphore_init(semaphore_t *sem, int initial_count)
{
    if (!sem)
        return;

    sem->count = initial_count;
    wait_queue_init(&sem->wait_queue);
}

int ring_buffer_init(ring_buffer_t *rb, size_t size)
{
    if (!rb || size == 0)
        return -1;

    /* A channel is user-triggerable; exhaustion must fail the create path,
     * not turn an ordinary IPC allocation into a kernel panic. */
    rb->buffer = kmalloc(size);
    if (!rb->buffer)
        return -1;

    rb->size = size;
    rb->read_pos = 0;
    rb->write_pos = 0;
    rb->count = 0;

    return 0;
}

static void ring_buffer_destroy(ring_buffer_t *rb)
{
    if (!rb)
        return;

    if (rb->buffer) {
        kfree(rb->buffer);
        rb->buffer = NULL;
    }
}

static size_t ring_buffer_available_write(ring_buffer_t *rb)
{
    if (!rb)
        return 0;
    return rb->size - rb->count;
}

static size_t ring_buffer_available_read(ring_buffer_t *rb)
{
    if (!rb)
        return 0;
    return rb->count;
}

static bool ring_buffer_empty(ring_buffer_t *rb)
{
    return !rb || rb->count == 0;
}

static bool ring_buffer_full(ring_buffer_t *rb)
{
    return !rb || rb->count >= rb->size;
}

size_t ring_buffer_write(ring_buffer_t *rb, const void *data, size_t len)
{
    if (!rb || !data || len == 0)
        return 0;

    size_t available = ring_buffer_available_write(rb);
    size_t to_write = (len < available) ? len : available;

    const uint8_t *src = (const uint8_t *)data;
    for (size_t i = 0; i < to_write; i++) {
        rb->buffer[rb->write_pos] = src[i];
        rb->write_pos = (rb->write_pos + 1) % rb->size;
    }

    rb->count += to_write;
    return to_write;
}

static size_t ring_buffer_read(ring_buffer_t *rb, void *data, size_t len)
{
    if (!rb || !data || len == 0)
        return 0;

    size_t available = ring_buffer_available_read(rb);
    size_t to_read = (len < available) ? len : available;

    uint8_t *dest = (uint8_t *)data;
    for (size_t i = 0; i < to_read; i++) {
        dest[i] = rb->buffer[rb->read_pos];
        rb->read_pos = (rb->read_pos + 1) % rb->size;
    }

    rb->count -= to_read;
    return to_read;
}

/* ========================================================================== */
/* IPC CHANNEL IMPLEMENTATION                                                 */
/* ========================================================================== */

ipc_channel_t *ipc_channel_create(uint32_t id)
{
    ipc_channel_t *channel = kmalloc(sizeof(ipc_channel_t));
    if (!channel)
        return NULL;

    /* Initialize ring buffer */
    if (ring_buffer_init(&channel->rb, IPC_CHANNEL_BUFFER_SIZE) != 0) {
        kfree(channel);
        return NULL;
    }

    channel->id = id;
    channel->readers = 0;
    channel->writers = 0;

    /* Initialize semaphores:
     * - sem_read: starts at 0 (no data to read)
     * - sem_write: starts at buffer size (can write that much)
     */
    semaphore_init(&channel->sem_read, 0);
    semaphore_init(&channel->sem_write, IPC_CHANNEL_BUFFER_SIZE);

    wait_queue_init(&channel->read_queue);
    wait_queue_init(&channel->write_queue);

    channel->ref_count = 0;
    channel->next = NULL;

    klog_info_fmt("IPC", "Created IPC channel %u", id);

    return channel;
}

void ipc_channel_destroy(ipc_channel_t *channel)
{
    if (!channel)
        return;

    klog_info_fmt("IPC", "Destroying IPC channel %u", channel->id);

    /* Wake up all waiting processes */
    wait_queue_wake_all(&channel->read_queue);
    wait_queue_wake_all(&channel->write_queue);

    /* Clean up ring buffer */
    ring_buffer_destroy(&channel->rb);

    kfree(channel);
}

/**
 * Get next available channel ID
 * Scans for gaps or returns next sequential ID
 */
static uint32_t ipc_get_next_available_id(void)
{
    unsigned long irq_flags;
    /* Find next available ID by checking if ID exists */
    uint32_t candidate_id = next_channel_id;
    
    /* Try up to 65536 IDs (avoid infinite loop) */
    irq_flags = ir0_spin_lock_irqsave(&ipc_lock);
    for (uint32_t attempts = 0; attempts < 65536; attempts++)
    {
        if (ipc_channel_find_locked(candidate_id) == NULL)
        {
            /* Found available ID */
            if (candidate_id >= next_channel_id)
            {
                next_channel_id = candidate_id + 1;
            }
            ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
            return candidate_id;
        }
        candidate_id++;
    }
    
    /* Fallback: return current next_channel_id */
    candidate_id = next_channel_id++;
    ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
    return candidate_id;
}

ipc_channel_t *ipc_channel_get_or_create(uint32_t id)
{
    ipc_channel_t *channel;
    unsigned long irq_flags;
    
    irq_flags = ir0_spin_lock_irqsave(&ipc_lock);
    channel = ipc_channel_find_locked(id);
    ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
    if (channel)
        return channel;

    channel = ipc_channel_create(id);
    if (!channel)
        return NULL;

    irq_flags = ir0_spin_lock_irqsave(&ipc_lock);
    {
        ipc_channel_t *existing = ipc_channel_find_locked(id);
        if (existing) {
            ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
            ipc_channel_destroy(channel);
            return existing;
        }

        /* Add to global list */
        channel->next = ipc_channels;
        ipc_channels = channel;
        /* Update next_channel_id if this ID is >= current */
        if (id >= next_channel_id)
            next_channel_id = id + 1;
    }
    ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);

    return channel;
}

uint32_t ipc_allocate_channel_id(void)
{
    return ipc_get_next_available_id();
}

void ipc_channel_ref(ipc_channel_t *channel)
{
    unsigned long irq_flags;
    if (!channel)
        return;
    irq_flags = ir0_spin_lock_irqsave(&ipc_lock);
    channel->ref_count++;
    ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
}

void ipc_channel_unref(ipc_channel_t *channel)
{
    int destroy = 0;
    unsigned long irq_flags;

    if (!channel)
        return;

    irq_flags = ir0_spin_lock_irqsave(&ipc_lock);
    channel->ref_count--;

    /* Auto-destroy when no references left */
    if (channel->ref_count <= 0) {
        /* Remove from global list */
        if (ipc_channels == channel) {
            ipc_channels = channel->next;
        } else {
            ipc_channel_t *prev = ipc_channels;
            while (prev && prev->next != channel)
                prev = prev->next;
            if (prev)
                prev->next = channel->next;
        }
        destroy = 1;
    }
    ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
    if (destroy)
        ipc_channel_destroy(channel);
}

/*
 * Enqueue, then look again before sleeping. The channel critical section is
 * only irq-save, so a peer can fill the ring and wake an empty queue in the
 * gap between unlock and wait_queue_add. Rechecking after the enqueue catches
 * that wakeup; otherwise the sleeper blocks with data already queued.
 */
void (*ipc_sleep_recheck_probe)(ipc_channel_t *channel);

static void ipc_channel_sleep(ipc_channel_t *channel, wait_queue_t *wq,
			      int for_read)
{
	unsigned long irq_flags;
	int proceed;

	wait_queue_add(wq, process_get_current());
	if (ipc_sleep_recheck_probe)
		ipc_sleep_recheck_probe(channel);

	irq_flags = ir0_spin_lock_irqsave(&ipc_lock);
	if (for_read)
		proceed = !ring_buffer_empty(&channel->rb) || channel->writers <= 0;
	else
		proceed = !ring_buffer_full(&channel->rb) || channel->readers <= 0;
	ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);

	if (proceed)
	{
		wait_queue_remove_process(wq, process_get_current());
		process_set_sched_state(process_get_current(), PROCESS_READY);
		return;
	}
	if (process_get_current()->state == PROCESS_BLOCKED)
		schedule();
}

ssize_t ipc_channel_read(ipc_channel_t *channel, void *buf, size_t count)
{
    size_t bytes_read = 0;
    unsigned long irq_flags;

    if (!channel || !buf || count == 0)
        return -1;

    if (!process_get_current())
        return -1;

    channel->readers++;

    for (;;)
    {
        irq_flags = ir0_spin_lock_irqsave(&ipc_lock);

        if (!ring_buffer_empty(&channel->rb))
        {
            bytes_read = ring_buffer_read(&channel->rb, buf, count);
            ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
            if (bytes_read > 0)
                wait_queue_wake_one(&channel->write_queue);
            break;
        }

        if (channel->writers <= 0)
        {
            ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
            break;
        }

        ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
        ipc_channel_sleep(channel, &channel->read_queue, 1);
    }

    channel->readers--;

    return (ssize_t)bytes_read;
}

ssize_t ipc_channel_write(ipc_channel_t *channel, const void *buf, size_t count)
{
    size_t bytes_written = 0;
    unsigned long irq_flags;

    if (!channel || !buf || count == 0)
        return -1;

    if (!process_get_current())
        return -1;

    channel->writers++;

    for (;;)
    {
        irq_flags = ir0_spin_lock_irqsave(&ipc_lock);

        if (!ring_buffer_full(&channel->rb))
        {
            bytes_written = ring_buffer_write(&channel->rb, buf, count);
            ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
            if (bytes_written > 0)
                wait_queue_wake_one(&channel->read_queue);
            break;
        }

        if (channel->readers <= 0)
        {
            ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
            break;
        }

        ir0_spin_unlock_irqrestore(&ipc_lock, irq_flags);
        ipc_channel_sleep(channel, &channel->write_queue, 0);
    }

    channel->writers--;

    return (ssize_t)bytes_written;
}

/* ========================================================================== */
/* IPC INITIALIZATION                                                         */
/* ========================================================================== */

int ipc_init(void)
{
    klog_info("IPC", "Initializing IPC subsystem");
    ipc_channels = NULL;
    next_channel_id = 1;
    return 0;
}
