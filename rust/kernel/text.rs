// SPDX-License-Identifier: GPL-3.0-only
//! Text for C: into a fixed buffer, cut when it is full, always NUL-terminated.

use core::ffi::CStr;
use core::fmt;

pub struct Text<'a> {
    buf: &'a mut [u8],
    len: usize,
}

impl<'a> Text<'a> {
    /// `buf` has room for the NUL at least.
    pub fn new(buf: &'a mut [u8]) -> Self {
        assert!(!buf.is_empty());
        buf[0] = 0;
        Self { buf, len: 0 }
    }

    pub fn len(&self) -> usize {
        self.len
    }

    pub fn as_cstr(&self) -> &CStr {
        CStr::from_bytes_until_nul(self.buf).unwrap_or(c"")
    }
}

impl fmt::Write for Text<'_> {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        let room = self.buf.len() - 1 - self.len;
        let n = s.len().min(room);

        self.buf[self.len..self.len + n].copy_from_slice(&s.as_bytes()[..n]);
        self.len += n;
        self.buf[self.len] = 0;
        Ok(())
    }
}
