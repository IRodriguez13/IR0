// SPDX-License-Identifier: GPL-3.0-only
//! The configuration space of a PCM (struct snd_pcm_hw_params): each
//! parameter is a set of values, and refining makes the sets agree with the
//! hardware and with each other (Linux sound/core/pcm_native.c and
//! pcm_lib.c). A program narrows the sets call by call, then hw_params
//! picks one value of each.

use crate::errno::{Result, EINVAL};
use crate::snd::pcm::{Hardware, ACCESS_MMAP_INTERLEAVED, ACCESS_RW_INTERLEAVED};

// SNDRV_PCM_HW_PARAM_*: the sets of numbers, then the ranges.
pub const ACCESS: usize = 0;
pub const FORMAT: usize = 1;
pub const SUBFORMAT: usize = 2;
const MASKS: usize = 3;
const FIRST_INTERVAL: usize = 8;
const SAMPLE_BITS: usize = 8;
const FRAME_BITS: usize = 9;
pub const CHANNELS: usize = 10;
pub const RATE: usize = 11;
const PERIOD_TIME: usize = 12;
pub const PERIOD_SIZE: usize = 13;
const PERIOD_BYTES: usize = 14;
const PERIODS: usize = 15;
const BUFFER_TIME: usize = 16;
pub const BUFFER_SIZE: usize = 17;
const BUFFER_BYTES: usize = 18;
const TICK_TIME: usize = 19;
const PARAMS: usize = 20;
const INTERVALS: usize = PARAMS - FIRST_INTERVAL;

// Offsets in struct snd_pcm_hw_params, and its size.
const OFF_FLAGS: usize = 0;
const OFF_MASKS: usize = 4;
const MASK_LEN: usize = 32;
const OFF_INTERVALS: usize = 260;
const INTERVAL_LEN: usize = 12;
const OFF_RMASK: usize = 512;
const OFF_CMASK: usize = 516;
const OFF_INFO: usize = 520;
const OFF_MSBITS: usize = 524;
const OFF_RATE_NUM: usize = 528;
const OFF_RATE_DEN: usize = 532;
const OFF_FIFO: usize = 536;
const OFF_SYNC: usize = 544;
const SYNC_LEN: usize = 16;
pub const RAW_LEN: usize = 608;

const SUBFORMAT_STD: u32 = 0;
const SUBFORMAT_MSBITS_MAX: u32 = 1;
const USEC: u32 = 1_000_000;

/// A format's bits per sample, how many it takes in memory, and the byte
/// pattern of silence.
#[derive(Clone, Copy)]
pub struct Format {
    pub width: u32,
    pub bits: u32,
    linear: bool,
    pub silence: &'static [u8],
}

const fn linear(width: u32, bits: u32, silence: &'static [u8]) -> Option<Format> {
    Some(Format { width, bits, linear: true, silence })
}

const fn other(width: u32, bits: u32, silence: &'static [u8]) -> Option<Format> {
    Some(Format { width, bits, linear: false, silence })
}

/// By SNDRV_PCM_FORMAT_*.
const FORMATS: [Option<Format>; 36] = {
    let mut f = [None; 36];
    f[0] = linear(8, 8, &[0]); // S8
    f[1] = linear(8, 8, &[0x80]); // U8
    f[2] = linear(16, 16, &[0]); // S16_LE
    f[3] = linear(16, 16, &[0]); // S16_BE
    f[4] = linear(16, 16, &[0, 0x80]); // U16_LE
    f[5] = linear(16, 16, &[0x80, 0]); // U16_BE
    f[6] = linear(24, 32, &[0]); // S24_LE
    f[7] = linear(24, 32, &[0]); // S24_BE
    f[8] = linear(24, 32, &[0, 0, 0x80, 0]); // U24_LE
    f[9] = linear(24, 32, &[0, 0x80, 0, 0]); // U24_BE
    f[10] = linear(32, 32, &[0]); // S32_LE
    f[11] = linear(32, 32, &[0]); // S32_BE
    f[12] = linear(32, 32, &[0, 0, 0, 0x80]); // U32_LE
    f[13] = linear(32, 32, &[0x80, 0, 0, 0]); // U32_BE
    f[14] = other(32, 32, &[0]); // FLOAT_LE
    f[15] = other(32, 32, &[0]); // FLOAT_BE
    f[16] = other(64, 64, &[0]); // FLOAT64_LE
    f[17] = other(64, 64, &[0]); // FLOAT64_BE
    f[18] = other(32, 32, &[0]); // IEC958_SUBFRAME_LE
    f[19] = other(32, 32, &[0]); // IEC958_SUBFRAME_BE
    f[20] = other(8, 8, &[0x7f]); // MU_LAW
    f[21] = other(8, 8, &[0x55]); // A_LAW
    f[25] = linear(20, 32, &[0]); // S20_LE
    f[26] = linear(20, 32, &[0]); // S20_BE
    f[32] = linear(24, 24, &[0]); // S24_3LE
    f[33] = linear(24, 24, &[0]); // S24_3BE
    f[34] = linear(24, 24, &[0, 0, 0x80]); // U24_3LE
    f[35] = linear(24, 24, &[0x80, 0, 0]); // U24_3BE
    f
};

