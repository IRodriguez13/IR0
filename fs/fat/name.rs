// SPDX-License-Identifier: GPL-3.0-only
//! Names: UTF-8 for the VFS, UTF-16 in the long entries, code page 437 in the
//! short ones. "a.txt" and "A.TXT" are one name.

use crate::errno::{Result, EINVAL, ENAMETOOLONG, ENOENT};

/// UTF-16 units of a long name.
pub const MAX: usize = 255;

/// The upper half of code page 437.
const CP437: [u16; 128] = [
    0xc7, 0xfc, 0xe9, 0xe2, 0xe4, 0xe0, 0xe5, 0xe7, 0xea, 0xeb, 0xe8, 0xef, 0xee, 0xec, 0xc4, 0xc5,
    0xc9, 0xe6, 0xc6, 0xf4, 0xf6, 0xf2, 0xfb, 0xf9, 0xff, 0xd6, 0xdc, 0xa2, 0xa3, 0xa5, 0x20a7,
    0x192, 0xe1, 0xed, 0xf3, 0xfa, 0xf1, 0xd1, 0xaa, 0xba, 0xbf, 0x2310, 0xac, 0xbd, 0xbc, 0xa1,
    0xab, 0xbb, 0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563,
    0x2551, 0x2557, 0x255d, 0x255c, 0x255b, 0x2510, 0x2514, 0x2534, 0x252c, 0x251c, 0x2500, 0x253c,
    0x255e, 0x255f, 0x255a, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256c, 0x2567, 0x2568, 0x2564,
    0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256b, 0x256a, 0x2518, 0x250c, 0x2588, 0x2584, 0x258c,
    0x2590, 0x2580, 0x3b1, 0xdf, 0x393, 0x3c0, 0x3a3, 0x3c3, 0xb5, 0x3c4, 0x3a6, 0x398, 0x3a9,
    0x3b4, 0x221e, 0x3c6, 0x3b5, 0x2229, 0x2261, 0xb1, 0x2265, 0x2264, 0x2320, 0x2321, 0xf7,
    0x2248, 0xb0, 0x2219, 0xb7, 0x221a, 0x207f, 0xb2, 0x25a0, 0xa0,
];

/// Lower case in the base or in the extension of a short name (Windows NT).
const LOWER_BASE: u8 = 0x08;
const LOWER_EXT: u8 = 0x10;

/// 8 and 3 bytes, filled with spaces.
pub type Short = [u8; 11];

#[derive(Clone)]
pub struct Name {
    units: [u16; MAX],
    len: usize,
}

/// The unit that all the cases of `unit` share.
fn fold(unit: u16) -> u16 {
    if unit < 0x80 {
        return (unit as u8).to_ascii_uppercase().into();
    }
    let Some(c) = char::from_u32(unit.into()) else {
        return unit;
    };
    let mut upper = c.to_uppercase();
    match (upper.next(), upper.next()) {
        (Some(up), None) => u16::try_from(up as u32).unwrap_or(unit),
        _ => unit,
    }
}

impl Name {
    pub const fn empty() -> Self {
        Self { units: [0; MAX], len: 0 }
    }

    /// The name that `bytes` look for: dots at the end do not count.
    pub fn parse(bytes: &[u8]) -> Result<Self> {
        let text = core::str::from_utf8(bytes).map_err(|_| EINVAL)?.trim_end_matches('.');
        let mut name = Self::empty();
        for unit in text.encode_utf16() {
            *name.units.get_mut(name.len).ok_or(ENAMETOOLONG)? = unit;
            name.len += 1;
        }
        if name.len == 0 { Err(ENOENT) } else { Ok(name) }
    }

    /// The same for a file to be made: only what FAT can hold.
    pub fn parse_new(bytes: &[u8]) -> Result<Self> {
        let name = Self::parse(bytes)?;
        let bad = |unit: &u16| {
            *unit < 0x20 || u8::try_from(*unit).is_ok_and(|c| b"*?<>|\":/\\".contains(&c))
        };
        // Windows takes spaces off the end, and would not find it.
        if name.units().iter().any(bad) || name.units().last() == Some(&0x20) {
            return Err(EINVAL);
        }
        Ok(name)
    }

    /// Of a short entry; `lower` is its byte of cases.
    pub fn from_short(short: &Short, lower: u8) -> Self {
        let mut name = Self::empty();
        let (base, ext) = short.split_at(8);
        for (part, bit) in [(base, LOWER_BASE), (ext, LOWER_EXT)] {
            let used = part.iter().rposition(|&c| c != b' ').map_or(0, |at| at + 1);
            if bit == LOWER_EXT && used > 0 {
                name.push(b'.'.into());
            }
            for (at, &c) in part[..used].iter().enumerate() {
                // 0xE5 marks a deleted entry: a name that begins so has 5.
                let c = if bit == LOWER_BASE && at == 0 && c == 5 { 0xe5 } else { c };
                let c = if lower & bit != 0 { c.to_ascii_lowercase() } else { c };
                name.push(if c < 0x80 { c.into() } else { CP437[usize::from(c - 0x80)] });
            }
        }
        name
    }

