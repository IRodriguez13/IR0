// SPDX-License-Identifier: GPL-3.0-only
//! DRM devices for Rust drivers (the core is C: drivers/gpu/drm).

use core::cell::UnsafeCell;
use core::ffi::CStr;
use core::marker::PhantomData;

use crate::bindings;
use crate::errno::{from_c, Result, EINVAL};
use crate::mmio::Regs;

pub use bindings::{DRIVER_ATOMIC, DRIVER_CURSOR_HOTSPOT, DRIVER_GEM, DRIVER_MODESET, DRIVER_RENDER};

/// What the driver tells userspace about itself (DRM_IOCTL_VERSION) and
/// the features it has.
pub struct Driver(bindings::drm_driver);

// SAFETY: only read after construction; the strings are 'static.
unsafe impl Sync for Driver {}

impl Driver {
    pub const fn new(
        name: &'static CStr,
        desc: &'static CStr,
        date: &'static CStr,
        version: (i32, i32, i32),
        features: u32,
        kms: Option<&'static KmsTable>,
    ) -> Self {
        Self(bindings::drm_driver {
            name: name.as_ptr(),
            desc: desc.as_ptr(),
            date: date.as_ptr(),
            major: version.0,
            minor: version.1,
            patchlevel: version.2,
            driver_features: features,
            kms: match kms {
                Some(t) => &t.0,
                None => core::ptr::null(),
            },
        })
    }
}

/// One DRM device; the C core keeps a pointer to it once registered.
pub struct Device(UnsafeCell<bindings::drm_device>);

// SAFETY: the core writes `index` once, in register(), before any other
// user; nothing else changes after that.
unsafe impl Sync for Device {}

/// Record whether the virtio-gpu agreed to VIRGL (C virtgpu_set_virgl()).
pub fn set_virgl(on: bool) {
    // SAFETY: stores a flag the C ioctl path reads; called once at probe.
    unsafe { bindings::virtgpu_set_virgl(on as i32) };
}

/// Record one capset from GET_CAPSET_INFO (C virtgpu_add_capset()).
pub fn add_capset(id: u32, max_version: u32, max_size: u32) -> Result {
    // SAFETY: appends to the C table the ioctl path reads; probe only.
    from_c(unsafe { bindings::virtgpu_add_capset(id, max_version, max_size) })
}

/// C GET_CAPS asks the host for a capset blob through the virtqueue.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn virtgpu_hw_get_capset(
    id: u32,
    version: u32,
    dst: *mut u8,
    len: u32,
) -> i32 {
    if dst.is_null() || len == 0 {
        return crate::errno::EINVAL.to_c();
    }
    // SAFETY: C passes a kmalloc() buffer of `len` bytes for this call.
    let out = unsafe { core::slice::from_raw_parts_mut(dst, len as usize) };
    match crate::virtio_gpu::get_capset(id, version, out) {
        Ok(n) => n as i32,
        Err(err) => err.to_c(),
    }
}

fn hw_ret(result: crate::errno::Result) -> i32 {
    crate::errno::to_c(result)
}

/// C RESOURCE_CREATE asks the host for CTX_CREATE.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn virtgpu_hw_ctx_create(ctx_id: u32) -> i32 {
    hw_ret(crate::virtio_gpu::ctx_create(ctx_id))
}

/// C postclose asks the host for CTX_DESTROY.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn virtgpu_hw_ctx_destroy(ctx_id: u32) -> i32 {
    hw_ret(crate::virtio_gpu::ctx_destroy(ctx_id))
}

/// C attaches a resource to the file's context.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn virtgpu_hw_ctx_attach(ctx_id: u32, res_id: u32) -> i32 {
    hw_ret(crate::virtio_gpu::ctx_attach(ctx_id, res_id))
}

/// C detaches a resource when the last GEM handle goes away.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn virtgpu_hw_ctx_detach(ctx_id: u32, res_id: u32) -> i32 {
    hw_ret(crate::virtio_gpu::ctx_detach(ctx_id, res_id))
}

/// C RESOURCE_CREATE unrefs a host image.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn virtgpu_hw_resource_unref(res_id: u32) -> i32 {
    hw_ret(crate::virtio_gpu::resource_unref_id(res_id))
}

