// SPDX-License-Identifier: GPL-3.0-only
//! Classic BPF socket filters (Linux net/core/filter.c): the program
//! SO_ATTACH_FILTER gives, checked once as bpf_check_classic() does, then
//! run on every packet a socket would receive. What it returns is how many
//! bytes of the packet the socket keeps; 0 drops it.

use crate::errno::{Result, EINVAL};
use crate::heap::KVec;

/// Linux BPF_MAXINSNS.
pub const MAX_INSNS: usize = 4096;
/// Linux BPF_MEMWORDS.
const MEM_WORDS: usize = 16;

const BPF_LD: u16 = 0x00;
const BPF_LDX: u16 = 0x01;
const BPF_ST: u16 = 0x02;
const BPF_STX: u16 = 0x03;
const BPF_ALU: u16 = 0x04;
const BPF_JMP: u16 = 0x05;
const BPF_RET: u16 = 0x06;
const BPF_MISC: u16 = 0x07;

const BPF_W: u16 = 0x00;
const BPF_H: u16 = 0x08;
const BPF_B: u16 = 0x10;

const BPF_IMM: u16 = 0x00;
const BPF_ABS: u16 = 0x20;
const BPF_IND: u16 = 0x40;
const BPF_MEM: u16 = 0x60;
const BPF_LEN: u16 = 0x80;
const BPF_MSH: u16 = 0xa0;

const BPF_ADD: u16 = 0x00;
const BPF_SUB: u16 = 0x10;
const BPF_MUL: u16 = 0x20;
const BPF_DIV: u16 = 0x30;
const BPF_OR: u16 = 0x40;
const BPF_AND: u16 = 0x50;
const BPF_LSH: u16 = 0x60;
const BPF_RSH: u16 = 0x70;
const BPF_NEG: u16 = 0x80;
const BPF_MOD: u16 = 0x90;
const BPF_XOR: u16 = 0xa0;

const BPF_JA: u16 = 0x00;
const BPF_JEQ: u16 = 0x10;
const BPF_JGT: u16 = 0x20;
const BPF_JGE: u16 = 0x30;
const BPF_JSET: u16 = 0x40;

const BPF_K: u16 = 0x00;
const BPF_X: u16 = 0x08;
const BPF_A: u16 = 0x10;

const BPF_TAX: u16 = 0x00;
const BPF_TXA: u16 = 0x80;

/// Linux SKF_AD_OFF and the ancillary loads below it.
const SKF_AD_OFF: i32 = -0x1000;
const SKF_AD_PROTOCOL: i32 = 0;
const SKF_AD_PKTTYPE: i32 = 4;
const SKF_AD_IFINDEX: i32 = 8;
const SKF_AD_HATYPE: i32 = 28;
/// Offsets from the network header and from the link header.
const SKF_NET_OFF: i32 = -0x10_0000;
const SKF_LL_OFF: i32 = -0x20_0000;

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
}

/// What a filter sees of one packet besides its bytes.
pub struct Packet<'a> {
    /// From the link header (SOCK_RAW) or the network header (SOCK_DGRAM).
    pub data: &'a [u8],
    /// Where the network header starts in `data`.
    pub net_off: usize,
    /// The EtherType, host order.
    pub protocol: u16,
    /// PACKET_HOST and kin.
    pub pkttype: u8,
    pub ifindex: i32,
    /// ARPHRD_*.
    pub hatype: u16,
}

/// A checked program.
pub struct Filter {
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
        BPF_RET => matches!(code & !0x07, BPF_K | BPF_X | BPF_A),
        BPF_MISC => matches!(code & !0x07, BPF_TAX | BPF_TXA),
        _ => false,
    }
}

impl Filter {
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
            if class == BPF_JMP {
                let (t, f) = if i.code & 0xf0 == BPF_JA {
                    (i.k as usize, i.k as usize)
                } else {
                    (usize::from(i.jt), usize::from(i.jf))
                };
                if pc + 1 + t.max(f) >= len {
                    return Err(EINVAL);
                }
            }
        }
        if insns[len - 1].code & 0x07 != BPF_RET {
            return Err(EINVAL);
        }
        check_mem(&insns)?;
        Ok(Filter { insns })
    }

    /// Linux bpf_prog_run() on a classic program: the bytes kept.
    pub fn run(&self, p: &Packet<'_>) -> u32 {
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
                        BPF_LEN => p.data.len() as u32,
                        mode => {
                            let off = if mode == BPF_IND { x.wrapping_add(k) } else { k };
                            match load(p, off as i32, i.code & 0x18) {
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
                        BPF_LEN => p.data.len() as u32,
                        _ => match load(p, k as i32, BPF_B) {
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
                        BPF_LSH => a.checked_shl(src).unwrap_or(0),
                        BPF_RSH => a.checked_shr(src).unwrap_or(0),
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
                    return match i.code & 0x18 {
                        BPF_X => x,
                        BPF_A => a,
                        _ => k,
                    };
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
            BPF_RET => {}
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

/// A big-endian load of `size` (BPF_W, BPF_H, BPF_B) at `off`, or an
/// ancillary value; None past the packet (the filter then returns 0).
fn load(p: &Packet<'_>, off: i32, size: u16) -> Option<u32> {
    let base = if off >= 0 {
        off as usize
    } else if off >= SKF_AD_OFF {
        return match off - SKF_AD_OFF {
            SKF_AD_PROTOCOL => Some(u32::from(p.protocol)),
            SKF_AD_PKTTYPE => Some(u32::from(p.pkttype)),
            SKF_AD_IFINDEX => Some(p.ifindex as u32),
            SKF_AD_HATYPE => Some(u32::from(p.hatype)),
            _ => None,
        };
    } else if off >= SKF_NET_OFF {
        p.net_off.checked_add((off - SKF_NET_OFF) as usize)?
    } else if off >= SKF_LL_OFF {
        (off - SKF_LL_OFF) as usize
    } else {
        return None;
    };
    let n = match size {
        BPF_W => 4,
        BPF_H => 2,
        _ => 1,
    };
    let b = p.data.get(base..base.checked_add(n)?)?;
    Some(b.iter().fold(0u32, |v, &c| v << 8 | u32::from(c)))
}
