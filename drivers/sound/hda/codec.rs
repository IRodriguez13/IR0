// SPDX-License-Identifier: GPL-3.0-only
//! A codec of High Definition Audio (Intel's specification 1.0a, chapter 7;
//! Linux sound/hda/): a graph of widgets. Playing needs a way from a
//! converter (DAC) to the pins that people plug something into, recording
//! one from such a pin to a converter (ADC). Nothing here is of one model.

use crate::errno::{Result, ENODEV};
use crate::heap::KVec;
use crate::snd_hda::Link;

// Verbs, with 8 bits of payload; the last three have 16.
const GET_PARAM: u32 = 0xf00;
const GET_CONNECT_LIST: u32 = 0xf02;
const GET_CONFIG_DEFAULT: u32 = 0xf1c;
const GET_SUBSYSTEM: u32 = 0xf20;
const SET_CONNECT_SEL: u32 = 0x701;
const SET_POWER_STATE: u32 = 0x705;
const SET_STREAM_TAG: u32 = 0x706;
const SET_PIN_CONTROL: u32 = 0x707;
const SET_EAPD: u32 = 0x70c;
const SET_FORMAT: u32 = 0x200;
const SET_AMP: u32 = 0x300;

const PARAM_VENDOR: u32 = 0x00;
const PARAM_REVISION: u32 = 0x02;
const PARAM_NODES: u32 = 0x04;
const PARAM_FUNCTION: u32 = 0x05;
const PARAM_WIDGET: u32 = 0x09;
const PARAM_PCM: u32 = 0x0a;
const PARAM_PIN: u32 = 0x0c;
const PARAM_AMP_IN: u32 = 0x0d;
const PARAM_CONNECTIONS: u32 = 0x0e;
const PARAM_AMP_OUT: u32 = 0x12;

const FUNCTION_AUDIO: u32 = 1;

// Widget capabilities.
const HAS_IN_AMP: u32 = 1 << 1;
const HAS_OUT_AMP: u32 = 1 << 2;
const OWN_AMP: u32 = 1 << 3;
const OWN_FORMAT: u32 = 1 << 4;
const HAS_CONNECTIONS: u32 = 1 << 8;
const DIGITAL: u32 = 1 << 9;
const HAS_POWER: u32 = 1 << 10;

const TYPE_DAC: u32 = 0;
const TYPE_ADC: u32 = 1;
const TYPE_MIXER: u32 = 2;
const TYPE_PIN: u32 = 4;

const PIN_CAN_HEADPHONE: u32 = 1 << 3;
const PIN_CAN_OUT: u32 = 1 << 4;
const PIN_CAN_IN: u32 = 1 << 5;
const PIN_VREF_80: u32 = 1 << 12;
const PIN_EAPD: u32 = 1 << 16;
const PIN_HEADPHONE: u32 = 1 << 7;
const PIN_OUT: u32 = 1 << 6;
const PIN_IN: u32 = 1 << 5;
const PIN_MIC_BIAS: u32 = 4;

// What a pin is for, in its configuration default.
const NOT_CONNECTED: u32 = 1;
const JACK_LINE_OUT: u32 = 0x0;
const JACK_HEADPHONE: u32 = 0x2;
const JACK_LINE_IN: u32 = 0x8;
const JACK_MIC: u32 = 0xa;

const AMP_SET_OUT: u32 = 1 << 15;
const AMP_SET_IN: u32 = 1 << 14;
const AMP_LEFT: u32 = 1 << 13;
const AMP_RIGHT: u32 = 1 << 12;
const AMP_MUTE: u32 = 1 << 7;

/// The longest way that is looked for.
const DEPTH: usize = 8;
/// More than any list that a codec has.
const CONNECTIONS: u32 = 32;

pub struct Codec {
    addr: u32,
    /// Its audio function.
    group: u32,
    first: u32,
    count: u32,
    pub vendor: u32,
    pub subsystem: u32,
    pub revision: u32,
}

