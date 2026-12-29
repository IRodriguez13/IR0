// SPDX-License-Identifier: GPL-3.0-only
//! What the inet stack keeps for one network namespace (Linux struct
//! netns_ipv4, netns_ipv6): the addresses and routes of both families and
//! the timers on them. `net/net_namespace.c` makes and ends the namespace;
//! the tables of the sockets, connections and neighbours are of the host,
//! each entry of its namespace or device.

use crate::addrconf::{Dad, IfAddr6, Solicit};
use crate::devinet::IfAddr;
use crate::errno::Result;
use crate::fib::Route;
use crate::heap::KVec;
use crate::ipv6::Route6;
use crate::net::{Dev, Net, NetId};
use crate::reassembly;
use crate::sync::SpinLock;
use crate::tcp;

pub struct NetState {
    /// The IPv4 addresses. Taken with the routes' lock never held: level
    /// 2c, as the protocols take it with their own lock held.
    pub addrs4: SpinLock<KVec<IfAddr>>,
    /// The IPv4 main table. Taken after addrs4 is released, never inside.
    pub routes4: SpinLock<KVec<Route>>,
    /// The IPv6 addresses, as addrs4.
    pub addrs6: SpinLock<KVec<IfAddr6>>,
    /// The IPv6 main table. Taken with no other IPv6 lock held.
    pub routes6: SpinLock<KVec<Route6>>,
    /// The IPv6 MTU a Router Advertisement gave an interface (Linux
    /// in6_dev->cnf.mtu6): (ifindex, MTU). A leaf.
    pub mtu6: SpinLock<KVec<(i32, u32)>>,
    /// The addresses under duplicate address detection. A leaf.
    pub dads: SpinLock<KVec<Dad>>,
    /// The Router Solicitations to send. A leaf.
    pub solicits: SpinLock<KVec<Solicit>>,
    /// The identification of the next IPv4 packet. A leaf.
    pub ip_id: SpinLock<u16>,
    /// net.ipv4.ping_group_range, (low, high): nobody while high < low.
    pub ping_range: SpinLock<(u32, u32)>,
    /// net.ipv4.tcp_*. A leaf.
    pub tcp: SpinLock<tcp::Sysctl>,
    /// The IPv6 datagrams that wait for fragments. A leaf.
    pub frags: SpinLock<reassembly::Table>,
    /// The namespaces this one has a number for (IFLA_LINK_NETNSID), each at
    /// its number. A leaf.
    pub nsids: SpinLock<KVec<Option<NetId>>>,
}

impl NetState {
    pub const fn new() -> Self {
        Self {
            addrs4: SpinLock::new_inner(KVec::new()),
            routes4: SpinLock::new_inner(KVec::new()),
            addrs6: SpinLock::new_inner(KVec::new()),
            routes6: SpinLock::new_inner(KVec::new()),
            mtu6: SpinLock::new_leaf(KVec::new()),
            dads: SpinLock::new_leaf(KVec::new()),
            solicits: SpinLock::new_leaf(KVec::new()),
            ip_id: SpinLock::new_leaf(1),
            ping_range: SpinLock::new_leaf((1, 0)),
            tcp: SpinLock::new_leaf(tcp::Sysctl::new()),
            frags: SpinLock::new_leaf(reassembly::Table::new()),
            nsids: SpinLock::new_leaf(KVec::new()),
        }
    }
}

/// Linux inetdev_destroy(), addrconf_ifdown(): `dev` leaves its namespace,
/// and with it go its addresses, routes, neighbours and timers.
pub fn dev_down_for_good(dev: Dev<'_>) {
    crate::mcast::dev_gone(dev);
    crate::addrconf::dev_gone(dev);
    crate::devinet::dev_gone(dev);
    crate::fib::dev_gone(dev);
    crate::ipv6::dev_gone(dev);
    crate::arp::dev_gone(dev);
}

/// Linux peernet2id_alloc(): the number `net` has for `peer`, a new one the
/// first time.
pub fn id_of_peer(net: &Net, peer: NetId) -> Result<usize> {
    let mut ids = net.nsids.lock();
    if let Some(i) = ids.iter().position(|n| *n == Some(peer)) {
        return Ok(i);
    }
    crate::inet::slot_insert(&mut ids, peer)
}

/// `gone` ends: `net` has no number for it any more.
pub fn forget_peer(net: &Net, gone: NetId) {
    if let Some(n) = net.nsids.lock().iter_mut().find(|n| **n == Some(gone)) {
        *n = None;
    }
}

/// The namespace `net` ends: no socket is left in it, only connections in
/// TIME_WAIT (Linux inet_twsk_purge()).
pub fn exit(net: NetId) {
    crate::tcp::purge(net);
}

/// The round of the receive thread in `net`.
pub fn tick(net: &Net, now: u32) {
    crate::addrconf::tick(net, now);
    crate::mcast::tick(net, now);
    crate::reassembly::tick(net, now);
}
