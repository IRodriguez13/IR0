// SPDX-License-Identifier: GPL-3.0-only
//! ICMPv6 (Linux net/ipv6/icmp.c, RFC 4443): echo replies, those to ping
//! sockets, the errors this host sends about a packet it cannot take, and
//! the Neighbor Discovery messages, which net/ndisc.rs handles.

use crate::inet::{Ip, RxInfo};
use crate::ipv6;
use crate::net::{Dev, Net};

pub const NEXTHDR_ICMP: u8 = 58;
pub const DEST_UNREACH: u8 = 1;
pub const CODE_PORT_UNREACH: u8 = 4;
pub const TIME_EXCEED: u8 = 3;
/// Time Exceeded: fragment reassembly time exceeded.
pub const CODE_FRAG_REASM: u8 = 1;
pub const PARAM_PROB: u8 = 4;
/// Parameter Problem: erroneous header field, unrecognized next header,
/// unrecognized option.
pub const CODE_HDR_FIELD: u8 = 0;
pub const CODE_UNK_NEXTHDR: u8 = 1;
pub const CODE_UNK_OPTION: u8 = 2;
const ECHO_REQUEST: u8 = crate::ping::ICMPV6_ECHO_REQUEST;
const ECHO_REPLY: u8 = crate::ping::ICMPV6_ECHO_REPLY;
const HDR_LEN: usize = 8;
/// RFC 4443 2.4 (c): an error fits the IPv6 minimum MTU.
const ERROR_MAX: usize = 1280 - ipv6::HDR_LEN;

/// Fill in the checksum of `msg` and send it from `src` to `dst`; `hops`
/// 0 is the default hop limit.
pub fn send(dev: Dev<'_>, src: Ip, dst: Ip, msg: &mut [u8], hops: u8) {
    msg[2..4].fill(0);
    let sum = ipv6::l4_checksum(NEXTHDR_ICMP, msg, &src, &dst);
    msg[2..4].copy_from_slice(&sum.to_be_bytes());
    let _ = ipv6::send(dev, src, dst, NEXTHDR_ICMP, msg, crate::ipv4::TxOpt { ttl: hops, ..crate::ipv4::TxOpt::KERNEL });
}

/// A message for us from `src` to `dst` that came with traffic class
/// `tclass` and hop limit `hops`.
pub fn rcv(dev: Dev<'_>, src: Ip, dst: Ip, tclass: u8, hops: u8, msg: &[u8]) {
    if msg.len() < 4 || ipv6::l4_checksum(NEXTHDR_ICMP, msg, &src, &dst) != 0 {
        dev.count_rx_dropped();
        return;
    }
    match msg[0] {
        ECHO_REQUEST if msg.len() >= HDR_LEN && msg[1] == 0 => echo_reply(dev, src, dst, msg),
        ECHO_REPLY => {
            crate::ping::deliver(dev.net(), src, dst, RxInfo::new6(dev, dst, tclass, hops), msg);
        }
        crate::mcast::MLD_QUERY => crate::mcast::mld_query(dev, src, hops, msg),
        _ => crate::ndisc::rcv(dev, src, dst, hops, msg),
    }
}

/// Linux icmpv6_echo_reply(): the request's identifier, sequence and data
/// back to its source; to a multicast request, from our address towards it.
fn echo_reply(dev: Dev<'_>, to: Ip, dst: Ip, request: &[u8]) {
    if to.is_multicast() || to == Ip::ANY {
        return;
    }
    let Ok(mut reply) = crate::net::PacketBuf::copy_from(request) else {
        return;
    };
    let src = if dst.is_multicast() { ipv6::source(dev, to) } else { dst };
    let Some(out) = ipv6::route(dev.net(), to) else {
        return;
    };
    let b = reply.as_mut_slice();
    b[0] = ECHO_REPLY;
    send(out.get(), src, to, b, 0);
}

/// Linux icmp6_send(): tell the source of `pkt` (a whole IPv6 packet that
/// was for `net`) about it with an error of `kind`, `code` and `info` (the
/// pointer of a Parameter Problem). Never about a packet from an
/// unspecified or multicast source, nor to a multicast destination but
/// for an unrecognized option that asks for it (RFC 4443 2.4 (e)); then
/// the source is ours towards the sender.
pub fn send_error(net: &Net, pkt: &[u8], kind: u8, code: u8, info: u32) {
    let mut src = Ip::ANY;
    let mut dst = Ip::ANY;
    src.0.copy_from_slice(&pkt[8..24]);
    dst.0.copy_from_slice(&pkt[24..40]);
    let to_group = kind == PARAM_PROB && code == CODE_UNK_OPTION;
    if (dst.is_multicast() && !to_group) || src.is_multicast() || src == Ip::ANY {
        return;
    }
    let Some(out) = ipv6::route(net, src) else {
        return;
    };
    let from = if dst.is_multicast() { ipv6::source(out.get(), src) } else { dst };
    let quote = &pkt[..pkt.len().min(ERROR_MAX - HDR_LEN)];
    let Ok(mut msg) = crate::net::PacketBuf::zeroed(HDR_LEN + quote.len()) else {
        return;
    };
    let b = msg.as_mut_slice();
    b[0] = kind;
    b[1] = code;
    b[4..8].copy_from_slice(&info.to_be_bytes());
    b[HDR_LEN..].copy_from_slice(quote);
    send(out.get(), from, src, b, 0);
}
