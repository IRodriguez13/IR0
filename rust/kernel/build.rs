// SPDX-License-Identifier: GPL-3.0-only
//! Generate bindings from the public C headers. Drivers never see this output.

use std::env;
use std::path::PathBuf;
use std::process::Command;

fn main() {
    println!("cargo::rustc-check-cfg=cfg(ir0_usb)");
    println!("cargo::rustc-check-cfg=cfg(ir0_bluetooth)");
    let root = PathBuf::from(env::var("IR0_ROOT").expect("IR0_ROOT"));
    let out = PathBuf::from(env::var("OUT_DIR").unwrap()).join("bindings.rs");
    let helper = root.join("rust/bindings/bindings_helper.h");

    let status = Command::new("bindgen")
        .arg(&helper)
        .arg("--use-core")
        .arg("--ctypes-prefix")
        .arg("core::ffi")
        .arg("--no-layout-tests")
        .arg("--allowlist-function")
        .arg("ir0_block_.*|bdev_read|ir0_rust_.*|pci_config_read|pci_config_write|ioremap|serial_.*|clock_get_uptime_milliseconds|klog_info|klog_error|klog_smoke|kmalloc|kcalloc|ir0_register_driver|kernel_idle_poll_register")
        .arg("--allowlist-type")
        .arg("dev_t|ir0_driver_.*")
        .arg("--allowlist-var")
        .arg("E[A-Z0-9]+")
        .arg("-o")
        .arg(&out)
        .arg("--")
        .arg(format!("-I{}", root.join("includes").display()))
        .arg(format!("-I{}", root.join("includes/ir0").display()))
        .arg(format!("-I{}", root.join("ktm/include").display()))
        .arg("-I/usr/lib/gcc/x86_64-linux-gnu/13/include")
        .status()
        .expect("spawn bindgen");
    if !status.success() {
        panic!("bindgen failed");
    }
    println!("cargo:rerun-if-changed={}", helper.display());
    write_errno_names(&root, &PathBuf::from(env::var("OUT_DIR").unwrap()));
}

/// Re-export every errno macro as an i32. Drivers name the code; the number stays in C.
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
            "pub const {name}: i32 = crate::bindings::{name} as i32;\n"
        ));
    }
    std::fs::write(out_dir.join("errno_names.rs"), body).expect("write errno names");
    println!("cargo:rerun-if-changed={}", header.display());
}
