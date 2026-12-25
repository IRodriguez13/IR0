// SPDX-License-Identifier: GPL-3.0-only
//! Packet sockets (Linux net/packet/af_packet.c): AF_PACKET SOCK_RAW gets
//! and sends whole link-layer frames, SOCK_DGRAM what follows the link
//! header. A socket hears one EtherType, or every one (ETH_P_ALL), on one
//! interface or all of them, through its classic BPF filter; ETH_P_ALL
//! sockets also hear what the host sends. Opening one needs CAP_NET_RAW.

use crate::errno::{
    Result, EAGAIN, EFAULT, EINVAL, EMSGSIZE, ENETDOWN, ENODEV, ENOENT, ENOPROTOOPT, ENXIO,
    EOPNOTSUPP, EPERM, ESOCKTNOSUPPORT,
};
use crate::filter::{self, Filter, Insn};
use crate::heap::KVec;
use crate::inet::{opt_int, slot_insert};
use crate::net::{self, NetDev, PacketBuf, ETH_ALEN};
use crate::socket::{
    capable_net_raw, Addr, Msg, Proto, SockName, Socket, POLL_READABLE, POLL_WRITABLE, SOCK_DGRAM,
    SOCK_RAW, SOL_SOCKET,
};
use crate::sync::SpinLock;

pub const AF_PACKET: u16 = 17;
const ETH_P_ALL: u16 = 0x0003;
const ETH_HLEN: usize = 14;
const ARPHRD_ETHER: u16 = 1;
const ARPHRD_LOOPBACK: u16 = 772;
/// sll_pkttype.
const PACKET_HOST: u8 = 0;
const PACKET_BROADCAST: u8 = 1;
const PACKET_MULTICAST: u8 = 2;
const PACKET_OTHERHOST: u8 = 3;
const PACKET_OUTGOING: u8 = 4;
/// struct sockaddr_ll: the fields before sll_addr, and all of it.
const SLL_ADDR_OFF: usize = 12;
const SLL_LEN: usize = 20;
/// asm-generic/socket.h, the same on every ISA IR0 has.
const SO_ATTACH_FILTER: i32 = 26;
const SO_DETACH_FILTER: i32 = 27;
const SO_LOCK_FILTER: i32 = 44;
/// struct sock_fprog on a 64-bit ABI: the count, padding, the pointer.
const FPROG_LEN: usize = 16;
const INSN_LEN: usize = 8;
/// Frames a socket keeps before it drops new ones.
const RX_MAX: usize = 64;

/// struct sockaddr_ll. `protocol` is in network order, as the caller
/// writes it.
#[derive(Clone, Copy, Default)]
pub struct PacketAddr {
    pub protocol: u16,
    pub ifindex: i32,
    pub hatype: u16,
    pub pkttype: u8,
    pub halen: u8,
    pub addr: [u8; 8],
}

impl SockName for PacketAddr {
    const FAMILY: u16 = AF_PACKET;

    /// Linux packet_sendmsg(): at least up to sll_addr, of AF_PACKET.
    fn parse(a: &Addr<'_>) -> Result<Self> {
        let b = a.bytes();
        if b.len() < SLL_ADDR_OFF || u16::from_ne_bytes([b[0], b[1]]) != AF_PACKET {
            return Err(EINVAL);
        }
        let mut addr = [0u8; 8];
        let n = b.len().min(SLL_LEN) - SLL_ADDR_OFF;
        addr[..n].copy_from_slice(&b[SLL_ADDR_OFF..SLL_ADDR_OFF + n]);
        Ok(PacketAddr {
            protocol: u16::from_ne_bytes([b[2], b[3]]),
            ifindex: i32::from_ne_bytes([b[4], b[5], b[6], b[7]]),
            hatype: u16::from_ne_bytes([b[8], b[9]]),
            pkttype: b[10],
            halen: b[11],
            addr,
        })
    }

