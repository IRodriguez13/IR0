// SPDX-License-Identifier: GPL-3.0-only
//! The programs of seccomp(2): classic BPF (lib/cbpf.rs) on a struct
//! seccomp_data, of which a program loads aligned words only.

use crate::cbpf::{Data, Insn, Program};
use crate::cbpf::{BPF_ABS, BPF_ALU, BPF_IND, BPF_LD, BPF_LDX, BPF_MOD, BPF_MSH, BPF_W};
use crate::errno::{Result, EINVAL};

/// struct seccomp_data: the number, the architecture, the instruction pointer
/// and six arguments, in the byte order of the machine.
pub const DATA_WORDS: usize = 16;
const WORD: usize = 4;

pub struct SeccompData<'a>(pub &'a [u32; DATA_WORDS]);

impl Data for SeccompData<'_> {
    fn len(&self) -> u32 {
        (DATA_WORDS * WORD) as u32
    }

    fn load(&self, off: i32, size: u16) -> Option<u32> {
        let off = usize::try_from(off).ok()?;
        if size != BPF_W || off % WORD != 0 {
            return None;
        }
        self.0.get(off / WORD).copied()
    }
}

/// Linux seccomp_check_filter(), after the checks of any program: loads of
/// the data are of a word there is, and there is no remainder.
fn allowed(i: &Insn) -> bool {
    let mode = i.code & 0xe0;
    match i.code & 0x07 {
        BPF_LD if mode == BPF_ABS => {
            i.code & 0x18 == BPF_W
                && (i.k as usize) < DATA_WORDS * WORD
                && i.k as usize % WORD == 0
        }
        BPF_LD => mode != BPF_IND,
        BPF_LDX => mode != BPF_MSH,
        BPF_ALU => i.code & 0xf0 != BPF_MOD,
        _ => true,
    }
}

/// The filter of the `len` instructions at user address `at`.
pub fn from_user(at: u64, len: usize) -> Result<Program> {
    let prog = Program::from_user(at, len)?;
    if !prog.insns().iter().all(allowed) {
        return Err(EINVAL);
    }
    Ok(prog)
}
