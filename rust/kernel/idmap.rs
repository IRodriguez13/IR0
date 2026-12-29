// SPDX-License-Identifier: GPL-3.0-only
//! The C side of the id maps (`<ir0/user_namespace.h>`): arrays become
//! slices here, and the core (kernel/nsproxy/idmap.rs) never sees a pointer.

use core::ffi::{c_char, c_int};

use crate::errno::EINVAL;
use crate::idmap_core::{self as core_map, Extent, NO_ID};

/// The `n` extents at `p`, which nobody changes during the call.
#[allow(unsafe_code)]
fn extents<'a>(p: *const Extent, n: usize) -> &'a [Extent] {
    if p.is_null() || n == 0 {
        return &[];
    }
    // SAFETY: the C caller owns n extents at p, written before n was.
    unsafe { core::slice::from_raw_parts(p, n) }
}

/// The `n` extents at `p`, which only the caller has.
#[allow(unsafe_code)]
fn extents_mut<'a>(p: *mut Extent, n: usize) -> &'a mut [Extent] {
    if p.is_null() || n == 0 {
        return &mut [];
    }
    // SAFETY: the C caller owns n writable extents at p for the call.
    unsafe { core::slice::from_raw_parts_mut(p, n) }
}

#[no_mangle]
pub extern "C" fn idmap_down(map: *const Extent, n: usize, id: u32, count: u32) -> u32 {
    core_map::down(extents(map, n), id, count).unwrap_or(NO_ID)
}

#[no_mangle]
pub extern "C" fn idmap_up(map: *const Extent, n: usize, id: u32) -> u32 {
    core_map::up(extents(map, n), id).unwrap_or(NO_ID)
}

#[no_mangle]
#[allow(unsafe_code)]
pub extern "C" fn idmap_parse(text: *const c_char, len: usize, map: *mut Extent, cap: usize) -> c_int {
    if text.is_null() {
        return EINVAL.to_c();
    }
    // SAFETY: the C caller owns len readable bytes at text for the call.
    let text = unsafe { core::slice::from_raw_parts(text.cast::<u8>(), len) };
    match core_map::parse(text, extents_mut(map, cap)) {
        Ok(n) => n as c_int,
        Err(e) => e.to_c(),
    }
}

#[no_mangle]
pub extern "C" fn idmap_compose(map: *mut Extent, n: usize, parent: *const Extent, parent_n: usize) -> c_int {
    crate::errno::to_c(core_map::compose(extents_mut(map, n), extents(parent, parent_n)))
}
