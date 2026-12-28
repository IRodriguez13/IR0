// SPDX-License-Identifier: GPL-3.0-only
//! ICMP (Linux net/ipv4/icmp.c): echo replies, those to ping sockets, and
//! the errors this host sends about a packet it cannot take. Every message also goes to the
//! raw ICMP sockets, as Linux raw_v4_input() does before icmp_rcv().

use crate::inet::{Ip, RxInfo};
use crate::net::Dev;

pub const IPPROTO_ICMP: u8 = 1;
const ECHO_REPLY: u8 = 0;
const DEST_UNREACH: u8 = 3;
const ECHO_REQUEST: u8 = 8;
const HDR_LEN: usize = 8;
pub const CODE_PROTO_UNREACH: u8 = 2;
/// The quoted part of the offending packet: its header and 8 bytes.
const QUOTE_DATA: usize = 8;
/// Linux icmp_send() keeps an error within 576 bytes of IP (RFC 1812).
const ERROR_MAX: usize = 576 - 20;

/// A message for us from `src` that came with TOS `tos` and TTL `ttl`:
/// an echo request is answered, an echo reply goes to its ping socket.
pub fn rcv(dev: Dev<'_>, src: u32, dst: u32, tos: u8, ttl: u8, msg: &[u8]) {
    if msg.len() < HDR_LEN || crate::ipv4::checksum(msg) != 0 {
        return;
    }
    match msg[0] {
        // Linux icmp_echo_ignore_broadcasts is 1.
        ECHO_REQUEST if msg[1] == 0 && !not_unicast(dev, dst) => echo_reply(dev, src, msg),
        ECHO_REPLY => {
            crate::ping::deliver(dev.net(), Ip::v4(src), Ip::v4_mapped(dst), RxInfo::new(dev, src, dst, tos, ttl), msg);
        }
        _ => {}
    }
}

fn not_unicast(dev: Dev<'_>, dst: u32) -> bool {
    crate::ipv4::is_broadcast(dev.net(), dst) || Ip::v4(dst).is_multicast()
}

fn echo_reply(dev: Dev<'_>, to: u32, request: &[u8]) {
    let Ok(mut reply) = crate::net::PacketBuf::copy_from(request) else {
        return;
    };
    let b = reply.as_mut_slice();
    b[0] = ECHO_REPLY;
    b[2..4].copy_from_slice(&[0, 0]);
    let sum = crate::ipv4::checksum(b);
    b[2..4].copy_from_slice(&sum.to_be_bytes());
    let _ = crate::ipv4::send(dev, 0, to, IPPROTO_ICMP, reply.as_slice(), crate::ipv4::TxOpt::KERNEL);
}

/// Linux icmp_send(ICMP_DEST_UNREACH): tell the source of `pkt` (a whole
/// IPv4 packet that was for us) that it could not be delivered. Never
/// about an ICMP error, a fragment past the first, a broadcast or a group.
pub fn send_unreachable(dev: Dev<'_>, pkt: &[u8], code: u8) {
    let hdr_len = usize::from(pkt[0] & 0xf) * 4;
    let src = u32::from_ne_bytes([pkt[12], pkt[13], pkt[14], pkt[15]]);
    let dst = u32::from_ne_bytes([pkt[16], pkt[17], pkt[18], pkt[19]]);
    let offset = u16::from_be_bytes([pkt[6], pkt[7]]) & 0x1fff;
    if offset != 0 || not_unicast(dev, dst) || src == 0 || src == u32::MAX {
        return;
    }
    if pkt[9] == IPPROTO_ICMP && pkt.len() > hdr_len && is_error(pkt[hdr_len]) {
        return;
    }
    let quote = &pkt[..pkt.len().min(hdr_len + QUOTE_DATA).min(ERROR_MAX - HDR_LEN)];
    let mut msg = [0u8; ERROR_MAX];
    msg[0] = DEST_UNREACH;
    msg[1] = code;
    msg[HDR_LEN..HDR_LEN + quote.len()].copy_from_slice(quote);
    let len = HDR_LEN + quote.len();
    let sum = crate::ipv4::checksum(&msg[..len]);
    msg[2..4].copy_from_slice(&sum.to_be_bytes());
    let _ = crate::ipv4::send(dev, 0, src, IPPROTO_ICMP, &msg[..len], crate::ipv4::TxOpt::KERNEL);
}

/// Error types; Linux never answers one with another (RFC 1122 3.2.2).
fn is_error(kind: u8) -> bool {
    matches!(kind, 3 | 4 | 5 | 11 | 12)
}
