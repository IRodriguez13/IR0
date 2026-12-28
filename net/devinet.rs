// SPDX-License-Identifier: GPL-3.0-only
//! The IPv4 addresses of the interfaces (Linux net/ipv4/devinet.c). Each
//! interface holds any number of addresses; the first of a subnet is its
//! primary. Adding one adds the route to its subnet, removing it removes
//! that route (Linux fib_add_ifaddr(), fib_del_ifaddr()), and both are
//! announced to the rtnetlink listeners.
//!
//! Addresses are `u32` as C keeps ip4_addr_t: network byte order in memory.

use crate::errno::{Result, EADDRNOTAVAIL, EEXIST, EINVAL};
use crate::heap::KVec;
use crate::net::{Dev, Net};

/// Linux RT_SCOPE_*.
pub const RT_SCOPE_UNIVERSE: u8 = 0;
pub const RT_SCOPE_LINK: u8 = 253;
pub const RT_SCOPE_HOST: u8 = 254;
/// Linux IFA_F_*.
pub const IFA_F_SECONDARY: u32 = 0x01;
pub const IFA_F_NODAD: u32 = 0x02;
pub const IFA_F_DADFAILED: u32 = 0x08;
pub const IFA_F_TENTATIVE: u32 = 0x40;
pub const IFA_F_NOPREFIXROUTE: u32 = 0x200;
pub const IFA_F_PERMANENT: u32 = 0x80;
const LIMITED_BROADCAST: u32 = u32::MAX;

/// One address of one interface (Linux struct in_ifaddr).
#[derive(Clone, Copy, Default, PartialEq, Eq)]
pub struct IfAddr {
    pub ifindex: i32,
    pub local: u32,
    pub prefixlen: u8,
    /// 0: none.
    pub broadcast: u32,
    pub scope: u8,
    pub flags: u32,
}

impl IfAddr {
    pub fn mask(&self) -> u32 {
        mask(self.prefixlen)
    }

    /// Does `addr` fall in this address's subnet?
    pub fn covers(&self, addr: u32) -> bool {
        (addr ^ self.local) & self.mask() == 0
    }
}

/// The netmask of a prefix length, network order.
pub const fn mask(prefixlen: u8) -> u32 {
    if prefixlen == 0 {
        0
    } else if prefixlen >= 32 {
        u32::MAX
    } else {
        (u32::MAX << (32 - prefixlen)).to_be()
    }
}

/// The prefix length of a netmask (its leading ones).
pub fn prefixlen(mask: u32) -> u8 {
    u32::from_be(mask).leading_ones() as u8
}

/// Linux __inet_insert_ifa(): the same address and prefix twice on an
/// interface is EEXIST; one inside the subnet of another primary is a
/// secondary.
pub fn add(net: &Net, mut a: IfAddr) -> Result {
    if a.prefixlen > 32 || a.local == 0 {
        return Err(EINVAL);
    }
    {
        let mut t = net.addrs4.lock();
        if t.iter().any(|o| o.ifindex == a.ifindex && o.local == a.local && o.prefixlen == a.prefixlen) {
            return Err(EEXIST);
        }
        a.flags &= !IFA_F_SECONDARY;
        if t.iter().any(|o| {
            o.ifindex == a.ifindex && o.prefixlen == a.prefixlen && o.covers(a.local) && o.flags & IFA_F_SECONDARY == 0
        }) {
            a.flags |= IFA_F_SECONDARY;
        }
        t.push(a)?;
    }
    crate::rtnetlink::notify_addr(net, true, &a);
    if a.flags & IFA_F_NOPREFIXROUTE == 0 {
        crate::fib::add_ifaddr(net, &a);
    }
    Ok(())
}

/// Linux inet_rtm_deladdr(): the address `local` (with `prefixlen`, when
/// given) of `ifindex`. Removing a primary promotes no secondary yet: the
/// secondaries of its subnet go with it, as Linux does without
/// promote_secondaries.
pub fn del(net: &Net, ifindex: i32, local: u32, prefixlen: Option<u8>) -> Result<IfAddr> {
    let mut gone = KVec::new();
    let a = {
        let mut t = net.addrs4.lock();
        let at = t
            .iter()
            .position(|o| o.ifindex == ifindex && o.local == local && prefixlen.is_none_or(|p| p == o.prefixlen))
            .ok_or(EADDRNOTAVAIL)?;
        let a = t.remove(at).ok_or(EADDRNOTAVAIL)?;
        if a.flags & IFA_F_SECONDARY == 0 {
            while let Some(i) = t.iter().position(|o| {
                o.ifindex == ifindex && o.prefixlen == a.prefixlen && a.covers(o.local)
            }) {
                if let Some(s) = t.remove(i) {
                    let _ = gone.push(s);
                }
            }
        }
        a
    };
    for s in gone.iter() {
        crate::rtnetlink::notify_addr(net, false, s);
    }
    crate::rtnetlink::notify_addr(net, false, &a);
    crate::fib::del_ifaddr(net, &a);
    Ok(a)
}

