// SPDX-License-Identifier: GPL-3.0-only
//! Elements that a program adds to a card (Linux struct user_element): a
//! value that it and others read and write, and that reaches no hardware.
//! alsa-lib keeps there the volume of a card that it scales itself.

use crate::errno::{Result, EBUSY, EINVAL, ENOENT, ENOMEM, ENXIO};
use crate::heap::KVec;
use crate::snd::control::{
    id_bytes, same_id, ACCESS_READ, ACCESS_TLV_READ, ACCESS_WRITE, INFO_COUNT, INFO_LEN, INFO_TYPE,
    INFO_VALUE, TYPE_BOOLEAN, TYPE_INTEGER,
};
use crate::snd::ioctl::{get32, put32};
use crate::sound::snd_ctl_elem_id;
use crate::uaccess::{copy_from_user, copy_to_user};

const TYPE_ENUMERATED: u32 = 3;
const TYPE_BYTES: u32 = 4;
const TYPE_IEC958: u32 = 5;
const TYPE_INTEGER64: u32 = 6;

const ACCESS_TLV_WRITE: u32 = 1 << 5;
const ACCESS_INACTIVE: u32 = 1 << 8;
const ACCESS_TLV_CALLBACK: u32 = 1 << 28;
const ACCESS_USER: u32 = 1 << 29;

// struct snd_ctl_elem_info of an enumeration, from INFO_VALUE.
const ITEMS: usize = INFO_VALUE;
const ITEM: usize = INFO_VALUE + 4;
const ITEM_NAME: usize = INFO_VALUE + 8;
const ITEM_NAME_LEN: usize = 64;
const NAMES_PTR: usize = INFO_VALUE + 72;
const NAMES_LEN: usize = INFO_VALUE + 80;

/// MAX_CONTROL_COUNT, and what the programs may take of memory.
const SET_MAX: u32 = 1028;
const BYTES_MAX: usize = 8 << 20;
const NAMES_MAX: usize = 64 << 10;
const TLV_MAX: usize = 128 << 10;
/// What an element costs besides its data.
const OVERHEAD: usize = size_of::<MadeElem>();

/// The size of a value and the most that an element has, by type.
fn value_size(kind: u32) -> Option<(usize, usize)> {
    Some(match kind {
        TYPE_BOOLEAN | TYPE_INTEGER => (8, 128),
        TYPE_ENUMERATED => (4, 128),
        TYPE_BYTES => (1, 512),
        TYPE_IEC958 => (176, 1),
        TYPE_INTEGER64 => (8, 64),
        _ => return None,
    })
}

fn bytes_from_user(from: u64, len: usize) -> Result<KVec<u8>> {
    let mut bytes = KVec::new();
    bytes.reserve(len)?;
    for _ in 0..len {
        bytes.push(0)?;
    }
    copy_from_user(&mut bytes, from)?;
    Ok(bytes)
}

fn get64(raw: &[u8], off: usize) -> i64 {
    let mut b = [0u8; 8];
    b.copy_from_slice(&raw[off..off + 8]);
    i64::from_ne_bytes(b)
}

pub struct MadeElem {
    pub id: snd_ctl_elem_id,
    /// Those made together, removed together: the numid of the first.
    set: u32,
    pub access: u32,
    /// The struct that it was made with.
    info: [u8; INFO_LEN],
    data: KVec<u8>,
    names: KVec<u8>,
    tlv: KVec<u8>,
}

impl MadeElem {
    fn kind(&self) -> u32 {
        get32(&self.info, INFO_TYPE)
    }

    fn cost(&self) -> usize {
        OVERHEAD + self.data.len() + self.names.len() + self.tlv.len()
    }