/// C RESOURCE_CREATE: host image plus guest backing pages.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn virtgpu_hw_resource_create(
    virgl: i32,
    target: u32,
    format: u32,
    bind: u32,
    width: u32,
    height: u32,
    depth: u32,
    array_size: u32,
    last_level: u32,
    nr_samples: u32,
    flags: u32,
    pages: *const usize,
    npages: u32,
    res_id: *mut u32,
) -> i32 {
    if pages.is_null() || npages == 0 || res_id.is_null() {
        return crate::errno::EINVAL.to_c();
    }
    // SAFETY: C passes the pinned frames of a GEM object for this call.
    let frames = unsafe { core::slice::from_raw_parts(pages, npages as usize) };
    match crate::virtio_gpu::resource_create_backed(
        virgl != 0,
        target,
        format,
        bind,
        width,
        height,
        depth,
        array_size,
        last_level,
        nr_samples,
        flags,
        frames,
    ) {
        Ok(id) => {
            // SAFETY: C passes a live u32 for the returned id.
            unsafe { *res_id = id };
            0
        }
        Err(err) => err.to_c(),
    }
}

/// C TRANSFER_TO_HOST on a 2D device: guest pages into the host image.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn virtgpu_hw_transfer_to_host_2d(
    res_id: u32,
    offset: u64,
    x: u32,
    y: u32,
    w: u32,
    h: u32,
) -> i32 {
    hw_ret(crate::virtio_gpu::transfer_to_host_2d(
        res_id, offset, x, y, w, h,
    ))
}

/// C TRANSFER_TO_HOST / TRANSFER_FROM_HOST on a 3D device.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn virtgpu_hw_transfer_3d(
    from_host: i32,
    ctx_id: u32,
    res_id: u32,
    offset: u64,
    level: u32,
    stride: u32,
    layer_stride: u32,
    x: u32,
    y: u32,
    z: u32,
    w: u32,
    h: u32,
    d: u32,
) -> i32 {
    hw_ret(crate::virtio_gpu::transfer_3d(
        from_host != 0,
        ctx_id,
        res_id,
        offset,
        level,
        stride,
        layer_stride,
        x,
        y,
        z,
        w,
        h,
        d,
    ))
}

/// C EXECBUFFER: SUBMIT_3D of the copied command stream.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn virtgpu_hw_submit_3d(ctx_id: u32, cmd: *const u8, size: u32) -> i32 {
    if size != 0 && cmd.is_null() {
        return crate::errno::EINVAL.to_c();
    }
    let bytes = if size == 0 {
        &[][..]
    } else {
        // SAFETY: C passes a kmalloc() buffer of `size` bytes for this call.
        unsafe { core::slice::from_raw_parts(cmd, size as usize) }
    };
    hw_ret(crate::virtio_gpu::submit_3d(ctx_id, bytes))
}

/// DRM_FORMAT_XRGB8888 (drm_fourcc.h: fourcc_code('X', 'R', '2', '4')).
pub const FORMAT_XRGB8888: u32 = u32::from_le_bytes(*b"XR24");
/// DRM_FORMAT_ARGB8888.
pub const FORMAT_ARGB8888: u32 = u32::from_le_bytes(*b"AR24");

impl Device {
    pub const fn new(driver: &'static Driver) -> Self {
        // SAFETY: drm_device is plain C data; all zeroes is its empty state.
        let mut raw: bindings::drm_device = unsafe { core::mem::zeroed() };
        raw.driver = &driver.0;
        raw.index = -1;
        Self(UnsafeCell::new(raw))
    }

    /// Add `output` (before register()): its primary plane scans out
    /// `formats`, its cursor plane `cursor`; no cursor formats, no cursor
    /// plane.
    pub fn add_output(
        &'static self,
        output: &'static Output,
        formats: &'static [u32],
        cursor: &'static [u32],
    ) -> Result {
        // SAFETY: all live for ever; registration has not happened, so the
        // core is not reading the device yet.
        from_c(unsafe {
            bindings::drm_output_init(
                self.0.get(),
                output.0.get(),
                formats.as_ptr(),
                formats.len() as u32,
                cursor.as_ptr(),
                cursor.len() as u32,
            )
        })
    }

    /// The device it drives, its parent in /sys (before register()).
    pub fn set_parent(&'static self, parent: Option<crate::device::Device>) {
        // SAFETY: registration has not happened; nothing reads the field yet.
        unsafe { (*self.0.get()).dev = parent.map_or(core::ptr::null_mut(), |p| p.as_raw()) };
    }

    /// Publish the device as /dev/dri/cardN.
    pub fn register(&'static self) -> Result {
        // SAFETY: the device lives for ever, as drm_dev_register() needs.
        from_c(unsafe { bindings::drm_dev_register(self.0.get()) })
    }

    /// Offer the device as /dev/fbN and hand it the console (after
    /// register()).
    pub fn client_setup(&'static self) -> Result {
        // SAFETY: the device lives for ever and is registered.
        from_c(unsafe { bindings::drm_client_setup(self.0.get()) })
    }

