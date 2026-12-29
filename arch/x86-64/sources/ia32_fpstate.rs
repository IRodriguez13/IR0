// SPDX-License-Identifier: GPL-3.0-only
//! The x87 state of an i386 signal frame. It starts with the FSAVE image
//! that i386 has always had, 108 bytes and two halves for the kernel, and the
//! FXSAVE image the CPU works with comes after it (Linux
//! arch/x86/kernel/fpu/regset.c, convert_from_fxsr() and convert_to_fxsr()).

use crate::errno::{Result, EINVAL};

const FXSAVE: usize = 512;
/// struct user_i387_ia32_struct, and with status and magic at its end.
const ENV: usize = 108;
const FSAVE: usize = 112;

/// Offsets in the FXSAVE image; 16 bytes a register.
const FX_CWD: usize = 0;
const FX_SWD: usize = 2;
const FX_TWD: usize = 4;
const FX_FOP: usize = 6;
const FX_RIP: usize = 8;
const FX_RDP: usize = 16;
const FX_ST: usize = 32;
/// Offsets in the FSAVE image, 32-bit fields; 10 bytes a register.
const FS_CWD: usize = 0;
const FS_SWD: usize = 4;
const FS_TWD: usize = 8;
const FS_FIP: usize = 12;
const FS_FCS: usize = 16;
const FS_FOO: usize = 20;
const FS_ST: usize = 28;
const FS_STATUS: usize = 108;
const FS_MAGIC: usize = 110;
const ST_BYTES: usize = 10;

fn get<const N: usize>(from: &[u8], at: usize) -> Result<[u8; N]> {
    from.get(at..).and_then(|b| b.first_chunk::<N>()).copied().ok_or(EINVAL)
}

fn put<const N: usize>(to: &mut [u8], at: usize, value: [u8; N]) -> Result {
    *to.get_mut(at..).and_then(|b| b.first_chunk_mut::<N>()).ok_or(EINVAL)? = value;
    Ok(())
}

/// The tag FSAVE has for a register that is in use.
fn tag_of(st: &[u8; ST_BYTES]) -> u16 {
    let significand = u64::from_le_bytes([st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7]]);
    match (u16::from_le_bytes([st[8], st[9]]) & 0x7fff, significand) {
        (0, 0) => 1,
        (0, _) | (0x7fff, _) => 2,
        _ if significand >> 63 != 0 => 0,
        _ => 2,
    }
}

/// Two bits a register from the FXSAVE tag word, one bit each: 3 is empty.
fn twd_to_fsave(fx: &[u8]) -> Result<u16> {
    let used = fx.get(FX_TWD).copied().ok_or(EINVAL)?;
    let top = usize::from(u16::from_le_bytes(get(fx, FX_SWD)?) >> 11 & 7);
    let mut tags = 0;
    for reg in 0..8 {
        // The images hold the stack from its top, the tags the registers.
        let st = get(fx, FX_ST + 16 * ((reg + 8 - top) & 7))?;
        let tag = if used >> reg & 1 != 0 { tag_of(&st) } else { 3 };
        tags |= tag << (2 * reg);
    }
    Ok(tags)
}

fn twd_to_fxsave(tags: u16) -> u16 {
    (0..8).filter(|reg| tags >> (2 * reg) & 3 != 3).fold(0, |used, reg| used | 1 << reg)
}

fn half(value: [u8; 2]) -> [u8; 4] {
    (u32::from(u16::from_le_bytes(value)) | 0xffff_0000).to_le_bytes()
}

fn fsave_from_fxsave(fx: &[u8], fsave: &mut [u8]) -> Result {
    let swd: [u8; 2] = get(fx, FX_SWD)?;
    put(fsave, FS_CWD, half(get(fx, FX_CWD)?))?;
    put(fsave, FS_SWD, half(swd))?;
    put(fsave, FS_TWD, half(twd_to_fsave(fx)?.to_le_bytes()))?;
    put(fsave, FS_FIP, get::<4>(fx, FX_RIP)?)?;
    put(fsave, FS_FOO, get::<4>(fx, FX_RDP)?)?;
    for reg in 0..8 {
        put(fsave, FS_ST + ST_BYTES * reg, get::<ST_BYTES>(fx, FX_ST + 16 * reg)?)?;
    }
    put(fsave, FS_STATUS, swd)?;
    // X86_FXSR_MAGIC: an FXSAVE image follows.
    put(fsave, FS_MAGIC, [0, 0])
}

fn fsave_to_fxsave(env: &[u8], fx: &mut [u8]) -> Result {
    let tags = u16::from_le_bytes(get(env, FS_TWD)?);
    put(fx, FX_CWD, get::<2>(env, FS_CWD)?)?;
    put(fx, FX_SWD, get::<2>(env, FS_SWD)?)?;
    put(fx, FX_TWD, twd_to_fxsave(tags).to_le_bytes())?;
    put(fx, FX_FOP, get::<2>(env, FS_FCS + 2)?)?;
    put(fx, FX_RIP, u64::from(u32::from_le_bytes(get(env, FS_FIP)?)).to_le_bytes())?;
    put(fx, FX_RDP, u64::from(u32::from_le_bytes(get(env, FS_FOO)?)).to_le_bytes())?;
    for reg in 0..8 {
        put(fx, FX_ST + 16 * reg, get::<ST_BYTES>(env, FS_ST + ST_BYTES * reg)?)?;
    }
    Ok(())
}

c_exchange! {
    /// The FSAVE image of the FXSAVE image `input`. The two selectors in it
    /// are the caller's to fill in.
    fn ia32_fsave_from_fxsave(input, output) {
        let fx = input.get(..FXSAVE).ok_or(EINVAL)?;
        let fsave = output.get_mut(..FSAVE).ok_or(EINVAL)?;
        fsave.fill(0);
        fsave_from_fxsave(fx, fsave)?;
        Ok(FSAVE)
    }

    /// Put the x87 state of an FSAVE image, `input`, over that of the FXSAVE
    /// image `output`. Any bytes are a state the CPU takes.
    fn ia32_fsave_to_fxsave(input, output) {
        let env = input.get(..ENV).ok_or(EINVAL)?;
        fsave_to_fxsave(env, output.get_mut(..FXSAVE).ok_or(EINVAL)?)?;
        Ok(FXSAVE)
    }
}
