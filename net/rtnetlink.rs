// SPDX-License-Identifier: GPL-3.0-only
//! rtnetlink (Linux net/core/rtnetlink.c, devinet.c, fib_frontend.c): the
//! requests a NETLINK_ROUTE socket writes, parsed from untrusted bytes, and
//! the answers and notifications `ip`, getifaddrs(3) and dhcpcd read:
//! RTM_GETLINK, RTM_NEWLINK, RTM_SETLINK and RTM_DELLINK on the interfaces;
//! RTM_NEWADDR, RTM_DELADDR and RTM_GETADDR on devinet's addresses; RTM_NEWROUTE, RTM_DELROUTE and RTM_GETROUTE on the main
//! table. Anything else is answered with an NLMSG_ERROR of EOPNOTSUPP.
//! Written in Rust so a malformed length can only end the parse, never read
//! past the request.

use crate::addrconf::{self, IfAddr6};
use crate::devinet::{self, IfAddr, IFA_F_PERMANENT, RT_SCOPE_UNIVERSE};
use crate::errno::{Result, EADDRNOTAVAIL, EAFNOSUPPORT, EEXIST, EINVAL, ENODEV, EOPNOTSUPP, EPERM};
use crate::fib::{self, Insert, Route, RTN_UNICAST};
use crate::inet::Ip;
use crate::ipv6::{self, Route6};
use crate::net::{self, DevRef, Net, NetRef, ETH_ALEN, IFNAMSIZ};
use crate::netlink::{self, LinkConf, LinkInfo, Sink};
use crate::nlmsg::{
    attr_value, name_of, u32_at, Header, Msg, Writer, NLMSG_HDRLEN, NLM_F_DUMP, NLM_F_MULTI,
};

const RTM_NEWLINK: u16 = 16;
const RTM_DELLINK: u16 = 17;
const RTM_GETLINK: u16 = 18;
const RTM_SETLINK: u16 = 19;
const RTM_NEWADDR: u16 = 20;
const RTM_DELADDR: u16 = 21;
const RTM_GETADDR: u16 = 22;
const RTM_NEWROUTE: u16 = 24;
const RTM_DELROUTE: u16 = 25;
const RTM_GETROUTE: u16 = 26;
const NLM_F_REPLACE: u16 = 0x100;
const NLM_F_EXCL: u16 = 0x200;
const NLM_F_CREATE: u16 = 0x400;
const AF_UNSPEC: u8 = 0;
const AF_INET: u8 = 2;
const AF_INET6: u8 = 10;
const IFINFOMSG_LEN: usize = 16;
const IFADDRMSG_LEN: usize = 8;
const RTMSG_LEN: usize = 12;
const RTGENMSG_LEN: usize = 1;
const IFLA_ADDRESS: u16 = 1;
const IFLA_BROADCAST: u16 = 2;
const IFLA_IFNAME: u16 = 3;
const IFLA_MTU: u16 = 4;
const IFLA_LINK: u16 = 5;
const IFLA_STATS: u16 = 7;
const IFLA_TXQLEN: u16 = 13;
const IFLA_OPERSTATE: u16 = 16;
const IFLA_LINKMODE: u16 = 17;
const IFLA_STATS64: u16 = 23;
const IFLA_LINKINFO: u16 = 18;
const IFLA_NET_NS_PID: u16 = 19;
const IFLA_NET_NS_FD: u16 = 28;
const IFLA_LINK_NETNSID: u16 = 37;
/// In IFLA_LINKINFO; VETH_INFO_PEER in its IFLA_INFO_DATA.
const IFLA_INFO_KIND: u16 = 1;
const IFLA_INFO_DATA: u16 = 2;
const VETH_INFO_PEER: u16 = 1;
const IFLA_ALT_IFNAME: u16 = 53;
const IFA_ADDRESS: u16 = 1;
const IFA_LOCAL: u16 = 2;
const IFA_LABEL: u16 = 3;
const IFA_BROADCAST: u16 = 4;
const IFA_CACHEINFO: u16 = 6;
const IFA_FLAGS: u16 = 8;
const RTA_DST: u16 = 1;
const RTA_OIF: u16 = 4;
const RTA_GATEWAY: u16 = 5;
const RTA_PRIORITY: u16 = 6;
const RTA_PREFSRC: u16 = 7;
const RTA_TABLE: u16 = 15;
const RT_TABLE_UNSPEC: u32 = 0;
const RT_TABLE_MAIN: u32 = 254;
/// Linux RTNLGRP_LINK, RTNLGRP_IPV4_IFADDR and RTNLGRP_IPV4_ROUTE.
const RTNLGRP_LINK: u32 = 1;
const RTNLGRP_IPV4_IFADDR: u32 = 5;
const RTNLGRP_IPV4_ROUTE: u32 = 7;
const RTNLGRP_IPV6_IFADDR: u32 = 9;
const RTNLGRP_IPV6_ROUTE: u32 = 11;
/// Linux RTNLGRP_ND_USEROPT, RTM_NEWNDUSEROPT, NDUSEROPT_SRCADDR.
const RTNLGRP_ND_USEROPT: u32 = 20;
const RTM_NEWNDUSEROPT: u16 = 68;
const NDUSEROPT_SRCADDR: u16 = 1;
/// struct nduseroptmsg.
const NDUSEROPTMSG_LEN: usize = 16;
/// Linux INFINITY_LIFE_TIME.
const LIFE_INFINITE: u32 = u32::MAX;
/// A notification: one message of one link, address or route.
const NOTIFY_LEN: usize = 512;
/// Fields of struct rtnl_link_stats (u32) and rtnl_link_stats64 (u64).
const LINK_STATS_FIELDS: usize = 24;

