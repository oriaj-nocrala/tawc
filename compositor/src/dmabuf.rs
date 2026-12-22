//! `zwp_linux_dmabuf_v1` support.
//!
//! The format/modifier table is whatever the vendor driver says it can import,
//! read back through smithay's `EGLDisplay`. Do not gate any of this on the EGL
//! extension string: Android's libEGL.so (META-EGL) filters
//! `EGL_EXT_image_dma_buf_import` out of it while still forwarding the entry
//! points, so the string says "no" on hardware that imports dmabufs fine. The
//! smithay fork probes the driver functionally instead (see
//! `EGLExtensions::from_display`), which is why `dmabuf_texture_formats()` is
//! non-empty here at all. Measurements behind that: notes/gpu-strategy.md,
//! "Follow-up (2026-09-02)".

use std::os::unix::fs::MetadataExt;

use log::{info, warn};
use smithay::backend::allocator::format::FormatSet;
use smithay::backend::egl::EGLDisplay;
use smithay::wayland::dmabuf::{DmabufFeedback, DmabufFeedbackBuilder};

/// The `dev_t` reported as `zwp_linux_dmabuf_feedback_v1.main_device`.
///
/// Clients use it to pick a device to allocate on. A render node is the right
/// answer and the only one a client can be expected to open unprivileged, so
/// prefer `renderD*`; fall back to `card*` so the number at least names this
/// GPU's real DRM device.
///
/// **This phone has no render node.** `/dev/dri/` holds only `card0`, owned
/// `system:system 0660`, which an `untrusted_app` cannot open. Reporting it is
/// still better than reporting nothing: a client that needs to open the device
/// fails with a permission error naming the node, which is a readable
/// diagnostic, where a synthetic or zero `dev_t` produces a confusing one. Any
/// client that actually needs to allocate through DRM is out of luck until
/// there is a node to open — see plans/dmabuf-v1-and-nested-kwin.md.
pub fn main_device() -> Option<libc::dev_t> {
    let mut card: Option<(String, libc::dev_t)> = None;

    let entries = match std::fs::read_dir("/dev/dri") {
        Ok(entries) => entries,
        Err(err) => {
            info!("dmabuf: no /dev/dri ({err}); not advertising zwp_linux_dmabuf_v1");
            return None;
        }
    };

    for entry in entries.flatten() {
        let name = entry.file_name().to_string_lossy().into_owned();
        let rdev = match entry.metadata() {
            Ok(meta) => meta.rdev(),
            Err(_) => continue,
        };
        if name.starts_with("renderD") {
            info!("dmabuf: main device {name} (render node)");
            return Some(rdev);
        }
        if name.starts_with("card") && card.is_none() {
            card = Some((name, rdev));
        }
    }

    match card {
        Some((name, rdev)) => {
            warn!(
                "dmabuf: no render node in /dev/dri; reporting {name} as the main device. \
                 Clients that need to open it will fail — it is not app-accessible."
            );
            Some(rdev)
        }
        None => {
            info!("dmabuf: /dev/dri has no usable node; not advertising zwp_linux_dmabuf_v1");
            None
        }
    }
}

/// Build the default feedback advertised to every client, or `None` if this
/// device cannot back a truthful `zwp_linux_dmabuf_v1`.
///
/// `None` means do not create the global at all. Advertising a global whose
/// buffer creation always fails is worse than not advertising: clients probe
/// for it and stop using paths that do work.
pub fn default_feedback(egl_display: &EGLDisplay) -> Option<DmabufFeedback> {
    // FormatSet exposes only iteration and `contains`, so count once here and
    // reuse it for both the emptiness check and the log line.
    let formats: FormatSet = egl_display.dmabuf_texture_formats().clone();
    let format_count = formats.iter().count();
    if format_count == 0 {
        info!("dmabuf: driver reports no importable formats; not advertising zwp_linux_dmabuf_v1");
        return None;
    }

    let main_device = main_device()?;

    // A single tranche: one GPU, one set of formats, no scanout preference to
    // express — Android owns the flip and we never hand a client buffer to a
    // plane ourselves.
    match DmabufFeedbackBuilder::new(main_device, formats.iter().copied()).build() {
        Ok(feedback) => {
            info!(
                "dmabuf: advertising zwp_linux_dmabuf_v1 with {} format/modifier pairs",
                format_count
            );
            Some(feedback)
        }
        Err(err) => {
            // The only failure mode is not being able to create the sealed
            // memfd holding the format table.
            warn!("dmabuf: could not build feedback format table: {err}");
            None
        }
    }
}
