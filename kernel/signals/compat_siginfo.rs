// SPDX-License-Identifier: GPL-3.0-only
//! siginfo_t of a 32-bit ABI (Linux kernel/signal.c, struct compat_siginfo).
//! Pointers, longs and clocks are 32 bits there, so what follows the first
//! three words has another place, and which fields those are depends on the
//! signal and its si_code.

use crate::errno::{Result, EINVAL};

/// Both are 128 bytes; the fields start here.
const SIGINFO: usize = 128;
const FIELDS64: usize = 16;
const FIELDS32: usize = 12;

const SIGILL: i32 = 4;
const SIGTRAP: i32 = 5;
const SIGBUS: i32 = 7;
const SIGFPE: i32 = 8;
const SIGSEGV: i32 = 11;
const SIGCHLD: i32 = 17;
const SIGIO: i32 = 29;
const SIGSYS: i32 = 31;

const SI_KERNEL: i32 = 0x80;
const SI_TIMER: i32 = -2;
const SI_SIGIO: i32 = -5;
const NSIGPOLL: i32 = 6;

/// How a field goes from one layout to the other. The number of each is its
/// offset from the start of the fields, in 64 and in 32 bits.
enum Field {
    /// 4 bytes, the same.
    Word(usize, usize),
    /// A pointer or a sigval: 8 bytes against 4, zero-extended.
    Pointer(usize, usize),
    /// A clock_t or a long: 8 bytes against 4, sign-extended.
    Long(usize, usize),
}

use Field::{Long, Pointer, Word};

const KILL: &[Field] = &[Word(0, 0), Word(4, 4)];
const TIMER: &[Field] = &[Word(0, 0), Word(4, 4), Pointer(8, 8)];
const RT: &[Field] = &[Word(0, 0), Word(4, 4), Pointer(8, 8)];
const CHLD: &[Field] = &[Word(0, 0), Word(4, 4), Word(8, 8), Long(16, 12), Long(24, 16)];
const POLL: &[Field] = &[Long(0, 0), Word(8, 4)];
/// si_addr_lsb, or the key of a protection key fault.
const FAULT: &[Field] = &[Pointer(0, 0), Word(8, 4)];
const SYS: &[Field] = &[Pointer(0, 0), Word(8, 4), Word(12, 8)];

/// Linux siginfo_layout().
fn layout(sig: i32, code: i32) -> &'static [Field] {
    if code > 0 && code < SI_KERNEL {
        let (limit, fields) = match sig {
            SIGILL => (11, FAULT),
            SIGFPE => (15, FAULT),
            SIGSEGV => (10, FAULT),
            SIGBUS => (5, FAULT),
            SIGTRAP => (6, FAULT),
            SIGCHLD => (6, CHLD),
            SIGIO => (NSIGPOLL, POLL),
            SIGSYS => (2, SYS),
            _ => (0, KILL),
        };
        return match code {
            _ if code <= limit => fields,
            _ if code <= NSIGPOLL => POLL,
            _ => KILL,
        };
    }
    match code {
        SI_TIMER => TIMER,
        SI_SIGIO => POLL,
        _ if code < 0 => RT,
        _ => KILL,
    }
}

fn get<const N: usize>(from: &[u8], at: usize) -> Result<[u8; N]> {
    from.get(at..).and_then(|b| b.first_chunk::<N>()).copied().ok_or(EINVAL)
}

fn put<const N: usize>(to: &mut [u8], at: usize, value: [u8; N]) -> Result {
    *to.get_mut(at..).and_then(|b| b.first_chunk_mut::<N>()).ok_or(EINVAL)? = value;
    Ok(())
}

fn layout_of(info: &[u8]) -> Result<&'static [Field]> {
    Ok(layout(i32::from_le_bytes(get(info, 0)?), i32::from_le_bytes(get(info, 8)?)))
}

fn to_compat(from: &[u8], to: &mut [u8]) -> Result {
    put(to, 0, get::<FIELDS32>(from, 0)?)?;
    for field in layout_of(from)? {
        let (Word(wide, narrow) | Pointer(wide, narrow) | Long(wide, narrow)) = *field;
        put(to, FIELDS32 + narrow, get::<4>(from, FIELDS64 + wide)?)?;
    }
    Ok(())
}

fn from_compat(from: &[u8], to: &mut [u8]) -> Result {
    put(to, 0, get::<FIELDS32>(from, 0)?)?;
    for field in layout_of(from)? {
        match *field {
            Word(wide, narrow) => put(to, FIELDS64 + wide, get::<4>(from, FIELDS32 + narrow)?)?,
            Pointer(wide, narrow) => {
                let value = u32::from_le_bytes(get(from, FIELDS32 + narrow)?);
                put(to, FIELDS64 + wide, u64::from(value).to_le_bytes())?;
            }
            Long(wide, narrow) => {
                let value = i32::from_le_bytes(get(from, FIELDS32 + narrow)?);
                put(to, FIELDS64 + wide, i64::from(value).to_le_bytes())?;
            }
        }
    }
    Ok(())
}

c_exchange! {
    /// The siginfo_t `input` as a compat_siginfo_t. What its layout does not
    /// name is 0, not what the kernel's copy had there.
    fn siginfo_to_compat(input, output) {
        let to = output.get_mut(..SIGINFO).ok_or(EINVAL)?;
        to.fill(0);
        to_compat(input, to)?;
        Ok(SIGINFO)
    }

    /// The compat_siginfo_t `input`, a program's, as a siginfo_t.
    fn siginfo_from_compat(input, output) {
        let to = output.get_mut(..SIGINFO).ok_or(EINVAL)?;
        to.fill(0);
        from_compat(input, to)?;
        Ok(SIGINFO)
    }
}
