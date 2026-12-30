// SPDX-License-Identifier: GPL-3.0-only
//! IR0 kernel abstractions. Subsystem `.rs` files call this crate only.
//!
//! C functions are black boxes: the wrapper returns what C returned and
//! does not reimplement the C algorithm. The subsystem modules at the end
//! are compiled with `unsafe` denied: what they need of it is here.

#![no_std]
#![allow(non_camel_case_types)]
#![deny(unsafe_op_in_unsafe_fn)]

#[allow(
    dead_code,
    non_camel_case_types,
    non_snake_case,
    non_upper_case_globals,
    improper_ctypes,
    unnecessary_transmutes,
    unsafe_op_in_unsafe_fn
)]
mod bindings {
    include!(concat!(env!("OUT_DIR"), "/bindings.rs"));
}

#[macro_use]
pub mod export;
pub mod arc;
pub mod block;
pub mod bus;
pub mod cgroup;
pub mod idmap;
pub mod chrdev;
pub mod clock;
pub mod device;
pub mod dma;
pub mod drm;
pub mod driver;
pub mod errno;
pub mod fs;
pub mod heap;
pub mod input;
#[cfg(ir0_ata)]
pub mod iomap;
pub mod irq;
pub mod klog;
pub mod mmio;
/// The inet stack (CONFIG_ENABLE_NETWORKING): its C half is not built without.
#[cfg(ir0_net)]
#[macro_use]
pub mod net;
#[cfg(ir0_net)]
pub mod pktbuf;
#[cfg(ir0_net)]
pub mod netlink;
pub mod p9;
pub mod page;
pub mod param;
pub mod pci;
pub mod procfs;
pub mod random;
pub mod rtc;
pub mod seccomp;
pub mod serial;
#[cfg(ir0_net)]
pub mod socket;
#[cfg(ir0_sound)]
pub mod sound;
pub mod sync;
pub mod task;
pub mod text;
pub mod timer;
pub mod uaccess;
pub mod uio;
pub mod virtio;

pub use bindings::partition_info_t;

#[panic_handler]
fn panic(info: &core::panic::PanicInfo) -> ! {
    use core::fmt::Write;

    let mut buf = [0u8; 256];
    let mut text = text::Text::new(&mut buf);
    let _ = write!(text, "{info}");
    // SAFETY: text is NUL-terminated; the helper enters the kernel panic
    // path and does not return.
    unsafe { bindings::ir0_rust_panic(text.as_cstr().as_ptr()) }
    loop {}
}

#[cfg(ir0_usb)]
#[deny(unsafe_code)]
#[path = "../../drivers/usb/usb_host.rs"]
mod usb_host;

#[cfg(ir0_usb)]
#[deny(unsafe_code)]
#[path = "../../drivers/usb/xhci.rs"]
mod xhci;

#[cfg(ir0_usb)]
#[deny(unsafe_code)]
#[path = "../../drivers/usb/hid.rs"]
mod hid;

#[cfg(ir0_usb)]
#[deny(unsafe_code)]
#[path = "../../drivers/usb/usb_core.rs"]
mod usb_core;

#[cfg(ir0_bluetooth)]
#[deny(unsafe_code)]
#[path = "../../drivers/bluetooth/hci_uart.rs"]
mod hci_uart;

#[cfg(ir0_bluetooth)]
#[deny(unsafe_code)]
#[path = "../../drivers/bluetooth/hci_core.rs"]
mod hci_core;

#[cfg(ir0_bluetooth)]
#[deny(unsafe_code)]
#[path = "../../drivers/bluetooth/bluetooth.rs"]
mod bluetooth;

#[cfg(ir0_vfat)]
#[deny(unsafe_code)]
#[path = "../../fs/fat/mod.rs"]
mod fat;

#[deny(unsafe_code)]
#[path = "../../drivers/storage/partition.rs"]
mod partition;

#[deny(unsafe_code)]
#[path = "../../drivers/storage/ata/libata.rs"]
mod libata;

#[cfg(ir0_ata)]
#[deny(unsafe_code)]
#[path = "../../drivers/storage/ata/ata_piix.rs"]
mod ata_piix;

#[deny(unsafe_code)]
#[path = "../../drivers/storage/ata/ahci.rs"]
mod ahci;

