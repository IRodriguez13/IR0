// SPDX-License-Identifier: GPL-3.0-only
//! The C side of the programs of seccomp(2) (`<ir0/seccomp.h>`): C holds one
//! by a pointer, and frees it.

use core::ffi::c_int;
use core::mem::ManuallyDrop;

use crate::cbpf::Program;
use crate::errno::{to_c, EFAULT, EINVAL};
use crate::heap::HeapArray;
use crate::seccomp_bpf::{self, SeccompData, DATA_WORDS};

/// Linux SECCOMP_RET_KILL_PROCESS: what a filter that is not there says.
const RET_KILL_PROCESS: u32 = 0x8000_0000;

/// struct seccomp_prog.
type Handle = Option<Program>;

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn seccomp_prog_create(insns: u64, len: usize, out: *mut *mut Handle) -> c_int {
    if out.is_null() {
        return EINVAL.to_c();
    }
    to_c(seccomp_bpf::from_user(insns, len).and_then(|prog| {
        let mut prog = Some(prog);
        let mut block = ManuallyDrop::new(HeapArray::new(1, |_| prog.take())?);
        // SAFETY: the C caller owns the pointer at out for the call; the
        // block is C's from here until seccomp_prog_free().
        unsafe { out.write(block.as_mut_ptr()) };
        Ok(())
    }))
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn seccomp_prog_run(prog: *const Handle, data: *const [u32; DATA_WORDS]) -> u32 {
    // SAFETY: a program of seccomp_prog_create() that is not freed yet, which
    // nobody writes, and the caller's struct seccomp_data, aligned to 8.
    match unsafe { (prog.as_ref(), data.as_ref()) } {
        (Some(Some(prog)), Some(data)) => prog.run(&SeccompData(data)),
        _ => RET_KILL_PROCESS,
    }
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn seccomp_prog_to_user(prog: *const Handle, insns: u64) -> c_int {
    // SAFETY: a program of seccomp_prog_create() that is not freed yet, which
    // nobody writes.
    match unsafe { prog.as_ref() } {
        Some(Some(prog)) => to_c(prog.to_user(insns)),
        _ => EFAULT.to_c(),
    }
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn seccomp_prog_free(prog: *mut Handle) {
    if !prog.is_null() {
        // SAFETY: the one block of seccomp_prog_create() at prog, given back
        // once.
        drop(unsafe { HeapArray::from_raw(prog, 1) });
    }
}
