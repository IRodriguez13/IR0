// SPDX-License-Identifier: GPL-3.0-only
//! /dev/snd/timer (Linux sound/core/timer.c and pcm_timer.c): tells a
//! program each time a stream finished a period, whoever has the stream
//! open. Programs that mix into one ring wait on it. Each stream is a timer
//! of class PCM; one tick is one period.

use core::sync::atomic::{AtomicU32, Ordering};

use crate::chrdev::{CharDevice, Dir as Side, POLLIN, POLLRDNORM};
use crate::clock;
use crate::errno::{Result, EAGAIN, EBADFD, EBUSY, EINVAL, EMFILE, ENODEV, ENOSYS, ENOTTY};
use crate::heap::HeapArray;
use crate::snd::ioctl::{io, ior, iow, iowr, put_str};
use crate::snd::pcm::{to_timespec, Dir, Stream};
use crate::snd::{self, NO_CARD};
use crate::sound::{
    snd_timer_ginfo, snd_timer_gparams, snd_timer_gstatus, snd_timer_id, snd_timer_info,
    snd_timer_params, snd_timer_read, snd_timer_select, snd_timer_status, snd_timer_tread,
};
use crate::sync::{SpinLock, WaitQueue};
use crate::text::Text;
use crate::uaccess::{read, write, Abi};
use crate::uio::Iter;

/// SNDRV_TIMER_VERSION: 2.0.8
const VERSION: i32 = 2 << 16 | 8;

const PVERSION: u32 = ior(b'T', 0x00, 4);
const NEXT_DEVICE: u32 = iowr(b'T', 0x01, size_of::<snd_timer_id>());
const TREAD: u32 = iow(b'T', 0x02, 4);
const GINFO: u32 = iowr(b'T', 0x03, size_of::<snd_timer_ginfo>());
const GPARAMS: u32 = iow(b'T', 0x04, size_of::<snd_timer_gparams>());
const GSTATUS: u32 = iowr(b'T', 0x05, size_of::<snd_timer_gstatus>());
const SELECT: u32 = iow(b'T', 0x10, size_of::<snd_timer_select>());
const INFO: u32 = ior(b'T', 0x11, size_of::<snd_timer_info>());
const PARAMS: u32 = iow(b'T', 0x12, size_of::<snd_timer_params>());
const STATUS: u32 = ior(b'T', 0x14, size_of::<snd_timer_status>());
const START: u32 = io(b'T', 0xa0);
const STOP: u32 = io(b'T', 0xa1);
const CONTINUE: u32 = io(b'T', 0xa2);
const PAUSE: u32 = io(b'T', 0xa3);
const TREAD64: u32 = iow(b'T', 0xa4, 4);

const CLASS_NONE: i32 = -1;
const CLASS_PCM: i32 = 3;
const FLG_SLAVE: u32 = 1;
const PSFLG_AUTO: u32 = 1;
const PSFLG_EARLY_EVENT: u32 = 1 << 2;
const EVENT_RESOLUTION: u32 = 0;
const EVENT_EARLY: u32 = 6;
/// RESOLUTION..PAUSE, SUSPEND, RESUME, and those of the master.
const EVENTS: u32 = 0x3f | 3 << 7 | 0xf << 12 | 3 << 17;
/// From an event of a program's own timer to that of the stream.
const MASTER: u32 = 10;

const QUEUE_DEFAULT: usize = 128;
const OPENS: usize = 64;

/// SNDRV_TIMER_EVENT_*: a period, and what is done to the stream.
#[derive(Clone, Copy)]
#[repr(u32)]
pub enum Event {
    Tick = 1,
    Start = 2,
    Stop = 3,
    Continue = 4,
    Pause = 5,
}

#[derive(Clone, Copy)]
struct Record {
    event: u32,
    value: u32,
    ns: u64,
}

const EMPTY: Record = Record { event: 0, value: 0, ns: 0 };

