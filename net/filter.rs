// SPDX-License-Identifier: GPL-3.0-only
//! Socket filters: the classic BPF program (lib/cbpf.rs) SO_ATTACH_FILTER
//! gives runs on every packet a socket would receive. What it returns is how
//! many bytes of the packet the socket keeps; 0 drops it. A family keeps the
//! filter of its sockets itself (packet.rs), or here, by handle (Linux
//! sk->sk_filter), when it is written in C (af_netlink.c).

use crate::cbpf::{Data, Program, BPF_H, BPF_W, SKF_AD_OFF};
use crate::errno::{Result, EINVAL};
use crate::heap::KVec;
use crate::inet::slot_insert;
use crate::sync::SpinLock;

/// struct sock_fprog on a 64-bit ABI: the count, padding, the pointer.
const FPROG_LEN: usize = 16;

/// The ancillary values there are, from SKF_AD_OFF.
const SKF_AD_PROTOCOL: i32 = 0;
const SKF_AD_PKTTYPE: i32 = 4;
const SKF_AD_IFINDEX: i32 = 8;
const SKF_AD_HATYPE: i32 = 28;
/// Offsets from the network header and from the link header.
const SKF_NET_OFF: i32 = -0x10_0000;
const SKF_LL_OFF: i32 = -0x20_0000;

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

/// Linux sk_attach_filter(): the program the struct sock_fprog in `val` (an
/// option's kernel copy) points to.
pub fn from_fprog(val: &[u8]) -> Result<Program> {
    if val.len() < FPROG_LEN {
        return Err(EINVAL);
    }
    let len = usize::from(u16::from_ne_bytes([val[0], val[1]]));
    let mut ptr = [0u8; 8];
    ptr.copy_from_slice(&val[8..16]);
    Program::from_user(u64::from_ne_bytes(ptr), len)
}

/// The filters of the sockets of C families: handle n is slot n - 1. A
/// leaf: a family runs them under its own lock.
static ATTACHED: SpinLock<KVec<Option<Program>>> = SpinLock::new_leaf(KVec::new());

/// SO_ATTACH_FILTER for a family of C: the handle (> 0) of the program
/// `val` gives.
pub fn attach(val: &[u8]) -> Result<usize> {
    let f = from_fprog(val)?;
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

impl Data for Packet<'_> {
    fn len(&self) -> u32 {
        self.data.len() as u32
    }

    /// Big-endian, from the start of the packet or of one of its headers, or
    /// an ancillary value.
    fn load(&self, off: i32, size: u16) -> Option<u32> {
        let base = if off >= 0 {
            off as usize
        } else if off >= SKF_AD_OFF {
            return match off - SKF_AD_OFF {
                SKF_AD_PROTOCOL => Some(u32::from(self.protocol)),
                SKF_AD_PKTTYPE => Some(u32::from(self.pkttype)),
                SKF_AD_IFINDEX => Some(self.ifindex as u32),
                SKF_AD_HATYPE => Some(u32::from(self.hatype)),
                _ => None,
            };
        } else if off >= SKF_NET_OFF {
            self.net_off.checked_add((off - SKF_NET_OFF) as usize)?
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
        let b = self.data.get(base..base.checked_add(n)?)?;
        Some(b.iter().fold(0u32, |v, &c| v << 8 | u32::from(c)))
    }
}
