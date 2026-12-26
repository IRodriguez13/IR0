// SPDX-License-Identifier: GPL-3.0-only
//! USB HID (HID 1.11): what the report descriptor of a keyboard or a pointer
//! says that its reports hold, and each report as input events. Nothing here
//! touches a controller: descriptor and reports are bytes from the device,
//! which may be wrong.

use crate::errno::{Result, EINVAL, ENODEV};
use crate::heap::KVec;
use crate::input::{AbsInfo, Builder};

// Linux uapi/linux/input-event-codes.h
const EV_SYN: u16 = 0x00;
const EV_KEY: u16 = 0x01;
const EV_REL: u16 = 0x02;
const EV_ABS: u16 = 0x03;
const EV_REP: u16 = 0x14;
const REL_HWHEEL: u16 = 0x06;
const REL_WHEEL: u16 = 0x08;
const BTN_MOUSE: u16 = 0x110;
/// BTN_LEFT to BTN_TASK.
const MOUSE_BUTTONS: u32 = 8;

// HID Usage Tables: the page is in the high half.
const PAGE_DESKTOP: u32 = 0x01;
const PAGE_KEYBOARD: u32 = 0x07;
const PAGE_BUTTON: u32 = 0x09;
const PAGE_CONSUMER: u32 = 0x0c;
const APP_POINTER: u32 = 0x0001_0001;
const APP_MOUSE: u32 = 0x0001_0002;
const APP_KEYBOARD: u32 = 0x0001_0006;
const APP_KEYPAD: u32 = 0x0001_0007;
const APP_SYSTEM: u32 = 0x0001_0080;
const APP_CONSUMER: u32 = 0x000c_0001;
/// ErrorRollOver, POSTFail and ErrorUndefined: the report names no keys.
const KEYS_ERROR: core::ops::RangeInclusive<u32> = 0x0007_0001..=0x0007_0003;

const INPUT_CONSTANT: u32 = 1 << 0;
const INPUT_VARIABLE: u32 = 1 << 1;
const INPUT_RELATIVE: u32 = 1 << 2;

/// Limits on what a device may ask for.
const REPORT_BITS_MAX: u32 = 8 * 1024;
const FIELDS_MAX: usize = 1024;
const REPORTS_MAX: usize = 32;
const GLOBALS_MAX: usize = 4;
const RANGES_MAX: usize = 256;
/// Keys of one array that are looked at.
const HELD_MAX: usize = 16;

/// Linux key codes of usages 0x00 to 0xa4 of the keyboard page; 0: none.
const KEYS: [u8; 0xa5] = [
    0, 0, 0, 0, 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, // a to m
    50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44, 2, 3, // n to z, 1, 2
    4, 5, 6, 7, 8, 9, 10, 11, 28, 1, 14, 15, 57, 12, 13, 26, // 3 to 0, enter to [
    27, 43, 43, 39, 40, 41, 51, 52, 53, 58, 59, 60, 61, 62, 63, 64, // ] to F6
    65, 66, 67, 68, 87, 88, 99, 70, 119, 110, 102, 104, 111, 107, 109, 106, // F7 to right
    105, 108, 103, 69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71, // left to keypad 7
    72, 73, 82, 83, 86, 127, 116, 117, 183, 184, 185, 186, 187, 188, 189, 190, // to F20
    191, 192, 193, 194, 134, 138, 130, 132, 128, 129, 131, 137, 133, 135, 136, 113, // to mute
    115, 114, 0, 0, 0, 121, 0, 89, 93, 124, 92, 94, 95, 0, 0, 0, // volume, international
    122, 123, 90, 91, 85, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, // languages
    0, 0, 0, 0, 0,
];
/// Usages 0xe0 to 0xe7: control, shift, alt and meta, left and right.
const MODIFIERS: [u8; 8] = [29, 42, 56, 125, 97, 54, 100, 126];

#[derive(Clone, Copy, Default, PartialEq, Eq)]
pub struct Event {
    pub ty: u16,
    pub code: u16,
    pub value: i32,
}

/// The events of one report.
pub struct Events {
    list: [Event; Self::MAX],
    len: usize,
}

