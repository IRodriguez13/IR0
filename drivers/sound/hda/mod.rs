// SPDX-License-Identifier: GPL-3.0-only
//! Intel High Definition Audio (specification 1.0a; Linux snd-hda-intel):
//! the sound of PCs since 2004, of QEMU and of VirtualBox. The controller
//! moves rings of memory to and from the link by DMA; what is on the link
//! are the codecs (codec.rs), which get their commands through a ring too.

mod codec;

use core::ffi::CStr;
use core::fmt::Write;

use crate::clock;
use crate::dma::{self, DmaBuf};
use crate::errno::{Errno, Result, EINVAL, EIO, ENODEV, ENXIO};
use crate::heap::{leak, KVec};
use crate::irq::{self, Handler, Msi, Registration};
use crate::klog;
use crate::mmio::Regs;
use crate::page::Pages;
use crate::pci;
use crate::snd::control::{Elem, ElemOps, Kind, IFACE_MIXER};
use crate::snd::pcm::{
    Config, Dir, Hardware, PcmOps, Stream, Trigger, INFO_BLOCK_TRANSFER, INFO_INTERLEAVED, INFO_MMAP,
    INFO_MMAP_VALID, INFO_PAUSE,
};
use crate::snd::{add_card, Desc, Pcm};
use crate::snd_hda::codec::{Amp, Codec, Route};
use crate::sync::{Mutex, SpinLock};
use crate::text::Text;

const CLASS_HDA: u32 = 0x04_0300;
const VENDOR_INTEL: u16 = 0x8086;
const DRIVER: &CStr = c"snd_hda_intel";
const REGS_LEN: usize = 0x4000;

const GCAP: usize = 0x00;
const GCTL: usize = 0x08;
const STATESTS: usize = 0x0e;
const INTCTL: usize = 0x20;
const INTSTS: usize = 0x24;
const CORB: usize = 0x40;
const RIRB: usize = 0x50;
const POSITION_LOW: usize = 0x70;
const POSITION_HIGH: usize = 0x74;
const STREAMS: usize = 0x80;
const STREAM_LEN: usize = 0x20;

// Of either command ring.
const RING_LOW: usize = 0x00;
const RING_HIGH: usize = 0x04;
const RING_WP: usize = 0x08;
const CORB_RP: usize = 0x0a;
const RIRB_INTERRUPT_AFTER: usize = 0x0a;
const RING_CTL: usize = 0x0c;
const RING_STATUS: usize = 0x0d;
const RING_SIZE: usize = 0x0e;

// Of a stream.
const SD_CTL: usize = 0x00;
const SD_STATUS: usize = 0x03;
const SD_POSITION: usize = 0x04;
const SD_LEN: usize = 0x08;
const SD_LAST: usize = 0x0c;
const SD_FORMAT: usize = 0x12;
const SD_LIST_LOW: usize = 0x18;
const SD_LIST_HIGH: usize = 0x1c;

const GCAP_64BIT: u16 = 1 << 0;
const GCTL_RUN: u32 = 1 << 0;
const INT_GLOBAL: u32 = 1 << 31;
const RING_RESET: u16 = 1 << 15;
const RING_RUN: u8 = 1 << 1;
const RIRB_INTERRUPT: u8 = 1 << 0;
/// Overrun and response: writing them lets the next response in.
const RIRB_STATUS: u8 = 1 << 2 | 1 << 0;
const RING_256: u8 = 2;
const SD_RESET: u32 = 1 << 0;
const SD_RUN: u32 = 1 << 1;
/// Interrupts at the end of a period and for errors.
const SD_INTERRUPTS: u32 = 1 << 2 | 1 << 3 | 1 << 4;
const SD_TAG_SHIFT: u32 = 20;
const SD_PERIOD_DONE: u8 = 1 << 2;
const SD_EVENTS: u8 = 1 << 2 | 1 << 3 | 1 << 4;

const RING_LEN: usize = 256;
const CORB_ENTRY: usize = 4;
const RIRB_ENTRY: usize = 8;
const RESPONSE_UNASKED: u32 = 1 << 4;

