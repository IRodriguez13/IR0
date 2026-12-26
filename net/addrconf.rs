// SPDX-License-Identifier: GPL-3.0-only
//! The IPv6 addresses of the interfaces (Linux net/ipv6/addrconf.c): lo
//! gets ::1 when it comes up, an Ethernet interface its link-local address
//! from its MAC, then asks the routers of the link to advertise, and
//! configures itself from what they say (SLAAC, RFC 4862). Each address
//! adds the route to its prefix (Linux addrconf_prefix_route()), unless
//! IFA_F_NOPREFIXROUTE. What a router gave expires with its lifetime.
//!
//! Addresses are used at once: there is no duplicate address detection
//! yet (as Linux with accept_dad 0).

use crate::clock;
use crate::devinet::{IFA_F_NOPREFIXROUTE, IFA_F_PERMANENT, RT_SCOPE_HOST, RT_SCOPE_LINK, RT_SCOPE_UNIVERSE};
use crate::errno::{Result, EADDRNOTAVAIL, EEXIST, EINVAL};
use crate::heap::KVec;
use crate::inet::Ip;
use crate::ipv6::{self, Route6, RTPROT_KERNEL};
use crate::net::{self, NetDev};
use crate::sync::SpinLock;

/// Linux RTPROT_RA: a route a Router Advertisement made.
pub const RTPROT_RA: u8 = 9;
/// Linux IP6_RT_PRIO_USER: the metric of a default route from an RA.
const METRIC_RA_DEFAULT: u32 = 1024;
/// RFC 4861 10: MAX_RTR_SOLICITATIONS, RTR_SOLICITATION_INTERVAL.
const RTR_SOLICITS: u8 = 3;
const RTR_SOLICIT_INTERVAL_MS: u32 = 4000;
/// Lifetimes beyond this (s) are kept as this: the uptime clock is ms in
/// 32 bits, compared as a window of half its range.
const LIFETIME_MAX_S: u32 = 1 << 20;
/// RFC 4861 4.6.2: an infinite lifetime.
const INFINITY: u32 = u32::MAX;

/// Linux IPV6_MIN_MTU.
pub const MIN_MTU: u32 = 1280;

/// The IPv6 MTU a Router Advertisement gave an interface (Linux
/// in6_dev->cnf.mtu6): (ifindex, MTU). A leaf.
static MTU6: SpinLock<KVec<(i32, u32)>> = SpinLock::new_leaf(KVec::new());

/// Linux RT_SCOPE_SITE: fec0::/10, the site-local prefix.
pub const RT_SCOPE_SITE: u8 = 200;

/// One address of one interface (Linux struct inet6_ifaddr).
#[derive(Clone, Copy, PartialEq, Eq)]
pub struct IfAddr6 {
    pub ifindex: i32,
    pub addr: Ip,
    pub prefixlen: u8,
    pub scope: u8,
    pub flags: u32,
    /// Uptime (ms) when it goes; None: never.
    pub expires: Option<u32>,
}

/// Taken by the protocols with their own lock held, as devinet's: level 2c.
static ADDRS: SpinLock<KVec<IfAddr6>> = SpinLock::new_inner(KVec::new());

/// Router Solicitations still to send on an interface.
#[derive(Clone, Copy)]
struct Solicit {
    ifindex: i32,
    left: u8,
    /// Uptime (ms) of the next one.
    next: u32,
}

/// A leaf: taken with no other lock held.
static SOLICITS: SpinLock<KVec<Solicit>> = SpinLock::new_leaf(KVec::new());

/// Is `at` (uptime ms) past at `now`?
fn due(now: u32, at: u32) -> bool {
    (now.wrapping_sub(at) as i32) >= 0
}

/// When something with a lifetime of `secs` given now goes.
pub fn expiry(secs: u32) -> Option<u32> {
    (secs != INFINITY).then(|| clock::uptime_ms().wrapping_add(secs.min(LIFETIME_MAX_S) * 1000))
}

/// The seconds until `expires` (uptime ms), 0 once past.
pub fn seconds_left(expires: u32) -> u32 {
    let left = expires.wrapping_sub(clock::uptime_ms()) as i32;
    left.max(0) as u32 / 1000
}