impl Events {
    const MAX: usize = 96;

    pub const fn new() -> Self {
        Self { list: [Event { ty: 0, code: 0, value: 0 }; Self::MAX], len: 0 }
    }

    pub fn as_slice(&self) -> &[Event] {
        self.list.get(..self.len).unwrap_or(&[])
    }

    /// False: no room, which leaves the last place for the EV_SYN.
    fn push(&mut self, ty: u16, code: u16, value: i32) -> bool {
        if self.len + 1 >= Self::MAX {
            return false;
        }
        self.put(Event { ty, code, value });
        true
    }

    fn put(&mut self, event: Event) {
        if let Some(place) = self.list.get_mut(self.len) {
            *place = event;
            self.len += 1;
        }
    }

    /// End the packet, if there is one.
    fn sync(&mut self) {
        if self.len > 0 {
            self.put(Event { ty: EV_SYN, code: 0, value: 0 });
        }
    }
}

/// Where a number is in a report, and its range.
#[derive(Clone, Copy)]
struct Bits {
    report: u8,
    at: u32,
    size: u32,
    min: i32,
    max: i32,
}

impl Bits {
    /// None: the report ends before it.
    fn number(&self, data: &[u8], index: u32) -> Option<i32> {
        let first = self.at + index * self.size;
        let mut raw = 0u32;

        for bit in 0..self.size {
            let at = first + bit;
            let byte = *data.get(at as usize / 8)?;
            raw |= (byte as u32 >> (at % 8) & 1) << bit;
        }
        let spare = 32 - self.size;
        if self.min < 0 {
            Some((raw << spare) as i32 >> spare)
        } else {
            i32::try_from(raw).ok()
        }
    }

    /// None too when it is out of its range, which is how a device says that
    /// it has no value.
    fn read(&self, data: &[u8], index: u32) -> Option<i32> {
        self.number(data, index).filter(|value| (self.min..=self.max).contains(value))
    }
}

/// A number that is always the same axis or button.
struct Value {
    bits: Bits,
    ty: u16,
    code: u16,
    last: Option<i32>,
}

/// Numbers that say which keys are down.
struct Array {
    bits: Bits,
    count: u32,
    /// The usages, as ranges, that the numbers from the lowest on stand for.
    usages: KVec<(u32, u32)>,
    held: [u16; HELD_MAX],
}

impl Array {
    /// The usage that `value`, which is in range, stands for.
    fn usage(&self, value: i32) -> Option<u32> {
        let mut left = value.wrapping_sub(self.bits.min) as u32;

        for &(min, max) in self.usages.iter() {
            if left <= max - min {
                return Some(min + left);
            }
            left -= max - min + 1;
        }
        None
    }

    fn code(usage: u32) -> Option<u16> {
        match event_of(usage, false, APP_KEYBOARD) {
            Some((EV_KEY, code)) => Some(code),
            _ => None,
        }
    }

    fn describe(&self, builder: &mut Builder) {
        // No usage page has more than 65536 usages.
        let numbers = self.bits.max as i64 - self.bits.min as i64 + 1;
        let mut left = numbers.clamp(0, 0x10000) as u32;

        for &(min, max) in self.usages.iter() {
            let count = left.min((max - min).saturating_add(1));
            for code in (0..count).filter_map(|index| Self::code(min + index)) {
                builder.capability(EV_KEY, code);
            }
            left -= count;
        }
    }

    fn decode(&mut self, data: &[u8], out: &mut Events) {
        let mut down = [0u16; HELD_MAX];

        for (index, key) in (0..self.count).zip(down.iter_mut()) {
            let Some(usage) = self.bits.read(data, index).and_then(|value| self.usage(value)) else {
                continue;
            };
            if KEYS_ERROR.contains(&usage) {
                return;
            }
            *key = Self::code(usage).unwrap_or(0);
        }
        self.change(down, out);
    }

