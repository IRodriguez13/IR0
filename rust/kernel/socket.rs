// SPDX-License-Identifier: GPL-3.0-only
//! Inet sockets: the C socket layer (net/socket_sys.c) and a family in
//! Rust meet here. A protocol implements [`Proto`]; this module allocates
//! its `struct socket`, builds the `struct proto_ops` table of trampolines,
//! and turns `struct sock_msg`, `union sock_kaddr` and the option buffers
//! into safe views. net/{inet,raw_sock,udp_sock,tcp_sock}.rs never touch C.

use core::ffi::{c_int, c_uint, c_void};
use core::mem::{align_of, size_of};
use core::ptr::NonNull;

use crate::bindings;
pub use crate::bindings::{TCP_SYSCTL_KEEPALIVE_INTVL, TCP_SYSCTL_KEEPALIVE_PROBES, TCP_SYSCTL_KEEPALIVE_TIME};
pub use crate::bindings::{TCP_SYSCTL_ORPHAN_RETRIES, TCP_SYSCTL_RETRIES2, TCP_SYSCTL_SYN_RETRIES};
use crate::net::{Net, NetId};
use crate::errno::{from_c, Errno, Result, EFAULT, EINVAL, ENOMEM, ENOPROTOOPT, EOPNOTSUPP};
use crate::heap::KVec;
use crate::sync::SpinLock;

pub const AF_UNSPEC: u16 = bindings::AF_UNSPEC as u16;
pub const AF_INET: u16 = bindings::AF_INET as u16;
pub const AF_INET6: u16 = bindings::AF_INET6 as u16;
pub const SOCK_STREAM: i32 = bindings::SOCK_STREAM as i32;
pub const SOCK_DGRAM: i32 = bindings::SOCK_DGRAM as i32;
pub const SOCK_RAW: i32 = bindings::SOCK_RAW as i32;
pub const IPPROTO_IP: i32 = bindings::IPPROTO_IP as i32;
pub const IPPROTO_ICMP: i32 = bindings::IPPROTO_ICMP as i32;
pub const IPPROTO_TCP: i32 = bindings::IPPROTO_TCP as i32;
pub const IPPROTO_UDP: i32 = bindings::IPPROTO_UDP as i32;
pub const IPPROTO_RAW: i32 = bindings::IPPROTO_RAW as i32;
pub const SOL_SOCKET: i32 = bindings::SOL_SOCKET as i32;
pub const SO_BINDTODEVICE: i32 = bindings::SO_BINDTODEVICE as i32;
pub const SO_ATTACH_FILTER: i32 = bindings::SO_ATTACH_FILTER as i32;
pub const SO_DETACH_FILTER: i32 = bindings::SO_DETACH_FILTER as i32;
pub const SO_LOCK_FILTER: i32 = bindings::SO_LOCK_FILTER as i32;
pub const IP_TTL: i32 = bindings::IP_TTL as i32;
pub const IP_HDRINCL: i32 = bindings::IP_HDRINCL as i32;
pub const IP_MULTICAST_IF: i32 = bindings::IP_MULTICAST_IF as i32;
pub const IP_MULTICAST_TTL: i32 = bindings::IP_MULTICAST_TTL as i32;
pub const IP_MULTICAST_LOOP: i32 = bindings::IP_MULTICAST_LOOP as i32;
pub const IP_MULTICAST_ALL: i32 = bindings::IP_MULTICAST_ALL as i32;
pub const IP_ADD_MEMBERSHIP: i32 = bindings::IP_ADD_MEMBERSHIP as i32;
pub const IP_DROP_MEMBERSHIP: i32 = bindings::IP_DROP_MEMBERSHIP as i32;
pub const IPV6_MULTICAST_IF: i32 = bindings::IPV6_MULTICAST_IF as i32;
pub const IPV6_MULTICAST_HOPS: i32 = bindings::IPV6_MULTICAST_HOPS as i32;
pub const IPV6_MULTICAST_LOOP: i32 = bindings::IPV6_MULTICAST_LOOP as i32;
pub const IPV6_MULTICAST_ALL: i32 = bindings::IPV6_MULTICAST_ALL as i32;
pub const IPV6_JOIN_GROUP: i32 = bindings::IPV6_JOIN_GROUP as i32;
pub const IPV6_LEAVE_GROUP: i32 = bindings::IPV6_LEAVE_GROUP as i32;
pub const IP_RECVERR: i32 = bindings::IP_RECVERR as i32;
pub const IP_TOS: i32 = bindings::IP_TOS as i32;
pub const IP_PKTINFO: i32 = bindings::IP_PKTINFO as i32;
pub const IP_MTU_DISCOVER: i32 = bindings::IP_MTU_DISCOVER as i32;
pub const IP_RECVTOS: i32 = bindings::IP_RECVTOS as i32;
pub const IPPROTO_IPV6: i32 = bindings::IPPROTO_IPV6 as i32;
pub const IPV6_UNICAST_HOPS: i32 = bindings::IPV6_UNICAST_HOPS as i32;
pub const IPV6_MTU_DISCOVER: i32 = bindings::IPV6_MTU_DISCOVER as i32;
pub const IPV6_RECVERR: i32 = bindings::IPV6_RECVERR as i32;
pub const IPV6_V6ONLY: i32 = bindings::IPV6_V6ONLY as i32;
pub const IPV6_TCLASS: i32 = bindings::IPV6_TCLASS as i32;
pub const IPV6_RECVPKTINFO: i32 = bindings::IPV6_RECVPKTINFO as i32;
pub const IPV6_PKTINFO: i32 = bindings::IPV6_PKTINFO as i32;
pub const IPV6_MTU: i32 = bindings::IPV6_MTU as i32;
pub const IPV6_DONTFRAG: i32 = bindings::IPV6_DONTFRAG as i32;
pub const IPV6_RECVHOPLIMIT: i32 = bindings::IPV6_RECVHOPLIMIT as i32;
pub const IPV6_HOPLIMIT: i32 = bindings::IPV6_HOPLIMIT as i32;
pub const IPV6_RECVTCLASS: i32 = bindings::IPV6_RECVTCLASS as i32;
pub const IP_RECVTTL: i32 = bindings::IP_RECVTTL as i32;
pub const IP_PMTUDISC_DONT: u8 = bindings::IP_PMTUDISC_DONT as u8;
pub const IP_PMTUDISC_WANT: u8 = bindings::IP_PMTUDISC_WANT as u8;
pub const IP_PMTUDISC_DO: u8 = bindings::IP_PMTUDISC_DO as u8;
pub const IP_PMTUDISC_PROBE: u8 = bindings::IP_PMTUDISC_PROBE as u8;
pub const IP_PMTUDISC_OMIT: u8 = bindings::IP_PMTUDISC_OMIT as u8;