    /// As Linux reports it: up to the link address it has.
    fn fill(&self, out: &mut [u8]) -> usize {
        out[..SLL_LEN].fill(0);
        out[0..2].copy_from_slice(&AF_PACKET.to_ne_bytes());
        out[2..4].copy_from_slice(&self.protocol.to_ne_bytes());
        out[4..8].copy_from_slice(&self.ifindex.to_ne_bytes());
        out[8..10].copy_from_slice(&self.hatype.to_ne_bytes());
        out[10] = self.pkttype;
        out[11] = self.halen;
        out[SLL_ADDR_OFF..SLL_LEN].copy_from_slice(&self.addr);
        SLL_ADDR_OFF + usize::from(self.halen).min(8)
    }
}

/// One frame a socket received.
struct Frame {
    from: PacketAddr,
    data: PacketBuf,
}

struct Pkt {
    kind: i32,
    /// The EtherType it hears, network order; 0: none yet.
    protocol: u16,
    /// 0: every interface.
    ifindex: i32,
    rx: KVec<Frame>,
    filter: Option<Filter>,
    /// SO_LOCK_FILTER: the filter can no longer change.
    locked: bool,
}

/// A leaf: frames are tapped from the transmit path, under any protocol's
/// lock.
static SOCKS: SpinLock<KVec<Option<Pkt>>> = SpinLock::new_leaf(KVec::new());

/// A packet socket: its slot in SOCKS.
pub struct PacketSock {
    slot: usize,
}

/// Linux packet_create(): SOCK_RAW or SOCK_DGRAM, CAP_NET_RAW, the
/// EtherType it hears from the start.
pub fn create(kind: i32, protocol: i32) -> Result<PacketSock> {
    if kind != SOCK_RAW && kind != SOCK_DGRAM {
        return Err(ESOCKTNOSUPPORT);
    }
    if !capable_net_raw() {
        return Err(EPERM);
    }
    let pkt = Pkt {
        kind,
        protocol: protocol as u16,
        ifindex: 0,
        rx: KVec::new(),
        filter: None,
        locked: false,
    };
    let slot = slot_insert(&mut SOCKS.lock(), pkt)?;
    Ok(PacketSock { slot })
}

fn hatype(dev: NetDev) -> u16 {
    if dev.is_loopback() { ARPHRD_LOOPBACK } else { ARPHRD_ETHER }
}

/// Linux eth_type_trans(): who a received frame was for.
fn pkttype(dev: NetDev, frame: &[u8]) -> u8 {
    let dest = &frame[..ETH_ALEN];
    if dest == dev.mac() {
        PACKET_HOST
    } else if dest.iter().all(|&b| b == 0xff) {
        PACKET_BROADCAST
    } else if dest[0] & 1 != 0 {
        PACKET_MULTICAST
    } else {
        PACKET_OTHERHOST
    }
}

/// A frame `dev` received (`outgoing`: one it sends, sent by socket
/// `sender` when that is a packet socket): a copy to every packet socket
/// that hears it (Linux packet_rcv(), dev_queue_xmit_nit()).
fn tap(dev: NetDev, frame: &[u8], outgoing: bool, sender: Option<usize>) {
    if frame.len() < ETH_HLEN {
        return;
    }
    let ethertype = u16::from_be_bytes([frame[12], frame[13]]);
    let pkttype = if outgoing { PACKET_OUTGOING } else { pkttype(dev, frame) };
    let mut from = PacketAddr {
        protocol: ethertype.to_be(),
        ifindex: dev.ifindex(),
        hatype: hatype(dev),
        pkttype,
        halen: ETH_ALEN as u8,
        addr: [0; 8],
    };
    from.addr[..ETH_ALEN].copy_from_slice(&frame[ETH_ALEN..2 * ETH_ALEN]);
    let mut woke = false;
    for (slot, s) in SOCKS.lock().iter_mut().enumerate() {
        let Some(p) = s.as_mut() else { continue };
        let hears = u16::from_be(p.protocol);
        if Some(slot) == sender
            || hears == 0
            || (outgoing && hears != ETH_P_ALL)
            || (hears != ETH_P_ALL && hears != ethertype)
            || (p.ifindex != 0 && p.ifindex != dev.ifindex())
            || p.rx.len() >= RX_MAX
        {
            continue;
        }
        let (data, net_off) = if p.kind == SOCK_RAW { (frame, ETH_HLEN) } else { (&frame[ETH_HLEN..], 0) };
        let keep = match &p.filter {
            Some(f) => f.run(&filter::Packet {
                data,
                net_off,
                protocol: ethertype,
                pkttype,
                ifindex: dev.ifindex(),
                hatype: hatype(dev),
            }) as usize,
            None => data.len(),
        };
        if keep == 0 {
            continue;
        }
        if let Ok(buf) = PacketBuf::copy_from(&data[..keep.min(data.len())]) {
            woke |= p.rx.push(Frame { from, data: buf }).is_ok();
        }
    }
    if woke {
        crate::poll::wake();
    }
}

