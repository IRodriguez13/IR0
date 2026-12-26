// SPDX-License-Identifier: GPL-3.0-only
//! The IPv4 routing table (Linux net/ipv4/fib_*.c, its main table): each
//! route names a destination prefix, a gateway or none (on link), the
//! interface traffic leaves by, a metric, who added it and the source to
//! prefer. The longest prefix decides, then the lowest metric. The local
//! table (this host's addresses) is devinet's.

use crate::devinet::{self, mask, IfAddr, RT_SCOPE_LINK, RT_SCOPE_UNIVERSE};
use crate::errno::{Result, EEXIST, ENETUNREACH, ENODEV, ESRCH};
use crate::net::{Dev, DevRef, Net};

/// Linux RTPROT_*.
pub const RTPROT_KERNEL: u8 = 2;
pub const RTPROT_BOOT: u8 = 3;
/// Linux RTN_UNICAST.
pub const RTN_UNICAST: u8 = 1;

/// One route (Linux struct fib_alias + fib_info, one next hop).
#[derive(Clone, Copy, Default, PartialEq, Eq)]
pub struct Route {
    pub dest: u32,
    pub prefixlen: u8,
    /// 0: on link.
    pub gateway: u32,
    /// The interface; 0: the one the gateway is reached by.
    pub oif: i32,
    pub metric: u32,
    pub protocol: u8,
    pub scope: u8,
    /// 0: none.
    pub prefsrc: u32,
}

impl Route {
    fn matches(&self, dst: u32) -> bool {
        (dst ^ self.dest) & mask(self.prefixlen) == 0
    }

    /// The fields that tell two routes apart (Linux: prefix, tos, metric).
    fn same_key(&self, o: &Route) -> bool {
        self.dest == o.dest && self.prefixlen == o.prefixlen && self.metric == o.metric
    }
}

/// How an insert treats a route with the same key (rtnetlink's flags).
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Insert {
    /// NLM_F_EXCL, or no flag: EEXIST.
    Exclusive,
    /// NLM_F_REPLACE: the new one takes its place.
    Replace,
}

/// Linux fib_table_insert(). The destination is cut to its prefix; an
/// interface named must exist; a gateway must be reachable on link.
pub fn insert(net: &Net, mut r: Route, how: Insert) -> Result {
    r.dest &= mask(r.prefixlen);
    if r.oif != 0 && net.dev_by_index(r.oif).is_none() {
        return Err(ENODEV);
    }
    if r.gateway == 0 && r.oif == 0 {
        return Err(ENODEV);
    }
    if r.gateway != 0 && r.oif == 0 {
        r.oif = on_link_dev(net, r.gateway).ok_or(ENETUNREACH)?;
    }
    {
        let mut t = net.routes4.lock();
        match t.iter().position(|o| o.same_key(&r)) {
            Some(_) if how == Insert::Exclusive => return Err(EEXIST),
            Some(at) => t[at] = r,
            None => t.push(r)?,
        }
    }
    crate::rtnetlink::notify_route(net, true, &r);
    Ok(())
}

/// Linux fib_table_delete(): the first route of the prefix whose given
/// fields (non-zero gateway, oif, protocol; metric when `by_metric`) match.
pub fn delete(net: &Net, want: &Route, by_metric: bool) -> Result<Route> {
    let dest = want.dest & mask(want.prefixlen);
    let r = {
        let mut t = net.routes4.lock();
        let at = t
            .iter()
            .position(|o| {
                o.dest == dest
                    && o.prefixlen == want.prefixlen
                    && (want.gateway == 0 || o.gateway == want.gateway)
                    && (want.oif == 0 || o.oif == want.oif)
                    && (want.protocol == 0 || o.protocol == want.protocol)
                    && (!by_metric || o.metric == want.metric)
            })
            .ok_or(ESRCH)?;
        t.remove(at).ok_or(ESRCH)?
    };
    crate::rtnetlink::notify_route(net, false, &r);
    Ok(r)
}

/// `f` on a copy of each route, in the order they were added.
pub fn each(net: &Net, mut f: impl FnMut(&Route)) {
    let mut i = 0;
    loop {
        let r = net.routes4.lock().get(i).copied();
        let Some(r) = r else { return };
        f(&r);
        i += 1;
    }
}

/// Linux fib_lookup() on the main table: the longest prefix holding
/// `dst`, the lowest metric among those.
pub fn lookup(net: &Net, dst: u32) -> Option<Route> {
    net.routes4
        .lock()
        .iter()
        .filter(|r| r.matches(dst))
        .min_by_key(|r| (core::cmp::Reverse(r.prefixlen), r.metric))
        .copied()
}

/// The index of the interface of the on-link route that holds `addr`.
fn on_link_dev(net: &Net, addr: u32) -> Option<i32> {
    let t = net.routes4.lock();
    t.iter()
        .filter(|r| r.gateway == 0 && r.oif != 0 && r.matches(addr))
        .max_by_key(|r| r.prefixlen)
        .map(|r| r.oif)
}