/// poll(2) bits a protocol reports.
pub const POLLERR: u32 = bindings::POLLERR;
pub const POLLHUP: u32 = bindings::POLLHUP;
pub const POLLRDHUP: u32 = bindings::POLLRDHUP;
pub const POLL_READABLE: u32 = bindings::POLL_READABLE;
pub const POLL_WRITABLE: u32 = bindings::POLL_WRITABLE;
/// A device without an interrupt line is polled while someone waits.
pub const POLL_BUSY_LOOP: u32 = bindings::POLL_BUSY_LOOP;

/// SHUT_RD / SHUT_WR / SHUT_RDWR + 1, as bits.
pub const SHUT_RCV: u8 = 1;
pub const SHUT_SEND: u8 = 2;
pub const SHUT_BOTH: u8 = SHUT_RCV | SHUT_SEND;

/// An IPv4 address (network order, as on the wire) and a port (host order).
#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
pub struct InetAddr {
    pub addr: u32,
    pub port: u16,
}

/// An IPv6 address (as on the wire) and a port (host order): what a
/// sockaddr_in6 holds.
#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
pub struct Inet6Addr {
    pub addr: [u8; 16],
    pub port: u16,
    pub flowinfo: u32,
    pub scope_id: u32,
}

/// Linux struct sockaddr_in6, and the RFC 2133 one without sin6_scope_id
/// that ipv6 still takes.
const SIN6_LEN: usize = 28;
const SIN6_LEN_RFC2133: usize = 24;

/// The address a call gave (bind, connect, sendto): kernel memory, `len`
/// bytes the caller passed.
pub struct Addr<'a> {
    raw: &'a bindings::sock_kaddr,
    len: usize,
}

impl Addr<'_> {
    /// sa_family, when the caller gave at least that much.
    pub fn family(&self) -> Option<u16> {
        // SAFETY: every member of the union starts with the family; the
        // union is fully initialized by move_addr_to_kernel().
        (self.len >= 2).then(|| unsafe { self.raw.sa.sa_family })
    }

    /// The bytes the caller gave, at most the size of the kernel copy.
    pub fn bytes(&self) -> &[u8] {
        // SAFETY: raw is the byte view of the union, fully initialized by
        // move_addr_to_kernel().
        let raw = unsafe { &self.raw.raw };
        &raw[..self.len.min(raw.len())]
    }

    /// Linux inet: shorter than sockaddr_in is EINVAL, another family
    /// EAFNOSUPPORT.
    pub fn inet(&self) -> Result<InetAddr> {
        if self.len < size_of::<bindings::sockaddr_in>() {
            return Err(EINVAL);
        }
        // SAFETY: as in family(); the sin member is plain integers.
        let sin = unsafe { self.raw.sin };
        if sin.sin_family != AF_INET {
            return Err(crate::errno::EAFNOSUPPORT);
        }
        Ok(InetAddr { addr: sin.sin_addr, port: u16::from_be(sin.sin_port) })
    }

    /// Linux inet6_bind(), tcp_v6_connect(): shorter than the RFC 2133
    /// sockaddr_in6 is EINVAL, another family EAFNOSUPPORT.
    pub fn inet6(&self) -> Result<Inet6Addr> {
        let b = self.bytes();
        if b.len() < SIN6_LEN_RFC2133 {
            return Err(EINVAL);
        }
        if self.family() != Some(AF_INET6) {
            return Err(crate::errno::EAFNOSUPPORT);
        }
        let word = |at: usize| u32::from_ne_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]]);
        let mut addr = [0u8; 16];
        addr.copy_from_slice(&b[8..24]);
        Ok(Inet6Addr {
            addr,
            port: u16::from_be_bytes([b[2], b[3]]),
            flowinfo: word(4),
            scope_id: if b.len() >= SIN6_LEN { word(24) } else { 0 },
        })
    }
}

/// The address type of a family: parsed from what a call gives, written
/// into what getsockname(2) and recvfrom(2) return.
pub trait SockName: Sized {
    const FAMILY: u16;
    fn parse(a: &Addr<'_>) -> Result<Self>;
    /// Writes the address at the start of `out`; its length.
    fn fill(&self, out: &mut [u8]) -> usize;
}

impl SockName for InetAddr {
    const FAMILY: u16 = AF_INET;

    fn parse(a: &Addr<'_>) -> Result<Self> {
        a.inet()
    }

    fn fill(&self, out: &mut [u8]) -> usize {
        let n = size_of::<bindings::sockaddr_in>();
        out[..n].fill(0);
        out[0..2].copy_from_slice(&AF_INET.to_ne_bytes());
        out[2..4].copy_from_slice(&self.port.to_be_bytes());
        out[4..8].copy_from_slice(&self.addr.to_ne_bytes());
        n
    }
}

impl SockName for Inet6Addr {
    const FAMILY: u16 = AF_INET6;