/// Linux ipv6_addr_scope() as an rtnetlink scope.
pub fn scope_of(a: &Ip) -> u8 {
    match () {
        _ if *a == Ip::LOOPBACK6 => RT_SCOPE_HOST,
        _ if a.is_link_local() => RT_SCOPE_LINK,
        _ if a.0[0] == 0xfe && a.0[1] & 0xc0 == 0xc0 => RT_SCOPE_SITE,
        _ => RT_SCOPE_UNIVERSE,
    }
}

/// Linux ipv6_addr_scope(), as /proc/net/if_inet6 shows it:
/// IPV6_ADDR_LOOPBACK, IPV6_ADDR_LINKLOCAL, IPV6_ADDR_SITELOCAL, else 0
/// (global).
pub fn addr_scope(a: &Ip) -> u8 {
    match scope_of(a) {
        RT_SCOPE_HOST => 0x10,
        RT_SCOPE_LINK => 0x20,
        RT_SCOPE_SITE => 0x50,
        _ => 0,
    }
}

/// RFC 4291 2.5.1: `prefix` (a /64) with the modified EUI-64 interface
/// identifier of `mac`.
fn eui64(prefix: &Ip, mac: &[u8; 6]) -> Ip {
    let mut a = *prefix;
    a.0[8..].copy_from_slice(&[mac[0] ^ 2, mac[1], mac[2], 0xff, 0xfe, mac[3], mac[4], mac[5]]);
    a
}

/// The first `len` bits of `a`, the rest zero.
pub fn prefix(a: &Ip, len: u8) -> Ip {
    let mut p = Ip::ANY;
    for (i, b) in p.0.iter_mut().enumerate() {
        let bits = usize::from(len).saturating_sub(i * 8).min(8);
        *b = a.0[i] & !(0xffu8.checked_shr(bits as u32).unwrap_or(0));
    }
    p
}

/// How many leading bits `a` and `b` share.
pub fn common_bits(a: &Ip, b: &Ip) -> u8 {
    let mut n = 0;
    for (x, y) in a.0.iter().zip(b.0.iter()) {
        let d = x ^ y;
        n += d.leading_zeros() as u8;
        if d != 0 {
            break;
        }
    }
    n
}

/// Linux ipv6_add_addr() + addrconf_prefix_route(): the same address twice
/// on an interface is EEXIST.
pub fn add(a: IfAddr6) -> Result {
    if a.prefixlen > 128 || a.addr.is_any() || a.addr.is_multicast() || a.addr.is_v4mapped() {
        return Err(EINVAL);
    }
    {
        let mut t = ADDRS.lock();
        if t.iter().any(|o| o.ifindex == a.ifindex && o.addr == a.addr) {
            return Err(EEXIST);
        }
        t.push(a)?;
    }
    crate::rtnetlink::notify_addr6(true, &a);
    if a.flags & IFA_F_NOPREFIXROUTE != 0 {
        return Ok(());
    }
    let route = Route6 {
        dst: prefix(&a.addr, a.prefixlen),
        prefixlen: a.prefixlen,
        oif: a.ifindex,
        protocol: RTPROT_KERNEL,
        ..Route6::default()
    };
    let _ = ipv6::route_add(route);
    Ok(())
}

/// Linux inet6_addr_del(): the address goes, and the route to its prefix
/// when no other address of the interface is in it.
pub fn del(ifindex: i32, addr: Ip) -> Result<IfAddr6> {
    let (a, shared) = {
        let mut t = ADDRS.lock();
        let at = t.iter().position(|o| o.ifindex == ifindex && o.addr == addr).ok_or(EADDRNOTAVAIL)?;
        let a = t.remove(at).ok_or(EADDRNOTAVAIL)?;
        let p = prefix(&a.addr, a.prefixlen);
        let shared = t.iter().any(|o| {
            o.ifindex == ifindex && o.prefixlen == a.prefixlen && o.flags & IFA_F_NOPREFIXROUTE == 0 && prefix(&o.addr, o.prefixlen) == p
        });
        (a, shared)
    };
    crate::rtnetlink::notify_addr6(false, &a);
    if !shared && a.flags & IFA_F_NOPREFIXROUTE == 0 {
        ipv6::route_del(&prefix(&a.addr, a.prefixlen), a.prefixlen, ifindex, None);
    }
    Ok(a)
}

/// `f` on a copy of each address, in the order they were added.
pub fn each(mut f: impl FnMut(&IfAddr6)) {
    let mut i = 0;
    loop {
        let a = ADDRS.lock().get(i).copied();
        let Some(a) = a else { return };
        f(&a);
        i += 1;
    }
}

