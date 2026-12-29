// SPDX-License-Identifier: GPL-3.0-only
//! /dev/snd/controlC<card> (Linux sound/core/control.c): what the card is,
//! which PCM devices it has, and its volumes and switches (elements), with
//! an event for whoever wants to know that one changed.

use crate::chrdev::{CharDevice, Dir as Side, POLLIN, POLLRDNORM};
use crate::errno::{
    Result, EAGAIN, EBADFD, EBUSY, EFAULT, EINVAL, ENOENT, ENOMEM, ENOPROTOOPT, ENOTTY, ENXIO, EPERM,
};
use crate::heap::KVec;
use crate::snd::ioctl::{get32, ior, iow, iowr, put32, put_str};
use crate::snd::made::{check_id, Made};
use crate::snd::{Card, NO_CARD};
use crate::snd::pcm::Dir;
use crate::sound::{snd_ctl_card_info, snd_ctl_elem_id, snd_ctl_elem_list, snd_pcm_info};
use crate::sync::{Mutex, SpinLock, WaitQueue};
use crate::task;
use crate::uaccess::{copy_from_user, copy_to_user, read, write, Abi};
use crate::uio::Iter;

/// SNDRV_CTL_VERSION: 2.0.9
const VERSION: i32 = 2 << 16 | 9;

const PVERSION: u32 = ior(b'U', 0x00, 4);
const CARD_INFO: u32 = ior(b'U', 0x01, size_of::<snd_ctl_card_info>());
const ELEM_LIST: u32 = iowr(b'U', 0x10, size_of::<snd_ctl_elem_list>());
const ELEM_INFO: u32 = iowr(b'U', 0x11, INFO_LEN);
const ELEM_READ: u32 = iowr(b'U', 0x12, VALUE_LEN);
const ELEM_WRITE: u32 = iowr(b'U', 0x13, VALUE_LEN);
const ELEM_LOCK: u32 = iow(b'U', 0x14, ID_LEN);
const ELEM_UNLOCK: u32 = iow(b'U', 0x15, ID_LEN);
const SUBSCRIBE_EVENTS: u32 = iowr(b'U', 0x16, 4);
const ELEM_ADD: u32 = iowr(b'U', 0x17, INFO_LEN);
const ELEM_REPLACE: u32 = iowr(b'U', 0x18, INFO_LEN);
const ELEM_REMOVE: u32 = iowr(b'U', 0x19, ID_LEN);
const TLV_READ: u32 = iowr(b'U', 0x1a, 8);
const TLV_WRITE: u32 = iowr(b'U', 0x1b, 8);
const TLV_COMMAND: u32 = iowr(b'U', 0x1c, 8);
const HWDEP_NEXT_DEVICE: u32 = iowr(b'U', 0x20, 4);
const PCM_NEXT_DEVICE: u32 = ior(b'U', 0x30, 4);
const PCM_INFO: u32 = iowr(b'U', 0x31, size_of::<snd_pcm_info>());
const PCM_PREFER_SUBDEVICE: u32 = iow(b'U', 0x32, 4);
const RAWMIDI_NEXT_DEVICE: u32 = iowr(b'U', 0x40, 4);
const RAWMIDI_PREFER_SUBDEVICE: u32 = iow(b'U', 0x42, 4);
const UMP_NEXT_DEVICE: u32 = iowr(b'U', 0x43, 4);
const POWER: u32 = iowr(b'U', 0xd0, 4);
const POWER_STATE: u32 = ior(b'U', 0xd1, 4);

const ID_LEN: usize = size_of::<snd_ctl_elem_id>();

// struct snd_ctl_elem_info, after its id.
pub const INFO_LEN: usize = 272;
pub const INFO_TYPE: usize = 64;
const INFO_ACCESS: usize = 68;
pub const INFO_COUNT: usize = 72;
const INFO_OWNER: usize = 76;
pub const INFO_VALUE: usize = 80;

// struct snd_ctl_elem_value, after its id.
const VALUE_LEN: usize = 1224;
const VALUE: usize = 72;

const EVENT_LEN: usize = 8 + ID_LEN;
const EVENT_MASK_VALUE: u32 = 1 << 0;
const EVENT_MASK_INFO: u32 = 1 << 1;
const EVENT_MASK_ADD: u32 = 1 << 2;
const EVENT_MASK_TLV: u32 = 1 << 3;
const EVENT_MASK_REMOVE: u32 = u32::MAX;

