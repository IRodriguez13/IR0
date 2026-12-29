// SPDX-License-Identifier: GPL-3.0-only
//! How a driver defines the functions that C calls.
//!
//! Arguments of `c_fn!` are integers, `Option<&T>` and `Option<&mut T>`: the
//! ABI of a C pointer, NULL included. A C buffer comes with its length and
//! has a macro of its own for each use.
//!
//! An unmangled name counts as unsafe code, which drivers may not have: it is
//! allowed for the function that the macro writes, not for the body.

// What each kernel uses depends on the drivers it has.
#![allow(unused_macros)]

/// Functions with the C ABI and an unmangled name.
macro_rules! c_fn {
    ($($(#[$meta:meta])* fn $name:ident($($arg:ident: $ty:ty),* $(,)?) $(-> $ret:ty)? $body:block)+) => {
        $(
            $(#[$meta])*
            #[allow(unsafe_code)]
            #[no_mangle]
            pub extern "C" fn $name($($arg: $ty),*) $(-> $ret)? {
                #[deny(unsafe_code)]
                fn body($($arg: $ty),*) $(-> $ret)? $body

                body($($arg),*)
            }
        )+
    };
}

/// `int name(char *buf, size_t len)`: text, cut to the buffer and ended by a
/// NUL. Returns its length, or the error of the body.
macro_rules! c_show {
    ($($(#[$meta:meta])* fn $name:ident($out:ident $(, $arg:ident: $ty:ty)*) $body:block)+) => {
        $(
            $(#[$meta])*
            #[allow(unsafe_code)]
            #[no_mangle]
            pub extern "C" fn $name(buf: *mut u8, len: usize $(, $arg: $ty)*) -> i32 {
                #[deny(unsafe_code)]
                fn show($out: &mut $crate::text::Text $(, $arg: $ty)*) -> $crate::errno::Result $body

                if buf.is_null() || len == 0 {
                    return $crate::errno::EINVAL.to_c();
                }
                // SAFETY: the C caller owns len writable bytes at buf for the
                // call, by the contract of this macro.
                let buf = unsafe { core::slice::from_raw_parts_mut(buf, len) };
                let mut text = $crate::text::Text::new(buf);
                match show(&mut text $(, $arg)*) {
                    Ok(()) => text.len() as i32,
                    Err(err) => err.to_c(),
                }
            }
        )+
    };
}

/// `int name(uint8_t *buf, size_t len)`: the body fills `out` and returns how
/// much of it.
macro_rules! c_read {
    ($($(#[$meta:meta])* fn $name:ident($out:ident) $body:block)+) => {
        $(
            $(#[$meta])*
            #[allow(unsafe_code)]
            #[no_mangle]
            pub extern "C" fn $name(buf: *mut u8, len: usize) -> i32 {
                #[deny(unsafe_code)]
                fn read($out: &mut [u8]) -> $crate::errno::Result<usize> $body

                if buf.is_null() {
                    return $crate::errno::EINVAL.to_c();
                }
                // SAFETY: the C caller owns len writable bytes at buf for the
                // call, by the contract of this macro.
                let buf = unsafe { core::slice::from_raw_parts_mut(buf, len) };
                match read(buf) {
                    Ok(done) => done as i32,
                    Err(err) => err.to_c(),
                }
            }
        )+
    };
}

/// `int name(const char *buf, size_t len)`: the body reads `data`.
macro_rules! c_store {
    ($($(#[$meta:meta])* fn $name:ident($data:ident $(, $arg:ident: $ty:ty)*) $body:block)+) => {
        $(
            $(#[$meta])*
            #[allow(unsafe_code)]
            #[no_mangle]
            pub extern "C" fn $name(buf: *const u8, len: usize $(, $arg: $ty)*) -> i32 {
                #[deny(unsafe_code)]
                fn store($data: &[u8] $(, $arg: $ty)*) -> $crate::errno::Result $body

                if buf.is_null() {
                    return $crate::errno::EINVAL.to_c();
                }
                // SAFETY: the C caller owns len readable bytes at buf for the
                // call, by the contract of this macro.
                $crate::errno::to_c(store(unsafe { core::slice::from_raw_parts(buf, len) } $(, $arg)*))
            }
        )+
    };
}

/// `int name(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_len)`:
/// the body reads `input`, fills `output` and returns how much of it.
macro_rules! c_exchange {
    ($($(#[$meta:meta])* fn $name:ident($input:ident, $output:ident) $body:block)+) => {
        $(
            $(#[$meta])*
            #[allow(unsafe_code)]
            #[no_mangle]
            pub extern "C" fn $name(inp: *const u8, in_len: usize, out: *mut u8, out_len: usize) -> i32 {
                #[deny(unsafe_code)]
                fn exchange($input: &[u8], $output: &mut [u8]) -> $crate::errno::Result<usize> $body
                if inp.is_null() || out.is_null() {
                    return $crate::errno::EINVAL.to_c();
                }
                // SAFETY: the C caller owns in_len readable bytes at inp and
                // out_len writable bytes at out, apart, for the call.
                let (input, output) = unsafe {
                    (core::slice::from_raw_parts(inp, in_len),
                     core::slice::from_raw_parts_mut(out, out_len))
                };
                match exchange(input, output) {
                    Ok(done) => done as i32,
                    Err(err) => err.to_c(),
                }
            }
        )+
    };
}