    fn parse(a: &Addr<'_>) -> Result<Self> {
        a.inet6()
    }

    fn fill(&self, out: &mut [u8]) -> usize {
        out[..SIN6_LEN].fill(0);
        out[0..2].copy_from_slice(&AF_INET6.to_ne_bytes());
        out[2..4].copy_from_slice(&self.port.to_be_bytes());
        out[4..8].copy_from_slice(&self.flowinfo.to_ne_bytes());
        out[8..24].copy_from_slice(&self.addr);
        out[24..28].copy_from_slice(&self.scope_id.to_ne_bytes());
        SIN6_LEN
    }
}

fn fill_name<N: SockName>(out: &mut bindings::sock_kaddr, a: &N) -> c_int {
    // SAFETY: an all-zero union is valid; its byte view is written.
    *out = unsafe { core::mem::zeroed() };
    // SAFETY: raw is a plain byte array member.
    a.fill(unsafe { &mut out.raw }) as c_int
}

/// Wakes the waiters of one socket (Linux sk_data_ready, sk_write_space,
/// sk_state_change): what poll(2), select(2), epoll and its blocking calls
/// sleep on. A protocol keeps a copy with the state that changes (a TCP
/// connection, a listener) and wakes it when that does. A copy never keeps
/// its socket: once the socket is released, it wakes nobody.
#[derive(Clone, Copy, PartialEq, Eq)]
pub struct Waker {
    slot: u32,
    gen: u32,
}

/// No slot: the end of the free list.
const NO_SLOT: u32 = u32::MAX;

/// The socket of one Waker.
struct WakeSlot {
    /// Null while reserved for a socket not made yet, or free.
    sock: *mut bindings::socket,
    /// Bumped when the slot is freed: older copies no longer match.
    gen: u32,
    /// The next free slot, while this one is free.
    next: u32,
}

// SAFETY: sock is followed only with WAKERS held, and a socket leaves its
// slot, under WAKERS, before it is freed (t_release).
unsafe impl Send for WakeSlot {}

struct Wakers {
    slots: KVec<WakeSlot>,
    free: u32,
}

/// A leaf: a wake takes only the socket's wait-queue lock under it.
static WAKERS: SpinLock<Wakers> = SpinLock::new_leaf(Wakers { slots: KVec::new(), free: NO_SLOT });

impl Waker {
    /// A slot for a socket about to be made (attach() names it).
    fn new() -> Result<Self> {
        let mut w = WAKERS.lock();
        let i = w.free;
        if let Some(s) = w.slots.get_mut(i as usize) {
            let (gen, next) = (s.gen, s.next);
            w.free = next;
            return Ok(Self { slot: i, gen });
        }
        let i = u32::try_from(w.slots.len()).map_err(|_| ENOMEM)?;
        w.slots.push(WakeSlot { sock: core::ptr::null_mut(), gen: 0, next: NO_SLOT })?;
        Ok(Self { slot: i, gen: 0 })
    }

    fn attach(self, sock: *mut bindings::socket) {
        let mut w = WAKERS.lock();
        if let Some(s) = w.slots.get_mut(self.slot as usize).filter(|s| s.gen == self.gen) {
            s.sock = sock;
        }
    }

    /// The socket goes: no copy reaches it from now on.
    fn retire(self) {
        let mut w = WAKERS.lock();
        let free = w.free;
        if let Some(s) = w.slots.get_mut(self.slot as usize).filter(|s| s.gen == self.gen) {
            s.sock = core::ptr::null_mut();
            s.gen = s.gen.wrapping_add(1);
            s.next = free;
            w.free = self.slot;
        }
    }

    /// Wake every task that polls or blocks on the socket (Linux
    /// wake_up_interruptible_poll() on sk_wq). Task context or not.
    pub fn wake(self) {
        let w = WAKERS.lock();
        let Some(s) = w.slots.get(self.slot as usize).filter(|s| s.gen == self.gen) else {
            return;
        };
        if s.sock.is_null() {
            return;
        }
        // SAFETY: a socket in its slot is live (retire() runs before it is
        // freed, under this lock); __wake_up() takes the queue's own lock.
        unsafe { bindings::__wake_up(core::ptr::addr_of_mut!((*s.sock).wq), 0) }
    }
}

/// The C socket a call is about: what the socket layer keeps for every
/// family (options it handles itself).
pub struct Socket {
    raw: NonNull<bindings::socket>,
    waker: Waker,
}

impl Socket {
    fn raw(&self) -> &bindings::socket {
        // SAFETY: the socket layer passes a live socket for the call.
        unsafe { self.raw.as_ref() }
    }

    /// What wakes this socket's waiters.
    pub fn waker(&self) -> Waker {
        self.waker
    }

    pub fn reuseaddr(&self) -> bool {
        self.raw().reuseaddr != 0
    }

    /// The namespace it was made in.
    pub fn net(&self) -> &Net {
        // SAFETY: the socket holds it.
        unsafe { Net::from_raw(self.raw().net) }
    }

    /// Its inode number (Linux sockfs), what /proc/net shows.
    pub fn ino(&self) -> u64 {
        self.raw().ino as u64
    }

    /// When a blocking send or connect gives up (SO_SNDTIMEO), or 0.
    pub fn send_deadline(&self) -> u64 {
        // SAFETY: plain arithmetic on the clock.
        unsafe { bindings::sock_deadline(self.raw().sndtimeo_ms) }
    }
}

/// One sendmsg/recvmsg: the data (an iov_iter over user or kernel
/// memory), the name and the flags.
pub struct Msg<'a> {
    raw: &'a mut bindings::sock_msg,
}