    /// The keys in `down` are the ones held now: releases go first.
    fn change(&mut self, down: [u16; HELD_MAX], out: &mut Events) {
        for key in self.held.iter_mut().filter(|key| **key != 0) {
            if !down.contains(key) && out.push(EV_KEY, *key, 0) {
                *key = 0;
            }
        }
        for key in down.into_iter().filter(|key| *key != 0) {
            if self.held.contains(&key) {
                continue;
            }
            if let Some(free) = self.held.iter_mut().find(|held| **held == 0) {
                if out.push(EV_KEY, key, 1) {
                    *free = key;
                }
            }
        }
    }
}

/// The event that `usage` is in a device for `app`.
fn event_of(usage: u32, relative: bool, app: u32) -> Option<(u16, u16)> {
    let id = usage & 0xffff;
    let key = |code: u16| (code != 0).then_some((EV_KEY, code));

    match usage >> 16 {
        PAGE_KEYBOARD => match id {
            0xe0..=0xe7 => key(*MODIFIERS.get(id as usize - 0xe0)? as u16),
            _ => key(*KEYS.get(id as usize)? as u16),
        },
        PAGE_BUTTON if matches!(app, APP_MOUSE | APP_POINTER) => {
            (1..=MOUSE_BUTTONS).contains(&id).then(|| (EV_KEY, BTN_MOUSE + id as u16 - 1))
        }
        PAGE_DESKTOP => match id {
            // X, Y, Z, Rx, Ry and Rz have the same order as ABS_* and REL_*.
            0x30..=0x35 => Some((if relative { EV_REL } else { EV_ABS }, id as u16 - 0x30)),
            0x38 if relative => Some((EV_REL, REL_WHEEL)),
            0x81 => key(116),
            0x82 => key(142),
            0x83 => key(143),
            _ => None,
        },
        PAGE_CONSUMER => match id {
            0x238 if relative => Some((EV_REL, REL_HWHEEL)),
            0x30 => key(116),
            0x32 => key(142),
            0x6f => key(225),
            0x70 => key(224),
            0xb5 => key(163),
            0xb6 => key(165),
            0xb7 => key(166),
            0xcd => key(164),
            0xe2 => key(113),
            0xe9 => key(115),
            0xea => key(114),
            0x18a => key(155),
            0x192 => key(140),
            0x221 => key(217),
            0x223 => key(172),
            0x224 => key(158),
            0x225 => key(159),
            0x227 => key(173),
            _ => None,
        },
        _ => None,
    }
}

/// The global items, which hold until they change.
#[derive(Clone, Copy, Default)]
struct Globals {
    page: u32,
    min: i32,
    /// As the item had it, and sign-extended: `min` says which one it is.
    max: (u32, i32),
    size: u32,
    count: u32,
    report: u8,
}

/// The usages of the next main item, as ranges. Those without a page get
/// the one that holds at that item.
#[derive(Default)]
struct Usages {
    ranges: KVec<(u32, u32, bool)>,
    min: Option<(u32, bool)>,
}

/// A usage with its page: `usage` is `whole` or only has the low half.
fn with_page(usage: u32, whole: bool, page: u32) -> u32 {
    if whole {
        usage
    } else {
        page << 16 | usage & 0xffff
    }
}

impl Usages {
    fn add(&mut self, min: u32, max: u32, whole: bool) -> Result {
        if max < min || self.ranges.len() >= RANGES_MAX {
            return Err(EINVAL);
        }
        self.ranges.push((min, max, whole))
    }

    /// Usage number `index`; the last one stands for those that are missing.
    fn get(&self, index: u32, page: u32) -> Option<u32> {
        let mut left = index;

        for &(min, max, whole) in self.ranges.iter() {
            if left <= max - min {
                return Some(with_page(min + left, whole, page));
            }
            left -= max - min + 1;
        }
        self.ranges.last().map(|&(_, max, whole)| with_page(max, whole, page))
    }

    /// All of them.
    fn all(&self, page: u32) -> Result<KVec<(u32, u32)>> {
        let mut all = KVec::new();

        all.reserve(self.ranges.len())?;
        for &(min, max, whole) in self.ranges.iter() {
            all.push((with_page(min, whole, page), with_page(max, whole, page)))?;
        }
        Ok(all)
    }

    fn clear(&mut self) {
        self.ranges.clear();
        self.min = None;
    }
}

