// SPDX-License-Identifier: GPL-3.0-only
//! IPv4: the packets in and out (Linux ip_input.c, ip_output.c).
//!
//! Addresses are `u32` as C keeps ip4_addr_t: network byte order in
//! memory, so masks and comparisons work on them as they are. The
//! addresses of the interfaces are net/devinet.rs, the routes
//! net/fib.rs. ICMP, UDP and TCP are net/icmp.rs, net/udp.rs and
//! net/tcp.rs; another protocol goes to C through crate::net::deliver_ip().

use crate::devinet;
use crate::errno::{Result, EINVAL, EMSGSIZE};
use crate::fib;
use crate::icmp;
use crate::inet::Ip;
use crate::net::{deliver_ip, Dev, DevRef, Net, PacketBuf, HEADROOM};
use crate::socket::{IP_PMTUDISC_DO, IP_PMTUDISC_DONT, IP_PMTUDISC_OMIT, IP_PMTUDISC_PROBE, IP_PMTUDISC_WANT};

pub const HDR_LEN: usize = 20;
pub const MAX_LEN: usize = 65535;
/// Linux sysctl_ip_default_ttl.
pub const DEFAULT_TTL: u8 = 64;
/// The Don't Fragment and More Fragments flags, and the offset bits of
/// flags_frag_off.
const IP_DF: u16 = 0x4000;
const IP_MF: u16 = 0x2000;
const IP_OFFSET: u16 = 0x1fff;

/// A host-order address as C stores it.
const fn raw(host: u32) -> u32 {
    host.to_be()
}

const fn host(raw: u32) -> u32 {
    u32::from_be(raw)
}

const LOOPBACK_ADDR: u32 = raw(0x7f00_0001);

/// An address of this host (Linux's local table).
pub fn is_local(net: &Net, addr: u32) -> bool {
    devinet::is_local(net, addr)
}

/// The device traffic to `dst` leaves by: lo for this host, else the
/// route's (None: no route).
pub fn route(net: &Net, dst: u32) -> Option<DevRef<'_>> {
    fib::output(net, dst).ok().map(|o| o.dev)
}

/// The source address of what goes to `dst` by `dev`: over loopback, the
/// address it was sent to when that is this host's one.
pub fn source(dev: Dev<'_>, dst: u32) -> u32 {
    if dev.is_loopback() && dst != 0 && host(dst) >> 24 != 127 {
        dst
    } else if dev.is_loopback() {
        LOOPBACK_ADDR
    } else {
        fib::via(dev, dst).map_or_else(|| devinet::select(dev, dst), |v| v.1)
    }
}

/// Is `dst` an address of this host, a broadcast `dev` hears or a group it
/// is in? Linux takes any local address on any interface (the weak host
/// model).
fn for_us(dev: Dev<'_>, dst: u32) -> bool {
    let to = Ip::v4(dst);
    if to.is_multicast() {
        return crate::mcast::is_member(dev, &to);
    }
    if dev.is_loopback() {
        return is_local(dev.net(), dst) && dst != 0;
    }
    (dst != 0 && host(dst) >> 24 != 127 && is_local(dev.net(), dst)) || devinet::is_broadcast_on(dev, dst)
}

/// RFC 1071: the one's complement of the one's complement sum of the
/// big-endian 16-bit words; 0 over a header with a right checksum.
pub fn checksum(data: &[u8]) -> u16 {
    !fold(sum_words(data))
}

/// RFC 768/9293: the checksum of a UDP or TCP segment over its
/// pseudo-header; `src`/`dst` in network order. 0 over a segment whose
/// checksum is right.
pub fn l4_checksum(proto: u8, seg: &[u8], src: u32, dst: u32) -> u16 {
    !fold(pseudo_sum(proto, seg.len(), src, dst) + sum_words(seg))
}

/// The sum of the pseudo-header of a segment of `len` bytes.
pub fn pseudo_sum(proto: u8, len: usize, src: u32, dst: u32) -> u32 {
    let mut pseudo = [0u8; 12];
    pseudo[..4].copy_from_slice(&src.to_ne_bytes());
    pseudo[4..8].copy_from_slice(&dst.to_ne_bytes());
    pseudo[9] = proto;
    pseudo[10..].copy_from_slice(&(len as u16).to_be_bytes());
    sum_words(&pseudo)
}

/// Linux skb_checksum_help(): the checksum of `seg` into its field, at
/// `at`, which holds the sum of the pseudo-header. Zero goes as all ones,
/// the same number: in UDP it would say that there is none (RFC 768).
pub fn finish_checksum(seg: &mut [u8], at: usize) {
    let sum = match checksum(seg) {
        0 => 0xffff,
        n => n,
    };
    seg[at..at + 2].copy_from_slice(&sum.to_be_bytes());
}

pub(crate) fn sum_words(data: &[u8]) -> u32 {
    let mut sum: u32 = 0;
    let mut words = data.chunks_exact(2);
    for w in &mut words {
        sum += u32::from(u16::from_be_bytes([w[0], w[1]]));
    }
    if let [last] = words.remainder() {
        sum += u32::from(*last) << 8;
    }
    sum
}

