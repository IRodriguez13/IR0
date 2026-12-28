// SPDX-License-Identifier: GPL-3.0-only
//! Multicast groups (Linux net/ipv4/igmp.c, net/ipv6/mcast.c): which ones
//! each interface listens to for the sockets, the IGMPv3 and MLDv2 reports
//! that tell the routers and switches of the link so, and the options of a
//! datagram socket that join, leave and send to them.
//!
//! The receive thread sends the reports (tick()): a join takes no packet
//! path of its own. No source filters: a group is taken from any sender.

use crate::errno::{Result, EADDRINUSE, EADDRNOTAVAIL, EINVAL, ENOBUFS, ENODEV};
use crate::heap::KVec;
use crate::inet::{self, Ip};
use crate::ipv4::TxOpt;
use crate::net::{Dev, Net, NetId, PacketBuf};
use crate::socket::{
    IPV6_JOIN_GROUP, IPV6_LEAVE_GROUP, IPV6_MULTICAST_ALL, IPV6_MULTICAST_HOPS, IPV6_MULTICAST_IF, IPV6_MULTICAST_LOOP, IP_ADD_MEMBERSHIP, IP_DROP_MEMBERSHIP,
    IP_MULTICAST_ALL, IP_MULTICAST_IF, IP_MULTICAST_LOOP, IP_MULTICAST_TTL,
};
use crate::sync::SpinLock;

pub const IPPROTO_IGMP: u8 = 2;
/// 224.0.0.1, all hosts: every interface is in it and nobody reports it.
const ALL_HOSTS: Ip = v4_group(224, 0, 0, 1);
/// 224.0.0.22: where IGMPv3 reports go (RFC 3376 4.2.14).
const IGMP_ROUTERS: Ip = v4_group(224, 0, 0, 22);
/// ff02::16: where MLDv2 reports go (RFC 3810 5.2.14).
const MLD_ROUTERS: Ip = Ip([0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x16]);
const ALL_NODES: Ip = Ip([0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1]);

const IGMP_QUERY: u8 = 0x11;
const IGMP_V2_REPORT: u8 = 0x16;
const IGMP_V3_REPORT: u8 = 0x22;
/// A query this long comes from an IGMPv3 or an MLDv2 router.
const IGMP_V3_QUERY_LEN: usize = 12;
const MLD_V2_QUERY_LEN: usize = 28;
pub const MLD_QUERY: u8 = 130;
const MLD_V1_REPORT: u8 = 131;
const MLD_V2_REPORT: u8 = 143;
const MLD_LEN: usize = 24;

/// Group record types (RFC 3376 4.2.12, RFC 3810 5.2.12).
const MODE_IS_EXCLUDE: u8 = 2;
const CHANGE_TO_INCLUDE: u8 = 3;
const CHANGE_TO_EXCLUDE: u8 = 4;

/// The IPv4 header of an IGMP message: with the Router Alert option.
const IGMP_HDR_LEN: usize = 24;
const ROUTER_ALERT: [u8; 4] = [0x94, 4, 0, 0];
const TOS_CONTROL: u8 = 0xc0;
/// The hop-by-hop header of an MLD message: ICMPv6 next, Router Alert, pad.
const MLD_HOP_OPTS: [u8; 8] = [crate::icmpv6::NEXTHDR_ICMP, 0, 5, 2, 0, 0, 1, 0];

/// A change is reported twice, a second apart (the robustness variable).
const REPORTS: u8 = 2;
const REPORT_INTERVAL_MS: u32 = 1000;
/// Linux igmp_max_memberships, of each socket.
const MEMBERSHIPS_MAX: usize = 20;

const fn v4_group(a: u8, b: u8, c: u8, d: u8) -> Ip {
    Ip::v4_mapped(u32::from_ne_bytes([a, b, c, d]))
}

/// A group an interface listens to.
#[derive(Clone, Copy)]
struct Group {
    net: NetId,
    ifindex: i32,
    ip: Ip,
    /// The sockets in it; 0: left, until that is reported.
    users: u32,
    /// Reports of the last change still to send, the next one at `due`.
    reports: u8,
    due: u32,
    /// A router asked; `old`: an IGMPv2 or MLDv1 one.
    asked: bool,
    old: bool,
}

/// A leaf: nothing is taken under it.
static GROUPS: SpinLock<KVec<Group>> = SpinLock::new_leaf(KVec::new());

