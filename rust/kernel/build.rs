// SPDX-License-Identifier: GPL-3.0-only
//! Generate bindings from the public C headers. Drivers never see this output.

use std::env;
use std::path::PathBuf;
use std::process::Command;

fn main() {
    println!("cargo::rustc-check-cfg=cfg(ir0_usb)");
    println!("cargo::rustc-check-cfg=cfg(ir0_bluetooth)");
    println!("cargo::rustc-check-cfg=cfg(ir0_ata)");
    println!("cargo::rustc-check-cfg=cfg(ir0_net)");
    println!("cargo::rustc-check-cfg=cfg(ir0_virtio_net)");
    println!("cargo::rustc-check-cfg=cfg(ir0_e1000)");
    println!("cargo::rustc-check-cfg=cfg(ir0_sound)");
    println!("cargo::rustc-check-cfg=cfg(ir0_vfat)");
    println!("cargo:rerun-if-env-changed=ARCH");
    let root = PathBuf::from(env::var("IR0_ROOT").expect("IR0_ROOT"));
    let out = PathBuf::from(env::var("OUT_DIR").unwrap()).join("bindings.rs");
    let helper = root.join("rust/bindings/bindings_helper.h");
    let deps = out.with_extension("d");

    let arch = env::var("ARCH").expect("ARCH");
    // The second: whose headers complete the port's own.
    let (clang_target, isas): (_, &[&str]) = match arch.as_str() {
        "arm64" => ("aarch64-unknown-none", &["arm64"]),
        "wasm" => ("wasm64-unknown-unknown", &["wasm", "arm64"]),
        _ => ("x86_64-unknown-none", &["x86-64"]),
    };
    let isa_includes = |sub: &str| -> Vec<String> {
        isas.iter().map(|isa| format!("-I{}", root.join("arch").join(isa).join(sub).display())).collect()
    };

    let status = Command::new("bindgen")
        .arg(&helper)
        .arg("--use-core")
        .arg("--ctypes-prefix")
        .arg("core::ffi")
        .arg("--no-layout-tests")
        .arg("--with-derive-default")
        .arg("--allowlist-function")
        .arg("ir0_block_.*|bdev_read|cgroup_events_notify|ir0_rust_.*|pci_config_read|pci_config_write|ioremap|ioremap_wc|ioport_map|ioread(8|16_rep)|iowrite(8|32|16_rep)|resource_register_ioport|serial_.*|clock_get_uptime_milliseconds|clock_sleep|kcalloc|mutex_lock|mutex_trylock|mutex_unlock|ir0_register_driver|kernel_idle_poll_register|irq_request|irq_free|msi_irq_.*|init_completion|reinit_completion|complete|wait_for_completion_timeout|wait_for_completion_killable|virtio_9p_start|drm_dev_register|drm_client_setup|drm_output_init|drm_fb_memcpy|drm_connector_set_mode|drm_add_modes_noedid|drm_edid_connector_update|drm_sysfs_hotplug_event|device_bind_driver|pci_get_device|pci_get_class|virtio_device_register|register_blkdev|rtnl_link_at|netlink_deliver|netlink_broadcast|netif_start_xmit|ip_deliver_proto|copy_from_iter|copy_to_iter|put_cmsg|iov_iter_advance|sock_wait|sock_init|sock_deadline|capable|net_capable|ip_output_dev|dev_get_by_name|dev_get_by_index|dev_change_flags|dev_set_mtu|alloc_etherdev|free_netdev|netdev_priv|register_netdev|netif_carrier_on|netif_carrier_off|copy_from_user|net_stack_poll|net_stack_needs_poll|net_poll_owed|rtnl_lock|rtnl_unlock|get_random_u32|__wake_up|kmalloc|input_allocate_device|input_free_device|input_register_device|input_unregister_device|bus_register|device_register|device_unregister|file_pos_read|copy_to_user|input_event|input_set_capability|input_set_abs_params|input_abs_set_res|ir0_current_cred|devfs_register_node|devfs_unregister_node|device_create|device_destroy|poll_wait_until|io_async_notify_device|spawn_kernel|ir0_current_pid|sysfs_create_file|kobject_uevent|rtnl_link_fill|sock_fini|current_net|get_net|maybe_get_net|put_net|cleanup_net|dev_hold|dev_put|dev_change_net_namespace|dev_change_name|dev_set_mac_address|get_net_ns_by_pid|get_net_ns_by_fd|rtnl_newlink|rtnl_dellink|rtc_init|rtc_read_time|rtc_set_time|rtc_civil_year|rtc_fields_to_unix|virtgpu_set_virgl|virtgpu_add_capset|virtgpu_bo_resource|pmm_alloc_frames|pmm_frame_get|pmm_frame_put|mod_timer|del_timer|pseudo_fs_register|pseudo_fs_stat_now|boot_memory_cmdline|ktime_get_ns|ktime_get_real_ns|bdev_read_direct|bdev_write|bdev_write_direct|sync_blockdev|lookup_bdev|inode_orphan")

        .arg("--allowlist-type")
        .arg("file_system_type|super_operations|dentry_operations|inode_operations|inode_io_operations|super_block|inode|fs_context|vfs_bdev|vfs_dirent|iattr|ir0_statfs|stat|dev_t|pid_t|uid_t|device|rtnl_link_info|ir0_driver_.*|mutex|partition_info_t|completion|ir0_spinlock|ir0_block_.*|drm_device|drm_driver|drm_output|drm_framebuffer|drm_kms_funcs|drm_plane|drm_gem_object|net_device|net_driver|inet_ifa_conf|ip_route_info|socket|proto_ops|sock_msg|sock_kaddr|sockaddr_in|sock_inet_snap|net_proto_family|input_dev|inet6_ifaddr_info|ip6_route_info|ir0_task_cred|class|file|file_operations|devfs_node_t|wait_queue_head_t|poll_table|iov_iter|attribute|attribute_group|bin_attribute|bus_type|kobject_action|net|mmap_region|vm_operations|timer_list|pseudo_fs_ops_t|snd_pcm_(info|sw_params|status|channel_info)|snd_xferi|snd_ctl_(card_info|elem_id|elem_list)|snd_timer_(id|ginfo|gparams|gstatus|select|info|params|status|read|tread)")
        .arg("--allowlist-var")
        .arg("E[A-Z0-9]+|VFS_NAME_MAX|FS_REQUIRES_DEV|ATTR_[A-Z]+|DT_(REG|DIR)|IR0_BLOCK_FLAG_.*|DRIVER_[A-Z_]+|AF_INET6?|AF_UNSPEC|SOCK_(STREAM|DGRAM|RAW|OPTVAL_MAX)|IPPROTO_(IP|IPV6|ICMP|TCP|UDP|RAW)|IPV6_(MULTICAST_(IF|HOPS|LOOP|ALL)|(JOIN|LEAVE)_GROUP|UNICAST_HOPS|MTU_DISCOVER|RECVERR|V6ONLY|TCLASS|RECVPKTINFO|PKTINFO|MTU|DONTFRAG|RECVHOPLIMIT|HOPLIMIT|RECVTCLASS)|IP_(TOS|TTL|HDRINCL|PKTINFO|MTU_DISCOVER|RECVERR|RECVTOS|RECVTTL|MULTICAST_(IF|TTL|LOOP|ALL)|(ADD|DROP)_MEMBERSHIP)|IP_PMTUDISC_[A-Z]+|SOL_SOCKET|SO_BINDTODEVICE|SO_(ATTACH|DETACH|LOCK)_FILTER|MSG_(PEEK|TRUNC|DONTWAIT)|POLL(ERR|HUP|RDHUP|_READABLE|_WRITABLE|_BUSY_LOOP)|CAP_NET_(RAW|BIND_SERVICE|ADMIN)|CAP_SYS_TIME|RTC_DEV_MAJOR|O_NONBLOCK|POLL(IN|OUT|RDNORM|WRNORM)|VIRTIO_PORTS_MAJOR|SYSFS_ATTR_SIZE|init_net|NR_CPUS|RTM_NEWLINK|VMA_NOMAYWRITE|PROT_(READ|WRITE)|MAP_SHARED|O_APPEND|IR0_UTS_RELEASE|TCP_SYSCTL_[A-Z0-9_]+")
        .arg("--depfile")
        .arg(&deps)
        .arg("-o")
        .arg(&out)
        .arg("--")
        .arg(format!("-I{}", root.display()))
        .arg(format!("-I{}", root.join("includes").display()))
        .arg(format!("-I{}", root.join("includes/ir0").display()))
        .args(isa_includes("include"))
        .arg(format!("-I{}", root.join("includes/uapi").display()))
        .args(isa_includes("include/uapi"))
        .arg(format!("--target={clang_target}"))
        .arg("-ffreestanding")
        // bindgen leaves out what is hidden, clang's default for WebAssembly.
        .arg("-fvisibility=default")
        .arg("-I/usr/lib/gcc/x86_64-linux-gnu/13/include")
        .status()
        .expect("spawn bindgen");
    if !status.success() {
        panic!("bindgen failed");
    }
    // Every header that the helper reads changes the bindings too, those of
    // net/, drivers/ and arch/ as well: "bindings.rs: helper.h header.h ...".
    let deps = std::fs::read_to_string(&deps).expect("read the depfile of bindgen");
    for header in deps.split_whitespace().skip(1) {
        println!("cargo:rerun-if-changed={header}");
    }
    println!("cargo:rerun-if-changed={}", root.join("includes").display());
    write_errno_names(&root, &PathBuf::from(env::var("OUT_DIR").unwrap()));
}

/// Name every errno macro as an Errno. Drivers name the code; the number stays in C.
fn write_errno_names(root: &PathBuf, out_dir: &PathBuf) {
    let header = root.join("includes/errno.h");
    let text = std::fs::read_to_string(&header).expect("read errno.h");
    let mut names = Vec::new();
    for line in text.lines() {
        let line = line.trim();
        let Some(rest) = line.strip_prefix("#define ") else {
            continue;
        };
        let name = rest.split_whitespace().next().unwrap_or("");
        if name.starts_with('E')
            && name.chars().all(|c| c.is_ascii_uppercase() || c.is_ascii_digit())
            && !names.iter().any(|n| n == name)
        {
            names.push(name.to_string());
        }
    }
    let mut body = String::from("// Generated from includes/errno.h. Do not edit.\n");
    for name in names {
        body.push_str(&format!(
            "pub const {name}: Errno = Errno(crate::bindings::{name} as i32);\n"
        ));
    }
    std::fs::write(out_dir.join("errno_names.rs"), body).expect("write errno names");
    println!("cargo:rerun-if-changed={}", header.display());
}
