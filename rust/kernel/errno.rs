// SPDX-License-Identifier: GPL-3.0-only
//! Errors: a value that is not a result by mistake. The numbers stay in C.

/// An errno. C gets it negated.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Errno(i32);

pub type Result<T = ()> = core::result::Result<T, Errno>;

impl Errno {
    pub const fn to_c(self) -> i32 {
        -self.0
    }
}

/// Text that somebody could not write.
impl From<core::fmt::Error> for Errno {
    fn from(_: core::fmt::Error) -> Self {
        EIO
    }
}

/// 0 or -errno.
pub fn to_c(result: Result) -> i32 {
    match result {
        Ok(()) => 0,
        Err(err) => err.to_c(),
    }
}

/// What a C function that returns 0 or -errno said.
pub(crate) fn from_c(ret: i32) -> Result {
    if ret < 0 {
        Err(Errno(ret.saturating_neg()))
    } else {
        Ok(())
    }
}

include!(concat!(env!("OUT_DIR"), "/errno_names.rs"));
