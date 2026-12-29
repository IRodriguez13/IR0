// SPDX-License-Identifier: GPL-3.0-only
//! Classic BPF (Linux net/core/filter.c): a program that comes from user
//! space, checked once as bpf_check_classic() does and then run on data of
//! any kind. What a load finds, and what the returned word means, is of the
//! user of it: a socket filter (net/filter.rs) or seccomp(2)
//! (kernel/process/seccomp_bpf.rs).

use crate::errno::{Result, EFAULT, EINVAL};
use crate::heap::KVec;

/// Linux BPF_MAXINSNS.
const MAX_INSNS: usize = 4096;
const INSN_LEN: usize = 8;
/// Linux BPF_MEMWORDS.
const MEM_WORDS: usize = 16;

pub const BPF_LD: u16 = 0x00;
pub const BPF_LDX: u16 = 0x01;
pub const BPF_ST: u16 = 0x02;
pub const BPF_STX: u16 = 0x03;
pub const BPF_ALU: u16 = 0x04;
pub const BPF_JMP: u16 = 0x05;
pub const BPF_RET: u16 = 0x06;
pub const BPF_MISC: u16 = 0x07;

pub const BPF_W: u16 = 0x00;
pub const BPF_H: u16 = 0x08;
pub const BPF_B: u16 = 0x10;

pub const BPF_IMM: u16 = 0x00;
pub const BPF_ABS: u16 = 0x20;
pub const BPF_IND: u16 = 0x40;
pub const BPF_MEM: u16 = 0x60;
pub const BPF_LEN: u16 = 0x80;
pub const BPF_MSH: u16 = 0xa0;

pub const BPF_ADD: u16 = 0x00;
pub const BPF_SUB: u16 = 0x10;
pub const BPF_MUL: u16 = 0x20;
pub const BPF_DIV: u16 = 0x30;
pub const BPF_OR: u16 = 0x40;
pub const BPF_AND: u16 = 0x50;
pub const BPF_LSH: u16 = 0x60;
pub const BPF_RSH: u16 = 0x70;
pub const BPF_NEG: u16 = 0x80;
pub const BPF_MOD: u16 = 0x90;
pub const BPF_XOR: u16 = 0xa0;

pub const BPF_JA: u16 = 0x00;
pub const BPF_JEQ: u16 = 0x10;
pub const BPF_JGT: u16 = 0x20;
pub const BPF_JGE: u16 = 0x30;
pub const BPF_JSET: u16 = 0x40;

pub const BPF_K: u16 = 0x00;
pub const BPF_X: u16 = 0x08;
pub const BPF_A: u16 = 0x10;

pub const BPF_TAX: u16 = 0x00;
pub const BPF_TXA: u16 = 0x80;

/// Linux SKF_AD_OFF: below it, absolute loads are of values that are not in the
/// data (SKF_AD_*, a word each up to SKF_AD_VLAN_TPID).
pub const SKF_AD_OFF: i32 = -0x1000;
const SKF_AD_LAST: i32 = 60;

/// struct sock_filter.
#[derive(Clone, Copy, Default)]
pub struct Insn {
    pub code: u16,
    pub jt: u8,
    pub jf: u8,
    pub k: u32,
}

impl Insn {
    /// One instruction from its 8 bytes in memory (struct sock_filter).
    pub fn from_bytes(b: &[u8; 8]) -> Self {
        Insn {
            code: u16::from_ne_bytes([b[0], b[1]]),
            jt: b[2],
            jf: b[3],
            k: u32::from_ne_bytes([b[4], b[5], b[6], b[7]]),
        }
    }

    /// And back.
    pub fn to_bytes(self) -> [u8; INSN_LEN] {
        let code = self.code.to_ne_bytes();
        let k = self.k.to_ne_bytes();
        [code[0], code[1], self.jt, self.jf, k[0], k[1], k[2], k[3]]
    }
}

/// What a program runs on.
pub trait Data {
    /// What BPF_LEN loads.
    fn len(&self) -> u32;

    /// The word, half word or byte (`size`: BPF_W, BPF_H, BPF_B) at `off`, as
    /// the program sees it. None, and the program returns 0, without one.
    fn load(&self, off: i32, size: u16) -> Option<u32>;
}

/// A checked program.
pub struct Program {
    insns: KVec<Insn>,
}