/// A C name buffer up to its NUL, with the NUL, as IFLA_IFNAME carries it.
fn c_name(name: &[core::ffi::c_char]) -> ([u8; 17], usize) {
    let mut out = [0u8; 17];
    let mut n = 0;
    while n < name.len() && n < 16 && name[n] != 0 {
        out[n] = name[n] as u8;
        n += 1;
    }
    (out, n + 1)
}

fn link_msg(m: &mut Msg<'_>, l: &LinkInfo) -> Option<()> {
    // struct ifinfomsg
    m.put(&[AF_UNSPEC, 0])?;
    m.put(&l.type_.to_ne_bytes())?;
    m.put(&l.ifindex.to_ne_bytes())?;
    m.put(&l.flags.to_ne_bytes())?;
    m.put(&0u32.to_ne_bytes())?;
    let (name, n) = c_name(&l.name);
    m.attr(IFLA_IFNAME, &name[..n])?;
    m.attr(IFLA_TXQLEN, &l.txqlen.to_ne_bytes())?;
    m.attr(IFLA_OPERSTATE, &[l.operstate])?;
    m.attr(IFLA_LINKMODE, &[0])?;
    m.attr(IFLA_MTU, &l.mtu.to_ne_bytes())?;
    let alen = usize::from(l.addr_len).min(l.addr.len());
    m.attr(IFLA_ADDRESS, &l.addr[..alen])?;
    m.attr(IFLA_BROADCAST, &l.broadcast[..alen])?;
    let counters = [
        l.rx_packets, l.tx_packets, l.rx_bytes, l.tx_bytes, l.rx_errors, l.tx_errors,
        l.rx_dropped, l.tx_dropped,
    ];
    let mut s32 = [0u8; LINK_STATS_FIELDS * 4];
    let mut s64 = [0u8; LINK_STATS_FIELDS * 8];
    for (i, c) in counters.iter().enumerate() {
        s32[i * 4..i * 4 + 4].copy_from_slice(&(*c as u32).to_ne_bytes());
        s64[i * 8..i * 8 + 8].copy_from_slice(&c.to_ne_bytes());
    }
    m.attr(IFLA_STATS, &s32)?;
    m.attr(IFLA_STATS64, &s64)?;
    if l.iflink != l.ifindex {
        m.attr(IFLA_LINK, &l.iflink.to_ne_bytes())?;
    }
    if l.link_netnsid >= 0 {
        m.attr(IFLA_LINK_NETNSID, &l.link_netnsid.to_ne_bytes())?;
    }
    let (kind, n) = c_name(&l.kind);
    if n > 1 {
        m.nest(IFLA_LINKINFO, |m| m.attr(IFLA_INFO_KIND, &kind[..n]))?;
    }
    Some(())
}

fn get_link(net: &Net, w: &mut Writer<'_>, msg: &[u8], h: Header) -> Result {
    if is_dump(&h) {
        let mut i = 0;
        while let Some(l) = netlink::link_at(net, i) {
            w.message(RTM_NEWLINK, NLM_F_MULTI, h.seq, &|m| link_msg(m, &l))?;
            i += 1;
        }
        return w.done(h.seq);
    }
    // One interface, by ifi_index, else by IFLA_IFNAME or IFLA_ALT_IFNAME
    // (Linux rtnl_getlink()); with neither the request names nothing.
    let index = u32_at(msg, NLMSG_HDRLEN + 4).ok_or(EINVAL)? as i32;
    let attrs = NLMSG_HDRLEN + IFINFOMSG_LEN;
    let name = attr_value(msg, attrs, IFLA_IFNAME)
        .or_else(|| attr_value(msg, attrs, IFLA_ALT_IFNAME))
        .map(name_of);
    if index <= 0 && name.is_none() {
        return Err(EINVAL);
    }
    let mut i = 0;
    while let Some(l) = netlink::link_at(net, i) {
        let (own, n) = c_name(&l.name);
        let hit = if index > 0 { l.ifindex == index } else { name == Some(&own[..n - 1]) };
        if hit {
            return w.message(RTM_NEWLINK, 0, h.seq, &|m| link_msg(m, &l));
        }
        i += 1;
    }
    Err(ENODEV)
}

