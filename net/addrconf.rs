// SPDX-License-Identifier: GPL-3.0-only
//! The IPv6 addresses of the interfaces (Linux net/ipv6/addrconf.c): lo
//! gets ::1 when it comes up. Each address adds the route to its prefix
//! (Linux addrconf_prefix_route()).

use crate::devinet::{IFA_F_PERMANENT, RT_SCOPE_HOST, RT_SCOPE_LINK, RT_SCOPE_UNIVERSE};
use crate::errno::{Result, EEXIST, EINVAL};
use crate::heap::KVec;
use crate::inet::Ip;
use crate::ipv6::{self, Route6, RTPROT_KERNEL};
use crate::net::NetDev;
use crate::sync::SpinLock;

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
}

/// Taken by the protocols with their own lock held, as devinet's: level 2c.
static ADDRS: SpinLock<KVec<IfAddr6>> = SpinLock::new_inner(KVec::new());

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

/// Linux addrconf_notify(NETDEV_UP) for loopback: lo gets ::1/128.
pub fn dev_up(dev: NetDev) {
    if dev.is_loopback() {
        let lo = IfAddr6 {
            ifindex: dev.ifindex(),
            addr: Ip::LOOPBACK6,
            prefixlen: 128,
            scope: RT_SCOPE_HOST,
            flags: IFA_F_PERMANENT,
        };
        // Already there when lo comes up again.
        let _ = add(lo);
    }
}
