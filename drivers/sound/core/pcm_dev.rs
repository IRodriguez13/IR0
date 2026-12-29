// SPDX-License-Identifier: GPL-3.0-only
//! /dev/snd/pcmC<card>D<device>{p,c}: the calls of a program on a Stream.

use crate::chrdev::{Access, CharDevice, Dir as Side, POLLERR, POLLIN, POLLOUT, POLLRDNORM, POLLWRNORM};
use crate::errno::{Errno, Result, EAGAIN, EBADFD, EBUSY, EINVAL, ENOSYS, ENOTTY, ENXIO};
use crate::page::{Frame, PAGE_SIZE};
use crate::snd::ioctl::{get32, io, ior, iow, iowr, put_str};
use crate::snd::params::{HwParams, RAW_LEN};
use crate::snd::pcm::{Dir, Positions, Stream};
use crate::sound::{
    snd_pcm_channel_info, snd_pcm_info, snd_pcm_status, snd_pcm_sw_params, snd_xferi, O_APPEND,
    O_NONBLOCK,
};
use crate::sync::WaitQueue;
use crate::uaccess::{copy_from_user, copy_to_user, read, write, Abi};
use crate::uio::Iter;

/// SNDRV_PCM_VERSION: 2.0.18
const VERSION: i32 = 2 << 16 | 18;

const PVERSION: u32 = ior(b'A', 0x00, 4);
const INFO: u32 = ior(b'A', 0x01, size_of::<snd_pcm_info>());
const TSTAMP: u32 = iow(b'A', 0x02, 4);
const TTSTAMP: u32 = iow(b'A', 0x03, 4);
const USER_PVERSION: u32 = iow(b'A', 0x04, 4);
const HW_REFINE: u32 = iowr(b'A', 0x10, RAW_LEN);
const HW_PARAMS: u32 = iowr(b'A', 0x11, RAW_LEN);
const HW_FREE: u32 = io(b'A', 0x12);
const SW_PARAMS: u32 = iowr(b'A', 0x13, size_of::<snd_pcm_sw_params>());
const STATUS: u32 = ior(b'A', 0x20, size_of::<snd_pcm_status>());
const DELAY: u32 = ior(b'A', 0x21, 8);
const HWSYNC: u32 = io(b'A', 0x22);
const SYNC_PTR: u32 = iowr(b'A', 0x23, SYNC_PTR_LEN);
const STATUS_EXT: u32 = iowr(b'A', 0x24, size_of::<snd_pcm_status>());
const CHANNEL_INFO: u32 = ior(b'A', 0x32, size_of::<snd_pcm_channel_info>());
const PREPARE: u32 = io(b'A', 0x40);
const RESET: u32 = io(b'A', 0x41);
const START: u32 = io(b'A', 0x42);
const DROP: u32 = io(b'A', 0x43);
const DRAIN: u32 = io(b'A', 0x44);
const PAUSE: u32 = iow(b'A', 0x45, 4);
const REWIND: u32 = iow(b'A', 0x46, 8);
const RESUME: u32 = io(b'A', 0x47);
const XRUN: u32 = io(b'A', 0x48);
const FORWARD: u32 = iow(b'A', 0x49, 8);
const WRITEI: u32 = iow(b'A', 0x50, size_of::<snd_xferi>());
const READI: u32 = ior(b'A', 0x51, size_of::<snd_xferi>());

/// struct snd_pcm_sync_ptr: flags, then two unions of 64 bytes.
const SYNC_PTR_LEN: usize = 136;
const SYNC_STATUS: usize = 8;
const SYNC_CONTROL: usize = 72;
const SYNC_PTR_HWSYNC: u32 = 1;
const SYNC_PTR_APPL: u32 = 2;
const SYNC_PTR_AVAIL_MIN: u32 = 4;

// SNDRV_PCM_MMAP_OFFSET_*: the ring at 0; the two pages have an offset for
// each layout of their struct, the same one for a 64-bit program.
const MAP_STATUS: [u64; 2] = [0x8000_0000, 0x8200_0000];
const MAP_CONTROL: [u64; 2] = [0x8100_0000, 0x8300_0000];

fn get64(raw: &[u8], off: usize) -> u64 {
    let mut b = [0u8; 8];
    b.copy_from_slice(&raw[off..off + 8]);
    u64::from_ne_bytes(b)
}