/// Where traffic to `dst` goes (Linux ip_route_output_key()).
pub struct Output<'n> {
    pub dev: DevRef<'n>,
    /// The neighbour to send to: the gateway, or `dst` on link.
    pub hop: u32,
    pub src: u32,
}

/// Traffic to this host goes by lo; anything else by the route, or
/// ENETUNREACH without one.
pub fn output(net: &Net, dst: u32) -> Result<Output<'_>> {
    if devinet::is_local(net, dst) {
        let dev = net.loopback().filter(|lo| lo.is_up()).ok_or(ENETUNREACH)?;
        let src = if dst != 0 && u32::from_be(dst) >> 24 != 127 { dst } else { devinet::select(dev, dst) };
        return Ok(Output { dev: dev.get_ref(), hop: dst, src });
    }
    // The limited broadcast leaves by the first interface that is up and
    // not lo, as Linux picks the device of a 255.255.255.255 send without
    // SO_BINDTODEVICE from the default route.
    let r = lookup(net, dst);
    let dev = match r {
        Some(r) => net.dev_by_index(r.oif).ok_or(ENETUNREACH)?,
        None if dst == u32::MAX => net.output_dev().ok_or(ENETUNREACH)?,
        None => return Err(ENETUNREACH),
    };
    let hop = r.map_or(dst, |r| if r.gateway != 0 { r.gateway } else { dst });
    let src = r.map_or(0, |r| r.prefsrc);
    let src = if src != 0 { src } else { devinet::select(dev.get(), dst) };
    Ok(Output { dev, hop, src })
}

/// The next hop and the preferred source of what goes to `dst` by `dev`,
/// when that is where output() sends it; None: `dst` itself, from an address
/// of `dev`. It looks no device up.
pub fn via(dev: Dev<'_>, dst: u32) -> Option<(u32, u32)> {
    let net = dev.net();
    if devinet::is_local(net, dst) {
        return None;
    }
    let r = lookup(net, dst).filter(|r| r.oif == dev.ifindex())?;
    let hop = if r.gateway != 0 { r.gateway } else { dst };
    Some((hop, if r.prefsrc != 0 { r.prefsrc } else { devinet::select(dev, dst) }))
}

/// `dev` leaves its namespace: the routes by it go (Linux
/// fib_disable_ip()).
pub fn dev_gone(dev: Dev<'_>) {
    let net = dev.net();
    loop {
        let dead = net.routes4.lock().iter().find(|r| r.oif == dev.ifindex()).copied();
        let Some(r) = dead else { return };
        let _ = delete(net, &r, true);
    }
}

/// Linux fib_add_ifaddr(): the subnet of a new primary address, on link
/// by its interface (lo's subnets go to the local table, not here).
pub fn add_ifaddr(net: &Net, a: &IfAddr) {
    let on_lo = net.dev_by_index(a.ifindex).is_none_or(|d| d.get().is_loopback());
    if on_lo || a.prefixlen == 32 || a.flags & devinet::IFA_F_SECONDARY != 0 {
        return;
    }
    let r = Route {
        dest: a.local & a.mask(),
        prefixlen: a.prefixlen,
        gateway: 0,
        oif: a.ifindex,
        metric: 0,
        protocol: RTPROT_KERNEL,
        scope: RT_SCOPE_LINK,
        prefsrc: a.local,
    };
    let _ = insert(net, r, Insert::Replace);
}

/// Linux fib_del_ifaddr(): its subnet route, and the routes that leave by
/// that subnet's gateways (Linux fib_sync_down_addr() drops them as dead).
pub fn del_ifaddr(net: &Net, a: &IfAddr) {
    let subnet = Route {
        dest: a.local & a.mask(),
        prefixlen: a.prefixlen,
        oif: a.ifindex,
        protocol: RTPROT_KERNEL,
        ..Default::default()
    };
    let _ = delete(net, &subnet, false);
    loop {
        let dead = net
            .routes4
            .lock()
            .iter()
            .find(|r| r.oif == a.ifindex && (r.prefsrc == a.local || (r.gateway != 0 && a.covers(r.gateway))))
            .copied();
        let Some(r) = dead else { return };
        let _ = delete(net, &r, true);
    }
}

/// A route for the old ioctl and boot callers: the default or a prefix,
/// by `gateway` or on link, scope by whether it has a gateway.
pub fn simple(dest: u32, prefixlen: u8, gateway: u32, protocol: u8) -> Route {
    Route {
        dest,
        prefixlen,
        gateway,
        oif: 0,
        metric: 0,
        protocol,
        scope: if gateway != 0 { RT_SCOPE_UNIVERSE } else { RT_SCOPE_LINK },
        prefsrc: 0,
    }
}