    /// The modes of its outputs changed (after register()): clients that
    /// listen to udev ask for them again.
    pub fn hotplug_event(&'static self) -> Result {
        // SAFETY: the device lives for ever and is registered.
        from_c(unsafe { bindings::drm_sysfs_hotplug_event(self.0.get()) })
    }

    /// N of /dev/dri/cardN, once registered.
    pub fn index(&self) -> i32 {
        // SAFETY: see the Sync impl.
        unsafe { (*self.0.get()).index }
    }
}

/// A CRTC with its planes, encoder and connector (struct drm_output).
pub struct Output(UnsafeCell<bindings::drm_output>);

// SAFETY: the C core owns the contents once added; Rust only passes it on.
unsafe impl Sync for Output {}

impl Output {
    pub const fn new() -> Self {
        // SAFETY: plain C data, empty when zeroed.
        Self(UnsafeCell::new(unsafe { core::mem::zeroed() }))
    }

    /// The host offers `width` x `height` here (0 x 0: disconnected).
    pub fn set_mode(&self, width: u32, height: u32) {
        // SAFETY: the connector is part of this output, which lives for ever.
        unsafe { bindings::drm_connector_set_mode(&mut (*self.0.get()).connector, width, height) }
    }

    /// The EDID its display gave, empty when it gave none; EINVAL, and none
    /// is kept, when it is damaged.
    pub fn set_edid(&self, edid: &[u8]) -> Result {
        // SAFETY: as in set_mode(); C copies the bytes of the slice.
        from_c(unsafe {
            bindings::drm_edid_connector_update(
                &mut (*self.0.get()).connector,
                edid.as_ptr(),
                edid.len() as u32,
            )
        })
    }

    /// After set_mode(): the standard sizes too, on a display that shows
    /// any size (once added to its device).
    pub fn add_standard_modes(&self) {
        // SAFETY: as in set_mode(); add_output() gave the connector its device.
        unsafe { bindings::drm_add_modes_noedid(&mut (*self.0.get()).connector) }
    }
}

/// A framebuffer the core handed to the driver (struct drm_framebuffer).
pub struct Framebuffer {
    raw: *mut bindings::drm_framebuffer,
}

impl Framebuffer {
    fn get(&self) -> &bindings::drm_framebuffer {
        // SAFETY: the core keeps the framebuffer alive across the hook.
        unsafe { &*self.raw }
    }

    pub fn width(&self) -> u32 {
        self.get().width
    }

    pub fn height(&self) -> u32 {
        self.get().height
    }

    pub fn pitch(&self) -> u32 {
        self.get().pitch
    }

    pub fn offset(&self) -> u32 {
        self.get().offset
    }

    pub fn format(&self) -> u32 {
        self.get().format
    }

    /// The pinned frames of its GEM object, one per page.
    pub fn pages(&self) -> &[usize] {
        let fb = self.get();
        // SAFETY: the object outlives the framebuffer, and its pages stay
        // pinned until the framebuffer is destroyed.
        unsafe {
            let n = (*fb.obj).size / 4096;
            core::slice::from_raw_parts(fb.pages, n)
        }
    }

    /// The host resource its GEM object already is, when a client made it with
    /// virtio-gpu's RESOURCE_CREATE (C virtgpu_bo_resource()).
    pub fn host_resource(&self) -> Option<u32> {
        // SAFETY: the framebuffer holds a reference to its GEM object.
        let id = unsafe { bindings::virtgpu_bo_resource(self.get().obj) };
        (id != 0).then_some(id)
    }

    /// Copy `clip` of the framebuffer into device memory: its first pixel
    /// goes to `at` in `dst`, a line every `pitch` bytes. EINVAL: the
    /// rectangle is not inside the framebuffer or its copy not inside `dst`.
    pub fn copy_to(&self, dst: &Regs, at: usize, pitch: usize, clip: Rect) -> Result {
        let w = clip.x2.saturating_sub(clip.x1) as usize;
        let h = clip.y2.saturating_sub(clip.y1) as usize;
        if w == 0 || h == 0 {
            return Ok(());
        }
        if clip.x2 as u32 > self.width() || clip.y2 as u32 > self.height() {
            return Err(EINVAL);
        }
        let len = (h - 1).checked_mul(pitch).and_then(|n| n.checked_add(w * 4)).ok_or(EINVAL)?;
        let out = dst.sub(at, len).ok_or(EINVAL)?;
        let raw: *const Rect = &clip;
        // SAFETY: `out` maps `len` bytes, all the lines of the copy; the
        // rectangle, a uapi struct drm_clip_rect as Rect mirrors it, is
        // inside the framebuffer, whose pages are pinned.
        unsafe { bindings::drm_fb_memcpy(out.as_ptr().cast(), pitch as u32, self.raw, raw.cast()) };
        Ok(())
    }

