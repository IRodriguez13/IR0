/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: rtc_cmos.c
 * Description: x86 CMOS RTC backend behind <ir0/rtc.h> facade.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "rtc_cmos.h"
#include <ir0/errno.h>
#include <ir0/rtc.h>
#include <ir0/spinlock.h>
#include <asm/io.h>

/* An update takes 2 ms and a port 1 us: this many reads is a broken clock. */
#define RTC_READ_SPINS 1000000U

/* An access is two ports, and the time is several registers. */
static ir0_spinlock_t rtc_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_LEAF);

static uint8_t rtc_read_register(uint8_t reg)
{
	outb(RTC_ADDRESS_REG, reg);
	return inb(RTC_DATA_REG);
}

static void rtc_write_register(uint8_t reg, uint8_t val)
{
	outb(RTC_ADDRESS_REG, reg);
	outb(RTC_DATA_REG, val);
}

static void rtc_read_raw(rtc_time_t *time)
{
	time->second = rtc_read_register(RTC_SECONDS);
	time->minute = rtc_read_register(RTC_MINUTES);
	time->hour = rtc_read_register(RTC_HOURS);
	time->day = rtc_read_register(RTC_DAY);
	time->month = rtc_read_register(RTC_MONTH);
	time->year = rtc_read_register(RTC_YEAR);
	time->century = rtc_read_register(RTC_CENTURY);
}

int rtc_init(void)
{
	unsigned long flags = ir0_spin_lock_irqsave(&rtc_lock);
	uint8_t status_b = rtc_read_register(RTC_STATUS_B);

	ir0_spin_unlock_irqrestore(&rtc_lock, flags);
	return status_b == 0xFF ? -ENODEV : 0;
}

/*
 * The time as the registers hold it, if no update ran while it was read. An
 * update announces itself (UIP) 244 us before it starts, and changes the
 * seconds.
 */
static int rtc_try_read(rtc_time_t *time, uint8_t *status_b)
{
	unsigned long flags = ir0_spin_lock_irqsave(&rtc_lock);
	int ok = 0;

	if (!(rtc_read_register(RTC_STATUS_A) & RTC_STATUS_A_UIP))
	{
		rtc_read_raw(time);
		*status_b = rtc_read_register(RTC_STATUS_B);
		ok = !(rtc_read_register(RTC_STATUS_A) & RTC_STATUS_A_UIP) &&
		     rtc_read_register(RTC_SECONDS) == time->second;
	}
	ir0_spin_unlock_irqrestore(&rtc_lock, flags);
	return ok;
}

int rtc_read_time(rtc_time_t *time)
{
	uint8_t status_b;
	unsigned int spins;

	if (!time)
		return -EINVAL;
	for (spins = 0; spins < RTC_READ_SPINS; spins++)
	{
		if (rtc_try_read(time, &status_b))
		{
			rtc_apply_cmos_format(time, status_b);
			return 0;
		}
	}
	return -EIO;
}

int rtc_set_time(const rtc_time_t *time)
{
	rtc_time_t raw = *time;
	unsigned long flags = ir0_spin_lock_irqsave(&rtc_lock);
	uint8_t status_b = rtc_read_register(RTC_STATUS_B);

	rtc_encode_cmos_format(&raw, status_b);
	rtc_write_register(RTC_STATUS_B, status_b | RTC_STATUS_B_SET);
	rtc_write_register(RTC_SECONDS, raw.second);
	rtc_write_register(RTC_MINUTES, raw.minute);
	rtc_write_register(RTC_HOURS, raw.hour);
	rtc_write_register(RTC_DAY, raw.day);
	rtc_write_register(RTC_MONTH, raw.month);
	rtc_write_register(RTC_YEAR, (uint8_t)raw.year);
	rtc_write_register(RTC_CENTURY, raw.century);
	rtc_write_register(RTC_STATUS_B, status_b);
	ir0_spin_unlock_irqrestore(&rtc_lock, flags);
	return 0;
}