const LIST_ENTRY: usize = 16;
const LIST_LEN: usize = 256;
const LIST_INTERRUPT: u32 = 1;
/// The address of a period: a multiple of it.
const ALIGN: u32 = 128;
const BUFFER_MAX: u32 = 64 * 1024;

const RESET_MS: u32 = 100;
const RESPONSE_MS: u32 = 1000;
/// Looks at a register before sleeping: most answers are there at once.
const LOOKS: u32 = 64;
const CODECS: u32 = 15;

/// Bits of SNDRV_PCM_FMTBIT.
const S16_LE: u32 = 2;
const S32_LE: u32 = 10;

/// Rates: the hertz, the bit in a converter's PARAM_PCM, the bit of
/// SNDRV_PCM_RATE, and the format of a stream: base, multiple, divisor.
const RATES: [(u32, u32, u32, u16); 11] = [
    (8000, 0, 1, 5 << 8),
    (11025, 1, 2, 1 << 14 | 3 << 8),
    (16000, 2, 3, 2 << 8),
    (22050, 3, 4, 1 << 14 | 1 << 8),
    (32000, 4, 5, 1 << 11 | 2 << 8),
    (44100, 5, 6, 1 << 14),
    (48000, 6, 7, 0),
    (88200, 7, 9, 1 << 14 | 1 << 11),
    (96000, 8, 10, 1 << 11),
    (176400, 9, 11, 1 << 14 | 3 << 11),
    (192000, 10, 12, 3 << 11),
];

/// Wait for `ready`, for `ms` at most.
fn wait_until(ms: u32, mut ready: impl FnMut() -> bool) -> Result {
    for _ in 0..LOOKS {
        if ready() {
            return Ok(());
        }
    }
    let start = clock::uptime_ms();
    loop {
        clock::sleep_ms(1)?;
        if ready() {
            return Ok(());
        }
        if clock::since(start) > ms {
            return Err(EIO);
        }
    }
}

/// The command rings, by which the codecs are talked to.
pub struct Link {
    regs: Regs,
    corb: DmaBuf,
    rirb: DmaBuf,
    /// The last command and the last response.
    sent: usize,
    seen: usize,
}

impl Link {
    fn new(regs: Regs) -> Result<Self> {
        let link = Self {
            regs,
            corb: DmaBuf::zeroed(RING_LEN * CORB_ENTRY)?,
            rirb: DmaBuf::zeroed(RING_LEN * RIRB_ENTRY)?,
            sent: 0,
            seen: 0,
        };
        for (ring, buf) in [(CORB, &link.corb), (RIRB, &link.rirb)] {
            regs.write8(ring + RING_CTL, 0);
            regs.write32(ring + RING_LOW, buf.phys(0) as u32);
            regs.write32(ring + RING_HIGH, (buf.phys(0) >> 32) as u32);
            regs.write8(ring + RING_SIZE, RING_256);
        }
        regs.write16(CORB + RING_WP, 0);
        // Not every controller shows the bit: Linux goes on too.
        regs.write16(CORB + CORB_RP, RING_RESET);
        let _ = wait_until(1, || regs.read16(CORB + CORB_RP) & RING_RESET != 0);
        regs.write16(CORB + CORB_RP, 0);
        let _ = wait_until(1, || regs.read16(CORB + CORB_RP) == 0);
        regs.write16(RIRB + RING_WP, RING_RESET);
        regs.write16(RIRB + RIRB_INTERRUPT_AFTER, 1);
        regs.write8(CORB + RING_CTL, RING_RUN);
        // INTCTL keeps the interrupt from the CPU: command() looks.
        regs.write8(RIRB + RING_CTL, RING_RUN | RIRB_INTERRUPT);
        Ok(link)
    }

    /// Send a command and wait for what the codec answers.
    pub fn command(&mut self, command: u32) -> Result<u32> {
        self.sent = (self.sent + 1) % RING_LEN;
        self.corb.write32(self.sent * CORB_ENTRY, command);
        dma::wmb();
        self.regs.write16(CORB + RING_WP, self.sent as u16);
        loop {
            let (regs, seen) = (self.regs, self.seen);
            wait_until(RESPONSE_MS, || regs.read16(RIRB + RING_WP) as usize % RING_LEN != seen)?;
            dma::rmb();
            self.seen = (self.seen + 1) % RING_LEN;
            let at = self.seen * RIRB_ENTRY;
            let (answer, from) = (self.rirb.read32(at), self.rirb.read32(at + 4));
            self.regs.write8(RIRB + RING_STATUS, RIRB_STATUS);
            if from & RESPONSE_UNASKED == 0 {
                return Ok(answer);
            }
        }
    }
}