    /// The driver's word for this framebuffer (0 until set).
    pub fn driver_data(&self) -> usize {
        self.get().driver_private as usize
    }

    pub fn set_driver_data(&self, value: usize) {
        // SAFETY: hooks run under the core's modeset lock, one at a time.
        unsafe { (*self.raw).driver_private = value as *mut core::ffi::c_void }
    }
}

/// A plane whose state a commit changed (struct drm_plane).
pub struct Plane {
    raw: *mut bindings::drm_plane,
}

/// A rectangle in pixels: x1, y1 inclusive, x2, y2 exclusive.
#[derive(Clone, Copy)]
#[repr(C)]
pub struct Rect {
    pub x1: u16,
    pub y1: u16,
    pub x2: u16,
    pub y2: u16,
}

impl Plane {
    fn get(&self) -> &bindings::drm_plane {
        // SAFETY: the core keeps the plane for ever.
        unsafe { &*self.raw }
    }

    pub fn is_cursor(&self) -> bool {
        self.get().type_ == bindings::drm_plane_type_DRM_PLANE_TYPE_CURSOR
    }

    /// Index of the CRTC it shows on, None when off or the CRTC is inactive.
    pub fn crtc_index(&self) -> Option<u32> {
        let crtc = self.get().state.crtc;
        // SAFETY: CRTCs live for ever.
        (!crtc.is_null() && unsafe { (*crtc).state.active }).then(|| unsafe { (*crtc).index })
    }

    /// Index of the only CRTC it can show on.
    pub fn possible_crtc(&self) -> u32 {
        self.get().possible_crtcs.trailing_zeros()
    }

    pub fn fb(&self) -> Option<Framebuffer> {
        let fb = self.get().state.fb;
        (!fb.is_null()).then_some(Framebuffer { raw: fb })
    }

    /// Source rectangle in whole pixels: x, y, width, height.
    pub fn src(&self) -> (u32, u32, u32, u32) {
        let s = &self.get().state;
        (s.src_x >> 16, s.src_y >> 16, s.src_w >> 16, s.src_h >> 16)
    }

    /// Where it shows on the CRTC: x, y.
    pub fn position(&self) -> (i32, i32) {
        let s = &self.get().state;
        (s.crtc_x, s.crtc_y)
    }

    /// A cursor's hotspot inside its image.
    pub fn hotspot(&self) -> (i32, i32) {
        let s = &self.get().state;
        (s.hotspot_x, s.hotspot_y)
    }
}

/// What a KMS driver does; the C core calls it under its modeset lock.
pub trait Kms: Sync + 'static {
    fn fb_create(fb: &Framebuffer) -> Result;
    fn fb_destroy(fb: &Framebuffer);
    fn plane_update(plane: &Plane);
    fn fb_dirty(fb: &Framebuffer, clips: &[Rect]);
}

/// The C table of a Kms implementation.
pub struct KmsTable(bindings::drm_kms_funcs);

// SAFETY: function pointers only.
unsafe impl Sync for KmsTable {}

pub struct KmsFuncs<T>(PhantomData<T>);

impl<T: Kms> KmsFuncs<T> {
    pub const TABLE: KmsTable = KmsTable(bindings::drm_kms_funcs {
        fb_create: Some(Self::fb_create),
        fb_destroy: Some(Self::fb_destroy),
        plane_update: Some(Self::plane_update),
        fb_dirty: Some(Self::fb_dirty),
    });

    extern "C" fn fb_create(fb: *mut bindings::drm_framebuffer) -> i32 {
        match T::fb_create(&Framebuffer { raw: fb }) {
            Ok(()) => 0,
            Err(e) => e.to_c(),
        }
    }

    extern "C" fn fb_destroy(fb: *mut bindings::drm_framebuffer) {
        T::fb_destroy(&Framebuffer { raw: fb })
    }

    extern "C" fn plane_update(plane: *mut bindings::drm_plane) {
        T::plane_update(&Plane { raw: plane })
    }

    extern "C" fn fb_dirty(
        fb: *mut bindings::drm_framebuffer,
        clips: *const bindings::drm_clip_rect,
        n: u32,
    ) {
        let clips = if clips.is_null() || n == 0 {
            &[][..]
        } else {
            // SAFETY: the core passes n rectangles of uapi struct
            // drm_clip_rect, which Rect mirrors.
            unsafe { core::slice::from_raw_parts(clips.cast::<Rect>(), n as usize) }
        };
        T::fb_dirty(&Framebuffer { raw: fb }, clips)
    }
}
