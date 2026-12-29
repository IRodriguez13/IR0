// SPDX-License-Identifier: GPL-3.0-only
//! A PCM stream (Linux sound/core/pcm_native.c and pcm_lib.c): a ring of
//! frames with two positions. For playback the program writes at appl_ptr
//! and the card reads at hw_ptr; both count up to `boundary`, a multiple of
//! the ring, so that full and empty differ. The state machine, the
//! positions and the waiting are here; a driver only starts, stops and says
//! where it is (PcmOps).

use core::fmt::Write;
use core::sync::atomic::{AtomicU64, Ordering};

use crate::clock;
use crate::errno::{Result, EAGAIN, EBADFD, EBUSY, EINVAL, EIO, ENOSYS, EPIPE};
use crate::page::{Pages, PAGE_SIZE};
use crate::sound::{snd_pcm_status, snd_pcm_sw_params, timespec};
use crate::snd::params::{self, HwParams};
use crate::snd::timer;
use crate::sync::{Mutex, SpinLock, WaitQueue};
use crate::text::Text;
use crate::uaccess::Abi;

pub const ACCESS_MMAP_INTERLEAVED: u32 = 0;
pub const ACCESS_RW_INTERLEAVED: u32 = 3;

// SNDRV_PCM_INFO_*
pub const INFO_MMAP: u32 = 0x1;
pub const INFO_MMAP_VALID: u32 = 0x2;
pub const INFO_INTERLEAVED: u32 = 0x100;
pub const INFO_BLOCK_TRANSFER: u32 = 0x1_0000;
pub const INFO_PAUSE: u32 = 0x8_0000;
pub const INFO_NO_PERIOD_WAKEUP: u32 = 0x80_0000;

/// SNDRV_PCM_HW_PARAMS_NO_PERIOD_WAKEUP
const HW_PARAMS_NO_PERIOD_WAKEUP: u32 = 1 << 2;
const TSTAMP_ENABLE: i32 = 1;
const TSTAMP_TYPE_REALTIME: u32 = 0;
pub const TSTAMP_TYPE_LAST: u32 = 2;
/// sw_params has tstamp_type from this protocol on.
const PROTO_TSTAMP_TYPE: u32 = 2 << 16 | 12;

// struct snd_pcm_mmap_status and snd_pcm_mmap_control
const STATUS_STATE: usize = 0;
const STATUS_HW_PTR: usize = 8;
const STATUS_TSTAMP: usize = 16;
const STATUS_AUDIO_TSTAMP: usize = 40;
const CONTROL_APPL_PTR: usize = 0;
const CONTROL_AVAIL_MIN: usize = 8;

const NSEC: u64 = 1_000_000_000;
/// The shortest that a stream is given to move before it counts as stuck.
const STUCK_MIN_NS: u64 = 100_000_000;

/// SNDRV_PCM_STATE_*
#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(u32)]
pub enum State {
    Open = 0,
    Setup = 1,
    Prepared = 2,
    Running = 3,
    Xrun = 4,
    Draining = 5,
    Paused = 6,
}