pub const IFACE_MIXER: i32 = 2;

pub const TYPE_BOOLEAN: u32 = 1;
pub const TYPE_INTEGER: u32 = 2;

pub const ACCESS_READ: u32 = 1;
pub const ACCESS_WRITE: u32 = 2;
pub const ACCESS_TLV_READ: u32 = 1 << 4;
const ACCESS_LOCK: u32 = 1 << 9;
const ACCESS_OWNER: u32 = 1 << 10;

/// The most values that an element has here.
pub const VALUES: usize = 8;

/// What the values of an element are.
#[derive(Clone, Copy)]
pub enum Kind {
    Boolean,
    /// The least, the most and the step.
    Integer(i64, i64, i64),
}

/// How an element reaches the card. May sleep.
pub trait ElemOps: Sync {
    fn get(&self, key: u32, values: &mut [i64]) -> Result;
    /// Whether that changed something.
    fn put(&self, key: u32, values: &[i64]) -> Result<bool>;
}

/// An element (Linux struct snd_kcontrol). numid is its place, from 1.
pub struct Elem {
    pub iface: i32,
    pub name: &'static str,
    pub index: u32,
    pub kind: Kind,
    /// How many values, at most VALUES: one for each channel.
    pub count: usize,
    pub writable: bool,
    /// SNDRV_CTL_TLVT_*: a type, a length in bytes and the data, as the dB
    /// of a volume; empty: none.
    pub tlv: &'static [u32],
    pub ops: &'static dyn ElemOps,
    /// What ops knows it by.
    pub key: u32,
}

impl Elem {
    fn id(&self, numid: u32) -> snd_ctl_elem_id {
        let mut id = snd_ctl_elem_id::zeroed();
        id.numid = numid;
        id.iface = self.iface as _;
        id.index = self.index;
        put_str(&mut id.name, self.name);
        id
    }

    fn access(&self) -> u32 {
        let write = if self.writable { ACCESS_WRITE } else { 0 };
        let tlv = if self.tlv.is_empty() { 0 } else { ACCESS_TLV_READ };
        ACCESS_READ | write | tlv
    }

    /// Its struct snd_ctl_elem_info without id, access and owner.
    fn info(&self) -> [u8; INFO_LEN] {
        let mut raw = [0u8; INFO_LEN];
        let (kind, range) = match self.kind {
            Kind::Boolean => (TYPE_BOOLEAN, [0, 1, 0]),
            Kind::Integer(min, max, step) => (TYPE_INTEGER, [min, max, step]),
        };
        put32(&mut raw, INFO_TYPE, kind);
        put32(&mut raw, INFO_COUNT, self.count as u32);
        for (n, v) in range.iter().enumerate() {
            let off = INFO_VALUE + n * 8;
            raw[off..off + 8].copy_from_slice(&v.to_ne_bytes());
        }
        raw
    }

    fn fits(&self, value: i64) -> bool {
        match self.kind {
            Kind::Boolean => (0..=1).contains(&value),
            Kind::Integer(min, max, _) => (min..=max).contains(&value),
        }
    }

}

/// The address of value `n` of the struct at `arg`.
fn value_at(arg: u64, n: usize) -> u64 {
    arg.wrapping_add((VALUE + n * size_of::<i64>()) as u64)
}

struct File {
    subscribed: bool,
    /// (element, what changed) not yet read; one for each element.
    events: KVec<(snd_ctl_elem_id, u32)>,
}

pub struct State {
    files: KVec<Option<File>>,
    /// Who locked an element: (numid, file, pid).
    owners: KVec<(u32, usize, i32)>,
}

/// The part of a card that its control device needs.
pub struct Control {
    /// Those of the card. The elements that programs add come after.
    elems: KVec<Elem>,
    /// Also: one caller of the ElemOps at a time.
    made: Mutex<Made>,
    state: SpinLock<State>,
    queue: WaitQueue,
}

/// The name of an element, without its NUL.
pub fn id_bytes(id: &snd_ctl_elem_id) -> &[u8] {
    let end = id.name.iter().position(|&c| c == 0).unwrap_or(id.name.len());
    &id.name[..end]
}