/// The controller writes to the rings until it is told to stop.
impl Drop for Link {
    fn drop(&mut self) {
        for ring in [CORB, RIRB] {
            self.regs.write8(ring + RING_CTL, 0);
            let _ = wait_until(RESET_MS, || self.regs.read8(ring + RING_CTL) & RING_RUN == 0);
        }
    }
}

/// What the parts of a card share.
struct Bus {
    codec: Codec,
    link: Mutex<Link>,
}

/// A DMA engine of the controller, with the converters of the codec that
/// play or record what it moves.
struct Engine {
    bus: &'static Bus,
    route: Route,
    hardware: Hardware,
    /// The number that ties the converters to it.
    tag: u32,
    /// Its bit in INTSTS.
    bit: u32,
    /// The periods, for the controller.
    list: Mutex<DmaBuf>,
    /// Taken under the lock of the stream.
    state: SpinLock<Moving>,
}

struct Moving {
    regs: Regs,
    frame_bytes: usize,
    stream: Option<&'static Stream>,
}

impl Moving {
    fn run(&self, on: bool) {
        let ctl = self.regs.read32(SD_CTL) & 0x00ff_ffff;
        if on {
            self.regs.write32(SD_CTL, ctl | SD_RUN | SD_INTERRUPTS);
            return;
        }
        self.regs.write32(SD_CTL, ctl & !(SD_RUN | SD_INTERRUPTS));
        // It stops at the end of a frame of the link, 21 us.
        for _ in 0..LOOKS {
            if self.regs.read32(SD_CTL) & SD_RUN == 0 {
                break;
            }
        }
        self.regs.write8(SD_STATUS, SD_EVENTS);
    }
}

impl Engine {
    fn new(bus: &'static Bus, route: Route, regs: &Regs, index: usize, tag: u32) -> Result<Self> {
        let regs = regs.sub(STREAMS + index * STREAM_LEN, STREAM_LEN).ok_or(ENXIO)?;
        let hardware = hardware_of(route.pcm)?;
        Ok(Self {
            bus,
            route,
            hardware,
            tag,
            bit: 1 << index,
            list: Mutex::new(DmaBuf::zeroed(LIST_LEN * LIST_ENTRY)?),
            state: SpinLock::new_inner(Moving { regs, frame_bytes: 1, stream: None }),
        })
    }

    /// A period may have ended.
    fn interrupt(&self) {
        let stream = {
            let state = self.state.lock();
            let events = state.regs.read8(SD_STATUS) & SD_EVENTS;
            state.regs.write8(SD_STATUS, events);
            state.stream.filter(|_| events & SD_PERIOD_DONE != 0)
        };
        if let Some(stream) = stream {
            stream.period_elapsed();
        }
    }
}

/// What a converter of these rates and sizes (PARAM_PCM) does here.
fn hardware_of(pcm: u32) -> Result<Hardware> {
    let mut rates = 0;
    let mut range = (u32::MAX, 0);
    for (hertz, theirs, alsa, _) in RATES {
        if pcm & 1 << theirs != 0 {
            rates |= 1 << alsa;
            range = (range.0.min(hertz), range.1.max(hertz));
        }
    }
    let small = pcm >> 17 & 1;
    // 20, 24 and 32 bits, in the top of 32.
    let large = (pcm >> 18 & 7 != 0) as u32;
    let formats = (small << S16_LE | large << S32_LE) as u64;
    if rates == 0 || formats == 0 {
        return Err(ENODEV);
    }
    Ok(Hardware {
        info: INFO_MMAP | INFO_MMAP_VALID | INFO_INTERLEAVED | INFO_BLOCK_TRANSFER | INFO_PAUSE,
        formats,
        rates,
        rate: range,
        channels: (2, 2),
        period_bytes: (ALIGN, BUFFER_MAX / 2),
        periods: (2, LIST_LEN as u32),
        buffer_bytes_max: BUFFER_MAX,
        bytes_step: ALIGN,
        fifo_frames: 0,
    })
}