/// One open file.
struct User {
    stream: Option<&'static Stream>,
    running: bool,
    paused: bool,
    auto: bool,
    /// Records of 32 bytes with the event and the time, not of 8.
    timed: bool,
    ticks: u32,
    /// Ticks to go, and since the last record.
    left: u32,
    passed: u32,
    filter: u32,
    last_resolution: u64,
    overrun: u32,
    tstamp: u64,
    queue: HeapArray<Record>,
    head: usize,
    used: usize,
}

/// Taken under the lock of a stream.
static USERS: [SpinLock<Option<User>>; OPENS] = [const { SpinLock::new_inner(None) }; OPENS];
/// How many run: without any, a period costs one load.
static RUNNING: AtomicU32 = AtomicU32::new(0);

pub struct TimerDev {
    queue: WaitQueue,
}

pub static TIMER: TimerDev = TimerDev { queue: WaitQueue::new() };

impl User {
    fn push(&mut self, record: Record) {
        if self.used == self.queue.len() {
            self.overrun = self.overrun.wrapping_add(1);
            return;
        }
        let tail = (self.head + self.used) % self.queue.len();
        self.queue[tail] = record;
        self.used += 1;
    }

    fn last(&mut self) -> Option<&mut Record> {
        let last = (self.head + self.used.checked_sub(1)?) % self.queue.len();
        Some(&mut self.queue[last])
    }

    fn wants(&self, event: u32) -> bool {
        self.filter & (1 << event) != 0
    }

    /// `ticks` more passed since the last record.
    fn expired(&mut self, ticks: u32, resolution: u64, now: u64) {
        if !self.timed {
            match self.last() {
                // The same resolution: one record, of more ticks.
                Some(last) if last.event as u64 == resolution => {
                    last.value = last.value.wrapping_add(ticks);
                }
                _ => self.push(Record { event: resolution as u32, value: ticks, ns: 0 }),
            }
            return;
        }
        if self.wants(EVENT_RESOLUTION) && self.last_resolution != resolution {
            self.push(Record { event: EVENT_RESOLUTION, value: resolution as u32, ns: now });
            self.last_resolution = resolution;
        }
        if !self.wants(Event::Tick as u32) {
            return;
        }
        match self.last() {
            Some(last) if last.event == Event::Tick as u32 => {
                last.ns = now;
                last.value = last.value.wrapping_add(ticks);
            }
            _ => self.push(Record { event: Event::Tick as u32, value: ticks, ns: now }),
        }
    }

    fn tick(&mut self, resolution: u64, now: u64) {
        self.passed = self.passed.wrapping_add(1);
        self.left = self.left.saturating_sub(1);
        if self.left != 0 {
            return;
        }
        if self.auto {
            self.left = self.ticks;
        } else {
            self.set_running(false);
        }
        let passed = core::mem::take(&mut self.passed);
        self.expired(passed, resolution, now);
    }

    fn set_running(&mut self, on: bool) {
        if on != self.running {
            self.running = on;
            if on {
                RUNNING.fetch_add(1, Ordering::SeqCst);
            } else {
                RUNNING.fetch_sub(1, Ordering::SeqCst);
            }
        }
    }

    /// Something was done to the timer, for a program that wants to know.
    fn event(&mut self, event: u32, value: u64, now: u64) {
        if event <= Event::Pause as u32 {
            self.tstamp = now;
        }
        if self.timed && self.wants(event) {
            self.push(Record { event, value: value as u32, ns: now });
        }
    }

    fn stop(&mut self) -> Result {
        if !self.running {
            return Err(EBUSY);
        }
        self.set_running(false);
        self.event(Event::Stop as u32, 0, clock::mono_ns());
        Ok(())
    }

    fn start(&mut self, resolution: u64) -> Result {
        if self.ticks == 0 {
            return Err(EINVAL);
        }
        // Not running already is no error here.
        let _ = self.stop();
        self.last_resolution = 0;
        self.left = self.ticks;
        self.passed = 0;
        self.paused = false;
        self.set_running(true);
        self.event(Event::Start as u32, resolution, clock::mono_ns());
        Ok(())
    }

