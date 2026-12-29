// SPDX-License-Identifier: GPL-3.0-only
//! /dev/rtc0: the battery clock for hwclock(8) (Linux drivers/rtc/dev.c).
//! One program has it open at a time. The clock raises no interrupt here, so
//! a read waits for ever and hwclock looks for the tick by itself, as with a
//! Linux driver that has no alarm.

use core::sync::atomic::{AtomicBool, Ordering};

use crate::chrdev::{Attribute, CharDevice, Class, Dir, Node, RTC_DEV_MAJOR};
use crate::errno::{Result, EACCES, EAGAIN, EBUSY, EINVAL, ENOTTY};
use crate::rtc::{self, Time};
use crate::sync::WaitQueue;
use crate::text::Text;
use crate::uaccess::{copy_from_user, copy_to_user};
use crate::uio::Iter;

/// struct rtc_time: sec, min, hour, mday, mon (from 0), year (from 1900),
/// wday, yday, isdst.
const TM_FIELDS: usize = 9;
const TM_LEN: usize = TM_FIELDS * 4;

/// _IO('p', n); the two that move a struct rtc_time carry its size.
const RTC_AIE_ON: u32 = 0x7001;
const RTC_AIE_OFF: u32 = 0x7002;
const RTC_UIE_ON: u32 = 0x7003;
const RTC_UIE_OFF: u32 = 0x7004;
const RTC_ALM_SET: u32 = 0x4024_7007;
const RTC_ALM_READ: u32 = 0x8024_7008;
const RTC_RD_TIME: u32 = 0x8024_7009;
const RTC_SET_TIME: u32 = 0x4024_700a;

static CLASS: Class = Class::new(c"rtc");
static NODE: Node<Rtc> = Node::new();
static RTC: Rtc = Rtc { open: AtomicBool::new(false), queue: WaitQueue::new() };

struct Rtc {
    open: AtomicBool,
    queue: WaitQueue,
}

fn days_in_month(year: u16, month: u8) -> u8 {
    match month {
        4 | 6 | 9 | 11 => 30,
        2 if year % 4 == 0 && (year % 100 != 0 || year % 400 == 0) => 29,
        2 => 28,
        _ => 31,
    }
}

fn to_tm(time: Time) -> [i32; TM_FIELDS] {
    let days = time.unix() / 86400;
    let new_year = Time { month: 1, day: 1, ..time }.unix() / 86400;
    [
        time.second as i32,
        time.minute as i32,
        time.hour as i32,
        time.day as i32,
        time.month as i32 - 1,
        time.year as i32 - 1900,
        // 1970-01-01 was a Thursday.
        ((days + 4) % 7) as i32,
        (days - new_year) as i32,
        0,
    ]
}

/// Linux rtc_valid_tm(): EINVAL for a date that does not exist.
fn from_tm(tm: &[i32; TM_FIELDS]) -> Result<Time> {
    let [second, minute, hour, day, month, year, ..] = *tm;
    if !(70..=8099).contains(&year)
        || !(0..12).contains(&month)
        || !(0..24).contains(&hour)
        || !(0..60).contains(&minute)
        || !(0..60).contains(&second)
    {
        return Err(EINVAL);
    }
    let (year, month) = (year as u16 + 1900, month as u8 + 1);
    if day < 1 || day > days_in_month(year, month) as i32 {
        return Err(EINVAL);
    }
    Ok(Time {
        year,
        month,
        day: day as u8,
        hour: hour as u8,
        minute: minute as u8,
        second: second as u8,
    })
}

impl CharDevice for Rtc {
    fn open(&self, _flags: u32) -> Result<usize> {
        if self.open.swap(true, Ordering::Acquire) {
            return Err(EBUSY);
        }
        Ok(0)
    }

    fn release(&self, _file: usize) {
        self.open.store(false, Ordering::Release);
    }

    fn read(&self, _file: usize, _flags: u32, _to: &mut Iter<'_>) -> Result<usize> {
        Err(EAGAIN)
    }

    fn write(&self, _file: usize, _flags: u32, _from: &mut Iter<'_>) -> Result<usize> {
        Err(EINVAL)
    }

    fn ioctl(&self, _file: usize, _flags: u32, cmd: u32, arg: u64) -> Result<i32> {
        let mut raw = [0u8; TM_LEN];
        match cmd {
            RTC_RD_TIME => {
                for (bytes, field) in raw.chunks_exact_mut(4).zip(to_tm(rtc::read()?)) {
                    bytes.copy_from_slice(&field.to_ne_bytes());
                }
                copy_to_user(arg, &raw)?;
            }
            RTC_SET_TIME => {
                if !rtc::may_set() {
                    return Err(EACCES);
                }
                copy_from_user(&mut raw, arg)?;
                let mut tm = [0i32; TM_FIELDS];
                for (field, bytes) in tm.iter_mut().zip(raw.chunks_exact(4)) {
                    *field = i32::from_ne_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]);
                }
                rtc::set(from_tm(&tm)?)?;
            }
            RTC_UIE_OFF => {}
            RTC_UIE_ON | RTC_AIE_ON | RTC_AIE_OFF | RTC_ALM_SET | RTC_ALM_READ => return Err(EINVAL),
            _ => return Err(ENOTTY),
        }
        Ok(0)
    }

    fn ready(&self, _file: usize, _dir: Dir) -> bool {
        false
    }

    fn poll(&self, _file: usize) -> u32 {
        0
    }

    fn wait_queue(&self) -> &WaitQueue {
        &self.queue
    }
}

/// The system took its time from this clock at boot: udev links /dev/rtc to it.
impl Attribute for Rtc {
    const NAME: &'static core::ffi::CStr = c"hctosys";

    fn show(&self, out: &mut Text<'_>) -> Result {
        use core::fmt::Write;

        let _ = out.write_str("1\n");
        Ok(())
    }
}

fn init() -> Result {
    rtc::probe()?;
    rtc::read()?;
    NODE.add(&RTC, &CLASS, None, (RTC_DEV_MAJOR, 0), 0o600, format_args!("rtc0"))?;
    NODE.create_file()?;
    Ok(())
}

c_fn! {
    fn rtc_dev_init() -> i32 {
        crate::errno::to_c(init())
    }
}