/// A frame `dev` received.
pub fn rcv(dev: NetDev, frame: &[u8]) {
    tap(dev, frame, false, None);
}

/// A frame to `dev` from the stack or a packet socket (`sender`): the
/// ETH_P_ALL sockets hear it, then the driver sends it.
pub fn xmit(dev: NetDev, frame: &[u8], sender: Option<usize>) -> Result {
    tap(dev, frame, true, sender);
    dev.xmit(frame)
}

impl PacketSock {
    fn with<R>(&self, f: impl FnOnce(&mut Pkt) -> R) -> R {
        let mut t = SOCKS.lock();
        f(t[self.slot].as_mut().expect("a live packet socket has its slot"))
    }

    /// SO_ATTACH_FILTER: the program the struct sock_fprog in `val` points
    /// to, copied from the caller and checked (Linux sk_attach_filter()).
    fn attach_filter(&self, val: &[u8]) -> Result {
        if val.len() < FPROG_LEN {
            return Err(EINVAL);
        }
        let len = usize::from(u16::from_ne_bytes([val[0], val[1]]));
        let mut ptr = [0u8; 8];
        ptr.copy_from_slice(&val[8..16]);
        let ptr = u64::from_ne_bytes(ptr);
        if len == 0 || len > filter::MAX_INSNS {
            return Err(EINVAL);
        }
        let mut insns = KVec::new();
        insns.reserve(len)?;
        for i in 0..len {
            let mut b = [0u8; INSN_LEN];
            crate::uaccess::copy_from_user(&mut b, ptr + (i * INSN_LEN) as u64).map_err(|_| EFAULT)?;
            insns.push(Insn::from_bytes(&b))?;
        }
        let f = Filter::new(insns)?;
        self.with(|p| {
            if p.locked {
                return Err(EPERM);
            }
            p.filter = Some(f);
            Ok(())
        })
    }
}

impl Proto for PacketSock {
    type Name = PacketAddr;

    fn release(self) {
        SOCKS.lock()[self.slot] = None;
    }

    /// Linux packet_bind(): a whole sockaddr_ll; the interface (0: all) and,
    /// when given, the EtherType.
    fn bind(&self, _sock: &Socket, addr: &Addr<'_>) -> Result {
        if addr.bytes().len() < SLL_LEN {
            return Err(EINVAL);
        }
        let a = PacketAddr::parse(addr)?;
        if a.ifindex != 0 && net::dev_by_index(a.ifindex).is_none() {
            return Err(ENODEV);
        }
        self.with(|p| {
            p.ifindex = a.ifindex;
            if a.protocol != 0 {
                p.protocol = a.protocol;
            }
        });
        Ok(())
    }

    fn getname(&self, _sock: &Socket, peer: bool) -> Result<PacketAddr> {
        if peer {
            return Err(EOPNOTSUPP);
        }
        let (protocol, ifindex) = self.with(|p| (p.protocol, p.ifindex));
        let mut a = PacketAddr { protocol, ifindex, ..Default::default() };
        if let Some(dev) = net::dev_by_index(ifindex) {
            a.hatype = hatype(dev);
            a.halen = ETH_ALEN as u8;
            a.addr[..ETH_ALEN].copy_from_slice(&dev.mac());
        }
        Ok(a)
    }