fn format_of(config: &Config, pcm: u32) -> Result<u16> {
    let rate = RATES.iter().find(|r| r.0 == config.rate).ok_or(EINVAL)?.3;
    let bits = match config.format {
        S16_LE => 1,
        // The largest size that the converter has.
        _ if pcm & 1 << 20 != 0 => 4,
        _ if pcm & 1 << 19 != 0 => 3,
        _ => 2,
    };
    Ok(rate | bits << 4 | (config.channels as u16 - 1))
}

impl PcmOps for Engine {
    fn hardware(&self) -> &Hardware {
        &self.hardware
    }

    fn prepare(&self, config: &Config, ring: &Pages) -> Result {
        let format = format_of(config, self.route.pcm)?;
        let mut list = self.list.lock();
        let (len, period) = (config.buffer_bytes(), config.period as usize * config.frame_bytes);
        let entries = len.div_ceil(period);
        if !(2..=LIST_LEN).contains(&entries) {
            return Err(EINVAL);
        }
        for n in 0..entries {
            let (at, start) = (n * LIST_ENTRY, n * period);
            list.write64(at, ring.phys(start));
            list.write32(at + 8, (len - start).min(period) as u32);
            list.write32(at + 12, LIST_INTERRUPT);
        }
        dma::wmb();
        let regs = {
            let mut state = self.state.lock();
            state.run(false);
            state.frame_bytes = config.frame_bytes;
            state.regs
        };
        regs.write32(SD_CTL, SD_RESET);
        wait_until(RESET_MS, || regs.read32(SD_CTL) & SD_RESET != 0)?;
        regs.write32(SD_CTL, 0);
        wait_until(RESET_MS, || regs.read32(SD_CTL) & SD_RESET == 0)?;
        regs.write32(SD_CTL, self.tag << SD_TAG_SHIFT);
        regs.write32(SD_LEN, len as u32);
        regs.write16(SD_LAST, entries as u16 - 1);
        regs.write16(SD_FORMAT, format);
        regs.write32(SD_LIST_LOW, list.phys(0) as u32);
        regs.write32(SD_LIST_HIGH, (list.phys(0) >> 32) as u32);
        self.bus.codec.connect(&mut self.bus.link.lock(), &self.route, self.tag, format)
    }

    fn trigger(&self, what: Trigger) -> Result {
        self.state.lock().run(matches!(what, Trigger::Start | Trigger::Resume));
        Ok(())
    }

    fn pointer(&self) -> u64 {
        let state = self.state.lock();
        (state.regs.read32(SD_POSITION) as usize / state.frame_bytes) as u64
    }

    fn hw_free(&self) {
        // Tag 0 is no stream. What fails here fails again in prepare().
        let _ = self.bus.codec.connect(&mut self.bus.link.lock(), &self.route, 0, 0);
    }
}

const KEY_VOLUME: u32 = 0;
const KEY_SWITCH: u32 = 1;

/// The volume and the switch of one direction.
struct Level {
    bus: &'static Bus,
    amps: KVec<Amp>,
    /// (gain, whether it sounds), left and right.
    now: SpinLock<([u32; 2], [bool; 2])>,
}

impl ElemOps for Level {
    fn get(&self, key: u32, values: &mut [i64]) -> Result {
        let (gain, on) = *self.now.lock();
        for (n, value) in values.iter_mut().enumerate() {
            *value = if key == KEY_VOLUME { gain[n] as i64 } else { on[n] as i64 };
        }
        Ok(())
    }

    fn put(&self, key: u32, values: &[i64]) -> Result<bool> {
        let was = *self.now.lock();
        let mut new = was;
        for (n, &value) in values.iter().enumerate() {
            if key == KEY_VOLUME {
                new.0[n] = value as u32;
            } else {
                new.1[n] = value != 0;
            }
        }
        if new == was {
            return Ok(false);
        }
        let mut link = self.bus.link.lock();
        for amp in self.amps.iter() {
            self.bus.codec.set_amp(&mut link, amp, new.0, new.1)?;
        }
        *self.now.lock() = new;
        Ok(true)
    }
}