/// What the core knows of format number `format`.
pub fn format(format: u32) -> Option<Format> {
    FORMATS.get(format as usize).copied().flatten()
}

/// Its name, as /proc/asound shows it.
pub fn format_name(format: u32) -> &'static str {
    match format {
        0 => "S8",
        1 => "U8",
        2 => "S16_LE",
        4 => "U16_LE",
        6 => "S24_LE",
        10 => "S32_LE",
        12 => "U32_LE",
        14 => "FLOAT_LE",
        16 => "FLOAT64_LE",
        25 => "S20_LE",
        32 => "S24_3LE",
        _ => "SPECIAL",
    }
}

/// The rate of each bit of SNDRV_PCM_RATE_*.
const RATES: [u32; 20] = [
    5512, 8000, 11025, 16000, 22050, 32000, 44100, 48000, 64000, 88200, 96000, 176400, 192000,
    352800, 384000, 705600, 768000, 12000, 24000, 128000,
];

/// A set of small numbers (struct snd_mask); all that the ABI defines are
/// below 64.
#[derive(Clone, Copy, PartialEq, Eq)]
struct Mask(u64);

impl Mask {
    fn refine(&mut self, with: u64) -> Result<bool> {
        let old = self.0;
        self.0 &= with;
        if self.0 == 0 { Err(EINVAL) } else { Ok(self.0 != old) }
    }

    fn has(self, n: u32) -> bool {
        n < 64 && self.0 & (1 << n) != 0
    }

    /// The lowest number, of a set that has one.
    fn first(self) -> u32 {
        self.0.trailing_zeros()
    }

    fn single(self) -> bool {
        self.0.is_power_of_two()
    }
}

/// A range of numbers (struct snd_interval). An open end is not part of
/// it: a bound that came from a division is between two integers.
#[derive(Clone, Copy, PartialEq, Eq)]
pub struct Interval {
    min: u32,
    max: u32,
    openmin: bool,
    openmax: bool,
    integer: bool,
    empty: bool,
}

/// a * b / c and whether something was left; too much is u32::MAX.
fn muldiv(a: u32, b: u32, c: u32) -> (u32, bool) {
    if c == 0 {
        return (u32::MAX, false);
    }
    let n = a as u64 * b as u64;
    match u32::try_from(n / c as u64) {
        Ok(q) if q != u32::MAX => (q, n % c as u64 != 0),
        _ => (u32::MAX, false),
    }
}

impl Interval {
    const NONE: Self = Self { empty: true, ..Self::closed(0, 0, false) };

    const fn closed(min: u32, max: u32, integer: bool) -> Self {
        Self { min, max, openmin: false, openmax: false, integer, empty: false }
    }

    fn is_empty(&self) -> bool {
        self.empty || self.min > self.max || (self.min == self.max && (self.openmin || self.openmax))
    }

    fn single(&self) -> bool {
        self.min == self.max
            || (self.min.checked_add(1) == Some(self.max) && (self.openmin || self.openmax))
    }

    /// The value of a single() one.
    pub fn value(&self) -> u32 {
        if self.openmin && !self.openmax { self.max } else { self.min }
    }

