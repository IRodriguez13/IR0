// SPDX-License-Identifier: GPL-3.0-only
//! UDP (Linux net/ipv4/udp.c, net/ipv6/udp.c): datagrams in and out of
//! both families, for the sockets of net/udp_sock.rs; an IPv4 datagram no
//! socket takes goes to a kernel port handler (DHCP), or is answered with
//! port unreachable.

use crate::errno::{Result, EMSGSIZE, ENOMEM};
use crate::icmp;
use crate::inet::{self, Endpoint, Ip, RxInfo};
use crate::ipv4::TxOpt;
use crate::net::{Dev, PacketBuf};
use crate::sync::SpinLock;

pub const IPPROTO_UDP: u8 = 17;
const HDR_LEN: usize = 8;
/// What fits the length field of IPv4 and of IPv6.
const MAX_PAYLOAD: usize = 65535 - 20 - HDR_LEN;
const MAX_PAYLOAD6: usize = crate::ipv6::MAX_PAYLOAD - HDR_LEN;
const NHANDLERS: usize = 8;
const CODE_PORT_UNREACH: u8 = 3;

/// A kernel port handler (DHCP): the device, the source address and
/// port, the payload.
pub type Handler = fn(Dev<'_>, u32, u16, &[u8]);

static HANDLERS: SpinLock<[Option<(u16, Handler)>; NHANDLERS]> =
    SpinLock::new_inner([None; NHANDLERS]);

/// RFC 768: the checksum over the pseudo-header and the datagram;
/// `src`/`dst` in network order.
pub fn checksum(dgram: &[u8], src: u32, dst: u32) -> u16 {
    crate::ipv4::l4_checksum(IPPROTO_UDP, dgram, src, dst)
}

/// One kernel handler per port; a second registration replaces it.
pub fn register(port: u16, h: Handler) -> Result {
    let mut t = HANDLERS.lock();
    if let Some(e) = t.iter_mut().flatten().find(|(p, _)| *p == port) {
        e.1 = h;
        return Ok(());
    }
    let slot = t.iter_mut().find(|e| e.is_none()).ok_or(ENOMEM)?;
    *slot = Some((port, h));
    Ok(())
}

/// Linux udp_rcv(): `pkt` is the whole IPv4 packet, `hdr_len` its header.
pub fn rcv(dev: Dev<'_>, pkt: &[u8], hdr_len: usize, src: u32, dst: u32) {
    let dgram = &pkt[hdr_len..];
    if dgram.len() < HDR_LEN {
        return;
    }
    let len = usize::from(u16::from_be_bytes([dgram[4], dgram[5]]));
    if len < HDR_LEN || len > dgram.len() {
        return;
    }
    let dgram = &dgram[..len];
    // A zero checksum means the sender did not compute one.
    if dgram[6..8] != [0, 0] && checksum(dgram, src, dst) != 0 {
        dev.count_rx_dropped();
        return;
    }
    let sport = u16::from_be_bytes([dgram[0], dgram[1]]);
    let dport = u16::from_be_bytes([dgram[2], dgram[3]]);
    let data = &dgram[HDR_LEN..];
    let from = Endpoint { ip: Ip::v4(src), port: sport };
    if crate::udp_sock::deliver(dev.net(), from, Ip::v4(dst), RxInfo::new(dev, src, dst, pkt[1], pkt[8]), dport, data) {
        return;
    }
    // The kernel's ports are of the initial namespace.
    let h = HANDLERS.lock().iter().flatten().find(|(p, _)| *p == dport && dev.net().is_init()).map(|e| e.1);
    match h {
        Some(h) => h(dev, src, sport, data),
        None if !crate::ipv4::is_broadcast(dev.net(), dst) => {
            icmp::send_unreachable(dev, &pkt[..hdr_len + len], CODE_PORT_UNREACH)
        }
        None => {}
    }
}

/// Linux __udp6_lib_rcv(): `dgram` is what follows the IPv6 headers,
/// which had traffic class `tclass` and hop limit `hops`. RFC 8200 8.1: a
/// zero checksum is not allowed. False when no socket has the port (the
/// caller answers port unreachable).
pub fn rcv6(dev: Dev<'_>, dgram: &[u8], src: Ip, dst: Ip, tclass: u8, hops: u8) -> bool {
    if dgram.len() < HDR_LEN {
        return true;
    }
    let len = usize::from(u16::from_be_bytes([dgram[4], dgram[5]]));
    if len < HDR_LEN || len > dgram.len() {
        return true;
    }
    let dgram = &dgram[..len];
    if dgram[6..8] == [0, 0] || inet::l4_checksum(IPPROTO_UDP, dgram, src, dst) != 0 {
        dev.count_rx_dropped();
        return true;
    }
    let from = Endpoint { ip: src, port: u16::from_be_bytes([dgram[0], dgram[1]]) };
    let dport = u16::from_be_bytes([dgram[2], dgram[3]]);
    let info = RxInfo::new6(dev, dst, tclass, hops);
    crate::udp_sock::deliver(dev.net(), from, dst, info, dport, &dgram[HDR_LEN..])
}

/// What a socket sent to a group that `dev` is in, for the sockets of this
/// host (Linux ip_mc_output()): the frame itself does not come back.
pub fn loop_back(dev: Dev<'_>, src: Ip, dst: Ip, sport: u16, dport: u16, data: &[u8], opt: TxOpt) {
    let info = if dst.is_v4mapped() {
        RxInfo::new(dev, src.v4_addr(), dst.v4_addr(), opt.tos, opt.ttl)
    } else {
        RxInfo::new6(dev, dst, opt.tos, opt.ttl)
    };
    crate::udp_sock::deliver(dev.net(), Endpoint { ip: src, port: sport }, dst, info, dport, data);
}

/// Linux udp_sendmsg(), udpv6_sendmsg() for a flow: header, checksum and
/// the IP of `dst`'s family, from `src`.
pub fn send(dev: Dev<'_>, src: Ip, dst: Ip, sport: u16, dport: u16, data: &[u8], opt: TxOpt) -> Result {
    if data.len() > if dst.is_v4mapped() { MAX_PAYLOAD } else { MAX_PAYLOAD6 } {
        return Err(EMSGSIZE);
    }
    let len = HDR_LEN + data.len();
    let mut buf = PacketBuf::zeroed(len)?;
    let b = buf.as_mut_slice();
    b[0..2].copy_from_slice(&sport.to_be_bytes());
    b[2..4].copy_from_slice(&dport.to_be_bytes());
    b[4..6].copy_from_slice(&(len as u16).to_be_bytes());
    b[HDR_LEN..].copy_from_slice(data);
    let mut sum = inet::l4_checksum(IPPROTO_UDP, b, src, dst);
    // RFC 768: a computed zero is sent as all ones.
    if sum == 0 {
        sum = 0xffff;
    }
    b[6..8].copy_from_slice(&sum.to_be_bytes());
    inet::send(dev, src, dst, IPPROTO_UDP, buf.as_slice(), opt)
}
