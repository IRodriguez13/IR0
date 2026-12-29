// SPDX-License-Identifier: GPL-3.0-only
//! The id maps of a user namespace (Linux struct uid_gid_map): which ids of
//! the namespace are which ids outside, and the text of uid_map and gid_map.
//!
//! Rust because a program without privilege writes the text, and a sum that
//! wraps or an extent that overlaps would give it the ids of someone else:
//! the sums are checked and the extents are a slice.

use crate::errno::{Result, EINVAL, EPERM};

/// One line of a map: `count` ids from `first` are those from `lower`.
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Extent {
    pub first: u32,
    pub lower: u32,
    pub count: u32,
}

/// The id that is none (Linux INVALID_UID).
pub const NO_ID: u32 = u32::MAX;

/// Where `id` and the `count - 1` that follow fall, from `start` to `to`.
fn translate(start: u32, to: u32, len: u32, id: u32, count: u32) -> Option<u32> {
    let off = id.checked_sub(start)?;
    (off.checked_add(count)? <= len).then(|| to + off)
}

/// The outer id of `id`, when all of `id..id + count` are in one extent.
pub fn down(map: &[Extent], id: u32, count: u32) -> Option<u32> {
    map.iter().find_map(|e| translate(e.first, e.lower, e.count, id, count))
}

/// The id of the namespace that is the outer `id`.
pub fn up(map: &[Extent], id: u32) -> Option<u32> {
    map.iter().find_map(|e| translate(e.lower, e.first, e.count, id, 1))
}

fn is_space(c: u8) -> bool {
    matches!(c, b' ' | 0x09..=0x0d)
}

fn skip_spaces(s: &[u8]) -> &[u8] {
    let n = s.iter().take_while(|&&c| is_space(c)).count();
    &s[n..]
}

/// A decimal number after optional blanks, and what follows it.
fn number(s: &[u8]) -> Option<(u32, &[u8])> {
    let s = skip_spaces(s);
    let n = s.iter().take_while(|c| c.is_ascii_digit()).count();
    if n == 0 {
        return None;
    }
    let v = s[..n]
        .iter()
        .try_fold(0u32, |v, &c| v.checked_mul(10)?.checked_add(u32::from(c - b'0')))?;
    Some((v, &s[n..]))
}

/// "first lower count", with blanks around and nothing else.
fn line(s: &[u8]) -> Option<Extent> {
    let (first, s) = number(s)?;
    let (lower, s) = number(s.first().filter(|&&c| is_space(c)).map(|_| s)?)?;
    let (count, s) = number(s.first().filter(|&&c| is_space(c)).map(|_| s)?)?;
    if !skip_spaces(s).is_empty() {
        return None;
    }
    /* Not empty, no id is NO_ID, and neither range wraps. */
    if count == 0 || first.checked_add(count).is_none() || lower.checked_add(count).is_none() {
        return None;
    }
    Some(Extent { first, lower, count })
}

fn overlap(a: u32, b: u32, a_len: u32, b_len: u32) -> bool {
    a < b + b_len && b < a + a_len
}

/// The extents of `text` into `map` (Linux map_write()): how many. A line
/// that is not one, an id twice on either side, or more than fit: EINVAL.
pub fn parse(text: &[u8], map: &mut [Extent]) -> Result<usize> {
    let text = text.strip_suffix(b"\n").unwrap_or(text);
    let mut n = 0;
    for l in text.split(|&c| c == b'\n') {
        let e = line(l).ok_or(EINVAL)?;
        if map[..n].iter().any(|o| {
            overlap(e.first, o.first, e.count, o.count) || overlap(e.lower, o.lower, e.count, o.count)
        }) {
            return Err(EINVAL);
        }
        *map.get_mut(n).ok_or(EINVAL)? = e;
        n += 1;
    }
    Ok(n)
}

/// The outer ids of `map`, given in the parent namespace, become those of
/// the initial one. EPERM when `parent` does not have one of them.
pub fn compose(map: &mut [Extent], parent: &[Extent]) -> Result {
    for e in map.iter_mut() {
        e.lower = down(parent, e.lower, e.count).ok_or(EPERM)?;
    }
    Ok(())
}
