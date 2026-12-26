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

    /// Bytes that need not be UTF-8: a name that a device gives.
    pub fn push_bytes(&mut self, bytes: &[u8]) {
        let n = bytes.len().min(self.buf.len() - 1 - self.len);

        self.buf[self.len..self.len + n].copy_from_slice(&bytes[..n]);
        self.len += n;
        self.buf[self.len] = 0;
    }

    pub fn as_cstr(&self) -> &CStr {
        CStr::from_bytes_until_nul(self.buf).unwrap_or(c"")
    }
}

impl fmt::Write for Text<'_> {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        self.push_bytes(s.as_bytes());
        Ok(())
    }
}