/// The elements of a direction, named as Linux names them.
fn add_level(
    bus: &'static Bus,
    amps: KVec<Amp>,
    (volume, switch): (&'static str, &'static str),
    elems: &mut KVec<Elem>,
) -> Result {
    let Some(&amp) = amps.first() else {
        return Ok(());
    };
    // SNDRV_CTL_TLVT_DB_SCALE, in hundredths of a dB.
    let least = -((amp.zero * amp.centi_db) as i32);
    let tlv = leak([1, 8, least as u32, amp.centi_db])?;
    let level = leak(Level { bus, amps, now: SpinLock::new(([amp.zero; 2], [true; 2])) })?;
    let elem = |name, kind, tlv, key| Elem {
        iface: IFACE_MIXER,
        name,
        index: 0,
        kind,
        count: 2,
        writable: true,
        tlv,
        ops: level,
        key,
    };
    if amp.steps > 0 {
        elems.push(elem(volume, Kind::Integer(0, amp.steps as i64, 0), tlv, KEY_VOLUME))?;
    }
    if amp.steps > 0 || amp.can_mute {
        elems.push(elem(switch, Kind::Boolean, &[], KEY_SWITCH))?;
    }
    Ok(())
}

/// One controller, for its interrupt.
struct Hda {
    regs: SpinLock<Regs>,
    engines: KVec<&'static Engine>,
}

impl Handler for Hda {
    fn handle(&self) {
        // Until none is left: a message is sent only when the first comes.
        for _ in 0..LOOKS {
            let pending = self.regs.lock().read32(INTSTS);
            let mut ours = self.engines.iter().filter(|e| pending & e.bit != 0).peekable();
            if pending == u32::MAX || ours.peek().is_none() {
                return;
            }
            ours.for_each(|e| e.interrupt());
        }
    }
}

struct Irq {
    line: Registration,
    _msi: Option<Msi>,
}

fn request_msi(function: &pci::Function, hda: &'static Hda) -> Result<Irq> {
    let msi = Msi::alloc()?;
    let line = irq::request(msi.irq(), hda, DRIVER)?;
    function.enable_msi(&msi)?;
    Ok(Irq { line, _msi: Some(msi) })
}

fn request_irq(function: &pci::Function, hda: &'static Hda) -> Result<Irq> {
    request_msi(function, hda).or_else(|_| {
        let line = function.irq_line().ok_or(ENXIO)?;
        Ok(Irq { line: irq::request(line, hda, DRIVER)?, _msi: None })
    })
}