impl State {
    fn name(self) -> &'static str {
        match self {
            State::Open => "OPEN",
            State::Setup => "SETUP",
            State::Prepared => "PREPARED",
            State::Running => "RUNNING",
            State::Xrun => "XRUN",
            State::Draining => "DRAINING",
            State::Paused => "PAUSED",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Dir {
    Playback,
    Capture,
}

/// What a stream of the card can do (Linux struct snd_pcm_hardware).
/// Pairs are the least and the most.
pub struct Hardware {
    /// INFO_*
    pub info: u32,
    /// A bit for each SNDRV_PCM_FORMAT_*.
    pub formats: u64,
    /// A bit for each SNDRV_PCM_RATE_*; 0: every rate from the least on.
    pub rates: u32,
    pub rate: (u32, u32),
    pub channels: (u32, u32),
    pub period_bytes: (u32, u32),
    pub periods: (u32, u32),
    pub buffer_bytes_max: u32,
    /// Periods and the ring are multiples of it.
    pub bytes_step: u32,
    pub fifo_frames: u32,
}

/// What hw_params chose.
#[derive(Clone, Copy)]
pub struct Config {
    pub access: u32,
    pub format: u32,
    pub channels: u32,
    pub rate: u32,
    pub period: u64,
    pub buffer: u64,
    pub frame_bytes: usize,
    /// The card need not interrupt at each period.
    pub no_period_wakeup: bool,
}

impl Config {
    pub fn buffer_bytes(&self) -> usize {
        self.buffer as usize * self.frame_bytes
    }

    pub fn ns(&self, frames: u64) -> u64 {
        frames.saturating_mul(NSEC) / self.rate as u64
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Trigger {
    Start,
    Stop,
    Pause,
    Resume,
}

/// A driver's stream (Linux struct snd_pcm_ops). The driver calls
/// Stream::period_elapsed() each time the card finishes a period.
pub trait PcmOps: Sync {
    fn hardware(&self) -> &'static Hardware;
    /// Get ready to play or record `ring` from its start. May sleep; the
    /// stream is stopped.
    fn prepare(&self, config: &Config, ring: &Pages) -> Result;
    /// Under the stream's lock, as pointer(): no sleeping, and only locks
    /// made with SpinLock::new_inner().
    fn trigger(&self, what: Trigger) -> Result;
    /// The frame of the ring that the card is at.
    fn pointer(&self) -> u64;
    /// The program is done with the configuration. May sleep.
    fn hw_free(&self) {}
}

struct Runtime {
    state: State,
    config: Option<Config>,
    /// How many files share it (O_APPEND).
    opens: u32,
    /// Copies to or from the ring under way, or -1: it is being configured.
    users: i32,
    /// Regions that map the ring.
    maps: u32,
    boundary: u64,
    hw_ptr: u64,
    /// hw_ptr of the start of the ring, and of the last period's end.
    hw_base: u64,
    hw_period: u64,
    /// Frames before hw_ptr last wrapped at the boundary.
    wrapped: u64,
    /// When hw_ptr was last looked at.
    seen_ns: u64,
    avail_max: u64,
    /// What a sleeping read or write waits for; 0: none does.
    want: u64,
    start_threshold: u64,
    stop_threshold: u64,
    silence_threshold: u64,
    silence_size: u64,
    silence_start: u64,
    silence_filled: u64,
    tstamp_mode: i32,
    tstamp_type: u32,
    period_step: u32,
    trigger_ns: u64,
    tstamp_ns: u64,
    audio_ns: u64,
    driver_ns: u64,
}

/// One direction of a PCM device of a card.
pub struct Stream {
    pub card: usize,
    pub device: u32,
    pub dir: Dir,
    pub id: &'static str,
    pub name: &'static str,
    ops: &'static dyn PcmOps,
    pub ring: Pages,
    /// What a program may map to see and move the positions without calls.
    pub status: Pages,
    pub control: Pages,
    /// hw_params, hw_free and prepare, one at a time.
    configure: Mutex<()>,
    period_ns: AtomicU64,
    rt: SpinLock<Runtime>,
    pub queue: WaitQueue,
}

pub fn to_timespec(ns: u64) -> timespec {
    timespec { tv_sec: (ns / NSEC) as _, tv_nsec: (ns % NSEC) as _ }
}

/// a - b of two positions that wrap at `boundary`.
fn distance(a: u64, b: u64, boundary: u64) -> u64 {
    if a >= b { a - b } else { a.wrapping_add(boundary).wrapping_sub(b) }
}

impl Stream {
    pub fn new(
        (card, device): (usize, u32),
        dir: Dir,
        (id, name): (&'static str, &'static str),
        ops: &'static dyn PcmOps,
    ) -> Result<Self> {
        let rt = Runtime {
            state: State::Open,
            config: None,
            opens: 0,
            users: 0,
            maps: 0,
            boundary: 0,
            hw_ptr: 0,
            hw_base: 0,
            hw_period: 0,
            wrapped: 0,
            seen_ns: 0,
            avail_max: 0,
            want: 0,
            start_threshold: 0,
            stop_threshold: 0,
            silence_threshold: 0,
            silence_size: 0,
            silence_start: 0,
            silence_filled: 0,
            tstamp_mode: 0,
            tstamp_type: TSTAMP_TYPE_REALTIME,
            period_step: 1,
            trigger_ns: 0,
            tstamp_ns: 0,
            audio_ns: 0,
            driver_ns: 0,
        };
        Ok(Self {
            card,
            device,
            dir,
            id,
            name,
            ops,
            ring: Pages::zeroed(ops.hardware().buffer_bytes_max as usize)?,
            status: Pages::zeroed(PAGE_SIZE)?,
            control: Pages::zeroed(PAGE_SIZE)?,
            configure: Mutex::new(()),
            period_ns: AtomicU64::new(0),
            rt: SpinLock::new(rt),
            queue: WaitQueue::new(),
        })
    }

    fn playback(&self) -> bool {
        self.dir == Dir::Playback
    }

    // The positions. appl_ptr and avail_min are in a page that the program
    // may write at any time: read once, and any value must do no harm.

    fn appl_ptr(&self) -> u64 {
        self.control.read64(CONTROL_APPL_PTR)
    }

    fn avail_min(&self) -> u64 {
        self.control.read64(CONTROL_AVAIL_MIN)
    }

    /// Frames that the program may write, or read, now.
    fn avail(&self, rt: &Runtime) -> u64 {
        let buffer = rt.config.map_or(0, |c| c.buffer);
        let (hw, appl) = (rt.hw_ptr, self.appl_ptr());
        if !self.playback() {
            return distance(hw, appl, rt.boundary);
        }
        // Linux snd_pcm_playback_avail(): signed, wrapped to one boundary.
        let avail = hw.wrapping_add(buffer).wrapping_sub(appl) as i64;
        if avail < 0 {
            avail.wrapping_add(rt.boundary as i64) as u64
        } else if avail as u64 >= rt.boundary && rt.boundary != 0 {
            avail as u64 - rt.boundary
        } else {
            avail as u64
        }
    }

    /// Frames that the card still has to play, or room it has to record.
    /// Negative: the program is behind it.
    fn hw_avail(&self, rt: &Runtime) -> i64 {
        let buffer = rt.config.map_or(0, |c| c.buffer);
        (buffer as i64).wrapping_sub(self.avail(rt) as i64)
    }

    fn set_state(&self, rt: &mut Runtime, state: State) {
        rt.state = state;
        self.status.write32(STATUS_STATE, state as u32);
    }

    fn set_hw_ptr(&self, rt: &mut Runtime, hw_ptr: u64) {
        rt.hw_ptr = hw_ptr;
        self.status.write64(STATUS_HW_PTR, hw_ptr);
    }

    fn now(rt: &Runtime) -> u64 {
        if rt.tstamp_type == TSTAMP_TYPE_REALTIME { clock::real_ns() } else { clock::mono_ns() }
    }

    fn write_time(&self, off: usize, ns: u64) {
        self.status.write64(off, ns / NSEC);
        self.status.write64(off + 8, ns % NSEC);
    }

    /// The time of the position, for a program that asked for it.
    fn update_tstamp(&self, rt: &mut Runtime, now: u64) {
        let Some(config) = rt.config.filter(|_| rt.tstamp_mode == TSTAMP_ENABLE) else {
            return;
        };
        let frames = rt.wrapped.wrapping_add(rt.hw_ptr);
        let rate = config.rate as u64;
        let audio = (frames / rate).wrapping_mul(NSEC).wrapping_add(frames % rate * NSEC / rate);
        if audio != rt.audio_ns {
            rt.audio_ns = audio;
            rt.tstamp_ns = now;
            self.write_time(STATUS_AUDIO_TSTAMP, audio);
            self.write_time(STATUS_TSTAMP, now);
        }
        rt.driver_ns = Self::now(rt);
    }

    fn running(&self, rt: &Runtime) -> bool {
        rt.state == State::Running || (rt.state == State::Draining && self.playback())
    }

    /// Stop the card if it runs, and be in `state`.
    fn stop(&self, rt: &mut Runtime, state: State) {
        if self.running(rt) {
            // It is stopped for the program whatever the card says.
            let _ = self.ops.trigger(Trigger::Stop);
        }
        if rt.state != state {
            rt.trigger_ns = Self::now(rt);
            self.set_state(rt, state);
            timer::notify(self, timer::Event::Stop);
        }
        self.queue.wake();
    }

    fn xrun(&self, rt: &mut Runtime) {
        if rt.tstamp_mode == TSTAMP_ENABLE {
            rt.tstamp_ns = Self::now(rt);
            self.write_time(STATUS_TSTAMP, rt.tstamp_ns);
        }
        self.stop(rt, State::Xrun);
    }

    /// After a position moved: the end of a drain, an underrun, or whoever
    /// waited for the room.
    fn update_state(&self, rt: &mut Runtime) -> Result {
        let avail = self.avail(rt);

        rt.avail_max = rt.avail_max.max(avail);
        if rt.state == State::Draining {
            if avail >= rt.config.map_or(0, |c| c.buffer) {
                self.stop(rt, State::Setup);
                return Err(EPIPE);
            }
        } else if avail >= rt.stop_threshold {
            self.xrun(rt);
            return Err(EPIPE);
        }
        if avail >= self.avail_min() || (rt.want != 0 && avail >= rt.want) {
            self.queue.wake();
        }
        Ok(())
    }

    /// Ask the card where it is (Linux snd_pcm_update_hw_ptr0()).
    /// `period`: it says that one more period is done.
    fn update_hw_ptr(&self, rt: &mut Runtime, period: bool) -> Result {
        let Some(config) = rt.config else {
            return Ok(());
        };
        let buffer = config.buffer;
        let old = rt.hw_ptr;
        let pos = self.ops.pointer() % buffer;
        let now = clock::mono_ns();
        let stamp = Self::now(rt);
        let half = config.ns(buffer) / 2;
        let mut base = rt.hw_base;
        let mut wraps = 0;
        let mut turn = |base: &mut u64| {
            *base += buffer;
            if *base >= rt.boundary {
                *base = 0;
                wraps += 1;
            }
        };
        // The card is where it was a whole turn ago, unless the interrupt
        // is one that a look between two of them already counted.
        let late = now.saturating_sub(rt.seen_ns) > half;
        if base + pos < old || (period && rt.hw_period + config.period > base + pos && late) {
            turn(&mut base);
        }
        let delta = distance(base + pos, old, rt.boundary);
        if config.no_period_wakeup {
            // No interrupt tells of whole turns: the clock does.
            let elapsed = now.saturating_sub(rt.seen_ns);
            let mut missing = elapsed.saturating_sub(config.ns(delta));
            while elapsed >= half && missing > half {
                turn(&mut base);
                missing = missing.saturating_sub(config.ns(buffer));
            }
        } else if delta >= buffer + config.period {
            return Ok(());
        }
        let new = base + pos;
        rt.seen_ns = now;
        if new == old {
            self.update_tstamp(rt, stamp);
            return Ok(());
        }
        if self.playback() && rt.silence_size > 0 {
            self.silence(rt, Some(new));
        }
        if period {
            let done = distance(new, rt.hw_period, rt.boundary);
            rt.hw_period += done - done % config.period;
            if rt.hw_period >= rt.boundary {
                rt.hw_period -= rt.boundary;
            }
        }
        rt.hw_base = base;
        rt.wrapped = rt.wrapped.wrapping_add(wraps * rt.boundary);
        self.set_hw_ptr(rt, new);
        self.update_tstamp(rt, stamp);
        self.update_state(rt)
    }

    /// The card finished a period. From its interrupt, without locks held.
    pub fn period_elapsed(&self) {
        let mut rt = self.rt.lock();
        if self.running(&rt) && self.update_hw_ptr(&mut rt, true).is_ok() {
            timer::notify(self, timer::Event::Tick);
        }
    }

    /// Put silence after what the program wrote, or over what was played
    /// (Linux snd_pcm_playback_silence()). `new`: where the card is now.
    fn silence(&self, rt: &mut Runtime, new: Option<u64>) {
        let Some(config) = rt.config else {
            return;
        };
        // Frames of the filled part from `from` to `to` are gone.
        let gone = |rt: &mut Runtime, from: u64, to: u64| {
            let gone = distance(to, from, rt.boundary);
            rt.silence_filled = rt.silence_filled.saturating_sub(gone);
            rt.silence_start = to;
        };
        let frames = if rt.silence_size < rt.boundary {
            let appl = self.appl_ptr();
            if appl >= rt.boundary {
                return;
            }
            let start = rt.silence_start;
            gone(rt, start, appl);
            let queued = distance(appl, new.unwrap_or(rt.hw_ptr), rt.boundary);
            let ahead = queued + rt.silence_filled;
            rt.silence_threshold.saturating_sub(ahead).min(rt.silence_size)
        } else {
            let hw_ptr = rt.hw_ptr;
            match new {
                None => {
                    let queued = distance(self.appl_ptr(), hw_ptr, rt.boundary);
                    rt.silence_filled = if queued > config.buffer { 0 } else { queued };
                    rt.silence_start = hw_ptr;
                }
                Some(new) => gone(rt, hw_ptr, new),
            }
            config.buffer.saturating_sub(rt.silence_filled)
        };
        let mut left = frames.min(config.buffer);
        let mut at = (rt.silence_start + rt.silence_filled) % config.buffer;
        rt.silence_filled += left;
        while left > 0 {
            let n = left.min(config.buffer - at);
            let _ = self.fill_silence(&config, at, n);
            left -= n;
            at = 0;
        }
    }

    fn fill_silence(&self, config: &Config, at: u64, frames: u64) -> Result {
        let pattern = params::format(config.format).map_or(&[0u8][..], |f| f.silence);
        self.ring.fill(at as usize * config.frame_bytes, frames as usize * config.frame_bytes, pattern)
    }

    // Open and close.

    /// Take the stream for one more file. EAGAIN: another program has it.
    pub fn attach(&self, share: bool) -> Result {
        let mut rt = self.rt.lock();
        match (rt.opens, share) {
            (0, true) => Err(EBADFD),
            (0, false) => {
                rt.opens = 1;
                rt.tstamp_mode = 0;
                rt.tstamp_type = TSTAMP_TYPE_REALTIME;
                self.set_hw_ptr(&mut rt, 0);
                self.control.write64(CONTROL_APPL_PTR, 0);
                self.control.write64(CONTROL_AVAIL_MIN, 0);
                Ok(())
            }
            (_, true) => {
                rt.opens += 1;
                Ok(())
            }
            (_, false) => Err(EAGAIN),
        }
    }

    pub fn is_free(&self) -> bool {
        self.rt.lock().opens == 0
    }

    pub fn detach(&self) {
        let last = {
            let mut rt = self.rt.lock();
            if rt.opens > 1 {
                rt.opens -= 1;
                return;
            }
            if rt.state != State::Open {
                self.stop(&mut rt, State::Setup);
            }
            self.period_ns.store(0, Ordering::Relaxed);
            rt.config.take()
        };
        if last.is_some() {
            self.ops.hw_free();
        }
        let mut rt = self.rt.lock();
        self.set_state(&mut rt, State::Open);
        rt.opens = 0;
        drop(rt);
        self.queue.wake();
    }

    pub fn is_open_state(&self) -> bool {
        self.rt.lock().state == State::Open
    }

    pub fn hardware(&self) -> &'static Hardware {
        self.ops.hardware()
    }

    pub fn map_count(&self, more: bool) {
        let mut rt = self.rt.lock();
        rt.maps = if more { rt.maps + 1 } else { rt.maps.saturating_sub(1) };
    }

    /// What hw_params chose, if it did.
    pub fn config(&self) -> Option<Config> {
        self.rt.lock().config
    }

    /// The time of a period in ns, 0 before hw_params. Takes no lock.
    pub fn period_ns(&self) -> u64 {
        self.period_ns.load(Ordering::Relaxed)
    }

    // Configuration.

    /// Run `f` while nobody copies to or from the ring: EBUSY if one does.
    fn configuring<R>(&self, f: impl FnOnce() -> Result<R>) -> Result<R> {
        let _one = self.configure.lock();
        {
            let mut rt = self.rt.lock();
            if rt.users > 0 {
                return Err(EBUSY);
            }
            rt.users = -1;
        }
        let ret = f();
        self.rt.lock().users = 0;
        ret
    }

    pub fn hw_refine(&self, params: &mut HwParams) -> Result {
        if !matches!(self.rt.lock().state, State::Open | State::Setup | State::Prepared) {
            return Err(EBADFD);
        }
        params.refine(self.hardware())?;
        params.fixup(self.hardware())
    }

    pub fn hw_params(&self, params: &mut HwParams) -> Result {
        self.configuring(|| {
            {
                let rt = self.rt.lock();
                let idle = matches!(rt.state, State::Open | State::Setup | State::Prepared);
                if !idle || rt.maps != 0 {
                    return Err(EBADFD);
                }
            }
            match self.choose(params) {
                Ok(config) => {
                    self.set_config(config);
                    Ok(())
                }
                Err(err) => {
                    // The old configuration is gone too, as in Linux.
                    self.ops.hw_free();
                    let mut rt = self.rt.lock();
                    rt.config = None;
                    self.set_state(&mut rt, State::Open);
                    Err(err)
                }
            }
        })
    }

    fn choose(&self, params: &mut HwParams) -> Result<Config> {
        let hw = self.hardware();
        params.choose(hw)?;
        params.fixup(hw)?;
        let value = |param| params.interval(param).value();
        let format = params.mask(params::FORMAT);
        let channels = value(params::CHANNELS);
        let bits = params::format(format).ok_or(EINVAL)?.bits;
        let config = Config {
            access: params.mask(params::ACCESS),
            format,
            channels,
            rate: value(params::RATE),
            period: value(params::PERIOD_SIZE) as u64,
            buffer: value(params::BUFFER_SIZE) as u64,
            frame_bytes: (bits * channels / 8) as usize,
            no_period_wakeup: hw.info & INFO_NO_PERIOD_WAKEUP != 0
                && params.flags & HW_PARAMS_NO_PERIOD_WAKEUP != 0,
        };
        let whole = config.rate != 0 && config.period != 0 && config.buffer != 0 && config.frame_bytes != 0;
        if !whole || config.buffer_bytes() > self.ring.len() {
            return Err(EINVAL);
        }
        // Nothing of what the last program played or recorded.
        self.ring.fill(0, self.ring.len(), &[0])?;
        Ok(config)
    }

    fn set_config(&self, config: Config) {
        let mut rt = self.rt.lock();
        rt.config = Some(config);
        self.period_ns.store(config.ns(config.period), Ordering::Relaxed);
        rt.tstamp_mode = 0;
        rt.period_step = 1;
        rt.start_threshold = 1;
        rt.stop_threshold = config.buffer;
        rt.silence_threshold = 0;
        rt.silence_size = 0;
        // The largest power of two times the ring that an i64 holds.
        rt.boundary = config.buffer;
        while rt.boundary * 2 <= i64::MAX as u64 - config.buffer {
            rt.boundary *= 2;
        }
        self.control.write64(CONTROL_AVAIL_MIN, config.period);
        self.set_state(&mut rt, State::Setup);
    }

    pub fn hw_free(&self) -> Result {
        self.configuring(|| {
            {
                let rt = self.rt.lock();
                if !matches!(rt.state, State::Setup | State::Prepared) || rt.maps != 0 {
                    return Err(EBADFD);
                }
            }
            self.ops.hw_free();
            let mut rt = self.rt.lock();
            rt.config = None;
            self.period_ns.store(0, Ordering::Relaxed);
            self.set_state(&mut rt, State::Open);
            Ok(())
        })
    }

    pub fn sw_params(&self, sw: &mut snd_pcm_sw_params) -> Result {
        let mut rt = self.rt.lock();
        let config = rt.config.ok_or(EBADFD)?;
        let typed = sw.proto >= PROTO_TSTAMP_TYPE;
        if !(0..=TSTAMP_ENABLE).contains(&sw.tstamp_mode)
            || (typed && sw.tstamp_type > TSTAMP_TYPE_LAST)
            || sw.avail_min == 0
        {
            return Err(EINVAL);
        }
        let silence_ok = if sw.silence_size >= rt.boundary {
            sw.silence_threshold == 0
        } else {
            sw.silence_size <= sw.silence_threshold && sw.silence_threshold <= config.buffer
        };
        if !silence_ok {
            return Err(EINVAL);
        }
        rt.tstamp_mode = sw.tstamp_mode;
        if typed {
            rt.tstamp_type = sw.tstamp_type;
        }
        rt.period_step = sw.period_step;
        self.control.write64(CONTROL_AVAIL_MIN, sw.avail_min);
        rt.start_threshold = sw.start_threshold;
        rt.stop_threshold = sw.stop_threshold;
        rt.silence_threshold = sw.silence_threshold;
        rt.silence_size = sw.silence_size;
        sw.boundary = rt.boundary;
        if self.running(&rt) {
            if self.playback() && rt.silence_size > 0 {
                self.silence(&mut rt, None);
            }
            return self.update_state(&mut rt);
        }
        Ok(())
    }

    pub fn set_tstamp_type(&self, kind: u32) -> Result {
        if kind > TSTAMP_TYPE_LAST {
            return Err(EINVAL);
        }
        self.rt.lock().tstamp_type = kind;
        Ok(())
    }

    // The state machine.

    pub fn prepare(&self) -> Result {
        {
            let mut rt = self.rt.lock();
            if rt.state == State::Paused {
                self.stop(&mut rt, State::Setup);
            }
        }
        self.configuring(|| {
            let config = {
                let rt = self.rt.lock();
                if self.running(&rt) {
                    return Err(EBUSY);
                }
                rt.config.ok_or(EBADFD)?
            };
            self.ops.prepare(&config, &self.ring)?;
            let mut rt = self.rt.lock();
            self.set_hw_ptr(&mut rt, 0);
            self.rewind(&mut rt, &config);
            self.set_state(&mut rt, State::Prepared);
            Ok(())
        })
    }

    /// Count the positions from the start of the ring that hw_ptr is in.
    fn rewind(&self, rt: &mut Runtime, config: &Config) {
        rt.hw_base = 0;
        rt.wrapped = 0;
        rt.hw_period = rt.hw_ptr - rt.hw_ptr % config.period;
        rt.silence_start = rt.hw_ptr;
        rt.silence_filled = 0;
        self.control.write64(CONTROL_APPL_PTR, rt.hw_ptr);
    }

    pub fn reset(&self) -> Result {
        let mut rt = self.rt.lock();
        let config = rt.config.ok_or(EBADFD)?;
        if !matches!(rt.state, State::Running | State::Prepared | State::Paused) {
            return Err(EBADFD);
        }
        let moved = rt.state == State::Running && self.update_hw_ptr(&mut rt, false).is_ok();
        let hw_ptr = if moved { rt.hw_ptr % config.buffer } else { 0 };
        self.set_hw_ptr(&mut rt, hw_ptr);
        self.rewind(&mut rt, &config);
        if self.playback() && rt.silence_size > 0 {
            self.silence(&mut rt, None);
        }
        Ok(())
    }

    fn start_as(&self, rt: &mut Runtime, state: State) -> Result {
        // The program's last writes are in the ring before the card reads.
        crate::dma::wmb();
        self.ops.trigger(Trigger::Start)?;
        rt.trigger_ns = Self::now(rt);
        rt.seen_ns = clock::mono_ns();
        self.set_state(rt, state);
        if self.playback() && rt.silence_size > 0 {
            self.silence(rt, None);
        }
        timer::notify(self, timer::Event::Start);
        Ok(())
    }

    fn start_locked(&self, rt: &mut Runtime) -> Result {
        if rt.state != State::Prepared || rt.users < 0 {
            return Err(EBADFD);
        }
        // Linux snd_pcm_playback_data(): one that never stops may start empty.
        if self.playback() && rt.stop_threshold < rt.boundary && self.hw_avail(rt) <= 0 {
            return Err(EPIPE);
        }
        self.start_as(rt, State::Running)
    }

    pub fn start(&self) -> Result {
        self.start_locked(&mut self.rt.lock())
    }

    pub fn drop_frames(&self) -> Result {
        let mut rt = self.rt.lock();
        if rt.state == State::Open {
            return Err(EBADFD);
        }
        self.stop(&mut rt, State::Setup);
        Ok(())
    }

    pub fn pause(&self, on: bool) -> Result {
        let mut rt = self.rt.lock();
        let (from, to, what) = if on {
            (State::Running, State::Paused, Trigger::Pause)
        } else {
            (State::Paused, State::Running, Trigger::Resume)
        };
        if self.hardware().info & INFO_PAUSE == 0 {
            return Err(ENOSYS);
        }
        if rt.state != from {
            return Err(EBADFD);
        }
        if on {
            self.update_hw_ptr(&mut rt, false)?;
        }
        self.ops.trigger(what)?;
        rt.seen_ns = clock::mono_ns();
        rt.trigger_ns = Self::now(&rt);
        self.set_state(&mut rt, to);
        timer::notify(self, if on { timer::Event::Pause } else { timer::Event::Continue });
        self.queue.wake();
        Ok(())
    }

    pub fn force_xrun(&self) -> Result {
        let mut rt = self.rt.lock();
        match rt.state {
            State::Xrun => Ok(()),
            State::Running => {
                self.xrun(&mut rt);
                Ok(())
            }
            _ => Err(EBADFD),
        }
    }

    /// How long the card may take for `frames` before it counts as stuck.
    fn patience(&self, rt: &Runtime) -> u64 {
        match rt.config {
            Some(c) if !c.no_period_wakeup => {
                clock::mono_ns().saturating_add((c.ns(c.buffer) / 10 * 11).max(STUCK_MIN_NS))
            }
            _ => u64::MAX,
        }
    }

    /// Play what is in the ring to its end, or keep what was recorded.
    pub fn drain(&self, nonblock: bool) -> Result {
        let paused = self.rt.lock().state == State::Paused;
        if paused {
            self.pause(false)?;
        }
        {
            let mut rt = self.rt.lock();
            if rt.state == State::Open {
                return Err(EBADFD);
            }
            if self.running(&rt) {
                self.update_hw_ptr(&mut rt, false)?;
            }
            match (self.dir, rt.state) {
                (Dir::Playback, State::Prepared) if self.hw_avail(&rt) > 0 => {
                    self.start_as(&mut rt, State::Draining)?;
                }
                (Dir::Playback, State::Prepared | State::Xrun) => self.set_state(&mut rt, State::Setup),
                (Dir::Playback, State::Running) => self.set_state(&mut rt, State::Draining),
                (Dir::Capture, State::Running) => {
                    let left = self.avail(&rt) > 0;
                    self.stop(&mut rt, if left { State::Draining } else { State::Setup });
                }
                _ => {}
            }
        }
        if nonblock {
            return Err(EAGAIN);
        }
        loop {
            let (seen, deadline) = {
                let rt = self.rt.lock();
                if !self.playback() || rt.state != State::Draining {
                    return Ok(());
                }
                (rt.hw_ptr, self.patience(&rt))
            };
            let moved = || {
                let rt = self.rt.lock();
                rt.state != State::Draining || rt.hw_ptr != seen
            };
            if !self.queue.wait(deadline, moved)? {
                let mut rt = self.rt.lock();
                self.stop(&mut rt, State::Setup);
                return Err(EIO);
            }
        }
    }

    // The positions, for the program.

    /// Bring hw_ptr up to date, or say why there is none.
    fn sync(&self, rt: &mut Runtime) -> Result {
        match rt.state {
            State::Draining if !self.playback() => Ok(()),
            State::Draining | State::Running => self.update_hw_ptr(rt, false),
            State::Prepared | State::Paused => Ok(()),
            State::Xrun => Err(EPIPE),
            _ => Err(EBADFD),
        }
    }

    pub fn hwsync(&self) -> Result {
        self.sync(&mut self.rt.lock())
    }

    fn delay_locked(&self, rt: &Runtime) -> i64 {
        if self.playback() { self.hw_avail(rt) } else { self.avail(rt) as i64 }
    }

    pub fn delay(&self) -> Result<i64> {
        let mut rt = self.rt.lock();
        self.sync(&mut rt)?;
        Ok(self.delay_locked(&rt))
    }

    /// Move appl_ptr by at most `frames`, back over what the card has not
    /// reached or on over what is free. How many it moved.
    pub fn move_appl(&self, frames: u64, back: bool) -> Result<u64> {
        if frames == 0 {
            return Ok(0);
        }
        let mut rt = self.rt.lock();
        self.sync(&mut rt)?;
        let room = if back { self.hw_avail(&rt) } else { self.avail(&rt) as i64 };
        let n = frames.min(room.max(0) as u64);
        let appl = self.appl_ptr();
        if appl >= rt.boundary {
            return Ok(0);
        }
        let new = if back { distance(appl, n, rt.boundary) } else { (appl + n) % rt.boundary };
        self.control.write64(CONTROL_APPL_PTR, new);
        Ok(n)
    }

    /// SNDRV_PCM_IOCTL_SYNC_PTR for a program that does not map the two
    /// pages: `appl` and `avail_min` to set, None to read.
    pub fn sync_ptr(&self, hwsync: bool, appl: Option<u64>, avail_min: Option<u64>) -> Result<Positions> {
        let mut rt = self.rt.lock();
        if hwsync {
            self.sync(&mut rt)?;
        }
        if let Some(appl) = appl.filter(|&a| a != self.appl_ptr()) {
            if appl >= rt.boundary {
                return Err(EINVAL);
            }
            self.control.write64(CONTROL_APPL_PTR, appl);
        }
        if let Some(min) = avail_min {
            self.control.write64(CONTROL_AVAIL_MIN, min);
        }
        Ok(Positions {
            state: rt.state as u32,
            hw_ptr: rt.hw_ptr,
            tstamp: to_timespec(rt.tstamp_ns),
            audio_tstamp: to_timespec(rt.audio_ns),
            appl_ptr: self.appl_ptr(),
            avail_min: self.avail_min(),
        })
    }

    pub fn status(&self) -> snd_pcm_status {
        let mut out = snd_pcm_status::zeroed();
        let mut rt = self.rt.lock();
        if rt.state == State::Open {
            return out;
        }
        if self.running(&rt) {
            // An underrun found now is in the state below.
            let _ = self.update_hw_ptr(&mut rt, false);
        }
        out.state = rt.state as _;
        out.trigger_tstamp = to_timespec(rt.trigger_ns);
        if rt.tstamp_mode == TSTAMP_ENABLE {
            if self.running(&rt) {
                out.tstamp = to_timespec(rt.tstamp_ns);
                out.driver_tstamp = to_timespec(rt.driver_ns);
                out.audio_tstamp = to_timespec(rt.audio_ns);
            } else {
                out.tstamp = to_timespec(Self::now(&rt));
            }
        }
        out.appl_ptr = self.appl_ptr() as _;
        out.hw_ptr = rt.hw_ptr as _;
        out.avail = self.avail(&rt) as _;
        out.delay = if self.running(&rt) { self.delay_locked(&rt) as _ } else { 0 };
        out.avail_max = core::mem::take(&mut rt.avail_max) as _;
        out
    }

    /// (the events of the direction are there, an error is)
    pub fn poll(&self) -> (bool, bool) {
        let rt = self.rt.lock();
        let avail = self.avail(&rt);
        match rt.state {
            State::Running | State::Prepared | State::Paused => (avail >= self.avail_min(), false),
            State::Draining if self.playback() => (false, false),
            State::Draining => (true, avail == 0),
            _ => (true, true),
        }
    }

    // Read and write.

    /// Whether a read or a write can go on in this state.
    fn accessible(&self, rt: &Runtime) -> Result {
        match rt.state {
            State::Prepared | State::Running | State::Paused => Ok(()),
            State::Draining if !self.playback() => Ok(()),
            State::Xrun => Err(EPIPE),
            _ => Err(EBADFD),
        }
    }

    /// Copy `frames` between the ring and user address `buf`, sleeping for
    /// room unless `nonblock`. How many went, or why none did.
    pub fn transfer(&self, buf: u64, frames: u64, nonblock: bool) -> Result<u64> {
        let config = {
            let mut rt = self.rt.lock();
            let config = rt.config.ok_or(EBADFD)?;
            if config.access != ACCESS_RW_INTERLEAVED && config.channels > 1 {
                return Err(EINVAL);
            }
            if rt.users < 0 {
                return Err(EBUSY);
            }
            rt.users += 1;
            config
        };
        let mut done = 0;
        let ret = self.transfer_all(&config, buf, frames, nonblock, &mut done);
        let mut rt = self.rt.lock();
        rt.users -= 1;
        rt.want = 0;
        match ret {
            Ok(()) => {
                if done > 0 && self.running(&rt) {
                    let _ = self.update_state(&mut rt);
                }
                Ok(done)
            }
            Err(_) if done > 0 => Ok(done),
            Err(err) => Err(err),
        }
    }

    fn transfer_all(&self, config: &Config, buf: u64, frames: u64, nonblock: bool, done: &mut u64) -> Result {
        if frames == 0 {
            return Ok(());
        }
        {
            let mut rt = self.rt.lock();
            self.accessible(&rt)?;
            if rt.state == State::Running {
                // An underrun is what accessible() finds below.
                let _ = self.update_hw_ptr(&mut rt, false);
            }
            if !self.playback() && rt.state == State::Prepared && frames >= rt.start_threshold {
                self.start_locked(&mut rt)?;
            }
        }
        while *done < frames {
            let left = frames - *done;
            let (at, n) = {
                let mut rt = self.rt.lock();
                self.accessible(&rt)?;
                let avail = self.avail(&rt);
                if avail == 0 {
                    if rt.state == State::Draining {
                        self.stop(&mut rt, State::Setup);
                        return Ok(());
                    }
                    if nonblock {
                        return Err(EAGAIN);
                    }
                    let want = left.min(self.avail_min().max(1));
                    rt.want = want;
                    let deadline = self.patience(&rt);
                    drop(rt);
                    self.wait_avail(want, deadline)?;
                    continue;
                }
                let at = self.appl_ptr() % config.buffer;
                (at, left.min(avail).min(config.buffer - at))
            };
            let (off, len) = (at as usize * config.frame_bytes, n as usize * config.frame_bytes);
            let user = buf.wrapping_add(*done * config.frame_bytes as u64);
            if self.playback() {
                self.ring.copy_from_user(off, user, len)?;
            } else {
                self.ring.copy_to_user(off, user, len)?;
            }
            let mut rt = self.rt.lock();
            self.accessible(&rt)?;
            let appl = self.appl_ptr() % rt.boundary;
            self.control.write64(CONTROL_APPL_PTR, (appl + n) % rt.boundary);
            *done += n;
            if self.playback()
                && rt.state == State::Prepared
                && self.hw_avail(&rt) >= rt.start_threshold.min(i64::MAX as u64) as i64
            {
                self.start_locked(&mut rt)?;
            }
        }
        Ok(())
    }

    fn wait_avail(&self, want: u64, deadline: u64) -> Result {
        let ready = || {
            let rt = self.rt.lock();
            self.accessible(&rt).is_err() || rt.state == State::Draining || self.avail(&rt) >= want
        };
        if self.queue.wait(deadline, ready)? {
            let drained = self.playback() && self.rt.lock().state == State::Draining;
            return if drained { Err(EPIPE) } else { Ok(()) };
        }
        // In a pause nothing moves; else the card should have.
        match self.rt.lock().state {
            State::Paused => Ok(()),
            _ => Err(EIO),
        }
    }

    // /proc/asound

    pub fn show_hw_params(&self, out: &mut Text<'_>) -> Result {
        let rt = self.rt.lock();
        let Some(c) = rt.config else {
            write!(out, "{}", if rt.opens == 0 { "closed\n" } else { "no setup\n" })?;
            return Ok(());
        };
        let access = if c.access == ACCESS_MMAP_INTERLEAVED { "MMAP_INTERLEAVED" } else { "RW_INTERLEAVED" };
        writeln!(out, "access: {access}\nformat: {}", params::format_name(c.format))?;
        writeln!(out, "subformat: STD\nchannels: {}", c.channels)?;
        writeln!(out, "rate: {} ({}/1)", c.rate, c.rate)?;
        writeln!(out, "period_size: {}\nbuffer_size: {}", c.period, c.buffer)?;
        Ok(())
    }

    pub fn show_sw_params(&self, out: &mut Text<'_>) -> Result {
        let rt = self.rt.lock();
        if rt.config.is_none() {
            write!(out, "{}", if rt.opens == 0 { "closed\n" } else { "no setup\n" })?;
            return Ok(());
        }
        let mode = if rt.tstamp_mode == TSTAMP_ENABLE { "ENABLE" } else { "NONE" };
        writeln!(out, "tstamp_mode: {mode}\nperiod_step: {}", rt.period_step)?;
        writeln!(out, "avail_min: {}", self.avail_min())?;
        writeln!(out, "start_threshold: {}\nstop_threshold: {}", rt.start_threshold, rt.stop_threshold)?;
        writeln!(out, "silence_threshold: {}\nsilence_size: {}", rt.silence_threshold, rt.silence_size)?;
        writeln!(out, "boundary: {}", rt.boundary)?;
        Ok(())
    }

    pub fn show_status(&self, out: &mut Text<'_>) -> Result {
        let mut rt = self.rt.lock();
        if rt.opens == 0 {
            writeln!(out, "closed")?;
            return Ok(());
        }
        if self.running(&rt) {
            let _ = self.update_hw_ptr(&mut rt, false);
        }
        writeln!(out, "state: {}", rt.state.name())?;
        writeln!(out, "trigger_time: {}.{:09}", rt.trigger_ns / NSEC, rt.trigger_ns % NSEC)?;
        writeln!(out, "tstamp      : {}.{:09}", rt.tstamp_ns / NSEC, rt.tstamp_ns % NSEC)?;
        writeln!(out, "delay       : {}\navail       : {}", self.delay_locked(&rt), self.avail(&rt))?;
        writeln!(out, "avail_max   : {}\n-----", rt.avail_max)?;
        writeln!(out, "hw_ptr      : {}\nappl_ptr    : {}", rt.hw_ptr, self.appl_ptr())?;
        Ok(())
    }
}

/// What sync_ptr() gives back.
pub struct Positions {
    pub state: u32,
    pub hw_ptr: u64,
    pub tstamp: timespec,
    pub audio_tstamp: timespec,
    pub appl_ptr: u64,
    pub avail_min: u64,
}