impl Positions {
    fn store(&self, raw: &mut [u8; SYNC_PTR_LEN]) {
        let mut put = |off: usize, value: u64| raw[off..off + 8].copy_from_slice(&value.to_ne_bytes());
        put(SYNC_STATUS, self.state as u64);
        put(SYNC_STATUS + 8, self.hw_ptr);
        put(SYNC_STATUS + 16, self.tstamp.tv_sec as u64);
        put(SYNC_STATUS + 24, self.tstamp.tv_nsec as u64);
        put(SYNC_STATUS + 32, 0);
        put(SYNC_STATUS + 40, self.audio_tstamp.tv_sec as u64);
        put(SYNC_STATUS + 48, self.audio_tstamp.tv_nsec as u64);
        put(SYNC_CONTROL, self.appl_ptr);
        put(SYNC_CONTROL + 8, self.avail_min);
    }
}

impl Stream {
    /// struct snd_pcm_info of its only substream.
    pub fn info(&self) -> snd_pcm_info {
        let mut info = snd_pcm_info::zeroed();
        info.device = self.device;
        info.stream = (self.dir == Dir::Capture) as i32;
        info.card = self.card as i32;
        put_str(&mut info.id, self.id);
        put_str(&mut info.name, self.name);
        put_str(&mut info.subname, "subdevice #0");
        info.subdevices_count = 1;
        info.subdevices_avail = self.is_free() as u32;
        info
    }

    fn channel_info(&self, arg: u64) -> Result {
        let mut info: snd_pcm_channel_info = read(arg)?;
        let config = self.config().ok_or(EBADFD)?;
        if info.channel >= config.channels {
            return Err(EINVAL);
        }
        let frame_bits = config.frame_bytes as u32 * 8;
        info.offset = 0;
        info.first = info.channel * (frame_bits / config.channels);
        info.step = frame_bits;
        write(arg, &info)
    }

    fn do_sync_ptr(&self, arg: u64) -> Result {
        let mut raw = [0u8; SYNC_PTR_LEN];
        copy_from_user(&mut raw, arg)?;
        let flags = get32(&raw, 0);
        let appl = (flags & SYNC_PTR_APPL == 0).then(|| get64(&raw, SYNC_CONTROL));
        let avail_min = (flags & SYNC_PTR_AVAIL_MIN == 0).then(|| get64(&raw, SYNC_CONTROL + 8));
        self.sync_ptr(flags & SYNC_PTR_HWSYNC != 0, appl, avail_min)?.store(&mut raw);
        copy_to_user(arg, &raw)
    }

    fn with_hw_params(&self, arg: u64, f: impl FnOnce(&mut HwParams) -> Result) -> Result {
        let mut raw = [0u8; RAW_LEN];
        copy_from_user(&mut raw, arg)?;
        let mut params = HwParams::load(&raw);
        f(&mut params)?;
        params.store(&mut raw);
        copy_to_user(arg, &raw)
    }

    /// WRITEI_FRAMES and READI_FRAMES: the count goes in the struct, a
    /// short one too.
    fn xferi(&self, arg: u64, nonblock: bool) -> Result {
        if self.is_open_state() {
            return Err(EBADFD);
        }
        let mut x: snd_xferi = read(arg)?;
        let ret = self.transfer(x.buf as usize as u64, x.frames as u64, nonblock);
        x.result = count(&ret) as _;
        // Only the result: the rest of the struct is the program's.
        write(arg, &(x.result as i64))?;
        ret.map(|_| ())
    }

    /// read(2) and write(2): whole frames. readv(2) and writev(2) have a
    /// buffer for each channel, and no card here keeps them apart.
    fn xfer_bytes(&self, dir: Dir, flags: u32, bytes: &Iter<'_>) -> Result<usize> {
        if self.dir != dir {
            return Err(EINVAL);
        }
        let frame = self.config().ok_or(EBADFD)?.frame_bytes;
        let buf = bytes.user_buffer().ok_or(EINVAL)?;
        if bytes.len() % frame != 0 {
            return Err(EINVAL);
        }
        let frames = (bytes.len() / frame) as u64;
        Ok(self.transfer(buf, frames, flags & O_NONBLOCK != 0)? as usize * frame)
    }

    fn move_ptr(&self, arg: u64, back: bool) -> Result {
        let frames: u64 = read(arg)?;
        let ret = self.move_appl(frames, back);
        write(arg, &count(&ret))?;
        ret.map(|_| ())
    }
}

/// A count or a negative errno, as the structs carry them.
fn count(ret: &Result<u64>) -> i64 {
    match ret {
        Ok(n) => *n as i64,
        Err(err) => Errno::to_c(*err) as i64,
    }
}