    /// Its struct snd_ctl_elem_info without id, access and owner. `item`:
    /// which name of an enumeration.
    pub fn info(&self, item: u32) -> [u8; INFO_LEN] {
        let mut raw = self.info;
        if self.kind() == TYPE_ENUMERATED {
            let item = item.min(get32(&raw, ITEMS) - 1);
            put32(&mut raw, ITEM, item);
            let name = self.names.split(|&c| c == 0).nth(item as usize).unwrap_or(&[]);
            let field = &mut raw[ITEM_NAME..ITEM_NAME + ITEM_NAME_LEN];
            field.fill(0);
            let n = name.len().min(ITEM_NAME_LEN - 1);
            field[..n].copy_from_slice(&name[..n]);
        }
        raw
    }

    pub fn get(&self, to: u64) -> Result {
        copy_to_user(to, &self.data)
    }

    /// Whether the value at `from` is another than it had.
    pub fn put(&mut self, from: u64) -> Result<bool> {
        let new = bytes_from_user(from, self.data.len())?;
        if !self.fits(&new) {
            return Err(EINVAL);
        }
        if *new == *self.data {
            return Ok(false);
        }
        self.data = new;
        Ok(true)
    }

    fn fits(&self, data: &[u8]) -> bool {
        let count = get32(&self.info, INFO_COUNT) as usize;
        let (min, max) = match self.kind() {
            TYPE_BOOLEAN => (0, 1),
            TYPE_INTEGER | TYPE_INTEGER64 => {
                (get64(&self.info, INFO_VALUE), get64(&self.info, INFO_VALUE + 8))
            }
            TYPE_ENUMERATED => {
                let items = get32(&self.info, ITEMS);
                return (0..count).all(|n| get32(data, n * 4) < items);
            }
            _ => return true,
        };
        (0..count).all(|n| (min..=max).contains(&get64(data, n * 8)))
    }

    pub fn read_tlv(&self, to: u64, room: usize) -> Result {
        if self.tlv.is_empty() {
            return Err(ENXIO);
        }
        if room < self.tlv.len() {
            return Err(crate::errno::ENOSPC);
        }
        copy_to_user(to, &self.tlv)
    }
}

/// The elements that programs made on one card.
pub struct Made {
    pub elems: KVec<MadeElem>,
    /// numids are not used again.
    next: u32,
    bytes: usize,
}

impl Made {
    /// `next`: the first numid after those of the card.
    pub fn new(next: u32) -> Self {
        Self { elems: KVec::new(), next, bytes: 0 }
    }

    pub fn get(&mut self, numid: u32) -> Result<&mut MadeElem> {
        self.elems.iter_mut().find(|e| e.id.numid == numid).ok_or(ENOENT)
    }

    /// Make the elements that the struct at `info` describes, `count` with
    /// indexes that follow. The first numid.
    pub fn add(&mut self, info: &[u8; INFO_LEN], mut id: snd_ctl_elem_id, count: u32, access: u32) -> Result<u32> {
        let (kind, values) = (get32(info, INFO_TYPE), get32(info, INFO_COUNT) as usize);
        let (size, most) = value_size(kind).ok_or(EINVAL)?;
        let count = count.max(1);
        if count > SET_MAX || !(1..=most).contains(&values) {
            return Err(EINVAL);
        }
        let mut access = if access == 0 { ACCESS_READ | ACCESS_WRITE } else { access };
        access &= ACCESS_READ | ACCESS_WRITE | ACCESS_INACTIVE | ACCESS_TLV_WRITE;
        if access & ACCESS_TLV_WRITE != 0 {
            access |= ACCESS_TLV_CALLBACK;
        }
        access |= ACCESS_USER;
        if kind == TYPE_ENUMERATED && get32(info, ITEMS) == 0 {
            return Err(EINVAL);
        }
        if self.bytes + count as usize * (OVERHEAD + size * values) > BYTES_MAX {
            return Err(ENOMEM);
        }
        let set = self.next;
        id.numid = set;
        for n in 0..count {
            let one = snd_ctl_elem_id { numid: set + n, index: id.index.wrapping_add(n), ..id };
            let elem = self.make(info, one, set, access, size * values);
            if let Err(err) = elem.and_then(|elem| {
                self.bytes += elem.cost();
                self.elems.push(elem)
            }) {
                self.drop_set(set);
                return Err(err);
            }
        }
        self.next += count;
        Ok(set)
    }

