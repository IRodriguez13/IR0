// SPDX-License-Identifier: GPL-3.0-only
//! The C side of the cgroup v2 core (`<ir0/cgroup.h>`): buffers become
//! slices here, and the core (kernel/cgroup/cgroup.rs) never sees a pointer.

use core::ffi::{c_char, c_int, c_uint};

use crate::errno::{Result, EINVAL, ENOMSG};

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

/// Store `v` in the caller's int at `p`, valid for the call.
#[allow(unsafe_code)]
fn set_int(p: *mut c_int, v: c_int) {
    // SAFETY: the C caller owns a writable int at p for the call.
    unsafe { *p = v };
}

fn len_or_errno(r: Result<usize>) -> c_int {
    match r {
        Ok(n) => n as c_int,
        Err(e) => e.to_c(),
    }
}

#[no_mangle]
pub extern "C" fn cgroup_charge(group: c_uint) -> c_uint {
    crate::cgroup_core::charge(group as usize) as c_uint
}

#[no_mangle]
pub extern "C" fn cgroup_uncharge(group: c_uint) {
    crate::cgroup_core::uncharge(group as usize);
}

#[no_mangle]
pub extern "C" fn cgroup_migrate(from: c_uint, to: c_uint) -> c_int {
    crate::errno::to_c(crate::cgroup_core::migrate(from as usize, to as usize))
}

/// cgroup.events (inode `file` of the group with inode `dir`) changed.
#[allow(unsafe_code)]
pub(crate) fn events_notify(dir: u32, file: u32) {
    // SAFETY: takes two numbers; allowed under a subsystem lock.
    unsafe { crate::bindings::cgroup_events_notify(dir, file) };
}

#[no_mangle]
pub extern "C" fn cgroup_node_ino(rel: *const c_char, len: usize) -> c_uint {
    bytes(rel, len).and_then(|rel| crate::cgroup_core::ino(rel).ok()).unwrap_or(0)
}

#[no_mangle]
pub extern "C" fn cgroup_node_events(rel: *const c_char, len: usize) -> i64 {
    bytes(rel, len).and_then(crate::cgroup_core::events).map_or(-1, i64::from)
}

#[no_mangle]
pub extern "C" fn cgroup_node_tasks(rel: *const c_char, len: usize, threads: *mut c_int) -> c_int {
    let Some(rel) = bytes(rel, len) else {
        return EINVAL.to_c();
    };
    match crate::cgroup_core::tasks_file(rel) {
        Ok(Some((g, t))) => {
            if !threads.is_null() {
                set_int(threads, t as c_int);
            }
            g as c_int
        }
        Ok(None) => ENOMSG.to_c(),
        Err(e) => e.to_c(),
    }
}

#[no_mangle]
pub extern "C" fn cgroup_group_show(group: c_uint, buf: *mut c_char, cap: usize) -> c_int {
    let Some(out) = bytes_mut(buf, cap) else {
        return EINVAL.to_c();
    };
    len_or_errno(crate::cgroup_core::proc_show(group as usize, out))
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
pub extern "C" fn cgroup_node_ids(
    rel: *const c_char,
    len: usize,
    uid: *mut c_uint,
    gid: *mut c_uint,
) -> c_int {
    let Some(rel) = bytes(rel, len) else {
        return EINVAL.to_c();
    };
    if uid.is_null() || gid.is_null() {
        return EINVAL.to_c();
    }
    match crate::cgroup_core::ids(rel) {
        Ok((u, g)) => {
            // SAFETY: the C caller owns writable uid_t/gid_t at uid and gid.
            unsafe {
                *uid = u;
                *gid = g;
            }
            0
        }
        Err(e) => e.to_c(),
    }
}

#[no_mangle]
pub extern "C" fn cgroup_node_chmod(rel: *const c_char, len: usize, mode: c_uint) -> c_int {
    let Some(rel) = bytes(rel, len) else {
        return EINVAL.to_c();
    };
    crate::errno::to_c(crate::cgroup_core::chmod(rel, mode))
}

#[no_mangle]
pub extern "C" fn cgroup_node_chown(
    rel: *const c_char,
    len: usize,
    owner: c_uint,
    group: c_uint,
) -> c_int {
    let Some(rel) = bytes(rel, len) else {
        return EINVAL.to_c();
    };
    crate::errno::to_c(crate::cgroup_core::chown(rel, owner, group))
}

#[no_mangle]
pub extern "C" fn cgroup_node_dir(rel: *const c_char, len: usize) -> c_int {
    let Some(rel) = bytes(rel, len) else {
        return EINVAL.to_c();
    };
    match crate::cgroup_core::dir_id(rel) {
        Ok(g) => g as c_int,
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
) -> c_int {
    let (Some(rel), Some(data)) = (bytes(rel, len), bytes(data, dlen)) else {
        return EINVAL.to_c();
    };
    crate::errno::to_c(crate::cgroup_core::store(rel, data))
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