/// Does `dev` hold `addr`?
pub fn holds(dev: NetDev, addr: &Ip) -> bool {
    ADDRS.lock().iter().any(|a| a.ifindex == dev.ifindex() && a.addr == *addr)
}

/// Is `group` the solicited-node group of an address of this host?
pub fn has_solicited(group: &Ip) -> bool {
    ADDRS.lock().iter().any(|a| a.addr.0[13..] == group.0[13..])
}

/// An address of this host: :: (any) or one an interface holds.
pub fn is_local(addr: Ip) -> bool {
    addr == Ip::ANY || ADDRS.lock().iter().any(|a| a.addr == addr)
}

/// Linux ipv6_dev_get_saddr() (RFC 6724, in short): for a link-local
/// destination the link-local address of `dev`; else the address of `dev`
/// of the widest scope sharing the most bits with `dst`, then one of
/// another interface; :: without any.
pub fn select(dev: NetDev, dst: Ip) -> Ip {
    let t = ADDRS.lock();
    let mine = |a: &&IfAddr6| a.ifindex == dev.ifindex();
    if dst.is_link_local() {
        return t.iter().filter(mine).find(|a| a.addr.is_link_local()).map_or(Ip::ANY, |a| a.addr);
    }
    let wide = |a: &&IfAddr6| a.scope < RT_SCOPE_LINK;
    t.iter()
        .filter(mine)
        .filter(wide)
        .max_by_key(|a| (common_bits(&a.addr, &dst), core::cmp::Reverse(a.scope)))
        .or_else(|| t.iter().filter(wide).find(|a| a.scope == RT_SCOPE_UNIVERSE || a.scope == RT_SCOPE_SITE))
        .or_else(|| t.iter().filter(mine).find(|a| a.addr.is_link_local()))
        .map_or(Ip::ANY, |a| a.addr)
}

/// Linux addrconf_notify(NETDEV_UP): lo gets ::1/128; an Ethernet
/// interface fe80::/64 with the EUI-64 of its MAC, then solicits the
/// routers, from the receive thread (tick()).
pub fn dev_up(dev: NetDev) {
    // Already there when the interface comes up again.
    if dev.is_loopback() {
        let lo = IfAddr6 {
            ifindex: dev.ifindex(),
            addr: Ip::LOOPBACK6,
            prefixlen: 128,
            scope: RT_SCOPE_HOST,
            flags: IFA_F_PERMANENT,
            expires: None,
        };
        let _ = add(lo);
        return;
    }
    let mac = dev.mac();
    if mac == [0; 6] || mac[0] & 1 != 0 {
        return;
    }
    let ll = Ip([0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]);
    let a = IfAddr6 {
        ifindex: dev.ifindex(),
        addr: eui64(&ll, &mac),
        prefixlen: 64,
        scope: RT_SCOPE_LINK,
        flags: IFA_F_PERMANENT,
        expires: None,
    };
    let _ = add(a);
    let s = Solicit { ifindex: dev.ifindex(), left: RTR_SOLICITS, next: clock::uptime_ms() };
    let mut t = SOLICITS.lock();
    match t.iter_mut().find(|o| o.ifindex == s.ifindex) {
        Some(o) => *o = s,
        None => {
            let _ = t.push(s);
        }
    }
    drop(t);
    crate::net_core::kick();
}

/// Linux rt6_add_dflt_router(), from a Router Advertisement of `router`
/// on `dev`: the default route by it for `lifetime` s; 0 takes it away.
/// The solicitations on `dev` stop.
pub fn router(dev: NetDev, router: Ip, lifetime: u16) {
    let mut t = SOLICITS.lock();
    while let Some(i) = t.iter().position(|s| s.ifindex == dev.ifindex()) {
        t.remove(i);
    }
    drop(t);
    if lifetime == 0 {
        ipv6::route_del(&Ip::ANY, 0, dev.ifindex(), Some(&router));
        return;
    }
    let r = Route6 {
        oif: dev.ifindex(),
        gateway: router,
        metric: METRIC_RA_DEFAULT,
        protocol: RTPROT_RA,
        expires: expiry(u32::from(lifetime)),
        ..Route6::default()
    };
    ipv6::route_set(r);
}

/// A Prefix Information option (RFC 4861 4.6.2); lifetimes in s.
pub struct PrefixInfo {
    pub prefix: Ip,
    pub prefixlen: u8,
    pub onlink: bool,
    pub autonomous: bool,
    pub valid: u32,
    pub preferred: u32,
}