/// The label of an address: its interface's name, NUL-terminated.
fn label(net: &Net, ifindex: i32) -> ([u8; 17], usize) {
    let mut out = [0u8; 17];
    let name = net.dev_by_index(ifindex).map(|d| d.get().name()).unwrap_or([0; 16]);
    let n = name.iter().position(|&c| c == 0).unwrap_or(name.len());
    out[..n].copy_from_slice(&name[..n]);
    (out, n + 1)
}

fn addr_msg(net: &Net, m: &mut Msg<'_>, a: &IfAddr) -> Option<()> {
    // struct ifaddrmsg
    m.put(&[AF_INET, a.prefixlen, a.flags as u8, a.scope])?;
    m.put(&(a.ifindex as u32).to_ne_bytes())?;
    // Network byte order already: the bytes go as they are in memory.
    m.attr(IFA_ADDRESS, &a.local.to_ne_bytes())?;
    m.attr(IFA_LOCAL, &a.local.to_ne_bytes())?;
    if a.broadcast != 0 {
        m.attr(IFA_BROADCAST, &a.broadcast.to_ne_bytes())?;
    }
    let (label, n) = label(net, a.ifindex);
    m.attr(IFA_LABEL, &label[..n])?;
    m.attr(IFA_FLAGS, &a.flags.to_ne_bytes())
}

/// Linux inet6_fill_ifaddr(): IFA_ADDRESS only (no peer), the lifetimes
/// left in IFA_CACHEINFO, and the flags.
fn addr6_msg(m: &mut Msg<'_>, a: &IfAddr6) -> Option<()> {
    m.put(&[AF_INET6, a.prefixlen, a.flags as u8, a.scope])?;
    m.put(&(a.ifindex as u32).to_ne_bytes())?;
    m.attr(IFA_ADDRESS, &a.addr.0)?;
    let left = a.expires.map_or(LIFE_INFINITE, addrconf::seconds_left);
    let mut ci = [0u8; 16];
    ci[0..4].copy_from_slice(&left.to_ne_bytes());
    ci[4..8].copy_from_slice(&left.to_ne_bytes());
    m.attr(IFA_CACHEINFO, &ci)?;
    m.attr(IFA_FLAGS, &a.flags.to_ne_bytes())
}

/// Linux rt6_fill_node() for the main table.
fn route6_msg(m: &mut Msg<'_>, r: &Route6) -> Option<()> {
    m.put(&[AF_INET6, r.prefixlen, 0, 0, RT_TABLE_MAIN as u8, r.protocol, RT_SCOPE_UNIVERSE, RTN_UNICAST])?;
    m.put(&0u32.to_ne_bytes())?;
    m.attr(RTA_TABLE, &RT_TABLE_MAIN.to_ne_bytes())?;
    if r.prefixlen != 0 {
        m.attr(RTA_DST, &r.dst.0)?;
    }
    m.attr(RTA_PRIORITY, &r.metric.to_ne_bytes())?;
    if r.gateway != Ip::ANY {
        m.attr(RTA_GATEWAY, &r.gateway.0)?;
    }
    m.attr(RTA_OIF, &(r.oif as u32).to_ne_bytes())
}

fn route_msg(m: &mut Msg<'_>, r: &Route) -> Option<()> {
    // struct rtmsg
    m.put(&[AF_INET, r.prefixlen, 0, 0, RT_TABLE_MAIN as u8, r.protocol, r.scope, RTN_UNICAST])?;
    m.put(&0u32.to_ne_bytes())?;
    m.attr(RTA_TABLE, &RT_TABLE_MAIN.to_ne_bytes())?;
    if r.prefixlen != 0 {
        m.attr(RTA_DST, &r.dest.to_ne_bytes())?;
    }
    if r.metric != 0 {
        m.attr(RTA_PRIORITY, &r.metric.to_ne_bytes())?;
    }
    if r.prefsrc != 0 {
        m.attr(RTA_PREFSRC, &r.prefsrc.to_ne_bytes())?;
    }
    if r.gateway != 0 {
        m.attr(RTA_GATEWAY, &r.gateway.to_ne_bytes())?;
    }
    m.attr(RTA_OIF, &(r.oif as u32).to_ne_bytes())
}