    fn make(&self, info: &[u8; INFO_LEN], id: snd_ctl_elem_id, set: u32, access: u32, len: usize) -> Result<MadeElem> {
        if self.elems.iter().any(|e| same_id(&e.id, &id)) {
            return Err(EBUSY);
        }
        let mut elem =
            MadeElem { id, set, access, info: *info, data: KVec::new(), names: KVec::new(), tlv: KVec::new() };
        elem.data.reserve(len)?;
        for _ in 0..len {
            elem.data.push(0)?;
        }
        if elem.kind() == TYPE_ENUMERATED {
            elem.names = names_from_user(info)?;
            // An address of the program is of no use to others.
            elem.info[NAMES_PTR..NAMES_PTR + 8].fill(0);
        }
        Ok(elem)
    }

    /// The elements made together with `numid`.
    pub fn set_of(&self, numid: u32) -> Result<u32> {
        self.elems.iter().find(|e| e.id.numid == numid).map(|e| e.set).ok_or(EINVAL)
    }

    pub fn in_set(&self, set: u32) -> impl Iterator<Item = &MadeElem> {
        self.elems.iter().filter(move |e| e.set == set)
    }

    pub fn drop_set(&mut self, set: u32) {
        while let Some(at) = self.elems.iter().position(|e| e.set == set) {
            if let Some(elem) = self.elems.remove(at) {
                self.bytes = self.bytes.saturating_sub(elem.cost());
            }
        }
    }

    /// Take the `len` bytes at `from` as the TLV of the set of `numid`.
    /// None: they are what it had; else whether it had none.
    pub fn write_tlv(&mut self, numid: u32, from: u64, len: usize) -> Result<Option<bool>> {
        let set = self.set_of(numid)?;
        if self.get(numid)?.access & ACCESS_TLV_WRITE == 0 {
            return Err(ENXIO);
        }
        if len > TLV_MAX {
            return Err(EINVAL);
        }
        if self.bytes + len * self.in_set(set).count() > BYTES_MAX {
            return Err(ENOMEM);
        }
        let new = bytes_from_user(from, len)?;
        if *self.get(numid)?.tlv == *new {
            return Ok(None);
        }
        let first = self.get(numid)?.tlv.is_empty();
        for elem in self.elems.iter_mut().filter(|e| e.set == set) {
            let mut copy = KVec::new();
            copy.reserve(len)?;
            for &byte in new.iter() {
                copy.push(byte)?;
            }
            self.bytes = self.bytes + len - elem.tlv.len();
            elem.tlv = copy;
            elem.access |= ACCESS_TLV_READ;
        }
        Ok(Some(first))
    }
}

/// The names of an enumeration, each with its NUL.
fn names_from_user(info: &[u8; INFO_LEN]) -> Result<KVec<u8>> {
    let len = get32(info, NAMES_LEN) as usize;
    if len > NAMES_MAX {
        return Err(EINVAL);
    }
    let names = bytes_from_user(get64(info, NAMES_PTR) as u64, len)?;
    let items = get32(info, ITEMS) as usize;
    let whole = |name: &&[u8]| (1..ITEM_NAME_LEN).contains(&(name.len()));
    // What follows the last NUL is no name.
    let ends = names.iter().filter(|&&c| c == 0).count();
    if ends < items || !names.split(|&c| c == 0).take(items).all(|n| whole(&n)) {
        return Err(EINVAL);
    }
    Ok(names)
}

/// The name of an id that a program gives has an end and is not empty.
pub fn check_id(id: &snd_ctl_elem_id) -> Result {
    let bytes = id_bytes(id);
    if bytes.is_empty() || bytes.len() == id.name.len() { Err(EINVAL) } else { Ok(()) }
}