    /// Linux packet_snd(): to the named interface, else the bound one; a
    /// raw socket gives the whole frame, a datagram one the payload and the
    /// link address to send it to.
    fn sendmsg(&self, _sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        let dest = msg.dest::<PacketAddr>()?;
        let (kind, bound_proto, bound_if) = self.with(|p| (p.kind, p.protocol, p.ifindex));
        let (ifindex, protocol) = match dest {
            Some(d) => (d.ifindex, d.protocol),
            None => (bound_if, bound_proto),
        };
        let dev = net::dev_by_index(ifindex).ok_or(ENXIO)?;
        if !dev.is_up() {
            return Err(ENETDOWN);
        }
        let len = msg.len();
        let frame = if kind == SOCK_RAW {
            if len < ETH_HLEN {
                return Err(EINVAL);
            }
            if len > dev.mtu() + ETH_HLEN {
                return Err(EMSGSIZE);
            }
            let mut buf = PacketBuf::zeroed(len)?;
            msg.read(buf.as_mut_slice())?;
            buf
        } else {
            let d = dest.ok_or(ENXIO)?;
            if usize::from(d.halen) < ETH_ALEN {
                return Err(EINVAL);
            }
            if len > dev.mtu() {
                return Err(EMSGSIZE);
            }
            let mut buf = PacketBuf::zeroed(ETH_HLEN + len)?;
            let b = buf.as_mut_slice();
            b[..ETH_ALEN].copy_from_slice(&d.addr[..ETH_ALEN]);
            b[ETH_ALEN..2 * ETH_ALEN].copy_from_slice(&dev.mac());
            b[12..ETH_HLEN].copy_from_slice(&protocol.to_ne_bytes());
            msg.read(&mut b[ETH_HLEN..])?;
            buf
        };
        xmit(dev, frame.as_slice(), Some(self.slot))?;
        Ok(len)
    }

    fn recvmsg(&self, _sock: &Socket, msg: &mut Msg<'_>) -> Result<usize> {
        let peek = msg.peek();
        let frame = self.with(|p| {
            if peek {
                p.rx.first().map(|f| PacketBuf::copy_from(f.data.as_slice()).map(|d| Frame { from: f.from, data: d }))
            } else {
                p.rx.remove(0).map(Ok)
            }
        });
        let frame = frame.ok_or(EAGAIN)??;
        let data = frame.data.as_slice();
        let take = data.len().min(msg.len());
        if take < data.len() {
            msg.set_truncated();
        }
        msg.set_source(&frame.from);
        msg.write(&data[..take])?;
        Ok(if msg.want_full_len() { data.len() } else { take })
    }

    fn poll(&self, _sock: &Socket) -> u32 {
        let readable = self.with(|p| !p.rx.is_empty());
        POLL_WRITABLE | if readable { POLL_READABLE } else { 0 }
    }

    fn readable(&self, _sock: &Socket) -> usize {
        self.with(|p| p.rx.first().map_or(0, |f| f.data.as_slice().len()))
    }

    fn setsockopt(&self, _sock: &Socket, level: i32, name: i32, val: &[u8]) -> Result {
        if level != SOL_SOCKET {
            return Err(ENOPROTOOPT);
        }
        match name {
            SO_ATTACH_FILTER => self.attach_filter(val),
            SO_DETACH_FILTER => self.with(|p| {
                if p.locked {
                    Err(EPERM)
                } else {
                    p.filter.take().map(|_| ()).ok_or(ENOENT)
                }
            }),
            SO_LOCK_FILTER => {
                let on = opt_int(val)? != 0;
                self.with(|p| {
                    if p.locked && !on {
                        return Err(EPERM);
                    }
                    p.locked = on;
                    Ok(())
                })
            }
            _ => Err(ENOPROTOOPT),
        }
    }
}