fn valid_code(code: u16) -> bool {
    let class = code & 0x07;
    match class {
        BPF_LD => matches!(
            code & !0x07,
            c if c == BPF_W | BPF_ABS || c == BPF_H | BPF_ABS || c == BPF_B | BPF_ABS
                || c == BPF_W | BPF_IND || c == BPF_H | BPF_IND || c == BPF_B | BPF_IND
                || c == BPF_IMM || c == BPF_MEM || c == BPF_W | BPF_LEN
        ),
        BPF_LDX => matches!(code & !0x07, c if c == BPF_IMM || c == BPF_MEM
            || c == BPF_W | BPF_LEN || c == BPF_B | BPF_MSH),
        BPF_ST | BPF_STX => code & !0x07 == 0,
        BPF_ALU => {
            let op = code & 0xf0;
            let src = code & 0x08;
            code & !0xff == 0
                && (op == BPF_NEG && src == 0
                    || matches!(op, BPF_ADD | BPF_SUB | BPF_MUL | BPF_DIV | BPF_OR | BPF_AND
                        | BPF_LSH | BPF_RSH | BPF_MOD | BPF_XOR))
        }
        BPF_JMP => {
            let op = code & 0xf0;
            code & !0xff == 0
                && (op == BPF_JA && code & 0x08 == 0
                    || matches!(op, BPF_JEQ | BPF_JGT | BPF_JGE | BPF_JSET))
        }
        BPF_RET => matches!(code & !0x07, BPF_K | BPF_A),
        BPF_MISC => matches!(code & !0x07, BPF_TAX | BPF_TXA),
        _ => false,
    }
}

/// The absolute load at `off` is in the packet, or an ancillary value that
/// Linux knows (bpf_anc_helper()). One that this kernel has not ends the
/// program with 0 when it gets there.
fn valid_ancillary(off: i32) -> bool {
    !(SKF_AD_OFF..0).contains(&off) || (off - SKF_AD_OFF <= SKF_AD_LAST && off & 3 == 0)
}

impl Program {
    /// The `len` instructions at user address `at`, checked.
    pub fn from_user(at: u64, len: usize) -> Result<Self> {
        if len == 0 || len > MAX_INSNS {
            return Err(EINVAL);
        }
        let mut insns = KVec::new();
        insns.reserve(len)?;
        for i in 0..len {
            let mut b = [0u8; INSN_LEN];
            let from = at.checked_add((i * INSN_LEN) as u64).ok_or(EFAULT)?;
            crate::uaccess::copy_from_user(&mut b, from).map_err(|_| EFAULT)?;
            insns.push(Insn::from_bytes(&b))?;
        }
        Program::new(insns)
    }

    /// Its instructions, as they were given, to user address `at`.
    pub fn to_user(&self, at: u64) -> Result {
        for (i, insn) in self.insns.iter().enumerate() {
            let to = at.checked_add((i * INSN_LEN) as u64).ok_or(EFAULT)?;
            crate::uaccess::copy_to_user(to, &insn.to_bytes()).map_err(|_| EFAULT)?;
        }
        Ok(())
    }

    /// Linux bpf_check_classic(): every code known, jumps forward and inside
    /// the program, no division by a zero constant, scratch memory in range
    /// and written before it is read on every path, a return at the end.
    pub fn new(insns: KVec<Insn>) -> Result<Self> {
        let len = insns.len();
        if len == 0 || len > MAX_INSNS {
            return Err(EINVAL);
        }
        for (pc, i) in insns.iter().enumerate() {
            if !valid_code(i.code) {
                return Err(EINVAL);
            }
            let class = i.code & 0x07;
            let mem = (class == BPF_LD || class == BPF_LDX) && i.code & 0xe0 == BPF_MEM;
            if (mem || class == BPF_ST || class == BPF_STX) && i.k as usize >= MEM_WORDS {
                return Err(EINVAL);
            }
            if class == BPF_ALU
                && i.code & 0x08 == BPF_K
                && matches!(i.code & 0xf0, BPF_DIV | BPF_MOD)
                && i.k == 0
            {
                return Err(EINVAL);
            }
            if class == BPF_ALU
                && i.code & 0x08 == BPF_K
                && matches!(i.code & 0xf0, BPF_LSH | BPF_RSH)
                && i.k >= u32::BITS
            {
                return Err(EINVAL);
            }
            if class == BPF_LD && i.code & 0xe0 == BPF_ABS && !valid_ancillary(i.k as i32) {
                return Err(EINVAL);
            }
            if class == BPF_JMP {
                let (t, f) = if i.code & 0xf0 == BPF_JA {
                    (i.k as usize, i.k as usize)
                } else {
                    (usize::from(i.jt), usize::from(i.jf))
                };
                // Not pc + 1 + k: that wraps where usize has 32 bits.
                if t.max(f) >= len - pc - 1 {
                    return Err(EINVAL);
                }
            }
        }
        if insns[len - 1].code & 0x07 != BPF_RET {
            return Err(EINVAL);
        }
        check_mem(&insns)?;
        Ok(Program { insns })
    }