/// Whether both name the same element, whatever their numids.
pub fn same_id(a: &snd_ctl_elem_id, b: &snd_ctl_elem_id) -> bool {
    (a.iface, a.device, a.subdevice, a.index) == (b.iface, b.device, b.subdevice, b.index)
        && id_bytes(a) == id_bytes(b)
}

impl Control {
    pub fn new(elems: KVec<Elem>) -> Self {
        let made = Made::new(elems.len() as u32 + 1);
        Self {
            elems,
            made: Mutex::new(made),
            state: SpinLock::new(State { files: KVec::new(), owners: KVec::new() }),
            queue: WaitQueue::new(),
        }
    }

    /// The element `numid` of the card itself.
    fn fixed(&self, numid: u32) -> Option<&Elem> {
        self.elems.get((numid as usize).checked_sub(1)?)
    }

    fn ids<'a>(&'a self, made: &'a Made) -> impl Iterator<Item = snd_ctl_elem_id> + 'a {
        let fixed = self.elems.iter().zip(1..).map(|(e, numid)| e.id(numid));
        fixed.chain(made.elems.iter().map(|e| e.id))
    }

    /// The whole id of the element that `id` names, by numid if it has one.
    fn find(&self, made: &Made, id: &snd_ctl_elem_id) -> Result<snd_ctl_elem_id> {
        let is = |e: &snd_ctl_elem_id| if id.numid != 0 { e.numid == id.numid } else { same_id(e, id) };
        self.ids(made).find(is).ok_or(ENOENT)
    }

    fn owner(&self, numid: u32) -> Option<(usize, i32)> {
        self.state.lock().owners.iter().find(|o| o.0 == numid).map(|o| (o.1, o.2))
    }

    fn locked_by_other(&self, numid: u32, file: usize) -> bool {
        self.owner(numid).is_some_and(|(by, _)| by != file)
    }

    /// Tell the subscribers what became of an element.
    fn notify(&self, id: &snd_ctl_elem_id, mask: u32) {
        {
            let mut state = self.state.lock();
            for file in state.files.iter_mut().flatten().filter(|f| f.subscribed) {
                match file.events.iter_mut().find(|e| e.0.numid == id.numid) {
                    Some(event) => event.1 |= mask,
                    // Without memory the event is lost, as in Linux.
                    None => drop(file.events.push((*id, mask))),
                }
            }
        }
        self.queue.wake();
    }

    fn list(&self, arg: u64) -> Result {
        let mut list: snd_ctl_elem_list = read(arg)?;
        let to = list.pids as usize as u64;
        let made = self.made.lock();
        list.count = (self.elems.len() + made.elems.len()) as u32;
        list.used = 0;
        for id in self.ids(&made).skip(list.offset as usize).take(list.space as usize) {
            write(to.wrapping_add(list.used as u64 * ID_LEN as u64), &id)?;
            list.used += 1;
        }
        write(arg, &list)
    }

    fn info(&self, file: usize, arg: u64) -> Result {
        let mut asked = [0u8; INFO_LEN];
        copy_from_user(&mut asked, arg)?;
        let mut made = self.made.lock();
        let id = self.find(&made, &read(arg)?)?;
        let (mut raw, mut access) = match self.fixed(id.numid) {
            Some(elem) => (elem.info(), elem.access()),
            None => {
                let elem = made.get(id.numid)?;
                // Of an enumeration the program asks for the name of one.
                (elem.info(get32(&asked, INFO_VALUE + 4)), elem.access)
            }
        };
        let mut owner = -1;
        if let Some((by, pid)) = self.owner(id.numid) {
            access |= ACCESS_LOCK | if by == file { ACCESS_OWNER } else { 0 };
            owner = pid;
        }
        put32(&mut raw, INFO_ACCESS, access);
        put32(&mut raw, INFO_OWNER, owner as u32);
        copy_to_user(arg, &raw)?;
        write(arg, &id)
    }

