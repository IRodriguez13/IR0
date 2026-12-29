// SPDX-License-Identifier: GPL-3.0-only
//! Classic BPF socket filters (Linux net/core/filter.c): the program
//! SO_ATTACH_FILTER gives, checked once as bpf_check_classic() does, then
//! run on every packet a socket would receive. What it returns is how many
//! bytes of the packet the socket keeps; 0 drops it. A family keeps the
//! filter of its sockets itself (packet.rs), or here, by handle (Linux
//! sk->sk_filter), when it is written in C (af_netlink.c).

use crate::errno::{Result, EFAULT, EINVAL};
use crate::heap::KVec;
use crate::inet::slot_insert;
use crate::sync::SpinLock;

/// Linux BPF_MAXINSNS.
const MAX_INSNS: usize = 4096;
/// struct sock_fprog on a 64-bit ABI: the count, padding, the pointer.
const FPROG_LEN: usize = 16;
const INSN_LEN: usize = 8;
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
/// Linux has a word at each 4 bytes up to this one (SKF_AD_VLAN_TPID).
const SKF_AD_LAST: i32 = 60;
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

impl Filter {
    /// Linux sk_attach_filter(): the program the struct sock_fprog in `val`
    /// (an option's kernel copy) points to, copied from the caller and
    /// checked.
    pub fn from_fprog(val: &[u8]) -> Result<Self> {
        if val.len() < FPROG_LEN {
            return Err(EINVAL);
        }
        let len = usize::from(u16::from_ne_bytes([val[0], val[1]]));
        let mut ptr = [0u8; 8];
        ptr.copy_from_slice(&val[8..16]);
        let ptr = u64::from_ne_bytes(ptr);
        if len == 0 || len > MAX_INSNS {
            return Err(EINVAL);
        }
        let mut insns = KVec::new();
        insns.reserve(len)?;
        for i in 0..len {
            let mut b = [0u8; INSN_LEN];
            crate::uaccess::copy_from_user(&mut b, ptr + (i * INSN_LEN) as u64).map_err(|_| EFAULT)?;
            insns.push(Insn::from_bytes(&b))?;
        }
        Filter::new(insns)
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

/// The filters of the sockets of C families: handle n is slot n - 1. A
/// leaf: a family runs them under its own lock.
static ATTACHED: SpinLock<KVec<Option<Filter>>> = SpinLock::new_leaf(KVec::new());

/// SO_ATTACH_FILTER for a family of C: the handle (> 0) of the program
/// `val` gives.
pub fn attach(val: &[u8]) -> Result<usize> {
    let f = Filter::from_fprog(val)?;
    Ok(slot_insert(&mut ATTACHED.lock(), f)? + 1)
}

/// Linux sk_filter_trim_cap(): how many bytes of `data`, a message with no
/// link or network header, the socket of filter `handle` keeps; 0 drops it.
pub fn run_attached(handle: usize, data: &[u8]) -> usize {
    let keep = match ATTACHED.lock().get(handle.wrapping_sub(1)) {
        Some(Some(f)) => f.run(&Packet { data, net_off: 0, protocol: 0, pkttype: 0, ifindex: 0, hatype: 0 }),
        _ => return data.len(),
    };
    data.len().min(keep as usize)
}

/// The socket of filter `handle` detached it or closed.
pub fn release(handle: usize) {
    if let Some(slot) = ATTACHED.lock().get_mut(handle.wrapping_sub(1)) {
        *slot = None;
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