fn join(net: NetId, ifindex: i32, ip: Ip) -> Result {
    let now = crate::clock::uptime_ms();
    let mut t = GROUPS.lock();
    match t.iter_mut().find(|g| g.net == net && g.ifindex == ifindex && g.ip == ip) {
        Some(g) => {
            g.users += 1;
            if g.users > 1 {
                return Ok(());
            }
            (g.reports, g.due) = (REPORTS, now);
        }
        None => t.push(Group { net, ifindex, ip, users: 1, reports: REPORTS, due: now, asked: false, old: false })?,
    }
    drop(t);
    crate::net_core::kick();
    Ok(())
}

fn leave(net: NetId, ifindex: i32, ip: Ip) {
    let mut t = GROUPS.lock();
    let Some(g) = t.iter_mut().find(|g| g.net == net && g.ifindex == ifindex && g.ip == ip && g.users > 0) else {
        return;
    };
    g.users -= 1;
    if g.users == 0 {
        (g.reports, g.due) = (REPORTS, crate::clock::uptime_ms());
        drop(t);
        crate::net_core::kick();
    }
}

/// Does `dev` take what is sent to the group `ip`: one a socket joined, or
/// one the kernel is always in (Linux ip_check_mc_rcu(),
/// ipv6_chk_mcast_addr())?
pub fn is_member(dev: Dev<'_>, ip: &Ip) -> bool {
    if *ip == ALL_HOSTS || (!ip.is_v4mapped() && crate::ndisc::is_member(dev.net(), ip)) {
        return true;
    }
    let (net, ifindex) = (dev.net().id(), dev.ifindex());
    GROUPS.lock().iter().any(|g| g.net == net && g.ifindex == ifindex && g.ip == *ip && g.users > 0)
}

/// `dev` leaves its namespace, and its groups.
pub fn dev_gone(dev: Dev<'_>) {
    let (net, ifindex) = (dev.net().id(), dev.ifindex());
    let mut t = GROUPS.lock();
    while let Some(i) = t.iter().position(|g| g.net == net && g.ifindex == ifindex) {
        t.remove(i);
    }
}

/// The reports of `net` that are due at `now`.
pub fn tick(net: &Net, now: u32) {
    let mut i = 0;
    loop {
        let mut t = GROUPS.lock();
        let Some(g) = t.get_mut(i) else { return };
        let changed = g.reports > 0 && now.wrapping_sub(g.due) as i32 >= 0;
        if g.net != net.id() || !(changed || g.asked) {
            i += 1;
            continue;
        }
        let kind = match () {
            _ if !changed => MODE_IS_EXCLUDE,
            _ if g.users > 0 => CHANGE_TO_EXCLUDE,
            _ => CHANGE_TO_INCLUDE,
        };
        if changed {
            g.reports -= 1;
            g.due = now.wrapping_add(REPORT_INTERVAL_MS);
        }
        let told = *g;
        g.asked = false;
        if g.users == 0 && g.reports == 0 {
            t.remove(i);
        } else {
            i += 1;
        }
        drop(t);
        if let Some(dev) = net.dev_by_index(told.ifindex) {
            report(dev.get(), &told, kind);
        }
    }
}

/// Tell the routers of the link about `g`, as the version of the one that
/// asked wants it. Not about the groups of every host, nor on loopback.
fn report(dev: Dev<'_>, g: &Group, kind: u8) {
    if dev.is_loopback() || g.ip == ALL_HOSTS || g.ip == ALL_NODES {
        return;
    }
    let old = g.asked && g.old;
    // A lost report is sent again, or asked for again.
    let _ = if g.ip.is_v4mapped() { report4(dev, g.ip, kind, old) } else { report6(dev, g.ip, kind, old) };
}