/// `f` on a copy of each address, in the order they were added.
pub fn each(net: &Net, mut f: impl FnMut(&IfAddr)) {
    let mut i = 0;
    loop {
        let a = net.addrs4.lock().get(i).copied();
        let Some(a) = a else { return };
        f(&a);
        i += 1;
    }
}

/// The first primary address of `dev`.
pub fn primary(dev: Dev<'_>) -> Option<IfAddr> {
    let (net, ifindex) = (dev.net(), dev.ifindex());
    net.addrs4.lock().iter().find(|a| a.ifindex == ifindex && a.flags & IFA_F_SECONDARY == 0).copied()
}

/// An address of this host: 0.0.0.0 (any), 127/8 once lo is up, or one an
/// interface holds (Linux's local table).
pub fn is_local(net: &Net, addr: u32) -> bool {
    if u32::from_be(addr) >> 24 == 127 {
        return net.loopback().is_some_and(|lo| lo.is_up());
    }
    addr == 0 || net.addrs4.lock().iter().any(|a| a.local == addr)
}

/// The index of the interface that holds `addr` (Linux ip_dev_find()).
pub fn dev_of(net: &Net, addr: u32) -> Option<i32> {
    net.addrs4.lock().iter().find(|a| a.local == addr).map(|a| a.ifindex)
}

/// The limited broadcast or the broadcast of an address `dev` holds.
pub fn is_broadcast_on(dev: Dev<'_>, addr: u32) -> bool {
    addr == LIMITED_BROADCAST
        || dev.net().addrs4.lock().iter().any(|a| a.ifindex == dev.ifindex() && a.broadcast != 0 && a.broadcast == addr)
}

/// The limited broadcast or any interface's broadcast address.
pub fn is_broadcast(net: &Net, addr: u32) -> bool {
    addr == LIMITED_BROADCAST || net.addrs4.lock().iter().any(|a| a.broadcast != 0 && a.broadcast == addr)
}

/// Linux inet_select_addr(): the source for `dst` leaving by `dev`: a
/// primary of `dev` whose subnet holds `dst`, else its first primary of
/// global scope, else any global primary of the host.
pub fn select(dev: Dev<'_>, dst: u32) -> u32 {
    let t = dev.net().addrs4.lock();
    let mine = |a: &&IfAddr| a.ifindex == dev.ifindex() && a.flags & IFA_F_SECONDARY == 0;
    t.iter()
        .filter(mine)
        .find(|a| dst != 0 && a.covers(dst))
        .or_else(|| t.iter().filter(mine).find(|a| a.scope <= RT_SCOPE_LINK))
        .or_else(|| t.iter().find(|a| a.flags & IFA_F_SECONDARY == 0 && a.scope == RT_SCOPE_UNIVERSE))
        .map_or(0, |a| a.local)
}

/// Linux devinet_ioctl() SIOCSIFADDR, SIOCSIFNETMASK, SIOCSIFBRDADDR: the
/// primary address of `dev` becomes `local` (0: it goes); a netmask 0 is
/// the address class's, a broadcast 0 the subnet's.
pub fn set_primary(dev: Dev<'_>, local: u32, netmask: u32, broadcast: u32) -> Result {
    let net = dev.net();
    let old = primary(dev);
    if let Some(o) = old {
        del(net, dev.ifindex(), o.local, Some(o.prefixlen))?;
    }
    if local == 0 {
        return Ok(());
    }
    let prefixlen = if netmask != 0 {
        prefixlen(netmask)
    } else {
        match local.to_ne_bytes()[0] {
            0..=127 => 8,
            128..=191 => 16,
            _ => 24,
        }
    };
    // lo has no IFF_BROADCAST; 127/8 is of host scope (Linux inet_set_ifa()).
    let broadcast = match broadcast {
        _ if dev.is_loopback() => 0,
        0 => local | !mask(prefixlen),
        b => b,
    };
    let scope = if u32::from_be(local) >> 24 == 127 { RT_SCOPE_HOST } else { RT_SCOPE_UNIVERSE };
    add(net, IfAddr { ifindex: dev.ifindex(), local, prefixlen, broadcast, scope, flags: IFA_F_PERMANENT })
}

/// Linux inetdev_event(NETDEV_UP) for loopback: lo gets 127.0.0.1/8.
pub fn loopback_up(dev: Dev<'_>) {
    let lo = IfAddr {
        ifindex: dev.ifindex(),
        local: 0x7f00_0001u32.to_be(),
        prefixlen: 8,
        broadcast: 0,
        scope: RT_SCOPE_HOST,
        flags: IFA_F_PERMANENT,
    };
    // Already there when lo comes up again.
    let _ = add(dev.net(), lo);
}

/// `dev` leaves its namespace: its addresses go.
pub fn dev_gone(dev: Dev<'_>) {
    while let Some(a) = primary(dev) {
        let _ = del(dev.net(), a.ifindex, a.local, Some(a.prefixlen));
    }
}