    fn get(&self, arg: u64) -> Result {
        let mut made = self.made.lock();
        let id = self.find(&made, &read(arg)?)?;
        let Some(elem) = self.fixed(id.numid) else {
            let elem = made.get(id.numid)?;
            if elem.access & ACCESS_READ == 0 {
                return Err(EPERM);
            }
            elem.get(value_at(arg, 0))?;
            return write(arg, &id);
        };
        let mut values = [0i64; VALUES];
        elem.ops.get(elem.key, &mut values[..elem.count])?;
        for (n, value) in values[..elem.count].iter().enumerate() {
            write(value_at(arg, n), value)?;
        }
        write(arg, &id)
    }

    fn put(&self, file: usize, arg: u64) -> Result {
        let mut made = self.made.lock();
        let id = self.find(&made, &read(arg)?)?;
        let access = match self.fixed(id.numid) {
            Some(elem) => elem.access(),
            None => made.get(id.numid)?.access,
        };
        if access & ACCESS_WRITE == 0 || self.locked_by_other(id.numid, file) {
            return Err(EPERM);
        }
        let changed = match self.fixed(id.numid) {
            Some(elem) => {
                let mut values = [0i64; VALUES];
                for (n, value) in values[..elem.count].iter_mut().enumerate() {
                    *value = read(value_at(arg, n))?;
                    if !elem.fits(*value) {
                        return Err(EINVAL);
                    }
                }
                elem.ops.put(elem.key, &values[..elem.count])?
            }
            None => made.get(id.numid)?.put(value_at(arg, 0))?,
        };
        if changed {
            self.notify(&id, EVENT_MASK_VALUE);
        }
        write(arg, &id)
    }

    fn lock(&self, file: usize, arg: u64) -> Result {
        let made = self.made.lock();
        let numid = self.find(&made, &read(arg)?)?.numid;
        let mut state = self.state.lock();
        if state.owners.iter().any(|o| o.0 == numid) {
            return Err(EBUSY);
        }
        state.owners.push((numid, file, task::current_pid()))
    }

    fn unlock(&self, file: usize, arg: u64) -> Result {
        let made = self.made.lock();
        let numid = self.find(&made, &read(arg)?)?.numid;
        let mut state = self.state.lock();
        let at = state.owners.iter().position(|o| o.0 == numid).ok_or(EINVAL)?;
        if state.owners[at].1 != file {
            return Err(EPERM);
        }
        state.owners.remove(at);
        Ok(())
    }

    /// ELEM_ADD and ELEM_REPLACE. The new elements are locked by `file`.
    fn add(&self, file: usize, arg: u64, replace: bool) -> Result {
        let mut info = [0u8; INFO_LEN];
        copy_from_user(&mut info, arg)?;
        let mut id: snd_ctl_elem_id = read(arg)?;
        check_id(&id)?;
        id.numid = 0;
        let mut made = self.made.lock();
        if replace {
            self.remove_set(&mut made, file, &id)?;
        }
        let count = get32(&info, INFO_OWNER);
        let fixed = |e: snd_ctl_elem_id| {
            let last = id.index.saturating_add(count.max(1) - 1);
            same_id(&snd_ctl_elem_id { index: id.index, ..e }, &id) && (id.index..=last).contains(&e.index)
        };
        if self.elems.iter().any(|e| fixed(e.id(0))) {
            return Err(EBUSY);
        }
        let set = made.add(&info, id, count, get32(&info, INFO_ACCESS))?;
        id.numid = set;
        let locked = {
            let mut state = self.state.lock();
            let pid = task::current_pid();
            made.in_set(set).try_for_each(|e| state.owners.push((e.id.numid, file, pid)))
        };
        if let Err(err) = locked.and_then(|()| write(arg, &id)) {
            self.state.lock().disown(|numid| numid >= set);
            made.drop_set(set);
            return Err(err);
        }
        made.in_set(set).for_each(|e| self.notify(&e.id, EVENT_MASK_ADD));
        Ok(())
    }

    fn remove(&self, file: usize, arg: u64) -> Result {
        let mut made = self.made.lock();
        self.remove_set(&mut made, file, &read(arg)?)
    }

    fn remove_set(&self, made: &mut Made, file: usize, id: &snd_ctl_elem_id) -> Result {
        // EINVAL: an element of the card.
        let set = made.set_of(self.find(made, id)?.numid)?;
        if made.in_set(set).any(|e| self.locked_by_other(e.id.numid, file)) {
            return Err(EBUSY);
        }
        for elem in made.in_set(set) {
            self.state.lock().disown(|numid| numid == elem.id.numid);
            self.notify(&elem.id, EVENT_MASK_REMOVE);
        }
        made.drop_set(set);
        Ok(())
    }