fn report4(dev: Dev<'_>, group: Ip, kind: u8, old: bool) -> Result {
    let mut msg = [0u8; 16];
    let (len, to) = if old {
        msg[0] = IGMP_V2_REPORT;
        msg[4..8].copy_from_slice(&group.0[12..]);
        (8, group)
    } else {
        msg[0] = IGMP_V3_REPORT;
        msg[7] = 1;
        msg[8] = kind;
        msg[12..16].copy_from_slice(&group.0[12..]);
        (16, IGMP_ROUTERS)
    };
    let sum = crate::ipv4::checksum(&msg[..len]);
    msg[2..4].copy_from_slice(&sum.to_be_bytes());

    let to = to.v4_addr();
    let mut pkt = PacketBuf::zeroed(IGMP_HDR_LEN + len)?;
    let b = pkt.as_mut_slice();
    b[0] = 0x40 | (IGMP_HDR_LEN / 4) as u8;
    b[1] = TOS_CONTROL;
    b[2..4].copy_from_slice(&((IGMP_HDR_LEN + len) as u16).to_be_bytes());
    // Don't Fragment, TTL 1.
    b[6] = 0x40;
    b[8] = 1;
    b[9] = IPPROTO_IGMP;
    b[12..16].copy_from_slice(&crate::devinet::select(dev, to).to_ne_bytes());
    b[16..20].copy_from_slice(&to.to_ne_bytes());
    b[20..24].copy_from_slice(&ROUTER_ALERT);
    let sum = crate::ipv4::checksum(&b[..IGMP_HDR_LEN]);
    b[10..12].copy_from_slice(&sum.to_be_bytes());
    b[IGMP_HDR_LEN..].copy_from_slice(&msg[..len]);
    crate::arp::output(dev, to, to, pkt)
}

fn report6(dev: Dev<'_>, group: Ip, kind: u8, old: bool) -> Result {
    const AT: usize = MLD_HOP_OPTS.len();
    let mut pkt = [0u8; AT + 28];
    pkt[..AT].copy_from_slice(&MLD_HOP_OPTS);
    let (len, to) = if old { (MLD_LEN, group) } else { (28, MLD_ROUTERS) };
    let msg = &mut pkt[AT..AT + len];
    if old {
        msg[0] = MLD_V1_REPORT;
    } else {
        msg[0] = MLD_V2_REPORT;
        msg[7] = 1;
        msg[8] = kind;
    }
    msg[len - 16..].copy_from_slice(&group.0);
    let src = crate::addrconf::select(dev, to);
    let sum = crate::ipv6::l4_checksum(crate::icmpv6::NEXTHDR_ICMP, msg, &src, &to);
    msg[2..4].copy_from_slice(&sum.to_be_bytes());
    crate::ipv6::send(dev, src, to, crate::ipv6::NEXTHDR_HOP, &pkt[..AT + len], TxOpt { ttl: 1, ..TxOpt::KERNEL })
}

/// A router asks for `group`, or for every one (::): answered by tick().
fn asked(dev: Dev<'_>, v6: bool, group: Ip, old: bool) {
    let (net, ifindex) = (dev.net().id(), dev.ifindex());
    for g in GROUPS.lock().iter_mut() {
        if g.net == net && g.ifindex == ifindex && g.users > 0 && g.ip.is_v4mapped() != v6 && (group.is_any() || g.ip == group) {
            (g.asked, g.old) = (true, old);
        }
    }
}

/// Linux igmp_rcv(): only the queries matter to a host.
pub fn igmp_rcv(dev: Dev<'_>, msg: &[u8]) {
    if msg.len() >= 8 && msg[0] == IGMP_QUERY && crate::ipv4::checksum(msg) == 0 {
        let group = u32::from_ne_bytes([msg[4], msg[5], msg[6], msg[7]]);
        asked(dev, false, Ip::v4(group), msg.len() < IGMP_V3_QUERY_LEN);
    }
}

/// Linux igmp6_event_query(): `msg` has a right checksum. RFC 3810 5.1.14:
/// a query comes from a link-local address with hop limit 1.
pub fn mld_query(dev: Dev<'_>, src: Ip, hops: u8, msg: &[u8]) {
    if msg.len() >= MLD_LEN && hops == 1 && src.is_link_local() {
        let mut group = Ip::ANY;
        group.0.copy_from_slice(&msg[8..24]);
        asked(dev, true, group, msg.len() < MLD_V2_QUERY_LEN);
    }
}

/// How a socket sends to groups of one family.
#[derive(Clone, Copy)]
pub struct McTx {
    /// The interface and the source it named (0 and ::: the route's).
    pub ifindex: i32,
    pub src: Ip,
    /// The TTL or hop limit; 0 does not leave this host.
    pub ttl: u8,
    /// The members of this host hear it too.
    pub looped: bool,
    /// Take the groups that other sockets joined (IP_MULTICAST_ALL).
    all: bool,
}

impl McTx {
    const NEW: Self = Self { ifindex: 0, src: Ip::ANY, ttl: 1, looped: true, all: true };
}

/// The multicast state of a datagram socket (Linux ip_mc_socklist,
/// ipv6_mc_socklist and the mc_* fields), IPv4 then IPv6.
pub struct McSock {
    tx: [McTx; 2],
    groups: KVec<(Ip, i32)>,
}