    fn store(&self, record: &Record, to: &mut [u8; 32]) -> usize {
        let mut put = |off: usize, bytes: &[u8]| to[off..off + bytes.len()].copy_from_slice(bytes);
        put(0, &record.event.to_ne_bytes());
        if !self.timed {
            put(4, &record.value.to_ne_bytes());
            return size_of::<snd_timer_read>();
        }
        let time = to_timespec(record.ns);
        put(8, &(time.tv_sec as i64).to_ne_bytes());
        put(16, &(time.tv_nsec as i64).to_ne_bytes());
        put(24, &record.value.to_ne_bytes());
        size_of::<snd_timer_tread>()
    }
}

/// A period of `stream` ended, or it was started, stopped, paused. Under its
/// lock, any context.
pub fn notify(stream: &Stream, event: Event) {
    if RUNNING.load(Ordering::SeqCst) == 0 {
        return;
    }
    let (now, resolution) = (clock::mono_ns(), stream.period_ns());
    let mut wake = false;
    for user in &USERS {
        let mut user = user.lock();
        let Some(user) = user.as_mut().filter(|u| u.running) else {
            continue;
        };
        if !user.stream.is_some_and(|s| core::ptr::eq(s, stream)) {
            continue;
        }
        match event {
            Event::Tick => user.tick(resolution, now),
            Event::Start | Event::Continue => user.event(event as u32 + MASTER, resolution, now),
            Event::Stop | Event::Pause => user.event(event as u32 + MASTER, 0, now),
        }
        wake |= user.used != 0;
    }
    if wake {
        TIMER.queue.wake();
    }
}

/// The order of the timers: by card, device and stream.
fn key(stream: &Stream) -> (i32, i32, i32) {
    (stream.card as i32, stream.device as i32, (stream.dir == Dir::Capture) as i32)
}

fn name(stream: &Stream, field: &mut [u8]) {
    let (card, device, sub) = key(stream);
    let what = if stream.dir == Dir::Playback { "playback" } else { "capture" };
    let _ = core::fmt::Write::write_fmt(
        &mut Text::new(field),
        format_args!("PCM {what} {card}-{device}-{sub}"),
    );
}

fn find(id: &snd_timer_id) -> Result<&'static Stream> {
    if id.dev_class != CLASS_PCM {
        return Err(ENODEV);
    }
    snd::streams().find(|s| key(s) == (id.card, id.device, id.subdevice)).ok_or(ENODEV)
}

/// The timer after `id`, or the first one.
fn next(id: &mut snd_timer_id) {
    let from = match id.dev_class {
        ..CLASS_PCM if id.dev_class != 0 => Some((0, 0, 0)),
        CLASS_PCM if id.card < 0 => Some((0, id.device, id.subdevice)),
        CLASS_PCM if id.device < 0 => Some((id.card, 0, id.subdevice)),
        CLASS_PCM => Some((id.card, id.device, id.subdevice.max(-1).saturating_add(1))),
        _ => None,
    };
    let found = from.and_then(|from| snd::streams().map(key).filter(|k| *k >= from).min());
    (id.dev_class, id.dev_sclass) = (CLASS_NONE, 0);
    (id.card, id.device, id.subdevice) = (NO_CARD, NO_CARD, NO_CARD);
    if let Some((card, device, sub)) = found {
        id.dev_class = CLASS_PCM;
        (id.card, id.device, id.subdevice) = (card, device, sub);
    }
}

pub fn show(_ctx: usize, out: &mut Text<'_>) -> Result {
    use core::fmt::Write;

    for stream in snd::streams() {
        let (card, device, sub) = key(stream);
        let what = if stream.dir == Dir::Playback { "playback" } else { "capture" };
        write!(out, "P{card}-{device}-{sub}: PCM {what} {card}-{device}-{sub} :")?;
        let ns = stream.period_ns();
        if ns != 0 {
            write!(out, " {}.{:03}us (1 ticks)", ns / 1000, ns % 1000)?;
        }
        writeln!(out, " SLAVE")?;
    }
    Ok(())
}