impl Msg<'_> {
    /// Bytes left in the buffers.
    pub fn len(&self) -> usize {
        self.raw.iter.count
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    fn has(&self, flag: u32) -> bool {
        self.raw.flags as u32 & flag != 0
    }

    pub fn peek(&self) -> bool {
        self.has(bindings::MSG_PEEK)
    }

    /// MSG_TRUNC: a datagram receive reports its whole length.
    pub fn want_full_len(&self) -> bool {
        self.has(bindings::MSG_TRUNC)
    }

    pub fn dontwait(&self) -> bool {
        self.has(bindings::MSG_DONTWAIT)
    }

    /// The destination sendto() named, if any.
    pub fn dest<N: SockName>(&self) -> Result<Option<N>> {
        if self.raw.namelen == 0 {
            return Ok(None);
        }
        N::parse(&Addr { raw: &self.raw.name, len: self.raw.namelen as usize }).map(Some)
    }

    /// The address sendto() named, if any, for a family to parse.
    pub fn name(&self) -> Option<Addr<'_>> {
        (self.raw.namelen != 0).then(|| Addr { raw: &self.raw.name, len: self.raw.namelen as usize })
    }

    /// Where a received datagram came from.
    pub fn set_source<N: SockName>(&mut self, a: &N) {
        self.raw.namelen = fill_name(&mut self.raw.name, a) as bindings::socklen_t;
    }

    /// The datagram did not fit (MSG_TRUNC in msg_flags).
    pub fn set_truncated(&mut self) {
        self.raw.out_flags |= bindings::MSG_TRUNC as c_int;
    }

    /// Fill `buf` from the buffers, which move past it. EFAULT when they
    /// do not hold that much readable memory.
    pub fn read(&mut self, buf: &mut [u8]) -> Result {
        // SAFETY: buf is valid for writes of its length; the iterator is
        // the caller's and copy_from_iter() checks the user memory.
        let n = unsafe { bindings::copy_from_iter(buf.as_mut_ptr().cast(), buf.len(), &mut self.raw.iter) };
        if n == buf.len() { Ok(()) } else { Err(EFAULT) }
    }

    /// As read(), but the buffers stay where they are (a stream send
    /// takes only what the connection accepts: advance() then).
    pub fn read_ahead(&self, buf: &mut [u8]) -> Result {
        let mut it = self.raw.iter;
        // SAFETY: as in read(), on a copy of the iterator.
        let n = unsafe { bindings::copy_from_iter(buf.as_mut_ptr().cast(), buf.len(), &mut it) };
        if n == buf.len() { Ok(()) } else { Err(EFAULT) }
    }

    pub fn advance(&mut self, n: usize) {
        // SAFETY: n is at most what read_ahead() copied.
        unsafe { bindings::iov_iter_advance(&mut self.raw.iter, n) }
    }

    /// The control messages of sendmsg(2), in order (Linux
    /// for_each_cmsghdr()); the socket layer checked their lengths.
    pub fn cmsgs(&self) -> Cmsgs<'_> {
        let buf = if self.raw.control.is_null() {
            &[][..]
        } else {
            // SAFETY: control is the socket layer's kernel copy of
            // controllen bytes, alive for the call.
            unsafe { core::slice::from_raw_parts(self.raw.control.cast::<u8>(), self.raw.controllen) }
        };
        Cmsgs { buf }
    }

    /// A control message for the caller of recvmsg(2) (Linux put_cmsg()):
    /// cut, with MSG_CTRUNC, when it does not fit; nothing without a buffer.
    pub fn put_cmsg(&mut self, level: i32, kind: i32, data: &[u8]) -> Result {
        // SAFETY: data is valid for reads of its length; put_cmsg() checks
        // the caller's control buffer.
        from_c(unsafe { bindings::put_cmsg(&mut *self.raw, level, kind, data.len(), data.as_ptr().cast()) })
    }

    /// Copy `data` into the buffers. EFAULT when they are not writable.
    pub fn write(&mut self, data: &[u8]) -> Result {
        // SAFETY: data is valid for reads; copy_to_iter() checks the user
        // memory.
        let n = unsafe { bindings::copy_to_iter(data.as_ptr().cast(), data.len(), &mut self.raw.iter) };
        if n == data.len() { Ok(()) } else { Err(EFAULT) }
    }
}

/// One control message of sendmsg(2): its level, type and data.
pub struct Cmsg<'a> {
    pub level: i32,
    pub kind: i32,
    pub data: &'a [u8],
}

/// The control messages of a sendmsg(2): struct cmsghdr (a size_t length,
/// then level and type) and data, each aligned to a size_t.
pub struct Cmsgs<'a> {
    buf: &'a [u8],
}

/// Linux CMSG_ALIGN().
const fn cmsg_align(len: usize) -> usize {
    (len + size_of::<usize>() - 1) & !(size_of::<usize>() - 1)
}

impl<'a> Iterator for Cmsgs<'a> {
    type Item = Cmsg<'a>;

    fn next(&mut self) -> Option<Cmsg<'a>> {
        const WORD: usize = size_of::<usize>();
        let hdr = cmsg_align(WORD + 8);
        let b = self.buf;
        if b.len() < hdr {
            return None;
        }
        let mut len_bytes = [0u8; WORD];
        len_bytes.copy_from_slice(&b[..WORD]);
        let len = usize::from_ne_bytes(len_bytes);
        if len < hdr || len > b.len() {
            return None;
        }
        let int = |at: usize| i32::from_ne_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]]);
        let msg = Cmsg { level: int(WORD), kind: int(WORD + 4), data: &b[hdr..len] };
        self.buf = &b[cmsg_align(len).min(b.len())..];
        Some(msg)
    }
}

