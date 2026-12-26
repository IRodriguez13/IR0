// SPDX-License-Identifier: GPL-3.0-only
//! IPv6 Neighbor Discovery (Linux net/ipv6/ndisc.c, RFC 4861) on Ethernet:
//! Neighbor Solicitations and Advertisements fill the neighbour table of
//! net/arp.rs; Router Solicitations go out when an interface comes up, and
//! Router Advertisements give net/addrconf.rs its routers and prefixes.

use crate::addrconf;
use crate::devinet::IFA_F_TENTATIVE;
use crate::icmpv6;
use crate::inet::Ip;
use crate::net::{Dev, Net, ETH_ALEN};

const ROUTER_SOLICIT: u8 = 133;
const ROUTER_ADVERT: u8 = 134;
const NEIGHBOUR_SOLICIT: u8 = 135;
const NEIGHBOUR_ADVERT: u8 = 136;
/// RFC 4861 4.6: option types.
const OPT_SOURCE_LLADDR: u8 = 1;
const OPT_TARGET_LLADDR: u8 = 2;
const OPT_PREFIX_INFO: u8 = 3;
const OPT_MTU: u8 = 5;
/// The options userspace handles (Linux ndisc_is_useropt()): RDNSS and
/// DNSSL (RFC 8106), the captive portal (RFC 8910), PREF64 (RFC 8781).
const USEROPTS: [u8; 4] = [25, 31, 37, 38];
/// RFC 4861 7.1: every ND message comes and goes with hop limit 255.
const HOP_LIMIT: u8 = 255;
/// Neighbor Advertisement flags.
const NA_SOLICITED: u8 = 0x40;
const NA_OVERRIDE: u8 = 0x20;
/// Prefix Information flags.
const PI_ONLINK: u8 = 0x80;
const PI_AUTONOMOUS: u8 = 0x40;
/// The fixed part of an NS or NA (type to target), of an RS, of an RA.
const NS_LEN: usize = 24;
const RS_LEN: usize = 8;
const RA_LEN: usize = 16;
/// A link-layer address option of Ethernet: 8 bytes.
const LLADDR_OPT_LEN: usize = 8;
const ALL_NODES: Ip = Ip([0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1]);
const ALL_ROUTERS: Ip = Ip([0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2]);

/// RFC 4291 2.7.1: the solicited-node multicast address of `a`.
pub fn solicited_node(a: &Ip) -> Ip {
    Ip([0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0xff, a.0[13], a.0[14], a.0[15]])
}

/// Is `a` a group this host listens to on any interface: all-nodes, or
/// the solicited-node group of one of its addresses?
pub fn is_member(net: &Net, a: &Ip) -> bool {
    *a == ALL_NODES || (a.0[..13] == solicited_node(&Ip::ANY).0[..13] && addrconf::has_solicited(net, a))
}

/// A link-layer address option of `kind` for `dev`.
fn lladdr_opt(kind: u8, dev: Dev<'_>) -> [u8; LLADDR_OPT_LEN] {
    let mac = dev.mac();
    [kind, 1, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]]
}

/// The Ethernet address option of `kind` among `opts`, if any.
fn find_lladdr(opts: &[u8], kind: u8) -> Option<[u8; ETH_ALEN]> {
    let mut o = opts;
    while o.len() >= 2 {
        let len = usize::from(o[1]) * 8;
        if len == 0 || len > o.len() {
            return None;
        }
        if o[0] == kind && len >= 2 + ETH_ALEN {
            let mut mac = [0u8; ETH_ALEN];
            mac.copy_from_slice(&o[2..2 + ETH_ALEN]);
            return Some(mac);
        }
        o = &o[len..];
    }
    None
}

/// Linux ndisc_send_ns(): ask the solicited-node group of `target` for its
/// link-layer address, from our address towards it.
pub fn solicit(dev: Dev<'_>, target: Ip) -> crate::errno::Result {
    let src = addrconf::select(dev, target);
    let mut msg = [0u8; NS_LEN + LLADDR_OPT_LEN];
    msg[0] = NEIGHBOUR_SOLICIT;
    msg[8..24].copy_from_slice(&target.0);
    msg[NS_LEN..].copy_from_slice(&lladdr_opt(OPT_SOURCE_LLADDR, dev));
    icmpv6::send(dev, src, solicited_node(&target), &mut msg, HOP_LIMIT);
    Ok(())
}

/// Linux ndisc_send_ns() for duplicate address detection: from ::, to the
/// solicited-node group of `target`, without a link-layer address.
pub fn send_dad(dev: Dev<'_>, target: &Ip) {
    let mut msg = [0u8; NS_LEN];
    msg[0] = NEIGHBOUR_SOLICIT;
    msg[8..24].copy_from_slice(&target.0);
    icmpv6::send(dev, Ip::ANY, solicited_node(target), &mut msg, HOP_LIMIT);
}

/// Linux ndisc_send_rs(): ask the routers of the link to advertise, from
/// the link-local address of `dev`.
pub fn send_rs(dev: Dev<'_>, src: Ip) {
    let mut msg = [0u8; RS_LEN + LLADDR_OPT_LEN];
    msg[0] = ROUTER_SOLICIT;
    msg[RS_LEN..].copy_from_slice(&lladdr_opt(OPT_SOURCE_LLADDR, dev));
    icmpv6::send(dev, src, ALL_ROUTERS, &mut msg, HOP_LIMIT);
}

