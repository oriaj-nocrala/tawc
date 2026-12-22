//! `zwp_linux_dmabuf_v1` advertisement.
//!
//! tawc imports dmabufs through Android's own libEGL, which filters
//! `EGL_EXT_image_dma_buf_import` out of the extension string while still
//! forwarding the entry points — so the capability is real but invisible to
//! anything that trusts the string. The smithay fork probes the driver
//! functionally instead; these tests guard the result of that probe reaching
//! clients. See notes/gpu-strategy.md "Follow-up (2026-09-02)".
//!
//! Version matters as much as presence: smithay's plain `create_global` yields
//! a version 3 global, and both Xwayland's GLAMOR and KWin's nested backend
//! check for version 4 specifically. A regression to v3 looks fine in a
//! registry listing and silently loses both.

use std::io::{BufRead, BufReader};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use tawc_integration::helpers::{assert_compositor_clean, TIMEOUT};
use tawc_integration::rootfs_process::RootfsProcess;
use tawc_integration::{adb, compositor, rootfs, GraphicsBackend};

/// The compositor advertises `zwp_linux_dmabuf_v1` at version 4 or newer.
///
/// Skipped rather than failed when the global is absent: a device whose driver
/// reports no importable formats, or which has no DRM node to name as the
/// feedback main device, correctly declines to advertise it (see
/// `compositor/src/dmabuf.rs`). Advertising a global whose buffer creation
/// always fails would be worse than not advertising — clients probe for it and
/// abandon paths that do work.
#[test]
#[cfg_attr(
    tawc_skip_libhybris_on_target,
    ignore = "no vendor dmabuf import on the x86 emulator"
)]
fn test_dmabuf_v1_advertised_at_v4_or_newer() {
    tawc_integration::helpers::test_init();

    let bin = rootfs::ensure_tawc_globals_test().expect("tawc-globals-test not deployed");
    let out = adb::rootfs_run(&format!("{bin} zwp_linux_dmabuf_v1:4"))
        .expect("failed to run tawc-globals-test in chroot");
    let stdout = String::from_utf8_lossy(&out.stdout);

    assert!(
        stdout.contains("globals:"),
        "tawc-globals-test did not reach the registry — compositor down?\n\
         stdout:\n{stdout}\nstderr:\n{}",
        String::from_utf8_lossy(&out.stderr)
    );

    if stdout.contains("MISSING  zwp_linux_dmabuf_v1") {
        eprintln!(
            "zwp_linux_dmabuf_v1 not advertised on this device; \
             see the compositor log for which precondition failed"
        );
        return;
    }

    assert!(
        !stdout.contains("TOO OLD  zwp_linux_dmabuf_v1"),
        "zwp_linux_dmabuf_v1 advertised below v4 — Xwayland GLAMOR and nested \
         KWin both check for v4 and will silently decline it. Is the global \
         being created with `create_global` instead of \
         `create_global_with_default_feedback`?\nstdout:\n{stdout}"
    );
}

/// The globals a nested KWin refuses to start without stay advertised.
///
/// Every one of these is a hard requirement in KWin's nested Wayland backend:
/// it logs "<protocol> isn't supported by the host compositor" and exits 1 out
/// of performStartup, so dropping one shows up only as a silent exit. Commit
/// f28a8b4 added them; this pins them so they cannot be quietly lost.
#[test]
fn test_nested_compositor_globals_present() {
    tawc_integration::helpers::test_init();

    let bin = rootfs::ensure_tawc_globals_test().expect("tawc-globals-test not deployed");
    let required = [
        "wp_single_pixel_buffer_manager_v1:1",
        "zwp_pointer_constraints_v1:1",
        "wp_presentation:1",
        "xdg_toplevel_icon_manager_v1:1",
        "zwp_keyboard_shortcuts_inhibit_manager_v1:1",
        "wp_viewporter:1",
        "wp_fractional_scale_manager_v1:1",
    ]
    .join(" ");

    let out = adb::rootfs_run(&format!("{bin} {required}"))
        .expect("failed to run tawc-globals-test in chroot");
    let stdout = String::from_utf8_lossy(&out.stdout);

    assert!(
        out.status.success(),
        "a global a nested KWin requires is missing or too old — nested KWin \
         will exit 1 with no diagnostic\nstdout:\n{stdout}\nstderr:\n{}",
        String::from_utf8_lossy(&out.stderr)
    );
}