/// /proc/net/{tcp,udp,raw}{,6}: one row.
#[derive(Clone, Copy, Default)]
pub struct InetSnap {
    pub local: crate::inet::Endpoint,
    pub remote: crate::inet::Endpoint,
    /// Linux TCP_* state.
    pub state: u8,
    pub ino: u64,
}

/// The current task's effective group, or one of its supplementary ones,
/// is within `low..=high` (Linux ping_init_sock()).
pub fn current_in_groups(low: u32, high: u32) -> bool {
    let within = |g: bindings::gid_t| low <= g && g <= high;
    // SAFETY: the current task's credentials stay valid for the call; its
    // supplementary groups are `ngroups` entries at `groups`.
    unsafe {
        let Some(cred) = bindings::ir0_current_cred().as_ref() else {
            return false;
        };
        if within(cred.egid) {
            return true;
        }
        let n = usize::try_from(cred.ngroups).unwrap_or(0);
        !cred.groups.is_null() && n != 0 && core::slice::from_raw_parts(cred.groups, n).iter().any(|&g| within(g))
    }
}

/// Sleep until `ready()` says so, a signal, or `deadline` (0: none). A
/// protocol's blocking call (connect) waits here, woken by `sock`'s
/// Waker; `ready` takes no lock it holds. ready sets its argument when the
/// event comes from a device that is polled, not interrupt driven
/// (net::poll_devices()): it is then looked at every tick.
pub fn wait<F: FnMut(&mut bool) -> bool>(sock: &Socket, deadline: u64, mut ready: F) -> Result {
    extern "C" fn trampoline<F: FnMut(&mut bool) -> bool>(
        arg: *mut c_void,
        pt: *mut bindings::poll_table,
    ) -> c_int {
        // SAFETY: arg is the &mut F below, alive for sock_wait().
        let f = unsafe { &mut *arg.cast::<F>() };
        let mut b = false;
        let done = f(&mut b);
        if b {
            // SAFETY: pt is poll_wait_until()'s table, never NULL.
            unsafe { (*pt).busy = 1 };
        }
        c_int::from(done)
    }
    let arg = (&mut ready as *mut F).cast::<c_void>();
    // SAFETY: the socket is live for the call, the trampoline matches
    // poll_ready_t and arg outlives the call.
    from_c(unsafe { bindings::sock_wait(sock.raw.as_ptr(), Some(trampoline::<F>), arg, deadline) })
}

/// A socket protocol: the state of one socket is `Self`, kept next to its
/// `struct socket`. A call never runs at the same time as release().
pub trait Proto: Sized + Send + Sync {
    /// The family's address (sockaddr_in, sockaddr_ll).
    type Name: SockName;

    /// Close: the last reference to the socket went.
    fn release(self);

    fn bind(&self, _sock: &Socket, _addr: &Addr<'_>) -> Result {
        Err(EOPNOTSUPP)
    }

    fn connect(&self, _sock: &Socket, _addr: &Addr<'_>, _nonblock: bool) -> Result {
        Err(EOPNOTSUPP)
    }

    fn listen(&self, _sock: &Socket, _backlog: i32) -> Result {
        Err(EOPNOTSUPP)
    }

    /// A connection to accept, or EAGAIN; `waker` wakes the socket it
    /// gets.
    fn accept(&self, _sock: &Socket, _waker: Waker) -> Result<Self> {
        Err(EOPNOTSUPP)
    }

    /// This end's name, or the peer's.
    fn getname(&self, sock: &Socket, peer: bool) -> Result<Self::Name>;

    /// how: SHUT_RD 0, SHUT_WR 1, SHUT_RDWR 2.
    fn shutdown(&self, _sock: &Socket, _how: i32) -> Result {
        Err(EOPNOTSUPP)
    }

    /// Bytes taken (a datagram: all of it), or EAGAIN when the caller is to
    /// wait for POLLOUT.
    fn sendmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize>;

    /// Bytes received (MSG_TRUNC: the datagram's length), 0 at end of
    /// stream, or EAGAIN when the caller is to wait for POLLIN.
    fn recvmsg(&self, sock: &Socket, msg: &mut Msg<'_>) -> Result<usize>;

    fn poll(&self, sock: &Socket) -> u32;

    /// SO_ERROR: the pending error, taken.
    fn take_error(&self, _sock: &Socket) -> Option<Errno> {
        None
    }

    /// FIONREAD.
    fn readable(&self, _sock: &Socket) -> usize {
        0
    }

    fn setsockopt(&self, _sock: &Socket, _level: i32, _name: i32, _val: &[u8]) -> Result {
        Err(ENOPROTOOPT)
    }

    /// SO_KEEPALIVE went on or off.
    fn keepalive(&self, _sock: &Socket, _on: bool) {}

    /// Writes the value at the start of `out`; its length.
    fn getsockopt(&self, _sock: &Socket, _level: i32, _name: i32, _out: &mut [u8]) -> Result<usize> {
        Err(ENOPROTOOPT)
    }
}

/// The C socket and the protocol's state, in one kmalloc block: the socket
/// first, so a `struct socket *` is the block.
#[repr(C)]
struct SockBox<P> {
    sock: bindings::socket,
    waker: Waker,
    proto: P,
}

/// kmalloc() blocks are 16-byte aligned.
const KMALLOC_ALIGN: usize = 16;

/// The socket of `proto`, which `waker` (Waker::new()) wakes from now on.
fn sockbox_new<P: Proto>(net: &Net, ops: &'static bindings::proto_ops, kind: i32, protocol: i32, waker: Waker, proto: P) -> Result<*mut bindings::socket> {
    if align_of::<SockBox<P>>() > KMALLOC_ALIGN {
        proto.release();
        return Err(EINVAL);
    }
    // SAFETY: kmalloc takes any size and returns NULL or a block.
    let raw = unsafe { bindings::kmalloc(size_of::<SockBox<P>>()) }.cast::<SockBox<P>>();
    let Some(ptr) = NonNull::new(raw) else {
        proto.release();
        return Err(ENOMEM);
    };
    // SAFETY: an all-zero socket is what the C families start from
    // (memset); the block is written once, whole.
    let mut sock: bindings::socket = unsafe { core::mem::zeroed() };
    // SAFETY: sock is a valid, exclusively borrowed socket; an empty queue
    // has no pointer into itself, so it may move into the box below.
    unsafe { bindings::sock_init(net.raw(), &mut sock, ops, kind, protocol) };
    // SAFETY: the block is large and aligned enough (checked above).
    unsafe { ptr.as_ptr().write(SockBox { sock, waker, proto }) };
    waker.attach(ptr.as_ptr().cast());
    Ok(ptr.as_ptr().cast())
}

/// The protocol state behind a socket of `P`'s table.
///
/// # Safety
/// `sock` is a live socket that sockbox_new::<P>() made.
unsafe fn proto_of<'a, P: Proto>(sock: *mut bindings::socket) -> (&'a P, Socket) {
    // SAFETY: by the contract, sock is the start of a live SockBox<P>.
    let b = unsafe { &*sock.cast::<SockBox<P>>() };
    // SAFETY: non-null by the contract.
    let raw = unsafe { NonNull::new_unchecked(sock) };
    (&b.proto, Socket { raw, waker: b.waker })
}