    /// Keep what `with` has too. Whether that changed it.
    fn refine(&mut self, with: &Interval) -> Result<bool> {
        let mut new = *self;
        if self.is_empty() || with.is_empty() {
            *self = Self::NONE;
            return Err(EINVAL);
        }
        if new.min < with.min {
            (new.min, new.openmin) = (with.min, with.openmin);
        } else if new.min == with.min {
            new.openmin |= with.openmin;
        }
        if new.max > with.max {
            (new.max, new.openmax) = (with.max, with.openmax);
        } else if new.max == with.max {
            new.openmax |= with.openmax;
        }
        new.integer |= with.integer;
        if new.integer {
            // An open end of integers is the next one, if there is one.
            let (min, max) = (new.min.checked_add(new.openmin as u32), new.max.checked_sub(new.openmax as u32));
            (new.openmin, new.openmax) = (false, false);
            match (min, max) {
                (Some(min), Some(max)) => (new.min, new.max) = (min, max),
                _ => new.empty = true,
            }
        } else if new.min == new.max && !new.openmin && !new.openmax {
            new.integer = true;
        }
        if new.is_empty() {
            *self = Self::NONE;
            return Err(EINVAL);
        }
        Ok(core::mem::replace(self, new) != new)
    }

    fn keep_first(&mut self) -> bool {
        if self.single() {
            return false;
        }
        let last = self.max;
        self.max = self.min + self.openmin as u32;
        self.openmax = self.openmax && self.max >= last;
        true
    }

    fn keep_last(&mut self) -> bool {
        if self.single() {
            return false;
        }
        let first = self.min;
        self.min = self.max - self.openmax as u32;
        self.openmin = self.openmin && self.min <= first;
        true
    }

    fn mul(a: &Self, b: &Self) -> Self {
        Self {
            min: a.min.saturating_mul(b.min),
            max: a.max.saturating_mul(b.max),
            openmin: a.openmin || b.openmin,
            openmax: a.openmax || b.openmax,
            integer: a.integer && b.integer,
            empty: false,
        }
    }

    /// a * b / k
    fn mul_div_k(a: &Self, b: &Self, k: u32) -> Self {
        let (min, rmin) = muldiv(a.min, b.min, k);
        let (max, rmax) = muldiv(a.max, b.max, k);
        Self {
            min,
            openmin: rmin || a.openmin || b.openmin,
            max: max + rmax as u32,
            openmax: rmax || a.openmax || b.openmax,
            integer: false,
            empty: false,
        }
    }

    /// a * k / b
    fn mul_k_div(a: &Self, k: u32, b: &Self) -> Self {
        let (min, rmin) = muldiv(a.min, k, b.max);
        let (max, openmax) = if b.min > 0 {
            let (max, rmax) = muldiv(a.max, k, b.min);
            (max + rmax as u32, rmax || a.openmax || b.openmin)
        } else {
            (u32::MAX, false)
        };
        Self { min, openmin: rmin || a.openmin || b.openmax, max, openmax, integer: false, empty: false }
    }

    /// Only the multiples of `step`.
    fn step(&self, step: u32) -> Self {
        let mut new = *self;
        let over = new.min % step;
        if over != 0 || new.openmin {
            new.min = new.min.saturating_add(step - over);
            new.openmin = false;
        }
        new.max -= new.max % step;
        new.openmax = false;
        new
    }

    fn load(raw: &[u8]) -> Self {
        let bits = get32(raw, 8);
        Self {
            min: get32(raw, 0),
            max: get32(raw, 4),
            openmin: bits & 1 != 0,
            openmax: bits & 2 != 0,
            integer: bits & 4 != 0,
            empty: bits & 8 != 0,
        }
    }

    fn store(&self, raw: &mut [u8]) {
        let bits = self.openmin as u32
            | (self.openmax as u32) << 1
            | (self.integer as u32) << 2
            | (self.empty as u32) << 3;
        put32(raw, 0, self.min);
        put32(raw, 4, self.max);
        put32(raw, 8, bits);
    }
}

pub fn get32(raw: &[u8], off: usize) -> u32 {
    let mut b = [0u8; 4];
    b.copy_from_slice(&raw[off..off + 4]);
    u32::from_ne_bytes(b)
}

pub fn put32(raw: &mut [u8], off: usize, value: u32) {
    raw[off..off + 4].copy_from_slice(&value.to_ne_bytes());
}

/// How one parameter follows from others.
#[derive(Clone, Copy)]
enum Rule {
    /// The formats of some sample size, and the reverse.
    FormatOfBits,
    BitsOfFormat,
    /// var = a * b
    Mul(usize, usize, usize),
    /// var = a / b
    Div(usize, usize, usize),
    /// var = a * b / k
    MulDivK(usize, usize, usize, u32),
    /// var = a * k / b
    MulKDiv(usize, usize, u32, usize),
    SubformatOfFormat,
    /// The rates that the hardware lists.
    RateList,
    /// The multiples of what the hardware moves at a time.
    BytesStep(usize),
}