/// An option to set, with its devices looked up: no lock is held for that.
#[derive(Clone, Copy)]
pub enum Req {
    Out { v6: bool, ifindex: i32, src: Ip },
    Ttl { v6: bool, ttl: u8 },
    Loop { v6: bool, on: bool },
    All { v6: bool, on: bool },
    Join { ip: Ip, ifindex: i32 },
    /// From the first interface it is joined on for 0.
    Leave { ip: Ip, ifindex: i32 },
}

fn word(val: &[u8], at: usize) -> u32 {
    u32::from_ne_bytes([val[at], val[at + 1], val[at + 2], val[at + 3]])
}

fn device(net: &Net, ifindex: i32) -> Result<i32> {
    net.dev_by_index(ifindex).map(|_| ifindex).ok_or(ENODEV)
}

fn flag(v: i32) -> Result<bool> {
    match v {
        0 => Ok(false),
        1 => Ok(true),
        _ => Err(EINVAL),
    }
}

/// struct ip_mreq (group, address of the interface) or ip_mreqn (and its
/// index): the interface it names, 0 for none.
fn mreq_dev(net: &Net, val: &[u8]) -> Result<i32> {
    let ifindex = if val.len() >= 12 { word(val, 8) as i32 } else { 0 };
    match word(val, 4) {
        _ if ifindex != 0 => device(net, ifindex),
        0 => Ok(0),
        addr => crate::devinet::dev_of(net, addr).ok_or(ENODEV),
    }
}

fn membership(net: &Net, v6: bool, add: bool, val: &[u8]) -> Result<Req> {
    let (ip, ifindex) = if v6 {
        // struct ipv6_mreq.
        if val.len() < 20 {
            return Err(EINVAL);
        }
        let mut ip = Ip::ANY;
        ip.0.copy_from_slice(&val[..16]);
        (ip, word(val, 16) as i32)
    } else {
        if val.len() < 8 {
            return Err(EINVAL);
        }
        (Ip::v4(word(val, 0)), mreq_dev(net, val)?)
    };
    if !ip.is_multicast() || ip.is_v4mapped() == v6 {
        return Err(EINVAL);
    }
    if !add {
        return Ok(Req::Leave { ip, ifindex });
    }
    let ifindex = match ifindex {
        0 => inet::route(net, ip).ok_or(ENODEV)?.get().ifindex(),
        i => device(net, i)?,
    };
    Ok(Req::Join { ip, ifindex })
}

/// Linux do_ip_setsockopt() IP_MULTICAST_IF: a struct in_addr, ip_mreq or
/// ip_mreqn; no address and no index goes back to the route's.
fn out_dev4(net: &Net, val: &[u8]) -> Result<Req> {
    let (addr, ifindex) = match val.len() {
        12.. => (word(val, 4), word(val, 8) as i32),
        8.. => (word(val, 4), 0),
        4.. => (word(val, 0), 0),
        _ => return Err(EINVAL),
    };
    let ifindex = match ifindex {
        0 if addr == 0 => 0,
        0 => crate::devinet::dev_of(net, addr).ok_or(EADDRNOTAVAIL)?,
        i => device(net, i).map_err(|_| EADDRNOTAVAIL)?,
    };
    Ok(Req::Out { v6: false, ifindex, src: Ip::v4(addr) })
}

impl Req {
    /// The option `name` of IPPROTO_IPV6 (`v6`) or IPPROTO_IP; None when it
    /// is not a multicast one.
    pub fn parse(net: &Net, v6: bool, name: i32, val: &[u8]) -> Option<Result<Self>> {
        let int = || inet::opt_int(val);
        let small = || if val.is_empty() { Err(EINVAL) } else { Ok(inet::opt_int_or_byte(val)) };
        let ttl = |v: i32| match v {
            -1 => Ok(Self::Ttl { v6, ttl: 1 }),
            _ => u8::try_from(v).map(|ttl| Self::Ttl { v6, ttl }).map_err(|_| EINVAL),
        };
        Some(match (v6, name) {
            (false, IP_MULTICAST_IF) => out_dev4(net, val),
            (false, IP_MULTICAST_TTL) => small().and_then(ttl),
            (false, IP_MULTICAST_LOOP) => small().map(|v| Self::Loop { v6, on: v != 0 }),
            (false, IP_MULTICAST_ALL) => small().and_then(flag).map(|on| Self::All { v6, on }),
            (false, IP_ADD_MEMBERSHIP | IP_DROP_MEMBERSHIP) => membership(net, v6, name == IP_ADD_MEMBERSHIP, val),
            (true, IPV6_MULTICAST_IF) => int()
                .and_then(|i| if i == 0 { Ok(0) } else { device(net, i) })
                .map(|ifindex| Self::Out { v6, ifindex, src: Ip::ANY }),
            (true, IPV6_MULTICAST_HOPS) => int().and_then(ttl),
            (true, IPV6_MULTICAST_LOOP) => int().and_then(flag).map(|on| Self::Loop { v6, on }),
            (true, IPV6_MULTICAST_ALL) => int().and_then(flag).map(|on| Self::All { v6, on }),
            (true, IPV6_JOIN_GROUP | IPV6_LEAVE_GROUP) => membership(net, v6, name == IPV6_JOIN_GROUP, val),
            _ => return None,
        })
    }