fn ret(r: Result) -> c_int {
    crate::errno::to_c(r)
}

fn ret_len(r: Result<usize>) -> isize {
    match r {
        Ok(n) => n as isize,
        Err(e) => e.to_c() as isize,
    }
}

// The trampolines: the socket layer calls them with a live socket of the
// table they are in (sockbox_new() put it there), and the pointers it
// passes valid for the call.

extern "C" fn t_release<P: Proto>(sock: *mut bindings::socket) {
    // SAFETY: release is the last call: the socket leaves its Waker, the
    // state is moved out once, then the block freed.
    unsafe {
        let b = sock.cast::<SockBox<P>>();
        (*b).waker.retire();
        let proto = core::ptr::addr_of_mut!((*b).proto).read();
        proto.release();
        bindings::sock_fini(sock);
        bindings::ir0_rust_kfree(b.cast());
    }
}

extern "C" fn t_bind<P: Proto>(sock: *mut bindings::socket, addr: *const bindings::sock_kaddr, len: bindings::socklen_t) -> c_int {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    // SAFETY: addr is the socket layer's kernel copy.
    let a = Addr { raw: unsafe { &*addr }, len: len as usize };
    ret(p.bind(&s, &a))
}

extern "C" fn t_connect<P: Proto>(sock: *mut bindings::socket, addr: *const bindings::sock_kaddr, len: bindings::socklen_t, nonblock: c_int) -> c_int {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    // SAFETY: as in t_bind.
    let a = Addr { raw: unsafe { &*addr }, len: len as usize };
    ret(p.connect(&s, &a, nonblock != 0))
}

extern "C" fn t_listen<P: Proto>(sock: *mut bindings::socket, backlog: c_int) -> c_int {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    ret(p.listen(&s, backlog))
}

extern "C" fn t_accept<P: Proto>(sock: *mut bindings::socket, newsock: *mut *mut bindings::socket) -> c_int {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    let waker = match Waker::new() {
        Ok(w) => w,
        Err(e) => return e.to_c(),
    };
    let child = match p.accept(&s, waker) {
        Ok(c) => c,
        Err(e) => {
            waker.retire();
            return e.to_c();
        }
    };
    let raw = s.raw();
    // SAFETY: the listener's ops table is 'static (a family's table).
    let ops = unsafe { &*raw.ops };
    match sockbox_new(s.net(), ops, raw.type_, raw.protocol, waker, child) {
        Ok(n) => {
            // SAFETY: newsock is the socket layer's out pointer; the new
            // socket keeps the listener's socket flags (Linux
            // sk_clone_lock() copies sk_flags; inet_accept()).
            unsafe {
                (*n).reuseaddr = raw.reuseaddr;
                (*n).keepalive = raw.keepalive;
                (*n).oobinline = raw.oobinline;
                (*n).linger_on = raw.linger_on;
                (*n).linger_secs = raw.linger_secs;
                *newsock = n;
            }
            0
        }
        Err(e) => {
            waker.retire();
            e.to_c()
        }
    }
}

extern "C" fn t_getname<P: Proto>(sock: *mut bindings::socket, addr: *mut bindings::sock_kaddr, peer: c_int) -> c_int {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    match p.getname(&s, peer != 0) {
        // SAFETY: addr is the socket layer's kernel buffer.
        Ok(a) => fill_name(unsafe { &mut *addr }, &a),
        Err(e) => e.to_c(),
    }
}

extern "C" fn t_shutdown<P: Proto>(sock: *mut bindings::socket, how: c_int) -> c_int {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    ret(p.shutdown(&s, how))
}

extern "C" fn t_sendmsg<P: Proto>(sock: *mut bindings::socket, msg: *mut bindings::sock_msg) -> isize {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    // SAFETY: msg is the socket layer's, for this call only.
    let mut m = Msg { raw: unsafe { &mut *msg } };
    ret_len(p.sendmsg(&s, &mut m))
}

extern "C" fn t_recvmsg<P: Proto>(sock: *mut bindings::socket, msg: *mut bindings::sock_msg) -> isize {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    // SAFETY: as in t_sendmsg.
    let mut m = Msg { raw: unsafe { &mut *msg } };
    ret_len(p.recvmsg(&s, &mut m))
}

extern "C" fn t_poll<P: Proto>(sock: *mut bindings::socket) -> c_uint {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    p.poll(&s)
}

