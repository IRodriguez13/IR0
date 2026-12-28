/**
 * Host tests — RTC calendar / BCD (no CMOS I/O).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "test_harness.h"
#include <ir0/rtc.h>
#include <string.h>

/* Host provider: calendar tests deliberately have no hardware RTC. */
int rtc_read_time(rtc_time_t *time)
{
	(void)time;
	return -1;
}

void test_rtc_calendar(void)
{
	rtc_time_t t;
	time_t unix_t;

	TEST_BEGIN("rtc_calendar");

	ASSERT_EQ(rtc_bcd_to_binary(0x23), 23);
	ASSERT_EQ(rtc_bcd_to_binary(0x59), 59);

	memset(&t, 0, sizeof(t));
	t.century = 20;
	t.year = 26;
	t.month = 7;
	t.day = 26;
	t.hour = 12;
	t.minute = 0;
	t.second = 0;
	ASSERT_EQ(rtc_civil_year(&t), 2026);
	unix_t = rtc_fields_to_unix(&t);
	/* 2026-07-26 12:00:00 UTC */
	ASSERT_EQ(unix_t, 1785067200L);

	/* Full year in .year with century=0 (same as date-string path). */
	memset(&t, 0, sizeof(t));
	t.year = 2026;
	t.month = 1;
	t.day = 1;
	ASSERT_EQ(rtc_civil_year(&t), 2026);

	/* Seconds-counting RTCs (PL031): the inverse round-trips. */
	rtc_unix_to_fields(1785067200L, &t);
	ASSERT_EQ(t.year, 2026);
	ASSERT_EQ(t.month, 7);
	ASSERT_EQ(t.day, 26);
	ASSERT_EQ(t.hour, 12);
	ASSERT_EQ(rtc_fields_to_unix(&t), 1785067200L);
	rtc_unix_to_fields(1709164800L + 3661L, &t);
	ASSERT_EQ(t.month, 2);
	ASSERT_EQ(t.day, 29);
	ASSERT_EQ(t.minute, 1);
	ASSERT_EQ(rtc_fields_to_unix(&t), 1709164800L + 3661L);
	rtc_unix_to_fields(0, &t);
	ASSERT_EQ(t.year, 1970);
	ASSERT_EQ(t.month, 1);
	ASSERT_EQ(t.day, 1);

	/* Leap day 2024-02-29 */
	memset(&t, 0, sizeof(t));
	t.century = 20;
	t.year = 24;
	t.month = 2;
	t.day = 29;
	t.hour = 0;
	t.minute = 0;
	t.second = 0;
	unix_t = rtc_fields_to_unix(&t);
	ASSERT_EQ(unix_t, 1709164800L);

	/* BCD + 12h PM → 13:00 */
	memset(&t, 0, sizeof(t));
	t.second = 0x00;
	t.minute = 0x00;
	t.hour = 0x81; /* PM + BCD 1 */
	t.day = 0x01;
	t.month = 0x01;
	t.year = 0x70;
	t.century = 0x19;
	rtc_apply_cmos_format(&t, 0); /* BCD, 12-hour */
	ASSERT_EQ(t.hour, 13);
	ASSERT_EQ(t.year, 70);
	ASSERT_EQ(t.century, 19);

	/* Out to the registers and back: every hour of both formats. */
	for (int hour = 0; hour < 24; hour++)
	{
		for (int fmt = 0; fmt < 4; fmt++)
		{
			uint8_t status_b = (uint8_t)(fmt * RTC_STATUS_B_24HOUR);

			rtc_unix_to_fields(1709164800L + 86399 - hour * 3600L, &t);
			rtc_encode_cmos_format(&t, status_b);
			rtc_apply_cmos_format(&t, status_b);
			ASSERT_EQ(rtc_fields_to_unix(&t),
				  1709164800L + 86399 - hour * 3600L);
		}
	}

	TEST_END();
}
