/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - KTM control
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: control.c
 * Description: The requests of <ir0/ktm/uapi.h>, on memory of the kernel.
 *              /dev/ktm and the links bring them here.
 */

#include <config.h>
#include <ir0/errno.h>
#include <ir0/ktm/control.h>
#include <ir0/ktm/klog.h>
#include <ir0/ktm/ktm.h>
#include <ir0/ktm/uapi.h>
#include <ir0/mutex.h>
#include <string.h>

/* What a message of a link carries at most: these many events, or a request. */
#define KTM_LINK_EVENTS 16

/* A scenario, a check, the reader of the ring: one at a time. */
static DEFINE_MUTEX(ktm_control_mutex);

static const struct ktm_link *control_link;

int ktm_control_take(ktm_event_t *events, size_t max)
{
	int n;

	mutex_lock(&ktm_control_mutex);
	n = ktm_event_copy_out(events, max);
	mutex_unlock(&ktm_control_mutex);
	return n;
}

int ktm_control_size(uint32_t request)
{
	switch (request)
	{
	case KTM_IOC_RUN_SCENARIO:
		return sizeof(ktm_user_scenario_t);
	case KTM_IOC_RUN_INVARIANTS:
		return sizeof(ktm_user_invariants_t);
	case KTM_IOC_TAKE_SNAPSHOT:
		return sizeof(ktm_ioc_snapshot_t);
	case KTM_IOC_CONFIG_FAULT:
		return sizeof(ktm_user_fault_t);
	case KTM_IOC_GET_CAPS:
		return sizeof(ktm_user_caps_t);
	case KTM_IOC_USER_EVENT:
		return sizeof(ktm_user_event_t);
	case KTM_IOC_RESET:
		return 0;
	default:
		return -ENOTTY;
	}
}

static int64_t ktm_control_run_scenario(ktm_user_scenario_t *sc)
{
	int ret;

	sc->name[sizeof(sc->name) - 1] = '\0';
	ret = ktm_scenario_run(sc->name);
	sc->result = ret;
	return ret < 0 ? ret : 0;
}

static int64_t ktm_control_run_invariants(ktm_user_invariants_t *inv)
{
	int ret;

	ret = ktm_invariants_run(inv->mask ? inv->mask : KTM_INV_ALL);
	inv->result = ret;
	return ret < 0 ? ret : 0;
}

static int64_t ktm_control_take_snapshot(ktm_ioc_snapshot_t *ioc)
{
	ktm_system_snapshot_t snap;

	if (ktm_snapshot_take(&snap) != 0)
		return -EIO;
	ioc->total_frames = snap.total_frames;
	ioc->used_frames = snap.used_frames;
	ioc->free_frames = snap.free_frames;
	ioc->processes = snap.processes;
	ioc->zombies = snap.zombies;
	ioc->open_fds = snap.open_fds;
	ioc->pipes = snap.pipes;
	return 0;
}

static int64_t ktm_control_config_fault(ktm_user_fault_t *fault)
{
	int ret;

#if !(defined(CONFIG_KTM_FAULT) && CONFIG_KTM_FAULT)
	(void)fault;
	(void)ret;
	return -ENOTSUPP;
#else
	fault->name[sizeof(fault->name) - 1] = '\0';
	if (fault->seed)
		ktm_fault_seed(fault->seed);
	ret = ktm_fault_configure(fault->name, (ktm_fault_mode_t)fault->mode,
				  fault->value);
	return ret < 0 ? -EINVAL : 0;
#endif
}

static int64_t ktm_control_get_caps(ktm_user_caps_t *caps)
{
	memset(caps, 0, sizeof(*caps));
	caps->version = KTM_UAPI_VERSION;
	caps->caps = KTM_CAP_USERDEV;
#if defined(CONFIG_KTM_EVENTS) && CONFIG_KTM_EVENTS
	caps->caps |= KTM_CAP_EVENTS;
#endif
#if defined(CONFIG_KTM_TEST) && CONFIG_KTM_TEST
	caps->caps |= KTM_CAP_TEST;
#endif
#if defined(CONFIG_KTM_FAULT) && CONFIG_KTM_FAULT
	caps->caps |= KTM_CAP_FAULT;
#endif
	return 0;
}