impl CharDevice for Stream {
    fn open(&self, flags: u32) -> Result<usize> {
        loop {
            match self.attach(flags & O_APPEND != 0) {
                Ok(()) => return Ok(0),
                Err(EAGAIN) if flags & O_NONBLOCK != 0 => return Err(EBUSY),
                Err(EAGAIN) => {}
                Err(err) => return Err(err),
            }
            self.queue.wait(u64::MAX, || self.is_free())?;
        }
    }

    fn release(&self, _file: usize) {
        self.detach();
    }

    fn read(&self, _file: usize, flags: u32, to: &mut Iter<'_>) -> Result<usize> {
        self.xfer_bytes(Dir::Capture, flags, to)
    }

    fn write(&self, _file: usize, flags: u32, from: &mut Iter<'_>) -> Result<usize> {
        self.xfer_bytes(Dir::Playback, flags, from)
    }

    fn ioctl(&self, _file: usize, flags: u32, cmd: u32, arg: u64) -> Result<i32> {
        let nonblock = flags & O_NONBLOCK != 0;
        match cmd {
            PVERSION => write(arg, &VERSION)?,
            INFO => write(arg, &self.info())?,
            TSTAMP => {}
            TTSTAMP => self.set_tstamp_type(read(arg)?)?,
            // It only changes what newer structs mean; ours are the newest.
            USER_PVERSION => {
                read::<u32>(arg)?;
            }
            HW_REFINE => self.with_hw_params(arg, |p| self.hw_refine(p))?,
            HW_PARAMS => self.with_hw_params(arg, |p| self.hw_params(p))?,
            HW_FREE => self.hw_free()?,
            SW_PARAMS => {
                let mut sw: snd_pcm_sw_params = read(arg)?;
                let ret = self.sw_params(&mut sw);
                write(arg, &sw)?;
                ret?
            }
            STATUS | STATUS_EXT => write(arg, &self.status())?,
            DELAY => write(arg, &self.delay()?)?,
            HWSYNC => self.hwsync()?,
            SYNC_PTR => self.do_sync_ptr(arg)?,
            CHANNEL_INFO => self.channel_info(arg)?,
            PREPARE => self.prepare()?,
            RESET => self.reset()?,
            START => self.start()?,
            DROP => self.drop_frames()?,
            DRAIN => self.drain(nonblock)?,
            PAUSE => self.pause(arg as u32 != 0)?,
            REWIND => self.move_ptr(arg, true)?,
            FORWARD => self.move_ptr(arg, false)?,
            // Nothing suspends here.
            RESUME => return Err(ENOSYS),
            XRUN => self.force_xrun()?,
            WRITEI if self.dir == Dir::Playback => self.xferi(arg, nonblock)?,
            READI if self.dir == Dir::Capture => self.xferi(arg, nonblock)?,
            WRITEI | READI => return Err(EINVAL),
            _ => return Err(ENOTTY),
        }
        Ok(0)
    }

    fn mmap(&self, _file: usize, off: u64, len: usize, access: Access) -> Result<Access> {
        if MAP_STATUS.contains(&off) || MAP_CONTROL.contains(&off) {
            if !access.read || len != PAGE_SIZE {
                return Err(EINVAL);
            }
            return Ok(Access { write: access.write && MAP_CONTROL.contains(&off), ..access });
        }
        if off >= MAP_STATUS[0] {
            return Err(ENXIO);
        }
        if !access.read && !(access.write && self.dir == Dir::Playback) {
            return Err(EINVAL);
        }
        let bytes = self.config().ok_or(EBADFD)?.buffer_bytes().next_multiple_of(PAGE_SIZE) as u64;
        if off > bytes || len as u64 > bytes - off {
            return Err(EINVAL);
        }
        Ok(access)
    }

    fn page(&self, _file: usize, off: u64) -> Option<Frame> {
        if MAP_STATUS.contains(&off) {
            return self.status.frame(0);
        }
        if MAP_CONTROL.contains(&off) {
            return self.control.frame(0);
        }
        self.ring.frame(usize::try_from(off).ok()? / PAGE_SIZE)
    }

    fn mapped(&self, _file: usize, off: u64, more: bool) {
        if off < MAP_STATUS[0] {
            self.map_count(more);
        }
    }

    fn ready(&self, _file: usize, _side: Side) -> bool {
        true
    }

    fn poll(&self, _file: usize) -> u32 {
        let (now, err) = Stream::poll(self);
        let events = match self.dir {
            Dir::Playback => POLLOUT | POLLWRNORM,
            Dir::Capture => POLLIN | POLLRDNORM,
        };
        (if now { events } else { 0 }) | (if err { POLLERR } else { 0 })
    }

    fn wait_queue(&self) -> &WaitQueue {
        &self.queue
    }
}