impl TimerDev {
    /// `f` on an open file that has a timer.
    fn with<R>(&self, file: usize, f: impl FnOnce(&mut User, &'static Stream) -> Result<R>) -> Result<R> {
        let mut user = USERS[file].lock();
        let user = user.as_mut().ok_or(EBADFD)?;
        let stream = user.stream.ok_or(EBADFD)?;
        f(user, stream)
    }

    fn select(&self, file: usize, arg: u64) -> Result {
        let old = {
            let mut user = USERS[file].lock();
            let user = user.as_mut().ok_or(EBADFD)?;
            user.set_running(false);
            user.stream.take()
        };
        let _ = old;
        let select: snd_timer_select = read(arg)?;
        let stream = find(&select.id)?;
        if let Some(user) = USERS[file].lock().as_mut() {
            user.stream = Some(stream);
            user.paused = false;
        }
        Ok(())
    }

    fn params(&self, file: usize, arg: u64) -> Result {
        self.with(file, |_, _| Ok(()))?;
        let params: snd_timer_params = read(arg)?;
        let size = params.queue_size as usize;
        if (size > 0 && !(32..=1024).contains(&size)) || params.filter & !EVENTS != 0 {
            return Err(EINVAL);
        }
        let mut queue = if size > 0 { Some(HeapArray::new(size, |_| EMPTY)?) } else { None };
        // The old queue is freed after the lock is dropped.
        self.with(file, |user, _| {
            let _ = user.stop();
            user.auto = params.flags & PSFLG_AUTO != 0;
            if let Some(queue) = queue.as_mut() {
                core::mem::swap(&mut user.queue, queue);
            }
            (user.head, user.used) = (0, 0);
            if params.flags & PSFLG_EARLY_EVENT != 0 {
                let event = if user.timed { EVENT_EARLY } else { 0 };
                user.push(Record { event, ..EMPTY });
            }
            user.filter = params.filter;
            user.ticks = params.ticks;
            Ok(())
        })?;
        write(arg, &params)
    }

    fn info(&self, file: usize, arg: u64) -> Result {
        let stream = self.with(file, |_, stream| Ok(stream))?;
        let mut info = snd_timer_info::zeroed();
        info.flags = FLG_SLAVE;
        info.card = stream.card as i32;
        put_str(&mut info.id, "PCM");
        name(stream, &mut info.name);
        info.resolution = stream.period_ns() as _;
        write(arg, &info)
    }

    fn ginfo(&self, arg: u64) -> Result {
        let tid = read::<snd_timer_ginfo>(arg)?.tid;
        let stream = find(&tid)?;
        let mut info = snd_timer_ginfo::zeroed();
        info.tid = tid;
        info.flags = FLG_SLAVE;
        info.card = stream.card as i32;
        put_str(&mut info.id, "PCM");
        name(stream, &mut info.name);
        info.resolution = stream.period_ns() as _;
        let has = |u: &User| u.stream.is_some_and(|s| core::ptr::eq(s, stream));
        info.clients = USERS.iter().filter(|u| u.lock().as_ref().is_some_and(has)).count() as u32;
        write(arg, &info)
    }

    fn gstatus(&self, arg: u64) -> Result {
        let tid = read::<snd_timer_gstatus>(arg)?.tid;
        let stream = find(&tid)?;
        let mut status = snd_timer_gstatus::zeroed();
        status.tid = tid;
        status.resolution = stream.period_ns() as _;
        status.resolution_num = status.resolution;
        status.resolution_den = 1_000_000_000;
        write(arg, &status)
    }

    fn status(&self, file: usize, arg: u64) -> Result {
        let status = self.with(file, |user, stream| {
            let mut status = snd_timer_status::zeroed();
            status.tstamp = to_timespec(user.tstamp);
            status.resolution = stream.period_ns() as u32;
            status.overrun = user.overrun;
            status.queue = user.used as u32;
            Ok(status)
        })?;
        write(arg, &status)
    }

    fn set_timed(&self, file: usize, arg: u64) -> Result {
        let on: i32 = read(arg)?;
        let mut user = USERS[file].lock();
        let user = user.as_mut().ok_or(EBADFD)?;
        if user.stream.is_some() {
            return Err(EBUSY);
        }
        user.timed = on != 0;
        Ok(())
    }
}

impl CharDevice for TimerDev {
    fn open(&self, _flags: u32) -> Result<usize> {
        let mut new = Some(User {
            stream: None,
            running: false,
            paused: false,
            auto: false,
            timed: false,
            ticks: 1,
            left: 0,
            passed: 0,
            filter: 1 << Event::Tick as u32,
            last_resolution: 0,
            overrun: 0,
            tstamp: 0,
            queue: HeapArray::new(QUEUE_DEFAULT, |_| EMPTY)?,
            head: 0,
            used: 0,
        });
        for (file, user) in USERS.iter().enumerate() {
            let mut user = user.lock();
            if user.is_none() {
                *user = new.take();
                return Ok(file);
            }
        }
        Err(EMFILE)
    }

