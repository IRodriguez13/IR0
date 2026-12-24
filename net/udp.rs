// SPDX-License-Identifier: GPL-3.0-only
//! UDP (Linux net/ipv4/udp.c): datagrams in and out. The sockets are still
//! net/sock_udp.c; a datagram no socket takes goes to a kernel port
//! handler (DHCP), or is answered with port unreachable.

use crate::errno::{Result, EMSGSIZE, ENOMEM};
use crate::icmp;
use crate::net::{sock_udp_deliver, NetDev, PacketBuf, UdpHandler};
use crate::sync::SpinLock;

pub const IPPROTO_UDP: u8 = 17;
const HDR_LEN: usize = 8;
const MAX_PAYLOAD: usize = 65535 - 20 - HDR_LEN;
const NHANDLERS: usize = 8;
const CODE_PORT_UNREACH: u8 = 3;

static HANDLERS: SpinLock<[Option<(u16, UdpHandler)>; NHANDLERS]> =
    SpinLock::new_inner([None; NHANDLERS]);

/// RFC 768: the checksum over the pseudo-header and the datagram, in
/// network order; `src`/`dst` are in network order too.
pub fn checksum(dgram: &[u8], src: u32, dst: u32) -> u16 {
    let mut pseudo = [0u8; 12];
    pseudo[..4].copy_from_slice(&src.to_ne_bytes());
    pseudo[4..8].copy_from_slice(&dst.to_ne_bytes());
    pseudo[9] = IPPROTO_UDP;
    pseudo[10..].copy_from_slice(&(dgram.len() as u16).to_be_bytes());
    let sum = fold(sum_words(&pseudo) + sum_words(dgram));
    !sum
}

fn sum_words(data: &[u8]) -> u32 {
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

fn fold(mut sum: u32) -> u16 {
    while sum >> 16 != 0 {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    sum as u16
}

/// One kernel handler per port; a second registration replaces it.
pub fn register(port: u16, h: UdpHandler) -> Result {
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
pub fn rcv(dev: NetDev, pkt: &[u8], hdr_len: usize, src: u32, dst: u32) {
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
    if sock_udp_deliver(src, sport, dport, data) {
        return;
    }
    let h = HANDLERS.lock().iter().flatten().find(|(p, _)| *p == dport).map(|e| e.1);
    match h {
        Some(h) => h.call(dev, src, sport, data),
        None if !crate::ipv4::is_broadcast(dst) => {
            icmp::send_unreachable(dev, &pkt[..hdr_len + len], CODE_PORT_UNREACH)
        }
        None => {}
    }
}

/// Linux udp_sendmsg() for a connected flow: header, checksum and IPv4.
pub fn send(dev: NetDev, dst: u32, sport: u16, dport: u16, data: &[u8]) -> Result {
    if data.len() > MAX_PAYLOAD {
        return Err(EMSGSIZE);
    }
    let len = HDR_LEN + data.len();
    let mut buf = PacketBuf::zeroed(len)?;
    let b = buf.as_mut_slice();
    b[0..2].copy_from_slice(&sport.to_be_bytes());
    b[2..4].copy_from_slice(&dport.to_be_bytes());
    b[4..6].copy_from_slice(&(len as u16).to_be_bytes());
    b[HDR_LEN..].copy_from_slice(data);
    let mut sum = checksum(b, crate::ipv4::local_addr(dev), dst);
    // RFC 768: a computed zero is sent as all ones.
    if sum == 0 {
        sum = 0xffff;
    }
    b[6..8].copy_from_slice(&sum.to_be_bytes());
    crate::ipv4::send(dev, dst, IPPROTO_UDP, buf.as_slice(), 0)
}