    /// After McSock::set() took it: the interface joins or leaves.
    pub fn commit(self, net: NetId) -> Result {
        match self {
            Self::Join { ip, ifindex } => join(net, ifindex, ip),
            Self::Leave { ip, ifindex } => {
                leave(net, ifindex, ip);
                Ok(())
            }
            _ => Ok(()),
        }
    }
}

impl McSock {
    pub const fn new() -> Self {
        Self { tx: [McTx::NEW; 2], groups: KVec::new() }
    }

    pub fn tx(&self, v6: bool) -> McTx {
        self.tx[usize::from(v6)]
    }

    /// Set `req`; what comes back is to commit() with no lock held.
    pub fn set(&mut self, req: Req) -> Result<Req> {
        match req {
            Req::Out { v6, ifindex, src } => {
                let tx = &mut self.tx[usize::from(v6)];
                (tx.ifindex, tx.src) = (ifindex, src);
            }
            Req::Ttl { v6, ttl } => self.tx[usize::from(v6)].ttl = ttl,
            Req::Loop { v6, on } => self.tx[usize::from(v6)].looped = on,
            Req::All { v6, on } => self.tx[usize::from(v6)].all = on,
            Req::Join { ip, ifindex } => {
                if self.groups.iter().any(|g| *g == (ip, ifindex)) {
                    return Err(EADDRINUSE);
                }
                if self.groups.len() >= MEMBERSHIPS_MAX {
                    return Err(ENOBUFS);
                }
                self.groups.push((ip, ifindex))?;
            }
            Req::Leave { ip, ifindex } => {
                let at = self.groups.iter().position(|g| g.0 == ip && (ifindex == 0 || g.1 == ifindex)).ok_or(EADDRNOTAVAIL)?;
                let (ip, ifindex) = self.groups.remove(at).ok_or(EADDRNOTAVAIL)?;
                return Ok(Req::Leave { ip, ifindex });
            }
        }
        Ok(req)
    }

    /// None: `name` is not a multicast option that can be read.
    pub fn get(&self, v6: bool, name: i32, out: &mut [u8]) -> Option<Result<usize>> {
        let tx = self.tx(v6);
        let v = match (v6, name) {
            (false, IP_MULTICAST_IF) => tx.src.v4_addr() as i32,
            (true, IPV6_MULTICAST_IF) => tx.ifindex,
            (false, IP_MULTICAST_TTL) | (true, IPV6_MULTICAST_HOPS) => i32::from(tx.ttl),
            (false, IP_MULTICAST_LOOP) | (true, IPV6_MULTICAST_LOOP) => i32::from(tx.looped),
            (false, IP_MULTICAST_ALL) | (true, IPV6_MULTICAST_ALL) => i32::from(tx.all),
            _ => return None,
        };
        // Linux do_ip_getsockopt(): a short buffer takes a small value as a
        // byte.
        Some(match out.len() {
            1..4 if !v6 && name != IP_MULTICAST_IF => {
                out[0] = v as u8;
                Ok(1)
            }
            _ => inet::put_int(out, v),
        })
    }

    /// Linux ip_mc_sf_allow(), inet6_mc_check(): does the socket take what
    /// came to `group` by `ifindex`: it joined it there, or takes any.
    pub fn takes(&self, group: Ip, ifindex: i32) -> bool {
        self.tx(!group.is_v4mapped()).all || self.groups.iter().any(|g| *g == (group, ifindex))
    }

    /// The socket is closed. No lock held.
    pub fn close(self, net: NetId) {
        for (ip, ifindex) in self.groups.iter() {
            leave(net, *ifindex, *ip);
        }
    }
}
