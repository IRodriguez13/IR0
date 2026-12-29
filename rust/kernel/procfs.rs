// SPDX-License-Identifier: GPL-3.0-only
//! Text files of /proc that a driver adds (`<ir0/pseudo_fs.h>`).

use core::ffi::{c_char, c_void, CStr};

use crate::bindings;
use crate::errno::{from_c, Result, EINVAL};
use crate::heap;
use crate::text::Text;

/// `<ir0/stat.h>`: octal, which bindgen does not read.
const S_IFREG: u32 = 0o100000;

/// What a file shows: `show(ctx)`, the whole text each time.
struct Entry {
    show: fn(usize, &mut Text<'_>) -> Result,
    ctx: usize,
}

const OPS: bindings::pseudo_fs_ops_t = bindings::pseudo_fs_ops_t {
    read: Some(read),
    write: None,
    open: None,
    close: None,
    stat: Some(stat),
};
static ENTRY_OPS: Ops = Ops(OPS);

struct Ops(bindings::pseudo_fs_ops_t);
// SAFETY: function pointers that nobody changes.
unsafe impl Sync for Ops {}

/// Add /proc/<path>, whose text is what `show(ctx)` writes. For ever.
pub fn add(path: &CStr, ctx: usize, show: fn(usize, &mut Text<'_>) -> Result) -> Result {
    let entry: &'static Entry = heap::leak(Entry { show, ctx })?;
    // SAFETY: C copies the path; the ops and the entry live for ever.
    from_c(unsafe {
        bindings::pseudo_fs_register(
            c"/proc".as_ptr(),
            path.as_ptr(),
            &ENTRY_OPS.0,
            (entry as *const Entry).cast_mut().cast(),
        )
    })
}

extern "C" fn stat(_ctx: *mut c_void, st: *mut bindings::stat_t) -> i32 {
    if st.is_null() {
        return EINVAL.to_c();
    }
    // SAFETY: C lends a stat to fill, integers that may all be zero.
    unsafe {
        st.write_bytes(0, 1);
        (*st).st_mode = S_IFREG | 0o444;
        (*st).st_nlink = 1;
        bindings::pseudo_fs_stat_now(st);
    }
    0
}

extern "C" fn read(ctx: *mut c_void, buf: *mut c_char, count: usize, _off: *mut bindings::off_t) -> i64 {
    if ctx.is_null() || buf.is_null() || count == 0 {
        return EINVAL.to_c() as i64;
    }
    // SAFETY: ctx is the Entry of add(), and C lends count writable bytes.
    let (entry, buf) = unsafe {
        (&*ctx.cast::<Entry>(), core::slice::from_raw_parts_mut(buf.cast::<u8>(), count))
    };
    let mut text = Text::new(buf);
    match (entry.show)(entry.ctx, &mut text) {
        // Cut: C asks again with more room.
        Ok(()) if text.len() + 1 == count => count as i64,
        Ok(()) => text.len() as i64,
        Err(err) => err.to_c() as i64,
    }
}