/// Linux rtmsg_ifa() and rtmsg_fib(): one message to the group's sockets.
fn notify(net: &Net, group: u32, kind: u16, fill: &dyn Fn(&mut Msg<'_>) -> Option<()>) {
    let mut buf = [0u8; NOTIFY_LEN];
    if let Some(len) = crate::nlmsg::build(&mut buf, kind, 0, 0, 0, fill) {
        netlink::broadcast(net, group, &buf[..len]);
    }
}

/// An address came (`new`) or went.
pub(crate) fn notify_addr(net: &Net, new: bool, a: &IfAddr) {
    let kind = if new { RTM_NEWADDR } else { RTM_DELADDR };
    notify(net, RTNLGRP_IPV4_IFADDR, kind, &|m| addr_msg(net, m, a));
}

/// A route came (`new`) or went.
pub(crate) fn notify_addr6(net: &Net, new: bool, a: &IfAddr6) {
    let kind = if new { RTM_NEWADDR } else { RTM_DELADDR };
    notify(net, RTNLGRP_IPV6_IFADDR, kind, &|m| addr6_msg(m, a));
}

pub(crate) fn notify_route6(net: &Net, new: bool, r: &Route6) {
    let kind = if new { RTM_NEWROUTE } else { RTM_DELROUTE };
    notify(net, RTNLGRP_IPV6_ROUTE, kind, &|m| route6_msg(m, r));
}

pub(crate) fn notify_route(net: &Net, new: bool, r: &Route) {
    let kind = if new { RTM_NEWROUTE } else { RTM_DELROUTE };
    notify(net, RTNLGRP_IPV4_ROUTE, kind, &|m| route_msg(m, r));
}

/// Linux ndisc_ra_useropt(): an option of an ND message of `icmp_type`
/// on `ifindex` that userspace handles, as it came, with the router `src`.
/// The message is as long as the option: it is built on the heap.
pub(crate) fn notify_useropt(net: &Net, ifindex: i32, icmp_type: u8, opt: &[u8], src: &Ip) {
    let Ok(opts_len) = u16::try_from(opt.len()) else { return };
    let len = NLMSG_HDRLEN + NDUSEROPTMSG_LEN + opt.len() + 4 + src.0.len();
    let Ok(mut buf) = crate::net::PacketBuf::zeroed(len) else { return };
    let fill = |m: &mut Msg<'_>| {
        m.put(&[AF_INET6, 0])?;
        m.put(&opts_len.to_ne_bytes())?;
        m.put(&ifindex.to_ne_bytes())?;
        m.put(&[icmp_type, 0, 0, 0, 0, 0, 0, 0])?;
        m.put(opt)?;
        m.attr(NDUSEROPT_SRCADDR, &src.0)
    };
    if let Some(n) = crate::nlmsg::build(buf.as_mut_slice(), RTM_NEWNDUSEROPT, 0, 0, 0, &fill) {
        netlink::broadcast(net, RTNLGRP_ND_USEROPT, &buf.as_slice()[..n]);
    }
}

/// A link came or changed (RTM_NEWLINK), or goes (Linux rtmsg_ifinfo()).
pub(crate) fn notify_link(net: &Net, kind: u16, l: &LinkInfo) {
    notify(net, RTNLGRP_LINK, kind, &|m| link_msg(m, l));
}

/// struct ifinfomsg and the attributes after it, of a request or of
/// VETH_INFO_PEER.
struct LinkReq<'a> {
    index: i32,
    flags: u32,
    change: u32,
    attrs: &'a [u8],
}

impl<'a> LinkReq<'a> {
    fn parse(b: &'a [u8]) -> Result<Self> {
        let (head, attrs) = b.split_at_checked(IFINFOMSG_LEN).ok_or(EINVAL)?;
        let word = |at| u32_at(head, at).unwrap_or(0);
        let r = Self { index: word(4) as i32, flags: word(8), change: word(12), attrs };
        if r.index < 0 || r.name().is_some_and(|n| n.len() >= IFNAMSIZ) {
            return Err(EINVAL);
        }
        Ok(r)
    }