    fn subscribe(&self, file: usize, arg: u64) -> Result {
        let on: i32 = read(arg)?;
        let was = {
            let mut state = self.state.lock();
            let file = state.files.get_mut(file).and_then(Option::as_mut).ok_or(EBADFD)?;
            let was = file.subscribed;
            if on >= 0 {
                file.subscribed = on != 0;
            }
            if on == 0 {
                file.events.clear();
            }
            was
        };
        if on < 0 { write(arg, &(was as i32)) } else { Ok(()) }
    }

    /// TLV_READ, TLV_WRITE and TLV_COMMAND: struct snd_ctl_tlv, a numid, a
    /// length and that many bytes.
    fn tlv(&self, file: usize, cmd: u32, arg: u64) -> Result {
        let mut header = [0u8; 8];
        copy_from_user(&mut header, arg)?;
        let (numid, len) = (get32(&header, 0), get32(&header, 4) as usize);
        let data = arg.wrapping_add(8);
        if numid == 0 || len < 8 {
            return Err(EINVAL);
        }
        let mut made = self.made.lock();
        let Some(elem) = self.fixed(numid) else {
            let elem = made.get(numid)?;
            let id = elem.id;
            if cmd == TLV_READ {
                return elem.read_tlv(data, len);
            }
            if cmd != TLV_WRITE {
                return Err(ENXIO);
            }
            if self.locked_by_other(numid, file) {
                return Err(EPERM);
            }
            if let Some(first) = made.write_tlv(numid, data, len)? {
                let info = if first { EVENT_MASK_INFO } else { 0 };
                let set = made.set_of(id.numid)?;
                made.in_set(set).for_each(|e| self.notify(&e.id, EVENT_MASK_TLV | info));
            }
            return Ok(());
        };
        if cmd != TLV_READ || elem.tlv.is_empty() {
            return Err(ENXIO);
        }
        if len < elem.tlv.len() * 4 {
            return Err(ENOMEM);
        }
        for (i, word) in elem.tlv.iter().enumerate() {
            write(data.wrapping_add(i as u64 * 4), word)?;
        }
        Ok(())
    }
}

impl State {
    /// Unlock the elements whose numid `which` takes.
    fn disown(&mut self, which: impl Fn(u32) -> bool) {
        while let Some(at) = self.owners.iter().position(|o| which(o.0)) {
            self.owners.remove(at);
        }
    }
}

impl Card {
    fn card_info(&self) -> snd_ctl_card_info {
        let mut info = snd_ctl_card_info::zeroed();
        info.card = self.index as i32;
        put_str(&mut info.id, self.desc.id);
        put_str(&mut info.driver, self.desc.driver);
        put_str(&mut info.name, self.desc.name);
        put_str(&mut info.longname, self.desc.longname);
        put_str(&mut info.mixername, self.desc.mixer);
        put_str(&mut info.components, self.desc.components);
        info
    }

    /// The PCM device after the one at `arg`, -1 after the last.
    fn next_pcm(&self, arg: u64) -> Result {
        let after: i32 = read(arg)?;
        let devices = self.streams.iter().map(|s| s.device as i32);
        let next = devices.filter(|&d| d > after.max(-1)).min().unwrap_or(NO_CARD);
        write(arg, &next)
    }

    fn pcm_info(&self, arg: u64) -> Result {
        let asked: snd_pcm_info = read(arg)?;
        let dir = match asked.stream {
            0 => Dir::Playback,
            1 => Dir::Capture,
            _ => return Err(EINVAL),
        };
        let mut device = self.streams.iter().filter(|s| s.device == asked.device).peekable();
        device.peek().ok_or(ENXIO)?;
        let stream = device.find(|s| s.dir == dir).ok_or(ENOENT)?;
        if asked.subdevice != 0 {
            return Err(ENXIO);
        }
        write(arg, &stream.info())
    }
}