const RULES: [Rule; 24] = [
    Rule::FormatOfBits,
    Rule::BitsOfFormat,
    Rule::Div(SAMPLE_BITS, FRAME_BITS, CHANNELS),
    Rule::Mul(FRAME_BITS, SAMPLE_BITS, CHANNELS),
    Rule::MulKDiv(FRAME_BITS, PERIOD_BYTES, 8, PERIOD_SIZE),
    Rule::MulKDiv(FRAME_BITS, BUFFER_BYTES, 8, BUFFER_SIZE),
    Rule::Div(CHANNELS, FRAME_BITS, SAMPLE_BITS),
    Rule::MulKDiv(RATE, PERIOD_SIZE, USEC, PERIOD_TIME),
    Rule::MulKDiv(RATE, BUFFER_SIZE, USEC, BUFFER_TIME),
    Rule::Div(PERIODS, BUFFER_SIZE, PERIOD_SIZE),
    Rule::Div(PERIOD_SIZE, BUFFER_SIZE, PERIODS),
    Rule::MulKDiv(PERIOD_SIZE, PERIOD_BYTES, 8, FRAME_BITS),
    Rule::MulDivK(PERIOD_SIZE, PERIOD_TIME, RATE, USEC),
    Rule::Mul(BUFFER_SIZE, PERIOD_SIZE, PERIODS),
    Rule::MulKDiv(BUFFER_SIZE, BUFFER_BYTES, 8, FRAME_BITS),
    Rule::MulDivK(BUFFER_SIZE, BUFFER_TIME, RATE, USEC),
    Rule::MulDivK(PERIOD_BYTES, PERIOD_SIZE, FRAME_BITS, 8),
    Rule::MulDivK(BUFFER_BYTES, BUFFER_SIZE, FRAME_BITS, 8),
    Rule::MulKDiv(PERIOD_TIME, PERIOD_SIZE, USEC, RATE),
    Rule::MulKDiv(BUFFER_TIME, BUFFER_SIZE, USEC, RATE),
    Rule::SubformatOfFormat,
    Rule::RateList,
    Rule::BytesStep(PERIOD_BYTES),
    Rule::BytesStep(BUFFER_BYTES),
];

impl Rule {
    /// The parameter it sets, and those it looks at.
    fn var_deps(self) -> (usize, [usize; 2]) {
        match self {
            Rule::FormatOfBits => (FORMAT, [SAMPLE_BITS; 2]),
            Rule::BitsOfFormat => (SAMPLE_BITS, [FORMAT, SAMPLE_BITS]),
            Rule::Mul(v, a, b) | Rule::Div(v, a, b) | Rule::MulDivK(v, a, b, _) => (v, [a, b]),
            Rule::MulKDiv(v, a, _, b) => (v, [a, b]),
            Rule::SubformatOfFormat => (SUBFORMAT, [FORMAT; 2]),
            Rule::RateList => (RATE, [RATE; 2]),
            Rule::BytesStep(v) => (v, [v; 2]),
        }
    }
}

/// The lowest and the highest of some values.
fn span(mut values: impl Iterator<Item = u32>) -> Result<Interval> {
    let first = values.next().ok_or(EINVAL)?;
    let (min, max) = values.fold((first, first), |(lo, hi), v| (lo.min(v), hi.max(v)));
    Ok(Interval::closed(min, max, true))
}

/// What a program asks for, or gets (struct snd_pcm_hw_params).
#[derive(Clone)]
pub struct HwParams {
    pub flags: u32,
    masks: [Mask; MASKS],
    intervals: [Interval; INTERVALS],
    /// Parameters to refine, and those that changed: a bit for each.
    rmask: u32,
    cmask: u32,
    info: u32,
    msbits: u32,
    rate_num: u32,
    rate_den: u32,
    fifo: u64,
}