    fn attr(&self, kind: u16) -> Option<&'a [u8]> {
        attr_value(self.attrs, 0, kind)
    }

    fn word(&self, kind: u16) -> Option<u32> {
        ip_attr(self.attrs, 0, kind)
    }

    /// IFLA_IFNAME; an empty one is none.
    fn name(&self) -> Option<&'a [u8]> {
        self.attr(IFLA_IFNAME).map(name_of).filter(|n| !n.is_empty())
    }

    /// IFLA_ADDRESS, of a station (Linux is_valid_ether_addr()).
    fn mac(&self) -> Result<Option<[u8; ETH_ALEN]>> {
        let Some(v) = self.attr(IFLA_ADDRESS) else {
            return Ok(None);
        };
        let mac: [u8; ETH_ALEN] = v.try_into().map_err(|_| EINVAL)?;
        if mac[0] & 1 != 0 || mac == [0; ETH_ALEN] {
            return Err(EADDRNOTAVAIL);
        }
        Ok(Some(mac))
    }

    /// Linux rtnl_link_get_net(): the namespace IFLA_NET_NS_PID or
    /// IFLA_NET_NS_FD names, if either does. The caller must be able to
    /// change that one too.
    fn target(&self) -> Result<Option<NetRef>> {
        let target = match (self.word(IFLA_NET_NS_PID), self.word(IFLA_NET_NS_FD)) {
            (None, None) => return Ok(None),
            (Some(pid), None) => Net::by_pid(pid as i32)?,
            (None, Some(fd)) => Net::by_fd(fd as i32)?,
            _ => return Err(EINVAL),
        };
        if target.may_admin() { Ok(Some(target)) } else { Err(EPERM) }
    }

    /// The interface it is about, by index, else by name.
    fn find<'n>(&self, net: &'n Net) -> Option<DevRef<'n>> {
        if self.index > 0 {
            return net.dev_by_index(self.index);
        }
        self.name().and_then(|n| net.dev_by_name(n))
    }

    fn conf(&self, net: &'a Net) -> Result<LinkConf<'a>> {
        Ok(LinkConf {
            net,
            name: self.name(),
            mac: self.mac()?,
            mtu: self.word(IFLA_MTU),
            ifindex: self.index,
            flags: self.flags,
            change: self.change,
        })
    }
}

/// RTM_NEWLINK (Linux rtnl_newlink()): a new link with NLM_F_CREATE, of the
/// kind in IFLA_LINKINFO; else changes to the interface it names.
fn new_link(net: &Net, msg: &[u8], h: Header) -> Result {
    let r = LinkReq::parse(&msg[NLMSG_HDRLEN..])?;
    let info = r.attr(IFLA_LINKINFO).unwrap_or(&[]);
    if let Some(dev) = r.find(net) {
        if h.flags & NLM_F_EXCL != 0 {
            return Err(EEXIST);
        }
        if h.flags & NLM_F_REPLACE != 0 {
            return Err(EOPNOTSUPP);
        }
        return change_link(dev, &r);
    }
    if h.flags & NLM_F_CREATE == 0 {
        return Err(ENODEV);
    }
    let kind = attr_value(info, 0, IFLA_INFO_KIND).map(name_of).ok_or(EOPNOTSUPP)?;
    let peer = attr_value(info, 0, IFLA_INFO_DATA).and_then(|d| attr_value(d, 0, VETH_INFO_PEER));
    let target = r.target()?;
    let conf = r.conf(target.as_deref().unwrap_or(net))?;
    // The other end follows this one but in its name when nothing is said
    // of it (Linux veth_newlink()).
    let p = peer.map(LinkReq::parse).transpose()?;
    let peer_target = p.as_ref().unwrap_or(&r).target()?;
    let peer_net = peer_target.as_deref().unwrap_or(net);
    let peer_conf = match &p {
        Some(p) => p.conf(peer_net)?,
        None => LinkConf { name: None, ifindex: 0, mac: None, flags: 0, change: 0, ..r.conf(peer_net)? },
    };
    netlink::new_link(kind, &conf, &peer_conf)
}

/// RTM_SETLINK (Linux rtnl_setlink()).
fn set_link(net: &Net, msg: &[u8]) -> Result {
    let r = LinkReq::parse(&msg[NLMSG_HDRLEN..])?;
    if r.index == 0 && r.name().is_none() {
        return Err(EINVAL);
    }
    change_link(r.find(net).ok_or(ENODEV)?, &r)
}

/// RTM_DELLINK (Linux rtnl_dellink()): a virtual link and its peer go.
fn del_link(net: &Net, msg: &[u8]) -> Result {
    let r = LinkReq::parse(&msg[NLMSG_HDRLEN..])?;
    if r.index == 0 && r.name().is_none() {
        return Err(EINVAL);
    }
    netlink::del_link(r.find(net).ok_or(ENODEV)?)
}