/// Linux addrconf_prefix_rcv(): an on-link prefix is a route for its
/// valid lifetime; an autonomous /64 gives `dev` an address in it, with
/// the EUI-64 of its MAC (RFC 4862 5.5.3). A link-local prefix, or a
/// preferred lifetime past the valid one, is ignored.
pub fn prefix_rcv(dev: NetDev, p: &PrefixInfo) {
    if p.prefix.is_link_local() || p.prefix.is_multicast() || p.prefixlen > 128 || p.preferred > p.valid {
        return;
    }
    let net = prefix(&p.prefix, p.prefixlen);
    if p.onlink {
        if p.valid == 0 {
            ipv6::route_del(&net, p.prefixlen, dev.ifindex(), Some(&Ip::ANY));
        } else {
            let r = Route6 {
                dst: net,
                prefixlen: p.prefixlen,
                oif: dev.ifindex(),
                protocol: RTPROT_RA,
                expires: expiry(p.valid),
                ..Route6::default()
            };
            ipv6::route_set(r);
        }
    }
    // An interface without a MAC (lo) has no EUI-64 (Linux
    // ipv6_generate_eui64() fails there).
    let mac = dev.mac();
    if !p.autonomous || p.prefixlen != 64 || mac == [0; 6] {
        return;
    }
    let addr = eui64(&net, &mac);
    let expires = expiry(p.valid);
    {
        let mut t = ADDRS.lock();
        if let Some(a) = t.iter_mut().find(|a| a.ifindex == dev.ifindex() && a.addr == addr) {
            // RFC 4862 5.5.3 e): refreshed (the two-hour rule aside).
            if a.flags & IFA_F_PERMANENT == 0 {
                a.expires = expires;
            }
            return;
        }
    }
    if p.valid == 0 {
        return;
    }
    let a = IfAddr6 {
        ifindex: dev.ifindex(),
        addr,
        prefixlen: 64,
        scope: scope_of(&addr),
        flags: IFA_F_NOPREFIXROUTE,
        expires,
    };
    let _ = add(a);
}

/// The IPv6 MTU of `dev`: what a Router Advertisement said, never more
/// than the device's.
pub fn mtu(dev: NetDev) -> usize {
    let set = MTU6.lock().iter().find(|m| m.0 == dev.ifindex()).map(|m| m.1 as usize);
    set.map_or(dev.mtu(), |m| m.min(dev.mtu()))
}

/// Linux ndisc_router_discovery() of an MTU option (accept_ra_mtu): from
/// IPV6_MIN_MTU to the device's MTU it is the interface's IPv6 MTU, else
/// it is ignored.
pub fn ra_mtu(dev: NetDev, mtu: u32) {
    if mtu < MIN_MTU || mtu as usize > dev.mtu() {
        return;
    }
    let mut t = MTU6.lock();
    match t.iter_mut().find(|m| m.0 == dev.ifindex()) {
        Some(m) => m.1 = mtu,
        None => {
            // No room: the device's MTU stays, as before the option.
            let _ = t.push((dev.ifindex(), mtu));
        }
    }
}

/// The receive thread's round: the Router Solicitations due, and the
/// addresses and routes whose lifetime ended.
pub fn tick() {
    let now = clock::uptime_ms();
    let mut send: KVec<i32> = KVec::new();
    {
        let mut t = SOLICITS.lock();
        for s in t.iter_mut().filter(|s| due(now, s.next)) {
            let _ = send.push(s.ifindex);
            s.left -= 1;
            s.next = now.wrapping_add(RTR_SOLICIT_INTERVAL_MS);
        }
        while let Some(i) = t.iter().position(|s| s.left == 0) {
            t.remove(i);
        }
    }
    for dev in send.iter().filter_map(|&i| net::dev_by_index(i)) {
        let ll = ADDRS.lock().iter().find(|a| a.ifindex == dev.ifindex() && a.addr.is_link_local()).map(|a| a.addr);
        if let Some(src) = ll {
            crate::ndisc::send_rs(dev, src);
        }
    }
    loop {
        let gone = ADDRS.lock().iter().find(|a| a.expires.is_some_and(|e| due(now, e))).map(|a| (a.ifindex, a.addr));
        let Some((ifindex, addr)) = gone else { break };
        let _ = del(ifindex, addr);
    }
    ipv6::route_expire(now);
}
