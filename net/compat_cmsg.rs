// SPDX-License-Identifier: GPL-3.0-only
//! The control messages of sendmsg(2) from a 32-bit program (Linux
//! net/compat.c, cmsghdr_from_user_compat_to_kern()). struct cmsghdr has a
//! size_t, so its header is 12 bytes there and 16 here, and the messages are
//! apart by multiples of 4 and of 8.

use crate::errno::{Result, EINVAL};

const HEADER32: usize = 12;
const ALIGN32: usize = 4;
const HEADER64: usize = 16;
const ALIGN64: usize = 8;

/// One message of the buffer, whose length was checked.
struct Message<'a> {
    /// cmsg_level and cmsg_type.
    kind: &'a [u8],
    data: &'a [u8],
}

/// The message at the start of `from`, and what comes after it. A message
/// says itself how long it is: less than its header or more than is left is
/// EINVAL. The padding of the last one may be missing.
fn next(from: &[u8]) -> Result<(Message<'_>, &[u8])> {
    let len: [u8; 4] = from.get(..4).ok_or(EINVAL)?.try_into().map_err(|_| EINVAL)?;
    let len = u32::from_le_bytes(len) as usize;
    let message = from.get(..len).ok_or(EINVAL)?;
    let kind = message.get(4..HEADER32).ok_or(EINVAL)?;
    let data = message.get(HEADER32..).ok_or(EINVAL)?;
    let rest = from.get(len.next_multiple_of(ALIGN32)..).unwrap_or(&[]);
    Ok((Message { kind, data }, rest))
}

impl Message<'_> {
    /// This message with the native layout at the start of `to`: its bytes,
    /// padding included.
    fn put(&self, to: &mut [u8]) -> Result<usize> {
        let len = HEADER64 + self.data.len();
        let space = len.next_multiple_of(ALIGN64);
        let to = to.get_mut(..space).ok_or(EINVAL)?;
        to.fill(0);
        to[..8].copy_from_slice(&(len as u64).to_le_bytes());
        to[8..HEADER64].copy_from_slice(self.kind);
        to[HEADER64..len].copy_from_slice(self.data);
        Ok(space)
    }
}

c_exchange! {
    /// The control messages `input` of a 32-bit program with the native
    /// layout. A buffer without room for one header is EINVAL, as on Linux;
    /// what is left after the last message, less than a header, is ignored.
    fn cmsgs_from_compat(input, output) {
        let mut left = input;
        let mut done = 0;
        while left.len() >= HEADER32 {
            let (message, rest) = next(left)?;
            done += message.put(output.get_mut(done..).ok_or(EINVAL)?)?;
            left = rest;
        }
        if done == 0 { Err(EINVAL) } else { Ok(done) }
    }
}