/// Linux do_setlink(): another namespace first, then the address, the MTU,
/// the name (when the index says which it is) and the IFF_* of ifi_flags
/// under the ifi_change mask (all of them when the mask is 0).
fn change_link(dev: DevRef<'_>, r: &LinkReq<'_>) -> Result {
    let target = r.target()?;
    let dev = match &target {
        Some(net) if net.id() != dev.get().net().id() => dev.moved_to(net, r.name())?,
        _ => dev,
    };
    let dev = dev.get();
    if let Some(mac) = r.mac()? {
        dev.set_mac(&mac)?;
    }
    if let Some(mtu) = r.word(IFLA_MTU) {
        dev.set_mtu(mtu as i32)?;
    }
    if let Some(name) = r.name().filter(|_| r.index > 0) {
        dev.set_name(name)?;
    }
    if r.flags != 0 || r.change != 0 {
        let new = if r.change != 0 { (dev.flags() & !r.change) | (r.flags & r.change) } else { r.flags };
        dev.change_flags(new)?;
    }
    netlink::link_changed(dev);
    Ok(())
}

fn ip_attr(msg: &[u8], at: usize, kind: u16) -> Option<u32> {
    attr_value(msg, at, kind).and_then(|v| u32_at(v, 0))
}

fn get_addr(net: &Net, w: &mut Writer<'_>, msg: &[u8], h: Header) -> Result {
    if !is_dump(&h) {
        return Err(EOPNOTSUPP);
    }
    // ifa_family filters the dump; IR0 has only IPv4 addresses.
    let family = msg.get(NLMSG_HDRLEN).copied().unwrap_or(AF_UNSPEC);
    if family == AF_UNSPEC || family == AF_INET {
        let mut err = Ok(());
        devinet::each(net, |a| {
            if err.is_ok() {
                err = w.message(RTM_NEWADDR, NLM_F_MULTI, h.seq, &|m| addr_msg(net, m, a));
            }
        });
        err?;
    }
    if family == AF_UNSPEC || family == AF_INET6 {
        let mut err = Ok(());
        addrconf::each(net, |a| {
            if err.is_ok() {
                err = w.message(RTM_NEWADDR, NLM_F_MULTI, h.seq, &|m| addr6_msg(m, a));
            }
        });
        err?;
    }
    w.done(h.seq)
}

/// struct ifaddrmsg of a request: family, prefix, interface.
fn ifaddrmsg(msg: &[u8]) -> Result<(u8, u8, u8, i32)> {
    let b = msg.get(NLMSG_HDRLEN..NLMSG_HDRLEN + IFADDRMSG_LEN).ok_or(EINVAL)?;
    Ok((b[0], b[1], b[3], i32::from_ne_bytes([b[4], b[5], b[6], b[7]])))
}

/// Linux inet_rtm_newaddr(): IFA_LOCAL (or IFA_ADDRESS) on ifa_index.
/// IFA_LOCAL, else IFA_ADDRESS, of an AF_INET6 request.
fn ip6_attr(msg: &[u8]) -> Option<Ip> {
    let at = NLMSG_HDRLEN + IFADDRMSG_LEN;
    let v = attr_value(msg, at, IFA_LOCAL).or_else(|| attr_value(msg, at, IFA_ADDRESS))?;
    let mut a = Ip::ANY;
    a.0.copy_from_slice(v.get(..16)?);
    Some(a)
}

/// Linux inet6_rtm_newaddr(): a permanent address (ip -6 addr add).
fn new_addr6(net: &Net, msg: &[u8], h: Header, prefixlen: u8, ifindex: i32) -> Result {
    let addr = ip6_attr(msg).ok_or(EINVAL)?;
    net.dev_by_index(ifindex).ok_or(ENODEV)?;
    let at = NLMSG_HDRLEN + IFADDRMSG_LEN;
    let flags = ip_attr(msg, at, IFA_FLAGS).unwrap_or_else(|| u32::from(msg[NLMSG_HDRLEN + 2]));
    let a = IfAddr6 {
        ifindex,
        addr,
        prefixlen: if prefixlen == 0 { 128 } else { prefixlen },
        scope: addrconf::scope_of(&addr),
        flags: (flags & (devinet::IFA_F_NOPREFIXROUTE | devinet::IFA_F_NODAD)) | IFA_F_PERMANENT,
        expires: None,
    };
    match addrconf::add(net, a) {
        Err(e) if e == EEXIST && h.flags & NLM_F_EXCL == 0 => Ok(()),
        r => r,
    }
}