extern "C" fn t_take_error<P: Proto>(sock: *mut bindings::socket) -> c_int {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    p.take_error(&s).map_or(0, |e| -e.to_c())
}

extern "C" fn t_readable<P: Proto>(sock: *mut bindings::socket) -> c_int {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    p.readable(&s).min(c_int::MAX as usize) as c_int
}

extern "C" fn t_setsockopt<P: Proto>(sock: *mut bindings::socket, level: c_int, name: c_int, val: *const c_void, len: bindings::socklen_t) -> c_int {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    let n = (len as usize).min(bindings::SOCK_OPTVAL_MAX as usize);
    let v = if n == 0 || val.is_null() {
        &[][..]
    } else {
        // SAFETY: the socket layer copied the value into kernel memory, at
        // most SOCK_OPTVAL_MAX bytes.
        unsafe { core::slice::from_raw_parts(val.cast::<u8>(), n) }
    };
    ret(p.setsockopt(&s, level, name, v))
}

extern "C" fn t_keepalive<P: Proto>(sock: *mut bindings::socket, on: c_int) {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    p.keepalive(&s, on != 0);
}

extern "C" fn t_getsockopt<P: Proto>(sock: *mut bindings::socket, level: c_int, name: c_int, val: *mut c_void, len: *mut bindings::socklen_t) -> c_int {
    // SAFETY: see above.
    let (p, s) = unsafe { proto_of::<P>(sock) };
    let mut buf = [0u8; bindings::SOCK_OPTVAL_MAX as usize];
    match p.getsockopt(&s, level, name, &mut buf) {
        Ok(n) => {
            // SAFETY: *len is the room the socket layer has at val (a
            // kernel buffer of SOCK_OPTVAL_MAX bytes).
            unsafe {
                let room = (*len as usize).min(n).min(buf.len());
                core::ptr::copy_nonoverlapping(buf.as_ptr(), val.cast::<u8>(), room);
                *len = room as bindings::socklen_t;
            }
            0
        }
        Err(e) => e.to_c(),
    }
}

/// The `struct proto_ops` of `P`. ioctl stays NULL: FIONREAD (readable)
/// and the netdevice(7) requests are the socket layer's.
struct Ops(bindings::proto_ops);

const fn ops<P: Proto>() -> Ops {
    Ops(bindings::proto_ops {
        family: P::Name::FAMILY as c_int,
        release: Some(t_release::<P>),
        bind: Some(t_bind::<P>),
        connect: Some(t_connect::<P>),
        listen: Some(t_listen::<P>),
        accept: Some(t_accept::<P>),
        socketpair: None,
        getname: Some(t_getname::<P>),
        shutdown: Some(t_shutdown::<P>),
        sendmsg: Some(t_sendmsg::<P>),
        recvmsg: Some(t_recvmsg::<P>),
        poll: Some(t_poll::<P>),
        take_error: Some(t_take_error::<P>),
        readable: Some(t_readable::<P>),
        setsockopt: Some(t_setsockopt::<P>),
        getsockopt: Some(t_getsockopt::<P>),
        keepalive: Some(t_keepalive::<P>),
        ioctl: None,
    })
}

/// A new socket of `P` for socket(2): `make` builds its state, given what
/// wakes it.
fn create<P: Proto>(ops: &'static Ops, kind: i32, protocol: i32, make: impl FnOnce(&Net, Waker) -> Result<P>, res: *mut *mut bindings::socket) -> c_int {
    let waker = match Waker::new() {
        Ok(w) => w,
        Err(e) => return e.to_c(),
    };
    let net = Net::current();
    match make(&net, waker).and_then(|p| sockbox_new(&net, &ops.0, kind, protocol, waker, p)) {
        Ok(s) => {
            // SAFETY: res is the socket layer's out pointer.
            unsafe { *res = s };
            0
        }
        Err(e) => {
            waker.retire();
            e.to_c()
        }
    }
}

/// A walk of /proc/net: `cb` for each row until it returns nonzero.
type WalkCb = Option<unsafe extern "C" fn(*const bindings::sock_inet_snap, *mut c_void) -> c_int>;

fn walk_row(cb: WalkCb, ctx: *mut c_void, s: &InetSnap) -> i32 {
    let Some(cb) = cb else { return 0 };
    let row = bindings::sock_inet_snap {
        local_ip: s.local.ip.0,
        local_port: s.local.port,
        rem_ip: s.remote.ip.0,
        rem_port: s.remote.port,
        st: s.state,
        inode: s.ino as _,
    };
    // SAFETY: procfs's callback, with its context, on a row that lives for
    // the call.
    unsafe { cb(&row, ctx) }
}

static TCP_OPS: Ops = ops::<crate::tcp_sock::TcpSock<crate::inet::V4>>();
static UDP_OPS: Ops = ops::<crate::udp_sock::UdpSock<crate::inet::V4>>();
static TCP6_OPS: Ops = ops::<crate::tcp_sock::TcpSock<crate::inet::V6>>();
static UDP6_OPS: Ops = ops::<crate::udp_sock::UdpSock<crate::inet::V6>>();
static RAW_OPS: Ops = ops::<crate::raw_sock::RawSock<crate::inet::V4>>();
static RAW6_OPS: Ops = ops::<crate::raw_sock::RawSock<crate::inet::V6>>();
static PING_OPS: Ops = ops::<crate::ping::PingSock<crate::inet::V4>>();
static PING6_OPS: Ops = ops::<crate::ping::PingSock<crate::inet::V6>>();
static PACKET_OPS: Ops = ops::<crate::packet::PacketSock>();

/// Linux packet_create(): socket(AF_PACKET, type, protocol).
extern "C" fn packet_create(kind: c_int, protocol: c_int, res: *mut *mut bindings::socket) -> c_int {
    create(&PACKET_OPS, kind, protocol, |n, w| crate::packet::create(n, kind, protocol, w), res)
}