    pub fn insns(&self) -> &[Insn] {
        &self.insns
    }

    /// Linux bpf_prog_run() on a classic program: what it returns, or 0
    /// for a load that `data` has not or a division by zero.
    pub fn run(&self, data: &impl Data) -> u32 {
        let mut a: u32 = 0;
        let mut x: u32 = 0;
        let mut mem = [0u32; MEM_WORDS];
        let mut pc = 0;
        while let Some(i) = self.insns.get(pc) {
            pc += 1;
            let k = i.k;
            match i.code & 0x07 {
                BPF_LD => {
                    a = match i.code & 0xe0 {
                        BPF_IMM => k,
                        BPF_MEM => mem[k as usize],
                        BPF_LEN => data.len(),
                        mode => {
                            let off = if mode == BPF_IND { x.wrapping_add(k) } else { k };
                            match data.load(off as i32, i.code & 0x18) {
                                Some(v) => v,
                                None => return 0,
                            }
                        }
                    }
                }
                BPF_LDX => {
                    x = match i.code & 0xe0 {
                        BPF_IMM => k,
                        BPF_MEM => mem[k as usize],
                        BPF_LEN => data.len(),
                        _ => match data.load(k as i32, BPF_B) {
                            Some(v) => (v & 0xf) << 2,
                            None => return 0,
                        },
                    }
                }
                BPF_ST => mem[k as usize] = a,
                BPF_STX => mem[k as usize] = x,
                BPF_ALU => {
                    let src = if i.code & 0x08 == BPF_X { x } else { k };
                    a = match i.code & 0xf0 {
                        BPF_ADD => a.wrapping_add(src),
                        BPF_SUB => a.wrapping_sub(src),
                        BPF_MUL => a.wrapping_mul(src),
                        BPF_DIV | BPF_MOD if src == 0 => return 0,
                        BPF_DIV => a / src,
                        BPF_MOD => a % src,
                        BPF_OR => a | src,
                        BPF_AND => a & src,
                        BPF_LSH => a.wrapping_shl(src),
                        BPF_RSH => a.wrapping_shr(src),
                        BPF_XOR => a ^ src,
                        _ => a.wrapping_neg(),
                    }
                }
                BPF_JMP => {
                    let src = if i.code & 0x08 == BPF_X { x } else { k };
                    let taken = match i.code & 0xf0 {
                        BPF_JA => {
                            pc += k as usize;
                            continue;
                        }
                        BPF_JEQ => a == src,
                        BPF_JGT => a > src,
                        BPF_JGE => a >= src,
                        _ => a & src != 0,
                    };
                    pc += usize::from(if taken { i.jt } else { i.jf });
                }
                BPF_RET => {
                    return if i.code & 0x18 == BPF_A { a } else { k };
                }
                _ => {
                    if i.code & 0xf8 == BPF_TXA {
                        a = x;
                    } else {
                        x = a;
                    }
                }
            }
        }
        0
    }
}

/// Linux check_load_and_stores(): each scratch word read is written on
/// every path before. Jumps go forward, so one pass in order sees every
/// path into an instruction before the instruction.
fn check_mem(insns: &[Insn]) -> Result {
    let mut valid = KVec::new();
    for _ in 0..insns.len() {
        valid.push(u16::MAX)?;
    }
    valid[0] = 0;
    for (pc, i) in insns.iter().enumerate() {
        let mut v = valid[pc];
        let class = i.code & 0x07;
        let bit = 1u16.checked_shl(i.k).unwrap_or(0);
        match class {
            BPF_ST | BPF_STX => v |= bit,
            BPF_LD | BPF_LDX if i.code & 0xe0 == BPF_MEM && v & bit == 0 => return Err(EINVAL),
            _ => {}
        }
        let next = |valid: &mut KVec<u16>, to: usize| {
            if let Some(m) = valid.get_mut(to) {
                *m &= v;
            }
        };
        match class {
            BPF_JMP if i.code & 0xf0 == BPF_JA => next(&mut valid, pc + 1 + i.k as usize),
            BPF_JMP => {
                next(&mut valid, pc + 1 + usize::from(i.jt));
                next(&mut valid, pc + 1 + usize::from(i.jf));
            }
            _ => next(&mut valid, pc + 1),
        }
    }
    Ok(())
}