fn new_addr(net: &Net, msg: &[u8], h: Header) -> Result {
    let (family, prefixlen, scope, ifindex) = ifaddrmsg(msg)?;
    if family == AF_INET6 {
        return new_addr6(net, msg, h, prefixlen, ifindex);
    }
    if family != AF_INET {
        return Err(EAFNOSUPPORT);
    }
    let at = NLMSG_HDRLEN + IFADDRMSG_LEN;
    let local = ip_attr(msg, at, IFA_LOCAL).or_else(|| ip_attr(msg, at, IFA_ADDRESS)).ok_or(EINVAL)?;
    net.dev_by_index(ifindex).ok_or(ENODEV)?;
    let flags = ip_attr(msg, at, IFA_FLAGS).unwrap_or_else(|| u32::from(msg[NLMSG_HDRLEN + 2]));
    let a = IfAddr {
        ifindex,
        local,
        prefixlen,
        broadcast: ip_attr(msg, at, IFA_BROADCAST).unwrap_or(0),
        scope,
        flags: (flags & devinet::IFA_F_NOPREFIXROUTE) | IFA_F_PERMANENT,
    };
    match devinet::add(net, a) {
        // Linux: an address already there is EEXIST only with NLM_F_EXCL.
        Err(e) if e == EEXIST && h.flags & NLM_F_EXCL == 0 => Ok(()),
        r => r,
    }
}

fn del_addr(net: &Net, msg: &[u8]) -> Result {
    let (family, prefixlen, _, ifindex) = ifaddrmsg(msg)?;
    if family == AF_INET6 {
        return addrconf::del(net, ifindex, ip6_attr(msg).ok_or(EINVAL)?).map(|_| ());
    }
    if family != AF_INET {
        return Err(EAFNOSUPPORT);
    }
    let at = NLMSG_HDRLEN + IFADDRMSG_LEN;
    let local = ip_attr(msg, at, IFA_LOCAL).or_else(|| ip_attr(msg, at, IFA_ADDRESS)).ok_or(EINVAL)?;
    let prefix = (prefixlen != 0).then_some(prefixlen);
    devinet::del(net, ifindex, local, prefix).map(|_| ())
}

/// struct rtmsg of a request and its attributes, as a route.
fn rtmsg(msg: &[u8]) -> Result<Route> {
    let b = msg.get(NLMSG_HDRLEN..NLMSG_HDRLEN + RTMSG_LEN).ok_or(EINVAL)?;
    if b[0] != AF_INET {
        return Err(EAFNOSUPPORT);
    }
    let at = NLMSG_HDRLEN + RTMSG_LEN;
    let table = ip_attr(msg, at, RTA_TABLE).unwrap_or(u32::from(b[4]));
    // Only the main table: policy routing has no other one yet.
    if table != RT_TABLE_MAIN && table != RT_TABLE_UNSPEC {
        return Err(EOPNOTSUPP);
    }
    if b[7] != RTN_UNICAST && b[7] != 0 {
        return Err(EOPNOTSUPP);
    }
    if b[1] > 32 {
        return Err(EINVAL);
    }
    Ok(Route {
        dest: ip_attr(msg, at, RTA_DST).unwrap_or(0),
        prefixlen: b[1],
        gateway: ip_attr(msg, at, RTA_GATEWAY).unwrap_or(0),
        oif: ip_attr(msg, at, RTA_OIF).unwrap_or(0) as i32,
        metric: ip_attr(msg, at, RTA_PRIORITY).unwrap_or(0),
        protocol: b[5],
        scope: b[6],
        prefsrc: ip_attr(msg, at, RTA_PREFSRC).unwrap_or(0),
    })
}

/// Linux inet_rtm_newroute(): a gateway or an interface is needed.
fn new_route(net: &Net, msg: &[u8], h: Header) -> Result {
    let r = rtmsg(msg)?;
    let how = if h.flags & NLM_F_REPLACE != 0 && h.flags & NLM_F_EXCL == 0 {
        Insert::Replace
    } else {
        Insert::Exclusive
    };
    fib::insert(net, r, how)
}

fn del_route(net: &Net, msg: &[u8]) -> Result {
    let r = rtmsg(msg)?;
    let has_metric = attr_value(msg, NLMSG_HDRLEN + RTMSG_LEN, RTA_PRIORITY).is_some();
    fib::delete(net, &r, has_metric).map(|_| ())
}