    /// Of the units that the long entries had, up to the first zero.
    pub fn from_long(units: &[u16]) -> Self {
        let mut name = Self::empty();
        for &unit in units.iter().take_while(|&&unit| unit != 0) {
            name.push(unit);
        }
        name
    }

    fn push(&mut self, unit: u16) {
        if let Some(to) = self.units.get_mut(self.len) {
            *to = unit;
            self.len += 1;
        }
    }

    pub fn units(&self) -> &[u16] {
        &self.units[..self.len]
    }

    pub fn same(&self, other: &Name) -> bool {
        self.len == other.len
            && self.units().iter().zip(other.units()).all(|(&a, &b)| a == b || fold(a) == fold(b))
    }

    /// As UTF-8 in `out`; None when it does not fit, or could not be asked for.
    pub fn text<'a>(&self, out: &'a mut [u8]) -> Option<&'a [u8]> {
        let mut len = 0;
        for c in char::decode_utf16(self.units().iter().copied()) {
            let c = c.unwrap_or(char::REPLACEMENT_CHARACTER);
            if c == '/' || c == '\0' {
                return None;
            }
            len += c.encode_utf8(out.get_mut(len..len + c.len_utf8())?).len();
        }
        Some(&out[..len])
    }

    /// The short entry that is this very name: upper case, 8 and 3.
    pub fn exact_short(&self) -> Option<Short> {
        let (short, exact) = self.shorten();
        (exact && self.units().iter().all(|&unit| fold(unit) == unit)).then_some(short)
    }

    /// The nearest short name, and whether only the case is another.
    pub fn shorten(&self) -> (Short, bool) {
        let units = self.units();
        let dot = units.iter().rposition(|&unit| unit == b'.'.into()).filter(|&at| at > 0);
        let (base, ext) = match dot {
            Some(at) => (&units[..at], &units[at + 1..]),
            None => (units, &[][..]),
        };
        let mut short = [b' '; 11];
        let mut exact = dot.is_none() || !ext.is_empty();
        let (to_base, to_ext) = short.split_at_mut(8);
        for (part, to) in [(base, to_base), (ext, to_ext)] {
            let mut used = 0;
            for &unit in part {
                let c = match u8::try_from(unit) {
                    Ok(b' ' | b'.') => {
                        exact = false;
                        continue;
                    }
                    Ok(c) if c.is_ascii_alphanumeric() || b"$%'-_@~`!(){}^#&".contains(&c) => {
                        c.to_ascii_uppercase()
                    }
                    _ => {
                        exact = false;
                        b'_'
                    }
                };
                match to.get_mut(used) {
                    Some(to) => *to = c,
                    None => exact = false,
                }
                used += 1;
            }
        }
        if short[0] == b' ' {
            short[0] = b'_';
            exact = false;
        }
        (short, exact)
    }
}

/// The units of a name in the VFS without its case; bytes that are no UTF-8
/// find nothing, and stay as they are.
fn folded(name: &[u8]) -> impl Iterator<Item = u16> + '_ {
    let (text, raw) = match core::str::from_utf8(name) {
        Ok(text) => (text.trim_end_matches('.'), &[][..]),
        Err(_) => ("", name),
    };
    text.encode_utf16().map(fold).chain(raw.iter().map(|&c| c.into()))
}

/// FNV-1a.
pub fn hash(name: &[u8]) -> u32 {
    folded(name).fold(0x811c_9dc5, |sum, unit| (sum ^ u32::from(unit)).wrapping_mul(0x0100_0193))
}

pub fn same(a: &[u8], b: &[u8]) -> bool {
    a == b || folded(a).eq(folded(b))
}

/// `short` with "~n" at the end of its base.
pub fn numbered(short: &Short, n: u32) -> Short {
    let mut digits = [0u8; 7];
    let mut at = digits.len();
    let mut left = n % 1_000_000;
    loop {
        at -= 1;
        digits[at] = b'0' + (left % 10) as u8;
        left /= 10;
        if left == 0 {
            break;
        }
    }
    at -= 1;
    digits[at] = b'~';
    let tail = &digits[at..];
    let used = short[..8].iter().position(|&c| c == b' ').unwrap_or(8).min(8 - tail.len());
    let mut out = *short;
    out[used..8].fill(b' ');
    out[used..used + tail.len()].copy_from_slice(tail);
    out
}

/// What each long entry has of the short one it belongs to.
pub fn checksum(short: &Short) -> u8 {
    short.iter().fold(0u8, |sum, &c| sum.rotate_right(1).wrapping_add(c))
}
