// SPDX-License-Identifier: GPL-3.0-only
//! A card without hardware (Linux snd-dummy, sound/drivers/dummy.c): plays
//! into nothing and records silence, at the pace of the clock. For a program
//! that wants a card where there is none, and to test the core. Only there
//! with `snd_dummy.enable=1` on the kernel command line.

use crate::clock;
use crate::errno::Result;
use crate::heap::KVec;
use crate::page::Pages;
use crate::param;
use crate::snd::control::{Elem, ElemOps, Kind, IFACE_MIXER};
use crate::snd::pcm::{
    Config, Dir, Hardware, PcmOps, Stream, Trigger, INFO_BLOCK_TRANSFER, INFO_INTERLEAVED, INFO_MMAP,
    INFO_MMAP_VALID, INFO_PAUSE,
};
use crate::snd::{add_card, Desc, Pcm};
use crate::sync::SpinLock;
use crate::timer::{Expire, Timer};

const NSEC: u128 = 1_000_000_000;
const BUFFER_MAX: u32 = 64 * 1024;
/// SNDRV_PCM_FMTBIT_U8 | S16_LE
const FORMATS: u64 = 1 << 1 | 1 << 2;

static HARDWARE: Hardware = Hardware {
    info: INFO_MMAP | INFO_MMAP_VALID | INFO_INTERLEAVED | INFO_BLOCK_TRANSFER | INFO_PAUSE,
    formats: FORMATS,
    rates: 0,
    rate: (5500, 48000),
    channels: (1, 2),
    period_bytes: (64, BUFFER_MAX),
    periods: (1, 1024),
    buffer_bytes_max: BUFFER_MAX,
    bytes_step: 1,
    fifo_frames: 0,
};

struct Clocked {
    stream: Option<&'static Stream>,
    config: Option<Config>,
    /// Since when it runs; None: it does not.
    since: Option<u64>,
    /// Frames before that.
    before: u64,
}

struct Dummy {
    /// Taken under the lock of the stream.
    state: SpinLock<Clocked>,
    timer: Timer<Dummy>,
}

impl Dummy {
    const fn new() -> Self {
        let state = Clocked { stream: None, config: None, since: None, before: 0 };
        Self { state: SpinLock::new_inner(state), timer: Timer::new() }
    }
}

impl Clocked {
    fn frames(&self) -> u64 {
        let (Some(config), Some(since)) = (self.config, self.since) else {
            return self.before;
        };
        let ns = clock::mono_ns().saturating_sub(since) as u128;
        self.before + (ns * config.rate as u128 / NSEC) as u64
    }

    /// When the period after this moment's ends.
    fn next(&self) -> Option<u64> {
        let (config, since) = (self.config?, self.since?);
        let end = (self.frames() / config.period + 1) * config.period;
        let ns = ((end - self.before) as u128 * NSEC).div_ceil(config.rate as u128);
        Some(since + ns as u64)
    }
}

impl PcmOps for &'static Dummy {
    fn hardware(&self) -> &'static Hardware {
        &HARDWARE
    }

    fn prepare(&self, config: &Config, _ring: &Pages) -> Result {
        let mut state = self.state.lock();
        state.config = Some(*config);
        (state.since, state.before) = (None, 0);
        Ok(())
    }

    fn trigger(&self, what: Trigger) -> Result {
        let mut state = self.state.lock();
        match what {
            Trigger::Start | Trigger::Resume => {
                state.since = Some(clock::mono_ns());
                if let Some(at) = state.next() {
                    Timer::arm(*self, at);
                }
            }
            Trigger::Stop | Trigger::Pause => {
                state.before = state.frames();
                state.since = None;
                self.timer.cancel();
            }
        }
        Ok(())
    }

    fn pointer(&self) -> u64 {
        self.state.lock().frames()
    }
}

impl Expire for Dummy {
    fn expired(&'static self) {
        let stream = {
            let state = self.state.lock();
            match state.next() {
                Some(at) => Timer::arm(self, at),
                None => return,
            }
            state.stream
        };
        if let Some(stream) = stream {
            stream.period_elapsed();
        }
    }

    fn timer(&'static self) -> &'static Timer<Self> {
        &self.timer
    }
}

static STREAMS: [Dummy; 2] = [Dummy::new(), Dummy::new()];
static OPS: [&Dummy; 2] = [&STREAMS[0], &STREAMS[1]];

// The mixer: what is written is what is read.
const MASTER_VOLUME: u32 = 0;
const MASTER_SWITCH: u32 = 1;
/// SNDRV_CTL_TLVT_DB_SCALE: from -45 dB, 0.3 dB each.
static VOLUME_DB: [u32; 4] = [1, 8, -4500i32 as u32, 30];

struct Mixer(SpinLock<[[i64; 2]; 2]>);

static MIXER: Mixer = Mixer(SpinLock::new([[0; 2]; 2]));

impl ElemOps for Mixer {
    fn get(&self, key: u32, values: &mut [i64]) -> Result {
        values.copy_from_slice(&self.0.lock()[key as usize]);
        Ok(())
    }

    fn put(&self, key: u32, values: &[i64]) -> Result<bool> {
        let mut kept = self.0.lock();
        let changed = kept[key as usize] != *values;
        kept[key as usize].copy_from_slice(values);
        Ok(changed)
    }
}

fn elem(name: &'static str, kind: Kind, tlv: &'static [u32], key: u32) -> Elem {
    Elem { iface: IFACE_MIXER, name, index: 0, kind, count: 2, writable: true, tlv, ops: &MIXER, key }
}

pub fn init() -> Result {
    if !param::enabled("snd_dummy.enable") {
        return Ok(());
    }
    let desc = Desc {
        id: "Dummy",
        driver: "Dummy",
        name: "Dummy",
        longname: "Dummy 1",
        mixer: "Dummy Mixer",
        components: "",
    };
    let pcm = |dir, ops| Pcm { device: 0, dir, id: "Dummy PCM", name: "Dummy PCM", ops };
    let mut elems = KVec::new();
    elems.push(elem("Master Volume", Kind::Integer(-50, 100, 0), &VOLUME_DB, MASTER_VOLUME))?;
    elems.push(elem("Master Capture Switch", Kind::Boolean, &[], MASTER_SWITCH))?;
    let pcms = [pcm(Dir::Playback, &OPS[0]), pcm(Dir::Capture, &OPS[1])];
    let card = add_card(desc, None, &pcms, elems)?;
    for (dummy, stream) in STREAMS.iter().zip(card.streams.iter()) {
        dummy.state.lock().stream = Some(stream);
    }
    Ok(())
}
