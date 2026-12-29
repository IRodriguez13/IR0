// SPDX-License-Identifier: GPL-3.0-only
//! The ALSA core (Linux sound/core): a driver describes its card, gives a
//! PcmOps for each stream and an ElemOps for its volumes, and add_card()
//! makes the devices of /dev/snd, /sys/class/sound and /proc/asound.

pub mod control;
mod ioctl;
mod made;
pub mod params;
pub mod pcm;
mod pcm_dev;
mod timer;

use core::fmt::Write;

use crate::chrdev::{Class, Node};
use crate::device::Device;
use crate::errno::{to_c, Result, EINVAL, ENODEV, ENOSPC};
use crate::heap::{leak, KVec};
use crate::procfs;
use crate::snd::control::{Control, Elem};
use crate::snd::pcm::{Dir, PcmOps, Stream};
use crate::sound::IR0_UTS_RELEASE;
use crate::sync::{Mutex, SpinLock};
use crate::text::Text;

/// CONFIG_SND_MAJOR, and the minors that Linux gives each kind of device.
const MAJOR: u32 = 116;
const MINORS_PER_CARD: u32 = 32;
const MINOR_PLAYBACK: u32 = 16;
const MINOR_CAPTURE: u32 = 24;
const MINOR_TIMER: u32 = 33;
const CARDS: usize = 8;
const DEVICES_PER_CARD: u32 = 8;
const MODE: u32 = 0o660;

/// In the ABI, no card, device or subdevice.
pub const NO_CARD: i32 = -1;

static CLASS: Class = Class::new(c"sound");
static TIMER_NODE: Node<timer::TimerDev> = Node::new();
static ALL: SpinLock<[Option<&'static Card>; CARDS]> = SpinLock::new_leaf([None; CARDS]);
/// One card at a time is added.
static ADDING: Mutex<()> = Mutex::new(());

/// How a card names itself (struct snd_ctl_card_info).
pub struct Desc {
    /// Short, for programs and the user to name the card by.
    pub id: &'static str,
    /// What programs choose a configuration by.
    pub driver: &'static str,
    pub name: &'static str,
    pub longname: &'static str,
    pub mixer: &'static str,
    pub components: &'static str,
}

/// One direction of PCM device `device`, as the driver describes it.
pub struct Pcm {
    pub device: u32,
    pub dir: Dir,
    pub id: &'static str,
    pub name: &'static str,
    pub ops: &'static dyn PcmOps,
}

pub struct Card {
    index: usize,
    desc: Desc,
    pub streams: KVec<&'static Stream>,
    control: Control,
}

fn cards() -> impl Iterator<Item = &'static Card> {
    let all = *ALL.lock();
    all.into_iter().flatten()
}

/// Every stream, in the order of card and device.
fn streams() -> impl Iterator<Item = &'static Stream> {
    cards().flat_map(|c| c.streams.iter().copied())
}

fn stream_name(dir: Dir) -> (&'static str, char, u32) {
    match dir {
        Dir::Playback => ("playback", 'p', MINOR_PLAYBACK),
        Dir::Capture => ("capture", 'c', MINOR_CAPTURE),
    }
}

/// Make a card of `desc` below `parent`. `pcms` in the order of devices.
/// The streams are those of `pcms`, in the same order.
pub fn add_card(desc: Desc, parent: Option<Device>, pcms: &[Pcm], elems: KVec<Elem>) -> Result<&'static Card> {
    let _one = ADDING.lock();
    let index = ALL.lock().iter().position(Option::is_none).ok_or(ENOSPC)?;
    let mut streams = KVec::new();

    for pcm in pcms {
        if pcm.device >= DEVICES_PER_CARD {
            return Err(EINVAL);
        }
        let stream = Stream::new((index, pcm.device), pcm.dir, (pcm.id, pcm.name), pcm.ops)?;
        streams.push(&*leak(stream)?)?;
    }
    let card = leak(Card { index, desc, streams, control: Control::new(elems) })?;
    ALL.lock()[index] = Some(card);
    if let Err(err) = register(card, parent) {
        // Its devices that were made answer, as those of any open file; the
        // number is free for no other.
        crate::klog::error(c"SOUND", format_args!("card{index} is without some of its devices"));
        return Err(err);
    }
    Ok(card)
}