/// The input reports of a device.
#[derive(Default)]
pub struct Reports {
    values: KVec<Value>,
    arrays: KVec<Array>,
    /// Each report's number and length in bits.
    lengths: KVec<(u8, u32)>,
    /// Reports start with their number.
    numbered: bool,
    keyboard: bool,
}

impl Reports {
    /// ENODEV: it describes neither a keyboard nor a pointer.
    pub fn parse(descriptor: &[u8]) -> Result<Self> {
        let mut reports = Self::default();
        let mut globals = Globals::default();
        let mut stack = KVec::new();
        let mut usages = Usages::default();
        let mut app = 0;
        let mut depth = 0u32;
        let mut rest = descriptor;

        while let Some((&prefix, tail)) = rest.split_first() {
            if prefix == 0xfe {
                // A long item: its size, its tag and that many bytes.
                let size = *tail.first().ok_or(EINVAL)? as usize;
                rest = tail.get(2 + size..).ok_or(EINVAL)?;
                continue;
            }
            let size = [0, 1, 2, 4][prefix as usize & 3];
            let bytes = tail.get(..size).ok_or(EINVAL)?;
            let raw = bytes.iter().rev().fold(0u32, |n, &b| n << 8 | b as u32);
            let signed = match size {
                1 => raw as u8 as i8 as i32,
                2 => raw as u16 as i16 as i32,
                _ => raw as i32,
            };
            rest = tail.get(size..).ok_or(EINVAL)?;

            match prefix & 0xfc {
                // Main: input, collection and its end, output and feature.
                0x80 => {
                    reports.input(raw, &globals, &usages, app)?;
                    usages.clear();
                }
                0xa0 => {
                    if raw == 1 && depth == 0 {
                        app = usages.get(0, globals.page).unwrap_or(0);
                    }
                    depth = depth.checked_add(1).ok_or(EINVAL)?;
                    usages.clear();
                }
                0xc0 => {
                    depth = depth.checked_sub(1).ok_or(EINVAL)?;
                    usages.clear();
                }
                0x90 | 0xb0 => usages.clear(),
                // Global.
                0x04 => globals.page = raw & 0xffff,
                0x14 => globals.min = signed,
                0x24 => globals.max = (raw, signed),
                0x74 => globals.size = raw,
                0x94 => globals.count = raw,
                0x84 => {
                    globals.report = u8::try_from(raw).ok().filter(|id| *id != 0).ok_or(EINVAL)?;
                    reports.numbered = true;
                }
                0xa4 => {
                    if stack.len() >= GLOBALS_MAX {
                        return Err(EINVAL);
                    }
                    stack.push(globals)?;
                }
                0xb4 => {
                    let top = stack.len().checked_sub(1).ok_or(EINVAL)?;
                    globals = stack.remove(top).ok_or(EINVAL)?;
                }
                // Local: a usage, and the ends of a range of them.
                0x08 => usages.add(raw, raw, size == 4)?,
                0x18 => usages.min = Some((raw, size == 4)),
                0x28 => {
                    let (min, whole) = usages.min.take().ok_or(EINVAL)?;
                    usages.add(min, raw, whole)?;
                }
                _ => {}
            }
        }
        if reports.values.is_empty() && reports.arrays.is_empty() {
            return Err(ENODEV);
        }
        Ok(reports)
    }