/// A gralloc buffer really does travel `zwp_linux_buffer_params_v1` and land on
/// screen — the end-to-end check the advertisement is worth nothing without.
///
/// `tawc-dmabuf-client-test` allocates through libhybris' gralloc (the only
/// dmabuf source on a device with no DRM render node — every GBM client here
/// dies on `/dev/dri/renderD128`), fills it a solid known colour, and submits
/// it with the non-immed `create`, so the compositor's eager import answers
/// created or failed truthfully.
///
/// Three things are asserted, and each rules out a different lie:
/// - the client reports `created`, so the compositor's `import_dmabuf`
///   produced a real texture rather than accepting the params blindly;
/// - `surfaces_dmabuf` counts it, so it is on the dmabuf draw path and not
///   quietly reclassified as SHM;
/// - the centre pixel is the fill colour, so the pixels are actually sampled
///   correctly. A wrong modifier or stride imports fine and draws garbage,
///   which only a pixel read catches. The centre is safe to sample because
///   the debug tint only touches a 10% band along each edge
///   (`render.rs` `TINT_EDGE_FADE`).
#[test]
#[cfg_attr(
    tawc_skip_libhybris_on_target,
    ignore = "needs libhybris gralloc; x86 emulator has none"
)]
fn test_gralloc_buffer_round_trips_through_linux_dmabuf() {
    tawc_integration::helpers::test_init();

    let bin = rootfs::ensure_tawc_dmabuf_client_test().expect("tawc-dmabuf-client-test not deployed");
    let mut client =
        RootfsProcess::spawn_with(GraphicsBackend::Libhybris, &format!("{bin} --seconds 30"))
            .expect("failed to spawn tawc-dmabuf-client-test");

    // Drain stdout on a thread: it is a pipe, so leaving it unread would block
    // the client once its buffer fills, and every assertion below quotes it.
    let output = Arc::new(Mutex::new(String::new()));
    {
        let stdout = client.take_stdout().expect("client stdout");
        let output = output.clone();
        thread::spawn(move || {
            for line in BufReader::new(stdout).lines().map_while(Result::ok) {
                let mut buf = output.lock().unwrap();
                buf.push_str(line.trim_end_matches('\r'));
                buf.push('\n');
            }
        });
    }
    let snapshot = || output.lock().unwrap().clone();

    // Wait for the compositor to see a dmabuf-backed surface rather than for a
    // line of client output: the client can print `created` a frame before the
    // compositor has anything attached.
    let deadline = Instant::now() + Duration::from_secs(30);
    let mut state = None;
    while Instant::now() < deadline {
        if !client.is_running() {
            break;
        }
        if let Ok(s) = compositor::query_state(TIMEOUT) {
            if s.surfaces_dmabuf >= 1 {
                state = Some(s);
                break;
            }
        }
        thread::sleep(Duration::from_millis(250));
    }

    let log = snapshot();
    let state = match state {
        Some(state) => state,
        None => {
            client.stop().ok();
            panic!(
                "no dmabuf-backed surface within 30s.\nclient output:\n{log}"
            );
        }
    };

    assert!(
        log.contains("result=created"),
        "client never got a wl_buffer back from create.\nclient output:\n{log}"
    );
    assert!(
        state.toplevels >= 1,
        "compositor sees no toplevel for the dmabuf client: {state:?}"
    );

    // Give the compositor a frame or two to actually draw it before reading pixels.
    thread::sleep(Duration::from_millis(500));
    let shot = adb::screencap_raw().expect("raw screencap");
    let (x, y) = (shot.width / 2, shot.height / 2);
    let [r, g, b, _a] = shot
        .pixel_rgba(x, y)
        .unwrap_or_else(|| panic!("screenshot missing centre pixel at {x},{y}"));

    // FILL_R/G/B in tawc-dmabuf-client-test.c. The tolerance covers the
    // compositor's own blend/rounding, not a different colour.
    let near = |got: u8, want: u8| (got as i32 - want as i32).abs() <= 12;
    assert!(
        near(r, 0x1e) && near(g, 0x7a) && near(b, 0xd2),
        "centre pixel is {r:#04x},{g:#04x},{b:#04x}, expected the client's \
         0x1e,0x7a,0xd2 fill — the buffer imported but sampled wrong (modifier \
         or stride).\nstate: {state:?}\nclient output:\n{}",
        snapshot()
    );

    client.stop().expect("dmabuf client failed to stop cleanly");
    assert_compositor_clean();
}
