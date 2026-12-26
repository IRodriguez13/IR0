// SPDX-License-Identifier: GPL-3.0-only
//! The C side of the cgroup v2 core (`<ir0/cgroup.h>`): buffers become
//! slices here, and the core (kernel/cgroup/cgroup.rs) never sees a pointer.

use core::ffi::{c_char, c_int, c_uint};

use crate::bindings;
use crate::errno::{Result, EINVAL};

/// What the registry says of task `pid`: its process and effective user.
pub fn task_lookup(pid: i32) -> Result<(i32, u32)> {
    let mut tgid: bindings::pid_t = 0;
    let mut euid: bindings::uid_t = 0;
    // SAFETY: both out-parameters are live locals for the call.
    let ret = unsafe { bindings::cgroup_task_lookup(pid, &mut tgid, &mut euid) };
    crate::errno::from_c(ret).map(|()| (tgid, euid))
}

/// `len` bytes at `p`, valid for the call by the contract of `<ir0/cgroup.h>`.
#[allow(unsafe_code)]
fn bytes<'a>(p: *const c_char, len: usize) -> Option<&'a [u8]> {
    if p.is_null() {
        return (len == 0).then_some(&[]);
    }
    // SAFETY: the C caller owns len readable bytes at p for the call.
    Some(unsafe { core::slice::from_raw_parts(p.cast::<u8>(), len) })
}

/// `cap` writable bytes at `p`, valid for the call.
#[allow(unsafe_code)]
fn bytes_mut<'a>(p: *mut c_char, cap: usize) -> Option<&'a mut [u8]> {
    if p.is_null() || cap == 0 {
        return None;
    }
    // SAFETY: the C caller owns cap writable bytes at p for the call.
    Some(unsafe { core::slice::from_raw_parts_mut(p.cast::<u8>(), cap) })
}

fn len_or_errno(r: Result<usize>) -> c_int {
    match r {
        Ok(n) => n as c_int,
        Err(e) => e.to_c(),
    }
}

#[no_mangle]
pub extern "C" fn cgroup_fork(pid: i32, tgid: i32, parent: i32) {
    crate::cgroup_core::fork(pid, tgid, parent);
}

#[no_mangle]
pub extern "C" fn cgroup_exit(pid: i32) {
    crate::cgroup_core::exit(pid);
}

#[no_mangle]
pub extern "C" fn cgroup_pid_swap(a: i32, b: i32) {
    crate::cgroup_core::pid_swap(a, b);
}

#[no_mangle]
pub extern "C" fn cgroup_proc_show(pid: i32, buf: *mut c_char, cap: usize) -> c_int {
    let Some(out) = bytes_mut(buf, cap) else {
        return EINVAL.to_c();
    };
    len_or_errno(crate::cgroup_core::proc_show(pid, out))
}

#[no_mangle]
pub extern "C" fn cgroup_node_stat(rel: *const c_char, len: usize) -> c_int {
    let Some(rel) = bytes(rel, len) else {
        return EINVAL.to_c();
    };
    match crate::cgroup_core::stat(rel) {
        Ok(mode) => mode as c_int,
        Err(e) => e.to_c(),
    }
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn cgroup_node_readdir(
    rel: *const c_char,
    len: usize,
    index: c_uint,
    name: *mut c_char,
    cap: usize,
    is_dir: *mut c_int,
) -> c_int {
    let (Some(rel), Some(out)) = (bytes(rel, len), bytes_mut(name, cap)) else {
        return EINVAL.to_c();
    };
    if is_dir.is_null() {
        return EINVAL.to_c();
    }
    match crate::cgroup_core::readdir(rel, index as usize, out) {
        Ok(Some((n, dir))) => {
            // SAFETY: is_dir is the caller's int, writable for the call.
            unsafe { *is_dir = dir as c_int };
            n as c_int
        }
        Ok(None) => 0,
        Err(e) => e.to_c(),
    }
}

#[no_mangle]
pub extern "C" fn cgroup_node_show(rel: *const c_char, len: usize, buf: *mut c_char, cap: usize) -> c_int {
    let (Some(rel), Some(out)) = (bytes(rel, len), bytes_mut(buf, cap)) else {
        return EINVAL.to_c();
    };
    len_or_errno(crate::cgroup_core::show(rel, out))
}

#[no_mangle]
pub extern "C" fn cgroup_node_store(
    rel: *const c_char,
    len: usize,
    data: *const c_char,
    dlen: usize,
    self_pid: i32,
    euid: u32,
) -> c_int {
    let (Some(rel), Some(data)) = (bytes(rel, len), bytes(data, dlen)) else {
        return EINVAL.to_c();
    };
    crate::errno::to_c(crate::cgroup_core::store(rel, data, self_pid, euid))
}

#[no_mangle]
pub extern "C" fn cgroup_node_mkdir(rel: *const c_char, len: usize) -> c_int {
    let Some(rel) = bytes(rel, len) else {
        return EINVAL.to_c();
    };
    crate::errno::to_c(crate::cgroup_core::mkdir(rel))
}

#[no_mangle]
pub extern "C" fn cgroup_node_rmdir(rel: *const c_char, len: usize) -> c_int {
    let Some(rel) = bytes(rel, len) else {
        return EINVAL.to_c();
    };
    crate::errno::to_c(crate::cgroup_core::rmdir(rel))
}