/// The AF_PACKET family of net/socket_sys.c.
#[no_mangle]
pub static packet_family_ops: bindings::net_proto_family = bindings::net_proto_family {
    family: crate::packet::AF_PACKET as c_int,
    create: Some(packet_create),
};

/// Linux inet_create(): socket(AF_INET, type, protocol).
extern "C" fn inet_create(kind: c_int, protocol: c_int, res: *mut *mut bindings::socket) -> c_int {
    use crate::inet::Kind;
    match crate::inet::lookup(&Net::current(), false, kind, protocol) {
        Ok((Kind::Tcp, p)) => create(&TCP_OPS, kind, p, crate::tcp_sock::create::<crate::inet::V4>, res),
        Ok((Kind::Udp, p)) => create(&UDP_OPS, kind, p, crate::udp_sock::create::<crate::inet::V4>, res),
        Ok((Kind::Ping, p)) => create(&PING_OPS, kind, p, crate::ping::create::<crate::inet::V4>, res),
        Ok((Kind::Raw, p)) => create(&RAW_OPS, kind, p, |n, w| crate::raw_sock::create::<crate::inet::V4>(n, p, w), res),
        Err(e) => e.to_c(),
    }
}

/// The AF_INET family of net/socket_sys.c.
#[no_mangle]
pub static inet_family_ops: bindings::net_proto_family = bindings::net_proto_family {
    family: AF_INET as c_int,
    create: Some(inet_create),
};

/// Linux inet6_create(): socket(AF_INET6, type, protocol).
extern "C" fn inet6_create(kind: c_int, protocol: c_int, res: *mut *mut bindings::socket) -> c_int {
    use crate::inet::Kind;
    match crate::inet::lookup(&Net::current(), true, kind, protocol) {
        Ok((Kind::Tcp, p)) => create(&TCP6_OPS, kind, p, crate::tcp_sock::create::<crate::inet::V6>, res),
        Ok((Kind::Udp, p)) => create(&UDP6_OPS, kind, p, crate::udp_sock::create::<crate::inet::V6>, res),
        Ok((Kind::Ping, p)) => create(&PING6_OPS, kind, p, crate::ping::create::<crate::inet::V6>, res),
        Ok((Kind::Raw, p)) => create(&RAW6_OPS, kind, p, |n, w| crate::raw_sock::create::<crate::inet::V6>(n, p, w), res),
        Err(e) => e.to_c(),
    }
}

/// The AF_INET6 family of net/socket_sys.c.
#[no_mangle]
pub static inet6_family_ops: bindings::net_proto_family = bindings::net_proto_family {
    family: AF_INET6 as c_int,
    create: Some(inet6_create),
};

c_show! {
    /// /proc/sys/net/ipv4/ping_group_range.
    fn ping_group_range_show(out) {
        crate::ping::group_range_show(&Net::current(), out)
    }

    /// /proc/sys/net/ipv4/tcp_*.
    fn tcp_sysctl_show(out, which: u32) {
        crate::tcp::sysctl_show(&Net::current(), which, out)
    }
}

c_store! {
    /// A write to /proc/sys/net/ipv4/ping_group_range.
    fn ping_group_range_store(text) {
        crate::ping::group_range_store(&Net::current(), text)
    }

    /// A write to one of them.
    fn tcp_sysctl_store(text, which: u32) {
        crate::tcp::sysctl_store(&Net::current(), which, text)
    }
}

/// /proc/net/tcp and tcp6 (fs/procfs_net.c): the sockets of `family`.
#[no_mangle]
pub extern "C" fn sock_tcp_walk(net: *const bindings::net, family: c_int, cb: WalkCb, ctx: *mut c_void) -> c_int {
    crate::tcp_sock::walk(NetId::of(net), family == AF_INET6 as c_int, |s| walk_row(cb, ctx, s))
}

/// /proc/net/udp and udp6.
#[no_mangle]
pub extern "C" fn sock_udp_walk(net: *const bindings::net, family: c_int, cb: WalkCb, ctx: *mut c_void) -> c_int {
    crate::udp_sock::walk(NetId::of(net), family == AF_INET6 as c_int, |s| walk_row(cb, ctx, s))
}

/// /proc/net/raw and raw6.
#[no_mangle]
pub extern "C" fn sock_raw_walk(net: *const bindings::net, family: c_int, cb: WalkCb, ctx: *mut c_void) -> c_int {
    crate::raw_sock::walk(NetId::of(net), family == AF_INET6 as c_int, |s| walk_row(cb, ctx, s))
}

/// Linux sk_attach_filter() for a family of C (`net/sock.h`): the handle of
/// the program the option `val` (`len` bytes) gives, or -errno.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn sk_filter_attach(val: *const u8, len: usize) -> c_int {
    if val.is_null() {
        return EINVAL.to_c();
    }
    // SAFETY: the socket layer's kernel copy of the option, len bytes, valid
    // for the call.
    let val = unsafe { core::slice::from_raw_parts(val, len) };
    match crate::filter::attach(val) {
        Ok(handle) => handle as c_int,
        Err(e) => e.to_c(),
    }
}

/// How many of the `len` bytes at `data` the socket of `filter` keeps.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn sk_filter_run(filter: c_int, data: *const u8, len: usize) -> usize {
    if data.is_null() || filter <= 0 {
        return len;
    }
    // SAFETY: the family owns len bytes at data for the call.
    let data = unsafe { core::slice::from_raw_parts(data, len) };
    crate::filter::run_attached(filter as usize, data)
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn sk_filter_release(filter: c_int) {
    if filter > 0 {
        crate::filter::release(filter as usize);
    }
}