/// RTM_GETROUTE: the main table dumped, or the route `ip route get` asks
/// for (Linux inet_rtm_getroute(): a /32 to RTA_DST by its device).
fn get_route(net: &Net, w: &mut Writer<'_>, msg: &[u8], h: Header) -> Result {
    if is_dump(&h) {
        let family = msg.get(NLMSG_HDRLEN).copied().unwrap_or(AF_UNSPEC);
        if family == AF_UNSPEC || family == AF_INET {
            let mut err = Ok(());
            fib::each(net, |r| {
                if err.is_ok() {
                    err = w.message(RTM_NEWROUTE, NLM_F_MULTI, h.seq, &|m| route_msg(m, r));
                }
            });
            err?;
        }
        if family == AF_UNSPEC || family == AF_INET6 {
            let mut err = Ok(());
            ipv6::each_route(net, |r| {
                if err.is_ok() {
                    err = w.message(RTM_NEWROUTE, NLM_F_MULTI, h.seq, &|m| route6_msg(m, r));
                }
            });
            err?;
        }
        return w.done(h.seq);
    }
    if msg.get(NLMSG_HDRLEN) == Some(&AF_INET6) {
        return get_route6(net, w, msg, h);
    }
    let dst = ip_attr(msg, NLMSG_HDRLEN + RTMSG_LEN, RTA_DST).ok_or(EINVAL)?;
    let o = fib::output(net, dst)?;
    let r = Route {
        dest: dst,
        prefixlen: 32,
        gateway: if o.hop != dst { o.hop } else { 0 },
        oif: o.dev.get().ifindex(),
        metric: 0,
        protocol: 0,
        scope: RT_SCOPE_UNIVERSE,
        prefsrc: o.src,
    };
    w.message(RTM_NEWROUTE, 0, h.seq, &|m| route_msg(m, &r))
}

/// Linux inet6_rtm_getroute(): the /128 to RTA_DST, by the device and
/// gateway it leaves by.
fn get_route6(net: &Net, w: &mut Writer<'_>, msg: &[u8], h: Header) -> Result {
    let v = attr_value(msg, NLMSG_HDRLEN + RTMSG_LEN, RTA_DST).ok_or(EINVAL)?;
    let mut dst = Ip::ANY;
    dst.0.copy_from_slice(v.get(..16).ok_or(EINVAL)?);
    let (dev, hop) = ipv6::output(net, dst).ok_or(crate::errno::ENETUNREACH)?;
    let r = Route6 {
        dst,
        prefixlen: 128,
        oif: dev.get().ifindex(),
        gateway: if hop != dst { hop } else { Ip::ANY },
        ..Route6::default()
    };
    w.message(RTM_NEWROUTE, 0, h.seq, &|m| route6_msg(m, &r))
}

/// Linux rtnetlink_rcv_msg(): a GET (type % 4 == 2) with NLM_F_ROOT or
/// NLM_F_MATCH is a dump; on the others those bits are NLM_F_REPLACE and
/// NLM_F_EXCL.
fn is_dump(h: &Header) -> bool {
    h.kind % 4 == 2 && h.flags & NLM_F_DUMP != 0
}

fn handle(net: &Net, w: &mut Writer<'_>, msg: &[u8], h: Header) -> Result {
    // A dump may come with a bare struct rtgenmsg, one byte of family: Linux
    // takes it for the GET dumps.
    let dump = is_dump(&h);
    let need = match h.kind {
        RTM_GETLINK if !dump => IFINFOMSG_LEN,
        RTM_NEWLINK | RTM_SETLINK | RTM_DELLINK => IFINFOMSG_LEN,
        RTM_GETLINK | RTM_GETADDR => RTGENMSG_LEN,
        RTM_GETROUTE if dump => RTGENMSG_LEN,
        RTM_NEWADDR | RTM_DELADDR => IFADDRMSG_LEN,
        RTM_NEWROUTE | RTM_DELROUTE | RTM_GETROUTE => RTMSG_LEN,
        _ => return Err(EOPNOTSUPP),
    };
    if h.len < NLMSG_HDRLEN + need {
        return Err(EINVAL);
    }
    // Linux rtnetlink_rcv_msg(): changes need CAP_NET_ADMIN.
    let change = !matches!(h.kind, RTM_GETLINK | RTM_GETADDR | RTM_GETROUTE);
    if change && !net.may_admin() {
        return Err(EPERM);
    }
    let _rtnl = net::Rtnl::lock();
    match h.kind {
        RTM_GETLINK => get_link(net, w, msg, h),
        RTM_GETADDR => get_addr(net, w, msg, h),
        RTM_GETROUTE => get_route(net, w, msg, h),
        RTM_NEWLINK => new_link(net, msg, h),
        RTM_DELLINK => del_link(net, msg),
        RTM_SETLINK => set_link(net, msg),
        RTM_NEWADDR => new_addr(net, msg, h),
        RTM_DELADDR => del_addr(net, msg),
        RTM_NEWROUTE => new_route(net, msg, h),
        _ => del_route(net, msg),
    }
}

/// Answer every request in `req` from port `portid` into `sink`.
pub(crate) fn rcv(net: &Net, req: &[u8], portid: u32, scratch: &mut [u8], sink: &Sink) {
    crate::nlmsg::rcv(req, portid, scratch, sink, &|w, msg, h| handle(net, w, msg, h), is_dump);
}