/// Linux ndisc_rcv(): an ND message from `src` to `dst`. RFC 4861 6.1, 7.1:
/// hop limit 255 and code 0, or it is not from the link.
/// Linux, as here, also takes a Router Advertisement on lo (accept_ra).
pub fn rcv(dev: Dev<'_>, src: Ip, dst: Ip, hops: u8, msg: &[u8]) {
    if hops != HOP_LIMIT || msg[1] != 0 || (dev.is_loopback() && msg[0] != ROUTER_ADVERT) {
        return;
    }
    match msg[0] {
        NEIGHBOUR_SOLICIT if msg.len() >= NS_LEN => rcv_ns(dev, src, msg),
        NEIGHBOUR_ADVERT if msg.len() >= NS_LEN => rcv_na(dev, dst, msg),
        ROUTER_ADVERT if msg.len() >= RA_LEN && src.is_link_local() => rcv_ra(dev, src, msg),
        _ => {}
    }
}

fn target_of(msg: &[u8]) -> Ip {
    let mut t = Ip::ANY;
    t.0.copy_from_slice(&msg[8..24]);
    t
}

/// Linux ndisc_recv_ns(): learn the sender, and advertise our address it
/// asks about; to all nodes when it asks from :: (duplicate address
/// detection). Someone detecting an address that is tentative here holds
/// it too; otherwise a tentative address is not answered for.
fn rcv_ns(dev: Dev<'_>, src: Ip, msg: &[u8]) {
    let target = target_of(msg);
    let Some(flags) = addrconf::flags_of(dev, &target).filter(|_| !target.is_multicast()) else {
        return;
    };
    let dad = src == Ip::ANY;
    if flags & IFA_F_TENTATIVE != 0 {
        if dad {
            addrconf::dad_failed(dev, &target);
        }
        return;
    }
    if !dad {
        if let Some(mac) = find_lladdr(&msg[NS_LEN..], OPT_SOURCE_LLADDR) {
            crate::arp::learn(dev, src, &mac, true);
        }
    }
    let mut na = [0u8; NS_LEN + LLADDR_OPT_LEN];
    na[0] = NEIGHBOUR_ADVERT;
    na[4] = NA_OVERRIDE | if dad { 0 } else { NA_SOLICITED };
    na[8..24].copy_from_slice(&target.0);
    na[NS_LEN..].copy_from_slice(&lladdr_opt(OPT_TARGET_LLADDR, dev));
    icmpv6::send(dev, target, if dad { ALL_NODES } else { src }, &mut na, HOP_LIMIT);
}

/// Linux ndisc_recv_na(): the link-layer address of a neighbour we asked
/// about (an unsolicited one only updates an entry there is). An
/// advertisement of an address tentative here ends its detection: someone
/// else holds it; of one of ours, it is ignored.
fn rcv_na(dev: Dev<'_>, dst: Ip, msg: &[u8]) {
    let target = target_of(msg);
    if target.is_multicast() || (dst.is_multicast() && msg[4] & NA_SOLICITED != 0) {
        return;
    }
    if let Some(flags) = addrconf::flags_of(dev, &target) {
        if flags & IFA_F_TENTATIVE != 0 {
            addrconf::dad_failed(dev, &target);
        }
        return;
    }
    if let Some(mac) = find_lladdr(&msg[NS_LEN..], OPT_TARGET_LLADDR) {
        crate::arp::learn(dev, target, &mac, false);
    }
}

fn be32(b: &[u8]) -> u32 {
    u32::from_be_bytes([b[0], b[1], b[2], b[3]])
}

/// Linux ndisc_router_discovery(): the router `src` (a default route while
/// its lifetime lasts), its link-layer address, and the prefixes it
/// advertises: on-link ones become routes, autonomous ones addresses
/// (RFC 4862 5.5.3); the MTU option sets the interface's IPv6 MTU, and
/// what userspace handles goes to it over rtnetlink (ndisc_ra_useropt()).
fn rcv_ra(dev: Dev<'_>, src: Ip, msg: &[u8]) {
    let opts = &msg[RA_LEN..];
    if let Some(mac) = find_lladdr(opts, OPT_SOURCE_LLADDR) {
        crate::arp::learn(dev, src, &mac, true);
    }
    addrconf::router(dev, src, u16::from_be_bytes([msg[6], msg[7]]));
    let mut o = opts;
    while o.len() >= 2 {
        let len = usize::from(o[1]) * 8;
        if len == 0 || len > o.len() {
            return;
        }
        if o[0] == OPT_PREFIX_INFO && len == 32 {
            let mut p = Ip::ANY;
            p.0.copy_from_slice(&o[16..32]);
            let info = addrconf::PrefixInfo {
                prefix: p,
                prefixlen: o[2],
                onlink: o[3] & PI_ONLINK != 0,
                autonomous: o[3] & PI_AUTONOMOUS != 0,
                valid: be32(&o[4..8]),
                preferred: be32(&o[8..12]),
            };
            addrconf::prefix_rcv(dev, &info);
        } else if o[0] == OPT_MTU && len == 8 {
            addrconf::ra_mtu(dev, be32(&o[4..8]));
        } else if USEROPTS.contains(&o[0]) {
            crate::rtnetlink::notify_useropt(dev.net(), dev.ifindex(), ROUTER_ADVERT, &o[..len], &src);
        }
        o = &o[len..];
    }
}
