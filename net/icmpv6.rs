// SPDX-License-Identifier: GPL-3.0-only
//! ICMPv6 (Linux net/ipv6/icmp.c, RFC 4443): echo replies, the errors this
//! host sends about a packet it cannot take, and the Neighbor Discovery
//! messages, which net/ndisc.rs handles.

use crate::inet::Ip;
use crate::ipv6;
use crate::net::NetDev;

pub const NEXTHDR_ICMP: u8 = 58;
const DEST_UNREACH: u8 = 1;
pub const CODE_PORT_UNREACH: u8 = 4;
const ECHO_REQUEST: u8 = 128;
const ECHO_REPLY: u8 = 129;
const HDR_LEN: usize = 8;
/// RFC 4443 2.4 (c): an error fits the IPv6 minimum MTU.
const ERROR_MAX: usize = 1280 - ipv6::HDR_LEN;

/// Fill in the checksum of `msg` and send it from `src` to `dst`; `hops`
/// 0 is the default hop limit.
pub fn send(dev: NetDev, src: Ip, dst: Ip, msg: &mut [u8], hops: u8) {
    msg[2..4].fill(0);
    let sum = ipv6::l4_checksum(NEXTHDR_ICMP, msg, &src, &dst);
    msg[2..4].copy_from_slice(&sum.to_be_bytes());
    let _ = ipv6::send(dev, src, dst, NEXTHDR_ICMP, msg, hops);
}

/// A message for us from `src` to `dst` that came with hop limit `hops`.
pub fn rcv(dev: NetDev, src: Ip, dst: Ip, hops: u8, msg: &[u8]) {
    if msg.len() < 4 || ipv6::l4_checksum(NEXTHDR_ICMP, msg, &src, &dst) != 0 {
        dev.count_rx_dropped();
        return;
    }
    match msg[0] {
        ECHO_REQUEST if msg.len() >= HDR_LEN && msg[1] == 0 => echo_reply(dev, src, dst, msg),
        _ => crate::ndisc::rcv(dev, src, dst, hops, msg),
    }
}

/// Linux icmpv6_echo_reply(): the request's identifier, sequence and data
/// back to its source; to a multicast request, from our address towards it.
fn echo_reply(dev: NetDev, to: Ip, dst: Ip, request: &[u8]) {
    if to.is_multicast() || to == Ip::ANY {
        return;
    }
    let Ok(mut reply) = crate::net::PacketBuf::copy_from(request) else {
        return;
    };
    let src = if dst.is_multicast() { ipv6::source(dev, to) } else { dst };
    let Some(out) = ipv6::route(to) else {
        return;
    };
    let b = reply.as_mut_slice();
    b[0] = ECHO_REPLY;
    send(out, src, to, b, 0);
}

/// Linux icmp6_send(ICMPV6_DEST_UNREACH): tell the source of `pkt` (a
/// whole IPv6 packet that was for us) that it could not be delivered.
/// Never about a packet to a multicast address or from an unspecified or
/// multicast source (RFC 4443 2.4 (e)).
pub fn send_unreachable(pkt: &[u8], code: u8) {
    let mut src = Ip::ANY;
    let mut dst = Ip::ANY;
    src.0.copy_from_slice(&pkt[8..24]);
    dst.0.copy_from_slice(&pkt[24..40]);
    if dst.is_multicast() || src.is_multicast() || src == Ip::ANY {
        return;
    }
    let Some(out) = ipv6::route(src) else {
        return;
    };
    let quote = &pkt[..pkt.len().min(ERROR_MAX - HDR_LEN)];
    let Ok(mut msg) = crate::net::PacketBuf::zeroed(HDR_LEN + quote.len()) else {
        return;
    };
    let b = msg.as_mut_slice();
    b[0] = DEST_UNREACH;
    b[1] = code;
    b[HDR_LEN..].copy_from_slice(quote);
    send(out, dst, src, b, 0);
}