fn register(card: &'static Card, parent: Option<Device>) -> Result {
    let index = card.index as u32;
    let mut name = [0u8; 48];
    let mut path = |args: core::fmt::Arguments<'_>| {
        name = [0; 48];
        // Longer than any name that is made here.
        let _ = Text::new(&mut name).write_fmt(args);
        name
    };
    let add = |name: &[u8; 48], ctx: usize, show: fn(usize, &mut Text<'_>) -> Result| {
        procfs::add(core::ffi::CStr::from_bytes_until_nul(name).map_err(|_| EINVAL)?, ctx, show)
    };

    let text = path(format_args!("card{index}"));
    let dir = Device::create(
        &CLASS,
        parent,
        core::ffi::CStr::from_bytes_until_nul(&text).map_err(|_| EINVAL)?,
    )?;
    dir.add_file(c"id", card.index, show_id)?;
    dir.add_file(c"number", card.index, show_number)?;
    add(&path(format_args!("asound/card{index}/id")), card.index, show_id)?;

    for (n, stream) in card.streams.iter().enumerate() {
        let (_, letter, minor) = stream_name(stream.dir);
        let device = stream.device;
        let node: &'static Node<Stream> = leak(Node::new())?;
        let number = (MAJOR, index * MINORS_PER_CARD + minor + device);
        node.add(stream, &CLASS, Some(dir), number, MODE, format_args!("snd/pcmC{index}D{device}{letter}"))?;
        if let Some(dev) = node.device() {
            dev.add_file(c"pcm_class", 0, show_pcm_class)?;
        }
        let ctx = card.index * MINORS_PER_CARD as usize + n;
        let base = format_args!("asound/card{index}/pcm{device}{letter}");
        add(&path(format_args!("{base}/info")), ctx, show_info)?;
        add(&path(format_args!("{base}/sub0/info")), ctx, show_info)?;
        add(&path(format_args!("{base}/sub0/hw_params")), ctx, |c, o| stream_of(c)?.show_hw_params(o))?;
        add(&path(format_args!("{base}/sub0/sw_params")), ctx, |c, o| stream_of(c)?.show_sw_params(o))?;
        add(&path(format_args!("{base}/sub0/status")), ctx, |c, o| stream_of(c)?.show_status(o))?;
    }
    // The last: a program that sees it expects the others.
    let node: &'static Node<Card> = leak(Node::new())?;
    let number = (MAJOR, index * MINORS_PER_CARD);
    node.add(card, &CLASS, Some(dir), number, MODE, format_args!("snd/controlC{index}"))
}

fn card_of(index: usize) -> Result<&'static Card> {
    ALL.lock().get(index).copied().flatten().ok_or(ENODEV)
}

fn stream_of(ctx: usize) -> Result<&'static Stream> {
    let card = card_of(ctx / MINORS_PER_CARD as usize)?;
    card.streams.get(ctx % MINORS_PER_CARD as usize).copied().ok_or(ENODEV)
}

fn show_id(card: usize, out: &mut Text<'_>) -> Result {
    writeln!(out, "{}", card_of(card)?.desc.id)?;
    Ok(())
}

fn show_number(card: usize, out: &mut Text<'_>) -> Result {
    writeln!(out, "{card}")?;
    Ok(())
}

fn show_pcm_class(_ctx: usize, out: &mut Text<'_>) -> Result {
    writeln!(out, "generic")?;
    Ok(())
}

fn show_info(ctx: usize, out: &mut Text<'_>) -> Result {
    let s = stream_of(ctx)?;
    let dir = if s.dir == Dir::Playback { "PLAYBACK" } else { "CAPTURE" };
    writeln!(out, "card: {}\ndevice: {}\nsubdevice: 0\nstream: {dir}", s.card, s.device)?;
    writeln!(out, "id: {}\nname: {}\nsubname: subdevice #0", s.id, s.name)?;
    writeln!(out, "class: 0\nsubclass: 0\nsubdevices_count: 1")?;
    writeln!(out, "subdevices_avail: {}", s.is_free() as u32)?;
    Ok(())
}

fn show_version(_ctx: usize, out: &mut Text<'_>) -> Result {
    write!(out, "Advanced Linux Sound Architecture Driver Version k")?;
    out.push_bytes(IR0_UTS_RELEASE.strip_suffix(b"\0").unwrap_or(IR0_UTS_RELEASE));
    writeln!(out, ".")?;
    Ok(())
}

fn show_cards(_ctx: usize, out: &mut Text<'_>) -> Result {
    if cards().next().is_none() {
        writeln!(out, "--- no soundcards ---")?;
    }
    for c in cards() {
        writeln!(out, "{:2} [{:<15}]: {} - {}", c.index, c.desc.id, c.desc.driver, c.desc.name)?;
        writeln!(out, "{:22}{}", "", c.desc.longname)?;
    }
    Ok(())
}

fn show_devices(_ctx: usize, out: &mut Text<'_>) -> Result {
    for c in cards() {
        let first = c.index as u32 * MINORS_PER_CARD;
        writeln!(out, "{first:3}: [{:2}]   : control", c.index)?;
        for s in c.streams.iter() {
            let (what, _, minor) = stream_name(s.dir);
            let minor = first + minor + s.device;
            writeln!(out, "{minor:3}: [{:2}-{:2}]: digital audio {what}", s.card, s.device)?;
        }
    }
    writeln!(out, "{MINOR_TIMER:3}:        : timer")?;
    Ok(())
}

fn show_pcms(_ctx: usize, out: &mut Text<'_>) -> Result {
    let mut last = None;
    for s in streams() {
        let (what, ..) = stream_name(s.dir);
        if last != Some((s.card, s.device)) {
            if last.is_some() {
                writeln!(out)?;
            }
            write!(out, "{:02}-{:02}: {} : {}", s.card, s.device, s.id, s.name)?;
        }
        last = Some((s.card, s.device));
        write!(out, " : {what} 1")?;
    }
    if last.is_some() {
        writeln!(out)?;
    }
    Ok(())
}

fn init() -> Result {
    TIMER_NODE.add(&timer::TIMER, &CLASS, None, (MAJOR, MINOR_TIMER), MODE, format_args!("snd/timer"))?;
    procfs::add(c"asound/version", 0, show_version)?;
    procfs::add(c"asound/cards", 0, show_cards)?;
    procfs::add(c"asound/devices", 0, show_devices)?;
    procfs::add(c"asound/pcm", 0, show_pcms)?;
    procfs::add(c"asound/timers", 0, timer::show)
}

c_fn! {
    /// The core, then the cards: the first one is the default of programs.
    fn snd_init() -> i32 {
        to_c(init().and_then(|()| {
            crate::snd_hda::init();
            crate::snd_dummy::init()
        }))
    }
}