impl HwParams {
    pub fn load(raw: &[u8; RAW_LEN]) -> Self {
        let mask = |i: usize| {
            let off = OFF_MASKS + i * MASK_LEN;
            Mask(get32(raw, off) as u64 | (get32(raw, off + 4) as u64) << 32)
        };
        let interval = |i: usize| Interval::load(&raw[OFF_INTERVALS + i * INTERVAL_LEN..]);
        Self {
            flags: get32(raw, OFF_FLAGS),
            masks: core::array::from_fn(mask),
            intervals: core::array::from_fn(interval),
            rmask: get32(raw, OFF_RMASK),
            cmask: get32(raw, OFF_CMASK),
            info: get32(raw, OFF_INFO),
            msbits: get32(raw, OFF_MSBITS),
            rate_num: get32(raw, OFF_RATE_NUM),
            rate_den: get32(raw, OFF_RATE_DEN),
            fifo: 0,
        }
    }

    /// Into the struct it came from, whose reserved parts stay.
    pub fn store(&self, raw: &mut [u8; RAW_LEN]) {
        for (i, mask) in self.masks.iter().enumerate() {
            put32(raw, OFF_MASKS + i * MASK_LEN, mask.0 as u32);
            put32(raw, OFF_MASKS + i * MASK_LEN + 4, (mask.0 >> 32) as u32);
        }
        for (i, interval) in self.intervals.iter().enumerate() {
            interval.store(&mut raw[OFF_INTERVALS + i * INTERVAL_LEN..]);
        }
        put32(raw, OFF_RMASK, self.rmask);
        put32(raw, OFF_CMASK, self.cmask);
        put32(raw, OFF_INFO, self.info);
        put32(raw, OFF_MSBITS, self.msbits);
        put32(raw, OFF_RATE_NUM, self.rate_num);
        put32(raw, OFF_RATE_DEN, self.rate_den);
        raw[OFF_FIFO..OFF_FIFO + 8].copy_from_slice(&self.fifo.to_ne_bytes());
        raw[OFF_SYNC..OFF_SYNC + SYNC_LEN].fill(0);
    }

    pub fn interval(&self, param: usize) -> &Interval {
        &self.intervals[param - FIRST_INTERVAL]
    }

    /// The only number of a set after choose().
    pub fn mask(&self, param: usize) -> u32 {
        self.masks[param].first()
    }

    fn refine_interval(&mut self, param: usize, with: &Interval) -> Result<bool> {
        self.intervals[param - FIRST_INTERVAL].refine(with)
    }

    fn apply(&mut self, rule: Rule, hw: &Hardware) -> Result<bool> {
        let (var, [a, b]) = rule.var_deps();
        let formats = self.masks[FORMAT];
        let with = match rule {
            Rule::FormatOfBits => {
                let bits = *self.interval(SAMPLE_BITS);
                let fits = |n: &u32| format(*n).is_none_or(|f| f.bits >= bits.min && f.bits <= bits.max);
                let set = (0..64).filter(fits).fold(0, |set, n| set | 1u64 << n);
                return self.masks[FORMAT].refine(set);
            }
            Rule::SubformatOfFormat => {
                let linear = (0..64).any(|n| formats.has(n) && format(n).is_some_and(|f| f.linear));
                let set = 1 << SUBFORMAT_STD | (linear as u64) << SUBFORMAT_MSBITS_MAX;
                return self.masks[SUBFORMAT].refine(set);
            }
            Rule::BitsOfFormat => {
                span((0..64).filter(|&n| formats.has(n)).filter_map(format).map(|f| f.bits))?
            }
            Rule::RateList => {
                if hw.rates == 0 {
                    return Ok(false);
                }
                let rate = *self.interval(RATE);
                let listed = RATES.iter().enumerate().filter(|(i, _)| hw.rates & (1 << i) != 0);
                span(listed.map(|(_, &r)| r).filter(|&r| rate.min <= r && r <= rate.max))?
            }
            Rule::BytesStep(_) => self.interval(var).step(hw.bytes_step.max(1)),
            Rule::Mul(..) => Interval::mul(self.interval(a), self.interval(b)),
            Rule::Div(..) => Interval::mul_k_div(self.interval(a), 1, self.interval(b)),
            Rule::MulDivK(.., k) => Interval::mul_div_k(self.interval(a), self.interval(b), k),
            Rule::MulKDiv(_, _, k, _) => Interval::mul_k_div(self.interval(a), k, self.interval(b)),
        };
        self.refine_interval(var, &with)
    }

