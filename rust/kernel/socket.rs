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
use crate::errno::{from_c, Errno, Result, EFAULT, EINVAL, ENOMEM, ENOPROTOOPT, EOPNOTSUPP};

pub const AF_UNSPEC: u16 = bindings::AF_UNSPEC as u16;
pub const AF_INET: u16 = bindings::AF_INET as u16;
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
pub const IP_RECVERR: i32 = bindings::IP_RECVERR as i32;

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

fn fill_name<N: SockName>(out: &mut bindings::sock_kaddr, a: &N) -> c_int {
    // SAFETY: an all-zero union is valid; its byte view is written.
    *out = unsafe { core::mem::zeroed() };
    // SAFETY: raw is a plain byte array member.
    a.fill(unsafe { &mut out.raw }) as c_int
}

/// The C socket a call is about: what the socket layer keeps for every
/// family (options it handles itself).
pub struct Socket(NonNull<bindings::socket>);

impl Socket {
    fn raw(&self) -> &bindings::socket {
        // SAFETY: the socket layer passes a live socket for the call.
        unsafe { self.0.as_ref() }
    }

    pub fn reuseaddr(&self) -> bool {
        self.raw().reuseaddr != 0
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

    /// Copy `data` into the buffers. EFAULT when they are not writable.
    pub fn write(&mut self, data: &[u8]) -> Result {
        // SAFETY: data is valid for reads; copy_to_iter() checks the user
        // memory.
        let n = unsafe { bindings::copy_to_iter(data.as_ptr().cast(), data.len(), &mut self.raw.iter) };
        if n == data.len() { Ok(()) } else { Err(EFAULT) }
    }
}

/// /proc/net/{tcp,udp,raw}: one row.
#[derive(Clone, Copy, Default)]
pub struct InetSnap {
    pub local: InetAddr,
    pub remote: InetAddr,
    /// Linux TCP_* state.
    pub state: u8,
    pub ino: u64,
}

/// The current task may do this (Linux capable()).
pub fn capable_net_raw() -> bool {
    // SAFETY: reads the current task's credentials.
    unsafe { bindings::capable(bindings::CAP_NET_RAW as c_int) }
}

pub fn capable_net_bind_service() -> bool {
    // SAFETY: as above.
    unsafe { bindings::capable(bindings::CAP_NET_BIND_SERVICE as c_int) }
}

/// Sleep until `ready()` says so, a signal, or `deadline` (0: none). A
/// protocol's blocking call (connect) waits here; `ready` takes no lock it
/// holds. ready sets its argument when the event needs device polling.
pub fn wait<F: FnMut(&mut bool) -> bool>(deadline: u64, mut ready: F) -> Result {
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
    // SAFETY: the trampoline matches poll_ready_t and arg outlives the call.
    from_c(unsafe { bindings::sock_wait(Some(trampoline::<F>), arg, deadline) })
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

    /// A connection to accept, or EAGAIN.
    fn accept(&self, _sock: &Socket) -> Result<Self> {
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
    proto: P,
}

/// kmalloc() blocks are 16-byte aligned.
const KMALLOC_ALIGN: usize = 16;

fn sockbox_new<P: Proto>(ops: &'static bindings::proto_ops, kind: i32, protocol: i32, proto: P) -> Result<*mut bindings::socket> {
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
    unsafe { bindings::sock_init(&mut sock, ops, kind, protocol) };
    // SAFETY: the block is large and aligned enough (checked above).
    unsafe { ptr.as_ptr().write(SockBox { sock, proto }) };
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
    (&b.proto, Socket(unsafe { NonNull::new_unchecked(sock) }))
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
    // SAFETY: release is the last call: the state is moved out once, then
    // the block freed.
    unsafe {
        let b = sock.cast::<SockBox<P>>();
        let proto = core::ptr::addr_of_mut!((*b).proto).read();
        bindings::ir0_rust_kfree(b.cast());
        proto.release();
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
    let child = match p.accept(&s) {
        Ok(c) => c,
        Err(e) => return e.to_c(),
    };
    let raw = s.raw();
    // SAFETY: the listener's ops table is 'static (a family's table).
    let ops = unsafe { &*raw.ops };
    match sockbox_new(ops, raw.type_, raw.protocol, child) {
        Ok(n) => {
            // SAFETY: newsock is the socket layer's out pointer; the new
            // socket keeps the listener's SO_REUSEADDR (Linux inet_accept).
            unsafe {
                (*n).reuseaddr = raw.reuseaddr;
                *newsock = n;
            }
            0
        }
        Err(e) => e.to_c(),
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
        ioctl: None,
    })
}

/// A new socket of `P` for socket(2).
fn create<P: Proto>(ops: &'static Ops, kind: i32, protocol: i32, proto: Result<P>, res: *mut *mut bindings::socket) -> c_int {
    let made = proto.and_then(|p| sockbox_new(&ops.0, kind, protocol, p));
    match made {
        Ok(s) => {
            // SAFETY: res is the socket layer's out pointer.
            unsafe { *res = s };
            0
        }
        Err(e) => e.to_c(),
    }
}

/// A walk of /proc/net: `cb` for each row until it returns nonzero.
type WalkCb = Option<unsafe extern "C" fn(*const bindings::sock_inet_snap, *mut c_void) -> c_int>;

fn walk_row(cb: WalkCb, ctx: *mut c_void, s: &InetSnap) -> i32 {
    let Some(cb) = cb else { return 0 };
    let row = bindings::sock_inet_snap {
        local_ip: s.local.addr,
        local_port: s.local.port,
        rem_ip: s.remote.addr,
        rem_port: s.remote.port,
        st: s.state,
        inode: s.ino as _,
    };
    // SAFETY: procfs's callback, with its context, on a row that lives for
    // the call.
    unsafe { cb(&row, ctx) }
}

static TCP_OPS: Ops = ops::<crate::tcp_sock::TcpSock>();
static UDP_OPS: Ops = ops::<crate::udp_sock::UdpSock>();
static RAW_OPS: Ops = ops::<crate::raw_sock::RawSock>();
static PACKET_OPS: Ops = ops::<crate::packet::PacketSock>();

/// Linux packet_create(): socket(AF_PACKET, type, protocol).
extern "C" fn packet_create(kind: c_int, protocol: c_int, res: *mut *mut bindings::socket) -> c_int {
    create(&PACKET_OPS, kind, protocol, crate::packet::create(kind, protocol), res)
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
    match crate::inet::lookup(kind, protocol) {
        Ok((Kind::Tcp, p)) => create(&TCP_OPS, kind, p, crate::tcp_sock::create(), res),
        Ok((Kind::Udp, p)) => create(&UDP_OPS, kind, p, crate::udp_sock::create(), res),
        Ok((Kind::Raw, p)) => create(&RAW_OPS, kind, p, crate::raw_sock::create(p), res),
        Err(e) => e.to_c(),
    }
}

/// The AF_INET family of net/socket_sys.c.
#[no_mangle]
pub static inet_family_ops: bindings::net_proto_family = bindings::net_proto_family {
    family: AF_INET as c_int,
    create: Some(inet_create),
};

/// /proc/net/tcp (fs/procfs_net.c).
#[no_mangle]
pub extern "C" fn sock_tcp_walk(cb: WalkCb, ctx: *mut c_void) -> c_int {
    crate::tcp_sock::walk(|s| walk_row(cb, ctx, s))
}

/// /proc/net/udp.
#[no_mangle]
pub extern "C" fn sock_udp_walk(cb: WalkCb, ctx: *mut c_void) -> c_int {
    crate::udp_sock::walk(|s| walk_row(cb, ctx, s))
}

/// /proc/net/raw.
#[no_mangle]
pub extern "C" fn sock_raw_walk(cb: WalkCb, ctx: *mut c_void) -> c_int {
    crate::raw_sock::walk(|s| walk_row(cb, ctx, s))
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