pub(crate) fn fold(mut sum: u32) -> u16 {
    while sum >> 16 != 0 {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    sum as u16
}

fn new_id(net: &Net) -> u16 {
    let mut next = net.ip_id.lock();
    let id = *next;
    *next = id.wrapping_add(1);
    id
}

/// Linux ip_rcv() + ip_local_deliver(). Fragments are not reassembled
/// yet: they are dropped, as before. `packet`: what `pkt` is
/// of, whose tail follows it.
pub fn rcv(dev: Dev<'_>, pkt: &[u8], packet: &PacketBuf) {
    if pkt.len() < HDR_LEN || pkt[0] >> 4 != 4 {
        return;
    }
    let hdr_len = usize::from(pkt[0] & 0xf) * 4;
    let total = usize::from(u16::from_be_bytes([pkt[2], pkt[3]]));
    let tail = packet.tail().map_or(0, |t| t.len());
    if hdr_len < HDR_LEN || total < hdr_len + tail || total > pkt.len() + tail {
        return;
    }
    // The part of it that is here.
    let total = total - tail;
    if checksum(&pkt[..hdr_len]) != 0 {
        return;
    }
    let src = u32::from_ne_bytes([pkt[12], pkt[13], pkt[14], pkt[15]]);
    let dst = u32::from_ne_bytes([pkt[16], pkt[17], pkt[18], pkt[19]]);
    if !for_us(dev, dst) {
        return;
    }
    let frag = u16::from_be_bytes([pkt[6], pkt[7]]);
    if frag & (IP_MF | IP_OFFSET) != 0 {
        dev.count_rx_dropped();
        return;
    }
    let payload = &pkt[hdr_len..total];
    let raw = crate::raw_sock::deliver(dev, &pkt[..total], packet, src, dst);
    if pkt[9] == icmp::IPPROTO_ICMP {
        icmp::rcv(dev, src, dst, pkt[1], pkt[8], payload);
    } else if pkt[9] == crate::udp::IPPROTO_UDP {
        crate::udp::rcv(dev, &pkt[..total], hdr_len, src, dst, packet.partial().is_some());
    } else if pkt[9] == crate::tcp::IPPROTO_TCP {
        crate::tcp::rcv(dev, &pkt[hdr_len..total], Ip::v4(src), Ip::v4(dst), packet);
    } else if pkt[9] == crate::mcast::IPPROTO_IGMP {
        crate::mcast::igmp_rcv(dev, payload);
    } else if deliver_ip(dev, pkt[9], payload, src, dst, pkt[8]).is_err() && !raw {
        dev.count_rx_dropped();
        if !is_broadcast(dev.net(), dst) {
            icmp::send_unreachable(dev, &pkt[..total], icmp::CODE_PROTO_UNREACH);
        }
    }
}

/// What a socket puts in the headers it sends (Linux inet_sock,
/// ipv6_pinfo): its TTL or hop limit (0: the default), TOS or traffic
/// class, IP_MTU_DISCOVER or IPV6_MTU_DISCOVER mode, and for IPv6
/// IPV6_DONTFRAG and the IPV6_MTU that caps the path's (0: none).
#[derive(Clone, Copy)]
pub struct TxOpt {
    pub ttl: u8,
    pub tos: u8,
    pub pmtudisc: u8,
    pub dontfrag: bool,
    pub frag_size: usize,
}

impl TxOpt {
    /// What the kernel's own packets carry: fragments, never DF.
    pub const KERNEL: Self = Self { ttl: 0, tos: 0, pmtudisc: IP_PMTUDISC_DONT, dontfrag: false, frag_size: 0 };

    /// Linux ip_sk_ignore_df(), ip6_sk_ignore_df(): whether a packet
    /// larger than the MTU is fragmented here rather than refused.
    pub fn may_fragment(&self) -> bool {
        self.pmtudisc < IP_PMTUDISC_DO || self.pmtudisc == IP_PMTUDISC_OMIT
    }

    /// Linux __ip_make_skb(): DF on a packet of `len` bytes that fits.
    fn df(&self, len: usize, mtu: usize) -> bool {
        match self.pmtudisc {
            IP_PMTUDISC_DO | IP_PMTUDISC_PROBE => true,
            IP_PMTUDISC_WANT => len <= mtu,
            _ => false,
        }
    }
}

/// What a packet of `len` bytes after the header needs to go to `dst` by
/// `dev`: its source (`src`, or ours when 0), and whether it fits whole.
fn check(dev: Dev<'_>, src: u32, dst: u32, len: usize, opt: &TxOpt) -> Result<(u32, bool)> {
    let mtu = dev.mtu();
    if HDR_LEN + len > MAX_LEN {
        return Err(EMSGSIZE);
    }
    if mtu <= HDR_LEN + 8 {
        return Err(EINVAL);
    }
    let whole = HDR_LEN + len <= mtu;
    if !whole && !opt.may_fragment() {
        return Err(EMSGSIZE);
    }
    let src = if src == 0 { source(dev, dst) } else { src };
    // Traffic to this host goes by loopback, not by a card.
    if dst == src && !dev.is_loopback() {
        return Err(EINVAL);
    }
    Ok((src, whole))
}

/// The header in front of `pkt`, and the neighbour layer to the next hop.
fn emit(dev: Dev<'_>, (src, dst, proto): (u32, u32, u8), (id, frag): (u16, u16), mut pkt: PacketBuf, opt: &TxOpt) -> Result {
    let total = HDR_LEN + pkt.total();
    let b = pkt.push(HDR_LEN)?;
    b[0] = 0x45;
    b[1] = opt.tos;
    b[2..4].copy_from_slice(&(total as u16).to_be_bytes());
    b[4..6].copy_from_slice(&id.to_be_bytes());
    b[6..8].copy_from_slice(&frag.to_be_bytes());
    b[8] = if opt.ttl == 0 { DEFAULT_TTL } else { opt.ttl };
    b[9] = proto;
    b[10..12].fill(0);
    b[12..16].copy_from_slice(&src.to_ne_bytes());
    b[16..20].copy_from_slice(&dst.to_ne_bytes());
    let sum = checksum(b);
    b[10..12].copy_from_slice(&sum.to_be_bytes());
    let hop = fib::via(dev, dst).map_or(dst, |v| v.0);
    crate::arp::output(dev, hop, dst, pkt)
}

/// Linux ip_queue_xmit() + ip_fragment(): the header, from `src` (0: our
/// address towards `dst`), fragments of the device's MTU, and the
/// neighbour layer to the next hop. EMSGSIZE for what does not fit when
/// `opt` forbids fragments.
pub fn send(dev: Dev<'_>, src: u32, dst: u32, proto: u8, payload: &[u8], opt: TxOpt) -> Result {
    let (src, whole) = check(dev, src, dst, payload.len(), &opt)?;
    let room = if whole { payload.len() } else { (dev.mtu() - HDR_LEN) / 8 * 8 };
    let df = if opt.df(HDR_LEN + payload.len(), dev.mtu()) { IP_DF } else { 0 };
    let id = new_id(dev.net());
    let mut offset = 0;
    loop {
        let chunk = room.min(payload.len() - offset);
        let more = offset + chunk < payload.len();
        let mut pkt = PacketBuf::with_room(HEADROOM, chunk)?;
        pkt.as_mut_slice().copy_from_slice(&payload[offset..offset + chunk]);
        let frag = (offset / 8) as u16 | if more { IP_MF } else { df };
        emit(dev, (src, dst, proto), (id, frag), pkt, &opt)?;
        offset += chunk;
        if !more {
            return Ok(());
        }
    }
}

/// As send(), for a segment that has its buffer and fits in one packet.
pub fn send_whole(dev: Dev<'_>, src: u32, dst: u32, proto: u8, pkt: PacketBuf, opt: TxOpt) -> Result {
    let len = pkt.total();
    let (src, whole) = check(dev, src, dst, len, &opt)?;
    if !whole {
        return Err(EMSGSIZE);
    }
    let df = if opt.df(HDR_LEN + len, dev.mtu()) { IP_DF } else { 0 };
    emit(dev, (src, dst, proto), (new_id(dev.net()), df), pkt, &opt)
}

/// Linux raw_send_hdrinc(): the caller's IP header goes as it is, with its
/// source (when 0: ours for `dst`), total length, id (when 0: a new one)
/// and checksum filled in, to the next hop of `dst`; it is not fragmented.
pub fn send_hdrincl(dev: Dev<'_>, dst: u32, pkt: &mut [u8]) -> Result {
    if pkt.len() < HDR_LEN {
        return Err(EINVAL);
    }
    let ihl = usize::from(pkt[0] & 0xf) * 4;
    if ihl > pkt.len() {
        return Err(EINVAL);
    }
    if pkt.len() > dev.mtu() {
        return Err(EMSGSIZE);
    }
    if ihl >= HDR_LEN {
        if pkt[12..16] == [0; 4] {
            pkt[12..16].copy_from_slice(&source(dev, dst).to_ne_bytes());
        }
        let total = pkt.len() as u16;
        pkt[2..4].copy_from_slice(&total.to_be_bytes());
        if pkt[4..6] == [0; 2] {
            pkt[4..6].copy_from_slice(&new_id(dev.net()).to_be_bytes());
        }
        pkt[10..12].fill(0);
        let sum = checksum(&pkt[..ihl]);
        pkt[10..12].copy_from_slice(&sum.to_be_bytes());
    }
    let to = u32::from_ne_bytes([pkt[16], pkt[17], pkt[18], pkt[19]]);
    let hop = fib::via(dev, dst).map_or(dst, |v| v.0);
    crate::arp::output(dev, hop, to, PacketBuf::copy_from(pkt)?)
}

/// The limited broadcast or the broadcast of an address of this host.
pub fn is_broadcast(net: &Net, addr: u32) -> bool {
    devinet::is_broadcast(net, addr)
}