    /// Leave in each set only what the hardware can do together with the
    /// rest. Only the parameters of rmask, and what follows from them, are
    /// looked at.
    pub fn refine(&mut self, hw: &Hardware) -> Result {
        let rmask = core::mem::take(&mut self.rmask);
        let asked = |param: usize| rmask & (1 << param) != 0;

        self.info = 0;
        self.fifo = 0;
        if asked(SAMPLE_BITS) {
            self.msbits = 0;
        }
        if asked(RATE) {
            (self.rate_num, self.rate_den) = (0, 0);
        }
        for param in 0..MASKS {
            if self.masks[param].0 == 0 {
                return Err(EINVAL);
            }
            let changed = asked(param) && self.masks[param].refine(hw.mask(param))?;
            self.cmask |= (changed as u32) << param;
        }
        for param in FIRST_INTERVAL..PARAMS {
            if self.interval(param).is_empty() {
                return Err(EINVAL);
            }
            let changed = asked(param) && self.refine_interval(param, &hw.interval(param))?;
            self.cmask |= (changed as u32) << param;
        }
        // When each parameter last changed and each rule last ran: a rule
        // runs again only after something it looks at changed.
        let mut changed_at: [u32; PARAMS] = core::array::from_fn(|p| asked(p) as u32);
        let mut ran_at = [0u32; RULES.len()];
        let mut now = 2;
        let mut again = true;
        while core::mem::take(&mut again) {
            for (rule, ran) in RULES.iter().zip(ran_at.iter_mut()) {
                let (var, deps) = rule.var_deps();
                if deps.iter().all(|&d| changed_at[d] <= *ran) {
                    continue;
                }
                if self.apply(*rule, hw)? {
                    self.cmask |= 1 << var;
                    changed_at[var] = now;
                    again = true;
                }
                *ran = now;
                now += 1;
            }
        }
        Ok(())
    }

    /// Fix one value of each parameter: the first access, format and
    /// channel count, the lowest rate, the shortest period and the largest
    /// buffer.
    pub fn choose(&mut self, hw: &Hardware) -> Result {
        self.rmask = u32::MAX;
        self.refine(hw)?;
        for param in [ACCESS, FORMAT, SUBFORMAT, CHANNELS, RATE, PERIOD_TIME, BUFFER_SIZE, TICK_TIME] {
            let changed = if param < MASKS {
                let first = Mask(1 << self.masks[param].first());
                core::mem::replace(&mut self.masks[param], first) != first
            } else {
                let interval = &mut self.intervals[param - FIRST_INTERVAL];
                if param == BUFFER_SIZE { interval.keep_last() } else { interval.keep_first() }
            };
            if changed {
                self.cmask |= 1 << param;
                self.rmask = 1 << param;
                self.refine(hw)?;
            }
        }
        Ok(())
    }

    /// What only follows once the parameters it comes from have one value.
    pub fn fixup(&mut self, hw: &Hardware) -> Result {
        let formats = self.masks[FORMAT];
        let one = if formats.single() { format(formats.first()) } else { None };
        if self.msbits == 0 {
            if self.interval(SAMPLE_BITS).single() {
                self.msbits = self.interval(SAMPLE_BITS).value();
            }
            if let Some(f) = one {
                self.msbits = f.width;
            }
        }
        if one.is_some_and(|f| f.linear && self.msbits != 0 && f.width != self.msbits) {
            self.masks[SUBFORMAT].refine(!(1 << SUBFORMAT_MSBITS_MAX))?;
        }
        if self.rate_den == 0 && self.interval(RATE).single() {
            (self.rate_num, self.rate_den) = (self.interval(RATE).value(), 1);
        }
        if self.fifo == 0 {
            self.fifo = hw.fifo_frames as u64;
        }
        if self.info == 0 {
            self.info = hw.info;
        }
        Ok(())
    }
}

impl Hardware {
    fn mask(&self, param: usize) -> u64 {
        match param {
            ACCESS => 1 << ACCESS_RW_INTERLEAVED | 1 << ACCESS_MMAP_INTERLEAVED,
            FORMAT => self.formats,
            _ => u64::MAX,
        }
    }

    fn interval(&self, param: usize) -> Interval {
        let (min, max) = match param {
            CHANNELS => self.channels,
            RATE => self.rate,
            PERIOD_BYTES => self.period_bytes,
            PERIODS => self.periods,
            BUFFER_BYTES => (self.period_bytes.0, self.buffer_bytes_max),
            _ => (0, u32::MAX),
        };
        let integer = !matches!(param, RATE | PERIOD_TIME | BUFFER_TIME | TICK_TIME);
        Interval::closed(min, max, integer)
    }
}