    fn release(&self, file: usize) {
        let user = {
            let mut user = USERS[file].lock();
            if let Some(user) = user.as_mut() {
                user.set_running(false);
            }
            user.take()
        };
        // Its queue is freed here, without the lock.
        drop(user);
    }

    fn read(&self, file: usize, _flags: u32, to: &mut Iter<'_>) -> Result<usize> {
        let mut done = 0;
        loop {
            let mut bytes = [0u8; 32];
            let size = {
                let mut user = USERS[file].lock();
                let user = user.as_mut().ok_or(EBADFD)?;
                let record = user.queue[user.head];
                let size = user.store(&record, &mut bytes);
                if to.len() < size {
                    return Ok(done);
                }
                if user.used == 0 {
                    return if done > 0 { Ok(done) } else { Err(EAGAIN) };
                }
                user.head = (user.head + 1) % user.queue.len();
                user.used -= 1;
                size
            };
            if to.write(&bytes[..size]) != size {
                return if done > 0 { Ok(done) } else { Err(crate::errno::EFAULT) };
            }
            done += size;
        }
    }

    fn write(&self, _file: usize, _flags: u32, _from: &mut Iter<'_>) -> Result<usize> {
        Err(EINVAL)
    }

    fn ioctl(&self, file: usize, _flags: u32, cmd: u32, arg: u64) -> Result<i32> {
        match cmd {
            PVERSION => write(arg, &VERSION)?,
            NEXT_DEVICE => {
                let mut id: snd_timer_id = read(arg)?;
                next(&mut id);
                write(arg, &id)?
            }
            TREAD | TREAD64 => self.set_timed(file, arg)?,
            GINFO => self.ginfo(arg)?,
            GPARAMS => {
                // The program that has the stream sets its period.
                find(&read::<snd_timer_gparams>(arg)?.tid)?;
                return Err(ENOSYS);
            }
            GSTATUS => self.gstatus(arg)?,
            SELECT => self.select(file, arg)?,
            INFO => self.info(file, arg)?,
            PARAMS => self.params(file, arg)?,
            STATUS => self.status(file, arg)?,
            START => self.with(file, |user, stream| user.start(stream.period_ns()))?,
            STOP => self.with(file, |user, _| {
                user.paused = false;
                user.stop()
            })?,
            CONTINUE => self.with(file, |user, stream| {
                if !user.paused {
                    return user.start(stream.period_ns());
                }
                user.paused = false;
                user.set_running(true);
                user.event(Event::Continue as u32, stream.period_ns(), clock::mono_ns());
                Ok(())
            })?,
            PAUSE => self.with(file, |user, _| {
                if !user.running {
                    return Err(EBUSY);
                }
                user.set_running(false);
                user.paused = true;
                user.event(Event::Pause as u32, 0, clock::mono_ns());
                Ok(())
            })?,
            _ => return Err(ENOTTY),
        }
        Ok(0)
    }

    fn ready(&self, file: usize, dir: Side) -> bool {
        matches!(dir, Side::Write) || USERS[file].lock().as_ref().is_none_or(|u| u.used != 0)
    }

    fn poll(&self, file: usize) -> u32 {
        if self.ready(file, Side::Read) { POLLIN | POLLRDNORM } else { 0 }
    }

    fn wait_queue(&self) -> &WaitQueue {
        &self.queue
    }
}