    /// An input item: `globals.count` numbers more in its report.
    fn input(&mut self, flags: u32, globals: &Globals, usages: &Usages, app: u32) -> Result {
        let bits = globals.size.checked_mul(globals.count).ok_or(EINVAL)?;
        let index = match self.lengths.iter().position(|(id, _)| *id == globals.report) {
            Some(index) => index,
            None if self.lengths.len() < REPORTS_MAX => {
                self.lengths.push((globals.report, 0))?;
                self.lengths.len() - 1
            }
            None => return Err(EINVAL),
        };
        let length = &mut self.lengths.get_mut(index).ok_or(EINVAL)?.1;
        let at = *length;

        *length = at.checked_add(bits).filter(|bits| *bits <= REPORT_BITS_MAX).ok_or(EINVAL)?;
        let known = matches!(
            app,
            APP_POINTER | APP_MOUSE | APP_KEYBOARD | APP_KEYPAD | APP_SYSTEM | APP_CONSUMER
        );
        if flags & INPUT_CONSTANT != 0 || !known || !(1..=32).contains(&globals.size) {
            return Ok(());
        }
        let max = if globals.min < 0 {
            globals.max.1
        } else {
            i32::try_from(globals.max.0).unwrap_or(i32::MAX)
        };
        let bits = Bits { report: globals.report, at, size: globals.size, min: globals.min, max };

        self.keyboard |= matches!(app, APP_KEYBOARD | APP_KEYPAD);
        if flags & INPUT_VARIABLE == 0 {
            return self.array(bits, globals, usages);
        }
        for index in 0..globals.count {
            let Some(usage) = usages.get(index, globals.page) else {
                break;
            };
            let Some((ty, code)) = event_of(usage, flags & INPUT_RELATIVE != 0, app) else {
                continue;
            };
            if self.values.len() >= FIELDS_MAX {
                return Err(EINVAL);
            }
            let bits = Bits { at: at + index * globals.size, ..bits };
            // A key is up until a report says otherwise.
            let last = (ty == EV_KEY).then_some(0);
            self.values.push(Value { bits, ty, code, last })?;
        }
        Ok(())
    }

    fn array(&mut self, bits: Bits, globals: &Globals, usages: &Usages) -> Result {
        if usages.ranges.is_empty() {
            return Ok(());
        }
        if self.arrays.len() >= REPORTS_MAX {
            return Err(EINVAL);
        }
        let usages = usages.all(globals.page)?;
        self.arrays.push(Array { bits, count: globals.count, usages, held: [0; HELD_MAX] })
    }

    /// The bytes of the longest report, its number included.
    pub fn max_len(&self) -> usize {
        let bits = self.lengths.iter().map(|(_, bits)| *bits).max().unwrap_or(0);

        bits.div_ceil(8) as usize + self.numbered as usize
    }

    /// Tell `builder` every event that the reports can give.
    pub fn describe(&self, builder: &mut Builder) {
        for value in self.values.iter() {
            if value.ty == EV_ABS {
                let Bits { min, max, .. } = value.bits;
                builder.abs(value.code, AbsInfo { min, max, ..AbsInfo::default() });
            } else {
                builder.capability(value.ty, value.code);
            }
        }
        for array in self.arrays.iter() {
            array.describe(builder);
        }
        if self.keyboard {
            builder.capability(EV_REP, 0);
        }
    }

    /// What `report` changes.
    pub fn decode(&mut self, report: &[u8], out: &mut Events) {
        let (id, data) = match report.split_first() {
            Some((&id, data)) if self.numbered => (id, data),
            _ => (0, report),
        };

        for value in self.values.iter_mut().filter(|value| value.bits.report == id) {
            let now = match value.ty {
                // Some mice go past the range that they gave when they are
                // fast: Linux takes it too.
                EV_REL => value.bits.number(data, 0),
                // 2 would be a repeat.
                EV_KEY => value.bits.read(data, 0).map(|now| (now != 0) as i32),
                _ => value.bits.read(data, 0),
            };
            let Some(now) = now else {
                continue;
            };
            let changed = if value.ty == EV_REL { now != 0 } else { value.last != Some(now) };
            if changed && out.push(value.ty, value.code, now) {
                value.last = Some(now);
            }
        }
        for array in self.arrays.iter_mut().filter(|array| array.bits.report == id) {
            array.decode(data, out);
        }
        out.sync();
    }

    /// The device is gone: nothing stays pressed.
    pub fn release(&mut self, out: &mut Events) {
        for value in self.values.iter_mut().filter(|value| value.ty == EV_KEY) {
            if value.last.is_some_and(|last| last != 0) && out.push(EV_KEY, value.code, 0) {
                value.last = Some(0);
            }
        }
        for array in self.arrays.iter_mut() {
            array.change([0; HELD_MAX], out);
        }
        out.sync();
    }
}