impl CharDevice for Card {
    fn open(&self, _flags: u32) -> Result<usize> {
        let new = Some(File { subscribed: false, events: KVec::new() });
        let mut state = self.control.state.lock();
        if let Some(file) = state.files.iter().position(Option::is_none) {
            state.files[file] = new;
            return Ok(file);
        }
        state.files.push(new)?;
        Ok(state.files.len() - 1)
    }

    fn release(&self, file: usize) {
        let mut state = self.control.state.lock();
        while let Some(at) = state.owners.iter().position(|o| o.1 == file) {
            state.owners.remove(at);
        }
        state.files[file] = None;
    }

    fn read(&self, file: usize, _flags: u32, to: &mut Iter<'_>) -> Result<usize> {
        let mut done = 0;
        loop {
            let (id, mask) = {
                let mut state = self.control.state.lock();
                let file = state.files.get_mut(file).and_then(Option::as_mut).ok_or(EBADFD)?;
                if !file.subscribed {
                    return Err(EBADFD);
                }
                if to.len() < EVENT_LEN {
                    return if done > 0 { Ok(done) } else { Err(EINVAL) };
                }
                match file.events.remove(0) {
                    Some(event) => event,
                    None if done > 0 => return Ok(done),
                    None => return Err(EAGAIN),
                }
            };
            let mut event = [0u8; EVENT_LEN];
            put32(&mut event, 4, mask);
            put32(&mut event, 8, id.numid);
            put32(&mut event, 12, id.iface as u32);
            put32(&mut event, 16, id.device);
            put32(&mut event, 20, id.subdevice);
            event[24..24 + id.name.len()].copy_from_slice(&id.name);
            put32(&mut event, 24 + id.name.len(), id.index);
            if to.write(&event) != EVENT_LEN {
                return if done > 0 { Ok(done) } else { Err(EFAULT) };
            }
            done += EVENT_LEN;
        }
    }

    fn write(&self, _file: usize, _flags: u32, _from: &mut Iter<'_>) -> Result<usize> {
        Err(EINVAL)
    }

    fn ioctl(&self, file: usize, _flags: u32, cmd: u32, arg: u64) -> Result<i32> {
        let control = &self.control;
        match cmd {
            PVERSION => write(arg, &VERSION)?,
            CARD_INFO => write(arg, &self.card_info())?,
            ELEM_LIST => control.list(arg)?,
            ELEM_INFO => control.info(file, arg)?,
            ELEM_READ => control.get(arg)?,
            ELEM_WRITE => control.put(file, arg)?,
            ELEM_LOCK => control.lock(file, arg)?,
            ELEM_UNLOCK => control.unlock(file, arg)?,
            SUBSCRIBE_EVENTS => control.subscribe(file, arg)?,
            ELEM_ADD | ELEM_REPLACE => control.add(file, arg, cmd == ELEM_REPLACE)?,
            ELEM_REMOVE => control.remove(file, arg)?,
            TLV_READ | TLV_WRITE | TLV_COMMAND => control.tlv(file, cmd, arg)?,
            PCM_NEXT_DEVICE => self.next_pcm(arg)?,
            PCM_INFO => self.pcm_info(arg)?,
            // Each device has one subdevice.
            PCM_PREFER_SUBDEVICE | RAWMIDI_PREFER_SUBDEVICE => {
                read::<i32>(arg)?;
            }
            HWDEP_NEXT_DEVICE | RAWMIDI_NEXT_DEVICE | UMP_NEXT_DEVICE => write(arg, &NO_CARD)?,
            POWER => return Err(ENOPROTOOPT),
            POWER_STATE => write(arg, &0i32)?,
            _ => return Err(ENOTTY),
        }
        Ok(0)
    }

    fn ready(&self, file: usize, dir: Side) -> bool {
        let state = self.control.state.lock();
        let pending = |f: &File| !f.subscribed || !f.events.is_empty();
        matches!(dir, Side::Write) || state.files.get(file).and_then(Option::as_ref).is_none_or(pending)
    }

    fn poll(&self, file: usize) -> u32 {
        let state = self.control.state.lock();
        let pending = |f: &File| f.subscribed && !f.events.is_empty();
        let now = state.files.get(file).and_then(Option::as_ref).is_some_and(pending);
        if now { POLLIN | POLLRDNORM } else { 0 }
    }

    fn wait_queue(&self) -> &WaitQueue {
        &self.control.queue
    }
}