/// An amplifier: gain 0 to `steps`, each `centi_db` hundredths of a dB, with
/// no change at `zero`.
#[derive(Clone, Copy)]
pub struct Amp {
    node: u32,
    /// Which input it is of; None: the output.
    input: Option<u32>,
    pub steps: u32,
    pub zero: u32,
    pub centi_db: u32,
    pub can_mute: bool,
}

/// What the codec has for one direction.
#[derive(Default)]
pub struct Route {
    /// The converters, all with the same data.
    converters: KVec<u32>,
    /// One amplifier of each way: its volume.
    pub amps: KVec<Amp>,
    /// PARAM_PCM of the first converter: rates and sizes.
    pub pcm: u32,
}

/// (widget, which of its connections leads on)
type Way = KVec<(u32, u32)>;

impl Codec {
    /// The codec at `addr`, if it has an audio function.
    pub fn find(link: &mut Link, addr: u32) -> Result<Self> {
        let mut codec = Self { addr, group: 0, first: 0, count: 0, vendor: 0, subsystem: 0, revision: 0 };
        codec.vendor = codec.param(link, 0, PARAM_VENDOR)?;
        codec.revision = codec.param(link, 0, PARAM_REVISION)?;
        let (first, count) = codec.nodes(link, 0)?;
        for group in first..first + count {
            if codec.param(link, group, PARAM_FUNCTION)? & 0xff == FUNCTION_AUDIO {
                codec.group = group;
                codec.verb(link, group, SET_POWER_STATE, 0)?;
                codec.subsystem = codec.verb(link, group, GET_SUBSYSTEM, 0)?;
                (codec.first, codec.count) = codec.nodes(link, group)?;
                codec.power_up(link)?;
                return Ok(codec);
            }
        }
        Err(ENODEV)
    }

    fn verb(&self, link: &mut Link, node: u32, verb: u32, payload: u32) -> Result<u32> {
        link.command(self.addr << 28 | (node & 0xff) << 20 | verb << 8 | payload)
    }

    fn param(&self, link: &mut Link, node: u32, param: u32) -> Result<u32> {
        self.verb(link, node, GET_PARAM, param)
    }

    fn nodes(&self, link: &mut Link, node: u32) -> Result<(u32, u32)> {
        let nodes = self.param(link, node, PARAM_NODES)?;
        Ok((nodes >> 16 & 0xff, nodes & 0xff))
    }

    fn widget(&self, link: &mut Link, node: u32) -> Result<u32> {
        self.param(link, node, PARAM_WIDGET)
    }

    fn power_up(&self, link: &mut Link) -> Result {
        for node in self.first..self.first + self.count {
            if self.widget(link, node)? & HAS_POWER != 0 {
                self.verb(link, node, SET_POWER_STATE, 0)?;
            }
        }
        Ok(())
    }

    /// The widgets that `node` can take its signal from.
    fn connections(&self, link: &mut Link, node: u32) -> Result<KVec<u32>> {
        let mut list = KVec::new();
        if self.widget(link, node)? & HAS_CONNECTIONS == 0 {
            return Ok(list);
        }
        let len = self.param(link, node, PARAM_CONNECTIONS)?;
        // Entries of 8 bits, four at a time, or of 16, two at a time.
        let (bits, each) = if len & 0x80 != 0 { (16, 2) } else { (8, 4) };
        let to_end = 1u32 << (bits - 1);
        for n in 0..(len & 0x7f).min(CONNECTIONS) {
            let reply = self.verb(link, node, GET_CONNECT_LIST, n - n % each)?;
            let entry = reply >> (n % each * bits) & ((1 << bits) - 1);
            let last = entry & (to_end - 1);
            // The top bit: every widget since the entry before.
            let from = match list.last() {
                Some(&before) if entry & to_end != 0 => before + 1,
                _ => last,
            };
            for other in from..=last {
                if list.len() < CONNECTIONS as usize {
                    list.push(other)?;
                }
            }
        }
        Ok(list)
    }

