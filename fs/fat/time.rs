// SPDX-License-Identifier: GPL-3.0-only
//! FAT dates: days and 2 seconds steps from 1980 to 2107, in UTC.

const DAY: i64 = 86_400;
/// 1980-01-01 and the last second of 2107.
const FIRST: i64 = 315_532_800;
const LAST: i64 = 4_354_819_199;

/// Days since 1970 of a date (proleptic Gregorian).
fn days(year: i64, month: i64, day: i64) -> i64 {
    // The year begins in March: the leap day is its last one.
    let y = if month <= 2 { year - 1 } else { year };
    let of_year = (153 * ((month + 9) % 12) + 2) / 5 + day - 1;
    y * 365 + y / 4 - y / 100 + y / 400 + of_year - 719_468
}

/// A field that is out of range counts as its first value.
pub fn to_unix(date: u16, time: u16) -> i64 {
    let (date, time) = (i64::from(date), i64::from(time));
    let month = match date >> 5 & 15 {
        month @ 1..=12 => month,
        _ => 1,
    };
    let clock = (time >> 11) * 3600 + (time >> 5 & 63) * 60 + (time & 31) * 2;
    days(1980 + (date >> 9), month, (date & 31).max(1)) * DAY + clock
}

/// (date, time)
pub fn from_unix(unix: i64) -> (u16, u16) {
    let unix = unix.clamp(FIRST, LAST);
    let (day, clock) = (unix / DAY, unix % DAY);
    let z = day + 719_468;
    let era = z / 146_097;
    let doe = z % 146_097;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let month = if mp < 10 { mp + 3 } else { mp - 9 };
    let year = yoe + era * 400 + i64::from(month <= 2);
    let date = (year - 1980) << 9 | month << 5 | (doy - (153 * mp + 2) / 5 + 1);
    let time = clock / 3600 << 11 | clock / 60 % 60 << 5 | clock % 60 / 2;
    (date as u16, time as u16)
}