static int64_t ktm_control_user_event(ktm_user_event_t *uev)
{
	const char *label;
	uint16_t type;
	uint16_t subsys;

	uev->name[sizeof(uev->name) - 1] = '\0';
	label = uev->name[0] ? uev->name : "user";
	type = (uint16_t)uev->type;
	subsys = (uint16_t)(uev->subsystem ? uev->subsystem : KTM_SUBSYS_TEST);

	ktm_event_emit4(type, subsys, uev->arg0, uev->arg1, uev->arg2, uev->arg3);

	if (type == KTM_EVENT_CASE_BEGIN || type == KTM_UAPI_EVENT_CASE_BEGIN)
	{
		ktm_transport_emit("TEST_BEGIN", label, NULL);
		return 0;
	}
	if (type == KTM_EVENT_CASE_END || type == KTM_UAPI_EVENT_CASE_END)
	{
		if (uev->arg0 == 0)
		{
			ktm_transport_emit("TEST_END", label, "PASS");
			ktm_transport_suite_end(1, 0);
			/* Contiguous host autokill tag (userspace write may fragment). */
			klog_smoke("KTM_USERDEV_OK");
		}
		else
		{
			ktm_transport_emit("TEST_END", label, "FAIL");
			ktm_transport_suite_end(0, 1);
			klog_smoke("KTM_USERDEV_FAIL");
		}
		return 0;
	}
	if (type == KTM_EVENT_USER_ASSERT || type == KTM_UAPI_EVENT_USER_ASSERT ||
	    type == KTM_EVENT_ASSERT_PASS || type == KTM_EVENT_ASSERT_FAIL)
	{
		if (uev->arg0)
			ktm_transport_emit("ASSERT_PASS", label, NULL);
		else
			ktm_transport_emit("ASSERT_FAIL", label, NULL);
		return 0;
	}
	if (type == KTM_EVENT_CHECKPOINT)
	{
		ktm_transport_emit("CHECKPOINT", label, NULL);
		return 0;
	}
	ktm_transport_emit("USER_EVENT", label, NULL);
	return 0;
}

static int64_t ktm_control_locked(uint32_t request, void *arg)
{
	switch (request)
	{
	case KTM_IOC_RUN_SCENARIO:
		return ktm_control_run_scenario(arg);
	case KTM_IOC_RUN_INVARIANTS:
		return ktm_control_run_invariants(arg);
	case KTM_IOC_TAKE_SNAPSHOT:
		return ktm_control_take_snapshot(arg);
	case KTM_IOC_CONFIG_FAULT:
		return ktm_control_config_fault(arg);
	case KTM_IOC_RESET:
		ktm_suite_reset();
		return 0;
	case KTM_IOC_GET_CAPS:
		return ktm_control_get_caps(arg);
	case KTM_IOC_USER_EVENT:
		return ktm_control_user_event(arg);
	default:
		return -ENOTTY;
	}
}

int64_t ktm_control(uint32_t request, void *arg)
{
	int64_t ret;

	mutex_lock(&ktm_control_mutex);
	ret = ktm_control_locked(request, arg);
	mutex_unlock(&ktm_control_mutex);
	return ret;
}

int ktm_link_register(const struct ktm_link *link)
{
	if (!link || !link->receive || !link->send)
		return -EINVAL;
	if (control_link)
		return -EBUSY;
	control_link = link;
	return 0;
}

static int link_answer(int64_t result, const void *data, size_t len)
{
	struct ktm_link_reply reply;
	int ret;

	reply.result = (int32_t)result;
	reply.length = (uint32_t)len;
	ret = control_link->send(&reply, sizeof(reply));
	return ret == 0 && len ? control_link->send(data, len) : ret;
}

void ktm_link_serve(void)
{
	static union
	{
		ktm_event_t events[KTM_LINK_EVENTS];
		ktm_user_scenario_t scenario;
		ktm_user_event_t event;
		ktm_ioc_snapshot_t snapshot;
		ktm_user_fault_t fault;
	} data;
	struct ktm_link_request request;
	int64_t ret;
	int size;

	if (!control_link)
		return;
	klog_info_fmt("KTM", "serving %s before init", control_link->name);
	while (control_link->receive(&request, sizeof(request)) == 0)
	{
		if (request.request == KTM_LINK_READ_EVENTS && request.length == 0)
		{
			ret = ktm_control_take(data.events, KTM_LINK_EVENTS);
			size = ret > 0 ? (int)ret * (int)sizeof(data.events[0]) : 0;
		}
		else
		{
			size = ktm_control_size(request.request);
			/* With a wrong length the next request cannot be found. */
			if (size < 0 || request.length != (uint32_t)size ||
			    (size_t)size > sizeof(data))
			{
				(void)link_answer(-EINVAL, NULL, 0);
				break;
			}
			if (size && control_link->receive(&data, (size_t)size) != 0)
				break;
			ret = ktm_control(request.request, &data);
		}
		if (link_answer(ret, &data, (size_t)size) != 0)
			break;
	}
	klog_info_fmt("KTM", "%s closed", control_link->name);
}