    /// Put in `way` the widgets from `node` to one that `goal` takes.
    fn way(
        &self,
        link: &mut Link,
        node: u32,
        goal: &dyn Fn(&mut Link, u32, u32) -> Result<bool>,
        way: &mut Way,
    ) -> Result<bool> {
        let caps = self.widget(link, node)?;
        if caps & DIGITAL != 0 {
            return Ok(false);
        }
        if !way.is_empty() {
            if goal(link, node, caps)? {
                way.push((node, 0))?;
                return Ok(true);
            }
            // A converter or a pin on the way is of another one.
            if matches!(caps >> 20 & 0xf, TYPE_DAC | TYPE_ADC | TYPE_PIN) {
                return Ok(false);
            }
        }
        if way.len() == DEPTH {
            return Ok(false);
        }
        let connections = self.connections(link, node)?;
        for (n, &next) in connections.iter().enumerate() {
            way.push((node, n as u32))?;
            if self.way(link, next, goal, way)? {
                return Ok(true);
            }
            way.remove(way.len() - 1);
        }
        Ok(false)
    }

    /// (what the pin is for, what it can do), of a pin with something on it.
    fn jack(&self, link: &mut Link, node: u32, caps: u32) -> Result<Option<(u32, u32)>> {
        if caps >> 20 & 0xf != TYPE_PIN || caps & DIGITAL != 0 {
            return Ok(None);
        }
        let config = self.verb(link, node, GET_CONFIG_DEFAULT, 0)?;
        if config >> 30 == NOT_CONNECTED {
            return Ok(None);
        }
        Ok(Some((config >> 20 & 0xf, self.param(link, node, PARAM_PIN)?)))
    }

    fn amp(&self, link: &mut Link, node: u32, input: Option<u32>) -> Result<Option<Amp>> {
        let caps = self.widget(link, node)?;
        let (has, param) = match input {
            Some(_) => (HAS_IN_AMP, PARAM_AMP_IN),
            None => (HAS_OUT_AMP, PARAM_AMP_OUT),
        };
        if caps & has == 0 {
            return Ok(None);
        }
        let from = if caps & OWN_AMP != 0 { node } else { self.group };
        let amp = self.param(link, from, param)?;
        Ok(Some(Amp {
            node,
            input,
            steps: amp >> 8 & 0x7f,
            zero: amp & 0x7f,
            centi_db: ((amp >> 16 & 0x7f) + 1) * 25,
            can_mute: amp >> 31 != 0,
        }))
    }

    /// Let the signal through a way, unchanged. The amplifier for its
    /// volume: the one that changes the most.
    fn open(&self, link: &mut Link, way: &Way) -> Result<Option<Amp>> {
        let mut best: Option<Amp> = None;
        for (i, &(node, index)) in way.iter().enumerate() {
            let last = i + 1 == way.len();
            let kind = self.widget(link, node)? >> 20 & 0xf;
            // A mixer takes all its inputs: the amplifier of each chooses.
            if !last && kind != TYPE_MIXER {
                self.verb(link, node, SET_CONNECT_SEL, index)?;
            }
            // The converter at the end of a way to play takes no widget.
            let input = if last && kind != TYPE_PIN { None } else { Some(index) };
            for amp in [self.amp(link, node, None)?, self.input_amp(link, node, input)?] {
                let Some(amp) = amp else {
                    continue;
                };
                self.set_amp(link, &amp, [amp.zero; 2], [true; 2])?;
                if best.is_none_or(|b| (amp.steps, amp.can_mute) > (b.steps, b.can_mute)) {
                    best = Some(amp);
                }
            }
        }
        Ok(best)
    }

    fn input_amp(&self, link: &mut Link, node: u32, input: Option<u32>) -> Result<Option<Amp>> {
        match input {
            Some(index) => self.amp(link, node, Some(index)),
            None => Ok(None),
        }
    }

    /// Gains and which channels sound, left and right.
    pub fn set_amp(&self, link: &mut Link, amp: &Amp, gain: [u32; 2], on: [bool; 2]) -> Result {
        let which = match amp.input {
            Some(index) => AMP_SET_IN | (index & 0xf) << 8,
            None => AMP_SET_OUT,
        };
        for (n, side) in [AMP_LEFT, AMP_RIGHT].into_iter().enumerate() {
            let level = match on[n] {
                true => gain[n].min(amp.steps),
                false if amp.can_mute => gain[n].min(amp.steps) | AMP_MUTE,
                false => 0,
            };
            self.verb16(link, amp.node, SET_AMP, which | side | level)?;
        }
        Ok(())
    }

