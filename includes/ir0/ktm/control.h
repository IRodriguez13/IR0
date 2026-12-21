/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - KTM control
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: control.h
 * Description: The requests to KTM, and the links that bring them from
 *              outside of the machine.
 */

#pragma once

#include <ir0/ktm/event.h>
#include <stddef.h>
#include <stdint.h>

/* Bytes that go with @request (KTM_IOC_*) and come back, or -ENOTTY. */
int ktm_control_size(uint32_t request);
/* Do @request on @arg, of that size, in kernel memory. */
int64_t ktm_control(uint32_t request, void *arg);
/* Up to @max events of the ring, taken from it: how many. */
int ktm_control_take(ktm_event_t *events, size_t max);

/*
 * A way for a tool outside of the machine to make requests, in the messages
 * of <ir0/ktm/uapi.h>. Both transfer all of @len or fail, and wait.
 */
struct ktm_link
{
	const char *name;
	int (*receive)(void *buf, size_t len);
	int (*send)(const void *buf, size_t len);
};

/* One link; -EBUSY when there is one. */
int ktm_link_register(const struct ktm_link *link);
/*
 * Boot, before init: answer the link, if there is one, until the other side
 * closes it (Linux kgdbwait).
 */
void ktm_link_serve(void);