/// Text that lives as long as the card.
fn text(args: core::fmt::Arguments<'_>) -> Result<&'static str> {
    let mut buf = [0u8; 80];
    let mut text = Text::new(&mut buf);
    text.write_fmt(args)?;
    let len = text.len();
    core::str::from_utf8(&leak(buf)?[..len]).map_err(|_| EINVAL)
}

/// Reset the link; the codecs that say they are there, a bit for each.
fn reset(regs: &Regs) -> Result<u16> {
    regs.write32(INTCTL, 0);
    regs.write16(STATESTS, u16::MAX);
    regs.write32(GCTL, regs.read32(GCTL) & !GCTL_RUN);
    wait_until(RESET_MS, || regs.read32(GCTL) & GCTL_RUN == 0)?;
    clock::sleep_ms(1)?;
    regs.write32(GCTL, regs.read32(GCTL) | GCTL_RUN);
    wait_until(RESET_MS, || regs.read32(GCTL) & GCTL_RUN != 0)?;
    // The codecs have 521 us to say that they are there.
    clock::sleep_ms(1)?;
    let _ = wait_until(RESET_MS, || regs.read16(STATESTS) != 0);
    match regs.read16(STATESTS) {
        0 => Err(ENODEV),
        codecs => Ok(codecs),
    }
}

/// The first codec that can play, and how.
fn find_codec(link: &mut Link, there: u16) -> Result<(Codec, Route)> {
    let mut found: Result<(Codec, Route)> = Err(ENODEV);
    for addr in (0..CODECS).filter(|a| there & 1 << a != 0) {
        found = Codec::find(link, addr).and_then(|codec| {
            let route = codec.playback(link)?;
            Ok((codec, route))
        });
        if found.is_ok() {
            break;
        }
    }
    found
}

fn attach(function: &pci::Function) -> Result {
    let bar = function.bar(0).ok_or(ENXIO)?;
    let regs = Regs::map(bar, REGS_LEN)?;
    function.enable();
    let there = reset(&regs)?;
    let mut link = Link::new(regs)?;
    regs.write32(POSITION_LOW, 0);
    regs.write32(POSITION_HIGH, 0);
    let (codec, mut playback) = find_codec(&mut link, there)?;
    let capture = codec.capture(&mut link).ok();
    let (vendor, subsystem, revision) = (codec.vendor, codec.subsystem, codec.revision);
    let bus: &'static Bus = leak(Bus { codec, link: Mutex::new(link) })?;

    // The streams that record come first.
    let caps = regs.read16(GCAP);
    let (inputs, outputs) = ((caps >> 8 & 0xf) as usize, (caps >> 12 & 0xf) as usize);
    if outputs == 0 {
        return Err(ENODEV);
    }
    let mut elems = KVec::new();
    let mut engines: KVec<&'static Engine> = KVec::new();
    let mut dirs: KVec<Dir> = KVec::new();
    let names = ("Master Playback Volume", "Master Playback Switch");
    add_level(bus, core::mem::take(&mut playback.amps), names, &mut elems)?;
    engines.push(leak(Engine::new(bus, playback, &regs, inputs, 1)?)?)?;
    dirs.push(Dir::Playback)?;
    if let Some(mut capture) = capture.filter(|_| inputs > 0) {
        let names = ("Capture Volume", "Capture Switch");
        add_level(bus, core::mem::take(&mut capture.amps), names, &mut elems)?;
        engines.push(leak(Engine::new(bus, capture, &regs, 0, 2)?)?)?;
        dirs.push(Dir::Capture)?;
    }

    let id = text(format_args!("Generic {:04x} ID {:x} Analog", vendor >> 16, vendor & 0xffff))?;
    let mut pcms: KVec<Pcm> = KVec::new();
    let mut enabled = INT_GLOBAL;
    for (&engine, &dir) in engines.iter().zip(dirs.iter()) {
        pcms.push(Pcm { device: 0, dir, id, name: id, ops: engine })?;
        enabled |= engine.bit;
    }
    let hda: &'static Hda = leak(Hda { regs: SpinLock::new_inner(regs), engines })?;
    let irq = leak(request_irq(function, hda)?)?;
    let intel = function.vendor() == VENDOR_INTEL;
    let name = if intel { "HDA Intel" } else { "HD-Audio Generic" };
    let desc = Desc {
        id: if intel { "Intel" } else { "Generic" },
        driver: "HDA-Intel",
        name,
        longname: text(format_args!("{name} at {bar:#x} irq {}", irq.line.irq()))?,
        mixer: text(format_args!("Generic {:04x} ID {:x}", vendor >> 16, vendor & 0xffff))?,
        components: text(format_args!("HDA:{vendor:08x},{subsystem:08x},{revision:08x}"))?,
    };
    if caps & GCAP_64BIT == 0 {
        klog::info(c"HDA", format_args!("a controller of 32-bit addresses"));
    }
    let card = add_card(desc, function.sysfs_device(), &pcms, elems)?;
    for (engine, stream) in hda.engines.iter().zip(card.streams.iter()) {
        engine.state.lock().stream = Some(stream);
    }
    regs.write32(INTCTL, enabled);
    Ok(())
}

/// Every controller of the PCI scan. One that does not work is left alone.
pub fn init() {
    for function in pci::by_class(CLASS_HDA) {
        match attach(&function) {
            Ok(()) => {
                if let Some(dev) = function.sysfs_device() {
                    let _ = dev.bind_driver(DRIVER);
                }
            }
            Err(err) => log_failure(err),
        }
    }
}

fn log_failure(err: Errno) {
    klog::error(c"HDA", format_args!("a controller without sound: {err:?}"));
}