    fn verb16(&self, link: &mut Link, node: u32, verb: u32, payload: u32) -> Result<u32> {
        link.command(self.addr << 28 | (node & 0xff) << 20 | verb << 8 | payload & 0xffff)
    }

    /// Every pin for a line, a speaker or headphones that a DAC reaches.
    pub fn playback(&self, link: &mut Link) -> Result<Route> {
        let mut route = Route::default();
        for node in self.first..self.first + self.count {
            let caps = self.widget(link, node)?;
            let Some((jack, can)) = self.jack(link, node, caps)? else {
                continue;
            };
            if !(JACK_LINE_OUT..=JACK_HEADPHONE).contains(&jack) || can & PIN_CAN_OUT == 0 {
                continue;
            }
            let mut way = Way::new();
            let dac = |_: &mut Link, _, caps: u32| Ok(caps >> 20 & 0xf == TYPE_DAC);
            if !self.way(link, node, &dac, &mut way)? {
                continue;
            }
            let drive = if can & PIN_CAN_HEADPHONE != 0 { PIN_HEADPHONE } else { 0 };
            self.verb(link, node, SET_PIN_CONTROL, PIN_OUT | drive)?;
            if can & PIN_EAPD != 0 {
                self.verb(link, node, SET_EAPD, 2)?;
            }
            self.add(link, &mut route, &way)?;
        }
        self.finish(link, route)
    }

    /// The first ADC that reaches a microphone, or a line.
    pub fn capture(&self, link: &mut Link) -> Result<Route> {
        let mut route = Route::default();
        for wanted in [JACK_MIC, JACK_LINE_IN] {
            for node in self.first..self.first + self.count {
                if self.widget(link, node)? >> 20 & 0xf != TYPE_ADC {
                    continue;
                }
                let mut way = Way::new();
                let pin = |link: &mut Link, node, caps| {
                    let jack = self.jack(link, node, caps)?;
                    Ok(jack.is_some_and(|(jack, can)| jack == wanted && can & PIN_CAN_IN != 0))
                };
                if !self.way(link, node, &pin, &mut way)? {
                    continue;
                }
                let pin = way[way.len() - 1].0;
                let can = self.param(link, pin, PARAM_PIN)?;
                let bias = if wanted == JACK_MIC && can & PIN_VREF_80 != 0 { PIN_MIC_BIAS } else { 0 };
                self.verb(link, pin, SET_PIN_CONTROL, PIN_IN | bias)?;
                // From the converter on, as the way of a playback.
                self.add(link, &mut route, &way)?;
                return self.finish(link, route);
            }
        }
        Err(ENODEV)
    }

    fn add(&self, link: &mut Link, route: &mut Route, way: &Way) -> Result {
        if let Some(amp) = self.open(link, way)? {
            let same = |a: &Amp| a.node == amp.node && a.input == amp.input;
            if !route.amps.iter().any(same) {
                route.amps.push(amp)?;
            }
        }
        for &(node, _) in way.iter() {
            let kind = self.widget(link, node)? >> 20 & 0xf;
            if matches!(kind, TYPE_DAC | TYPE_ADC) && !route.converters.contains(&node) {
                route.converters.push(node)?;
            }
        }
        Ok(())
    }

    fn finish(&self, link: &mut Link, mut route: Route) -> Result<Route> {
        let first = *route.converters.first().ok_or(ENODEV)?;
        let own = self.widget(link, first)? & OWN_FORMAT != 0;
        route.pcm = self.param(link, if own { first } else { self.group }, PARAM_PCM)?;
        Ok(route)
    }

    /// Tie the converters to stream `tag` of the link, in `format`.
    pub fn connect(&self, link: &mut Link, route: &Route, tag: u32, format: u16) -> Result {
        for &node in route.converters.iter() {
            self.verb(link, node, SET_STREAM_TAG, tag << 4)?;
            self.verb16(link, node, SET_FORMAT, format as u32)?;
        }
        Ok(())
    }
}