#[deny(unsafe_code)]
#[path = "../../lib/cbpf.rs"]
mod cbpf;

#[deny(unsafe_code)]
#[path = "../../kernel/process/seccomp_bpf.rs"]
mod seccomp_bpf;

#[deny(unsafe_code)]
#[path = "../../kernel/cgroup/cgroup.rs"]
mod cgroup_core;
#[path = "../../kernel/nsproxy/idmap.rs"]
mod idmap_core;

#[deny(unsafe_code)]
#[path = "../../fs/elf32.rs"]
mod elf32;
#[deny(unsafe_code)]
#[path = "../../kernel/signals/compat_siginfo.rs"]
mod compat_siginfo;
#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/compat_cmsg.rs"]
mod compat_cmsg;
#[cfg(target_arch = "x86_64")]
#[deny(unsafe_code)]
#[path = "../../arch/x86-64/sources/ia32_fpstate.rs"]
mod ia32_fpstate;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/nlmsg.rs"]
mod nlmsg;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/rtnetlink.rs"]
mod rtnetlink;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/genetlink.rs"]
mod genetlink;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/core.rs"]
mod net_core;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/arp.rs"]
mod arp;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/mcast.rs"]
mod mcast;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/ipv4.rs"]
mod ipv4;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/icmp.rs"]
mod icmp;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/ipv6.rs"]
mod ipv6;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/reassembly.rs"]
mod reassembly;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/addrconf.rs"]
mod addrconf;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/icmpv6.rs"]
mod icmpv6;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/ndisc.rs"]
mod ndisc;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/udp.rs"]
mod udp;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/tcp.rs"]
mod tcp;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/dhcp.rs"]
mod dhcp;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/inet.rs"]
mod inet;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/ping.rs"]
mod ping;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/raw_sock.rs"]
mod raw_sock;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/netns.rs"]
mod netns;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/devinet.rs"]
mod devinet;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/fib.rs"]
mod fib;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/filter.rs"]
mod filter;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/packet.rs"]
mod packet;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/udp_sock.rs"]
mod udp_sock;

#[cfg(ir0_net)]
#[deny(unsafe_code)]
#[path = "../../net/tcp_sock.rs"]
mod tcp_sock;

#[deny(unsafe_code)]
#[path = "../../drivers/virtio/bus.rs"]
mod virtio_bus;

#[deny(unsafe_code)]
#[path = "../../drivers/virtio/blk.rs"]
mod virtio_blk;

#[deny(unsafe_code)]
#[path = "../../drivers/virtio/p9.rs"]
mod virtio_p9;

#[deny(unsafe_code)]
#[path = "../../drivers/rtc/dev.rs"]
mod rtc_dev;

/// The ALSA core (CONFIG_ENABLE_SOUND) and its drivers.
#[cfg(ir0_sound)]
#[deny(unsafe_code)]
#[path = "../../drivers/sound/core/mod.rs"]
mod snd;

#[cfg(ir0_sound)]
#[deny(unsafe_code)]
#[path = "../../drivers/sound/hda/mod.rs"]
mod snd_hda;

#[cfg(ir0_sound)]
#[deny(unsafe_code)]
#[path = "../../drivers/sound/dummy.rs"]
mod snd_dummy;

#[deny(unsafe_code)]
#[path = "../../drivers/virtio/gpu.rs"]
mod virtio_gpu;

#[deny(unsafe_code)]
#[path = "../../drivers/virtio/input.rs"]
mod virtio_input;

#[deny(unsafe_code)]
#[path = "../../drivers/virtio/console.rs"]
mod virtio_console;

#[deny(unsafe_code)]
#[path = "../../drivers/gpu/drm/tiny/bochs.rs"]
mod bochs;

#[deny(unsafe_code)]
#[path = "../../drivers/gpu/drm/pci.rs"]
mod drm_pci;

#[cfg(ir0_virtio_net)]
#[deny(unsafe_code)]
#[path = "../../drivers/virtio/net.rs"]
mod virtio_net;

#[cfg(ir0_e1000)]
#[deny(unsafe_code)]
#[path = "../../drivers/net/e1000.rs"]
mod e1000;
