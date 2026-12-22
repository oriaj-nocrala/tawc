# `zwp_linux_dmabuf_v1` in tawc, and what it would take to accelerate nested KWin

Two linked threads, in order. The second cannot start until the first
lands, because nested KWin currently fails *silently* and dmabuf-v1 is
the only thing that will make it say anything.

Read first — these are instructions, not background:

- [notes/gpu-strategy.md](../notes/gpu-strategy.md) **"Buffer Sharing via
  AHardwareBuffer"** — the shipped AHB path, and the 2026-09-02
  correction block with the dmabuf findings this plan builds on.
- [notes/gfxstream-bridge.md](../notes/gfxstream-bridge.md) lines around
  the "Update (May 2026)" / "Correction (2026-09-02)" pair — why the
  dmabuf-v1 stepping stone was retired, and why that reasoning is now
  partly void.
- `compositor/src/wlegl.rs` + `compositor/native/wlegl_import.c` — the
  android_wlegl import path any dmabuf path has to sit beside.
- `tests/apps/tawc-dmabuf-test/` and `tests/apps/tawc-ahb-handle-test/` —
  the rootfs-side reproducers, run under libhybris. Rebuild with
  `cd tests/apps && make tawc-dmabuf-test tawc-ahb-handle-test`.
- `tests/apps/tawc-app-egl-probe/` — the *app*-side reproducer, the one
  that settled step 0. NDK-built, runs on Android's own EGL in the app
  process; see step 0 for how to stage and run it.
- `tests/apps/tawc-dmabuf-client-test/` — the protocol-side client that
  settled step 1: gralloc buffer in, `zwp_linux_buffer_params_v1` out.
  Deployed by `scripts/run-integration-tests.sh`; run it by hand with
  `scripts/rootfs-run.sh '/usr/local/bin/tawc-dmabuf-client-test --seconds 12'`.

## Step 0 — check the premise before writing any code — **DONE, premise refuted**

The premise was that tawc cannot import a dmabuf, because it runs on
Android's `libEGL.so` (META-EGL), the wrapper that filters
`EGL_EXT_image_dma_buf_import` out of the extension string. **The
filtering is cosmetic.** META-EGL hides the extension *string* and
forwards the entry points anyway.

Measured with `tests/apps/tawc-app-egl-probe` — an NDK binary staged as a
jniLib and run through the exec broker, so it inherits the app's uid and
`untrusted_app:s0:c134,...` domain, which is the compositor's own
context. Full write-up in
[notes/gpu-strategy.md](../notes/gpu-strategy.md) "Follow-up
(2026-09-02)". In short:

- The extension is indeed absent from `eglQueryString(EGL_EXTENSIONS)`.
- `eglGetProcAddress` resolves `eglCreateImageKHR`,
  `glEGLImageTargetTexture2DOES`, `eglQueryDmaBufFormatsEXT` and
  `eglQueryDmaBufModifiersEXT` regardless, and they are live: 39 formats,
  33 modifiers for ABGR8888 (LINEAR + the ARM AFBC set).
- `eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT)` succeeds, the image is
  FBO-complete, and readback is byte-exact. Zero-copy.
- Same across processes, which is the shape dmabuf-v1 uses: a separate
  process allocates through gralloc and passes the dmabuf over
  `SCM_RIGHTS`; the app imports and samples it byte-exact.

So none of options 1–3 are needed. **tawc can advertise
`zwp_linux_dmabuf_v1` honestly today**, on stock Android EGL, with no
unfiltered driver, no second EGL stack, and no `android_wlegl` side
channel. The one rule: do not gate anything on the extension string —
probe `eglGetProcAddress` instead.

Option 1 (the sphal route) was tested too and also works, including two
EGL stacks coexisting in one process — but only from a fork-exec'd
binary. `android_get_exported_namespace` lives in `libdl_android.so`, not
`libdl.so`, and `libdl_android.so` is not in `public.libraries.txt`, so
`libcompositor.so` in the app's classloader namespace could not reach it.
Moot; recorded in the notes so it is not re-derived.

Rerun the probe with:

```sh
cd tests/apps && make tawc-app-egl-probe
cp ../../build/test-apps/android-aarch64/tawc-app-egl-probe/tawc-app-egl-probe \
   ../../app/src/main/jniLibs/arm64-v8a/libtawc-app-egl-probe.so
scripts/app-build-install.sh --no-launch
NLD=$(adb shell pm path me.phie.tawc | sed 's|package:||; s|/base.apk||')/lib/arm64
scripts/tawc-exec.sh -- "$NLD/libtawc-app-egl-probe.so"
```

It is staged in `jniLibs/` right now, so it ships in the current debug
APK. Drop the `.so` and rebuild to get rid of it.

## Step 1 — advertise `zwp_linux_dmabuf_v1` — **DONE, verified end to end on device**

Run on the Motorola Edge 40 Neo, 2026-09-02. The global is advertised at
**v5** with **310 format/modifier pairs**, and a real client's gralloc
buffer travels `zwp_linux_buffer_params_v1` and lands on screen sampled
correctly. Nothing here is owed any more; step 2 is unblocked.

What landed:

- **The smithay fork's EGL capability detection**
  (`deps/smithay/src/backend/egl/display.rs`). `EGLExtensions::from_display`
  decided `has_import_dmabuf` purely from the extension string, which
  Android's META-EGL filters, so smithay disabled dmabuf import on hardware
  that does it fine. It now falls back to a *functional* probe — call
  `eglQueryDmaBufFormatsEXT` and require a non-empty format list — rather
  than a pointer check, because `eglGetProcAddress` may legally return
  non-null for unsupported functions. Gated on `cfg!(target_os = "android")`
  so no other platform's detection changes. Everything downstream
  (`get_dmabuf_formats`, `create_image_from_dmabuf`,
  `GlesRenderer::import_dmabuf`) then works unmodified. **Uncommitted**; the
  pin in `deps/deps.list` is untouched, so the checkout is a tracked edit,
  which `depTreeState` picks up but which still needs the usual fork
  discipline before it can ship.
- **`compositor/src/dmabuf.rs`** — the format table comes from
  `EGLDisplay::dmabuf_texture_formats()`, i.e. from the driver, and
  `main_device()` picks the `dev_t` (see below).
- **`compositor/src/compositor.rs`** — `DmabufState` on `TawcState` plus a
  `DmabufHandler` impl. The global is created with
  `create_global_with_default_feedback`, which is what makes it **version 5**;
  smithay's plain `create_global` is version 3. As predicted, the fork's
  blanket `delegate_dispatch2!` supplied every Dispatch impl — the dmabuf
  module is written against `Dispatch2`.
- `dmabuf_imported` imports eagerly rather than at first draw, so
  `zwp_linux_buffer_params_v1.create` answers created/failed truthfully and a
  client that we cannot sample can still fall back. The texture is dropped
  immediately: `GlesRenderer` caches it against the `Dmabuf`, so the
  draw-time import is a cache hit, not a second EGLImage.
- **`compositor/src/render.rs`** — dmabuf surfaces get their own debug tint
  (orange) instead of falling into the magenta SHM bucket, which would have
  labelled the fast path as the software fallback.
- The global is **not** created when the driver reports no importable
  formats or there is no DRM node to name. Advertising a global whose buffer
  creation always fails is worse than not advertising it.

### The `dev_t`, which is still the weak point

`DmabufFeedbackBuilder::new` needs a `main_device`, and this phone has no
render node — `/dev/dri/` holds only `card0`, `system:system 0660`, which an
`untrusted_app` cannot open. `main_device()` prefers `renderD*` and falls
back to `card*`, so on this device it reports `card0`.

That is a deliberate choice of failure mode, not a fix: a client that needs
to open the device now fails with a permission error naming a real node,
which is readable, instead of failing against a synthetic or zero `dev_t`,
which is not. Smithay never opens the number itself. **Any client that
genuinely needs to allocate through DRM is still stuck**, and reading the
resulting error is exactly what step 2 is for.

### Verified on device (2026-09-02, Motorola Edge 40 Neo)

- **`/dev/dri` and `/dev/mali0` re-measured from the app process** (through
  the exec broker, so `uid=10390 u:r:untrusted_app:s0:c134,...` — the
  compositor's own uid and domain). The inherited claim holds exactly:
  `/dev/dri` contains only `card0`, `system:system 0660`,
  `u:object_r:dri_device:s0`, and opening it from the app fails
  `Permission denied`; no `renderD*` exists (nor `/dev/kgsl-3d0`).
  `/dev/mali0` is `system:graphics 0666`, `u:object_r:gpu_device:s0`, and
  opens fine.
- **`scripts/run-integration-tests.sh dmabuf` passes**, 2/2. Note the bug it
  hid: `tests/integration/tests/dmabuf.rs` was never declared in
  `tests/integration/tests/integration.rs`, so the filter matched **zero**
  tests and the run still exited 0. `mod dmabuf;` added. Any new module here
  needs that line or it silently does not exist.
- **The global is real, at v5.** `tawc-globals-test` against the live
  compositor lists 21 globals including `zwp_linux_dmabuf_v1 v5`
  (`create_global_with_default_feedback`, as intended — plain `create_global`
  would have given v3). Compositor log:
  `dmabuf: advertising zwp_linux_dmabuf_v1 with 310 format/modifier pairs`,
  preceded by the expected `no render node in /dev/dri; reporting card0 as
  the main device` warning. Worth knowing the dmabuf test *passes* rather
  than fails when the global is missing (deliberate skip branch) — read the
  compositor log, not just the test result.
- **No regression in the shipped AHB path**:
  `scripts/run-integration-tests.sh libhybris` is 12 passed / 2 ignored
  (the two pre-existing `libhybris_zink` ignores), so the smithay
  `EGLExtensions::from_display` functional probe did not disturb the
  android_wlegl path.

### The end-to-end client, and why it had to be written

Nothing in the rootfs could produce a dmabuf: every producer allocates
through GBM, which needs a render node this phone does not have.
`weston-simple-dmabuf-egl` dies with `Failed to open drm render node
/dev/dri/renderD128`; Firefox's own probe agrees (`vaapitest: VA-API test
failed: failed to open renderDeviceFD`). So the Firefox "stops tinting
magenta" check from `notes/firefox.md` was moot and stays moot — with no
render node Firefox has no dmabuf path to take. Revisit it only if a
render node ever appears.

`tests/apps/tawc-dmabuf-client-test` goes around that through gralloc:
allocate with `hybris_gralloc_allocate` (CPU usage flags, so linear),
fill a solid known colour through the CPU mapping, pick the dmabuf fd by
reading `/proc/self/fd` — `data[0]` is `anon_inode:gralloc_extra`,
`data[1]` is `/dmabuf:Gralloc`, `data[2]` ashmem, exactly as the
`ahb_export.rs` issue says — and submit it with the **non-immed**
`create`, so the compositor's eager import answers created/failed
truthfully. It binds the global at v3: the format/modifier events stop
there, and v4+ feedback would need a format-table memfd parser for no
extra coverage.

Measured:

```
DMABUF_CLIENT global version=5 bound=3 format_events=310 abgr8888_modifiers=34
DMABUF_CLIENT gralloc 540x1088 stride_px=544 numFds=3
DMABUF_CLIENT handle-fd index=0 dmabuf=0 link=anon_inode:gralloc_extra
DMABUF_CLIENT handle-fd index=1 dmabuf=1 link=/dmabuf:Gralloc
DMABUF_CLIENT create modifier=0x0000000000000000 result=created
DMABUF_CLIENT frames 653
```

`dmabuf::test_gralloc_buffer_round_trips_through_linux_dmabuf` pins all
three halves of that: `created` (the import produced a real texture), the
new `surfaces_dmabuf` query-state counter (it is on the dmabuf draw path,
not silently reclassified as SHM), and the window's **centre pixel**
matching the fill colour (it is sampled correctly — a wrong modifier or
stride imports fine and draws garbage, which only a pixel read catches).
The centre is samplable because the debug tint only touches a 10% band
along each edge (`render.rs` `TINT_EDGE_FADE`).

`surfaces_dmabuf` is new: `attached_buffer_counts` now returns
`(wlegl, shm, dmabuf)` and the split mirrors
`render::surface_kind_for_buffer`, so the counter and the pixels cannot
disagree.

No regressions: `libhybris` 12 passed / 2 ignored, `rendering` 2/2,
`cpu_graphics` 4/4.

## Step 2 — make nested KWin talk

Today `kwin_wayland` nested on tawc prints exactly this, with the
hardware path enabled and `QT_LOGGING_RULES="kwin*=true"`:

```
kwin_core: Configured compositor not supported by Platform. Falling back to defaults
kwin_core: Attempting to load the QPainter scene
```

and **zero** mentions of gbm, EGL, OpenGL, dmabuf or DRM in the whole
log. It discards OpenGL before trying, and there is no diagnostic string
in `libkwin.so.6.7.4` for that case, hence the silence.

What the binary does show:

```
KWin::DrmDevice(QString path, dev_t, FileDescriptor, gbm_device*)
KWin::GbmGraphicsBufferAllocator(gbm_device*)
renderD          15 references
libinput        201     (native session only — nested gets input from Wayland)
wl_egl_window     0
```

So every buffer KWin allocates comes from a `gbm_device` hanging off a
`DrmDevice`, and it has no `wl_egl_window` fallback. **Inferred, not
proven:** the nested backend learns which device to open from the host's
`zwp_linux_dmabuf_v1` main device, which is why it bails without a word
against a compositor that advertises none.

Re-run the probe after step 1 lands and read the new error. The script
used, for reuse:

```sh
mkdir -p /run/user/0 && chmod 700 /run/user/0
export XDG_RUNTIME_DIR=/run/user/0 QT_FORCE_STDERR_LOGGING=1
export QT_LOGGING_RULES="kwin*=true;qt.qpa.*=true"
# deliberately NOT setting QT_QUICK_BACKEND=software / LIBGL_ALWAYS_SOFTWARE
timeout 25 dbus-run-session -- kwin_wayland --wayland-display "$WAYLAND_DISPLAY"
```

Filter the log: it drowns in `kwin_core: Detected a touch move that
never has been down`. Kill leftover `kwin_wayland`/`plasmashell` between
runs with `pkill -x`, never `pkill -f` (a script whose own argv contains
the name kills itself), or later `ps` checks lie.

### The speculative route beyond that

Untested, recorded so it is not re-derived from scratch. A render node
needs no modesetting and no DRM master — `VERSION`, `GET_CAP`,
`PRIME_HANDLE_TO_FD`, `GEM_CLOSE` is close to the whole surface — which
is a far smaller thing to synthesise than the KMS + `libinput` + udev +
seat stack a *native* KWin session would need. The chain would be:
a synthetic `/dev/dri/renderD*` through tawcroot's existing ioctl
interception, a `libgbm` backend (`GBM_BACKEND` / `gbm_backend_v0` is a
real loadable ABI) that allocates through gralloc, an
`EGL_PLATFORM_GBM` implementation in the libhybris fork, and tawc
importing the resulting dmabufs. Every piece is in code we own. Nobody
has checked whether KWin is satisfied by it — step 2's error message is
what tells you.

**Not** on the table: Plasma as the sole compositor. The GPU on this
device is `/dev/mali0` (Mali kbase uAPI, 10,106), not a DRM device;
`card0` is MediaTek's KMS display node, `system:system 0660`, and
SurfaceFlinger holds the display. Faking DRM master is the small part —
after it you still owe a userspace KMS driver, a GPU driver Mesa can
load for kbase (does not exist), and fake udev/libinput/seat.

## Pending, related, not started

- **`compositor/src/ahb_export.rs:106` is wrong on this device.**
  Written up in
  `issues/ahb-export-picks-the-wrong-native-handle-fd.md`, and
  re-confirmed from the NDK side by `tawc-app-egl-probe` stage 3. It
  takes `native_handle_t.data[0]` as the backing dmabuf and comments
  that the other fds are "gralloc bookkeeping, not memory".
  `tests/apps/tawc-ahb-handle-test` shows that for
  `AHardwareBuffer_allocate` — the exact API that path consumes — across
  `FORMAT_BLOB` (the host-visible case that is its only caller),
  RGBA GPU-only and RGBA GPU+CPU, all three give
  `data[0] = anon_inode:gralloc_extra` (metadata, `lseek` fails) and the
  dmabuf in `data[1]` (`/dmabuf:Gralloc`, exact requested size).
  Pick the fd by reading `/proc/self/fd/<n>`, not by index. Only the
  gfxstream/kumquat path uses it; the shipped android_wlegl path is fine
  because `wlegl_import.c` passes the whole handle.
- **The libhybris change is not in a fork yet.** `hybris_dlopen_gl_driver`
  lives in `deps/libhybris-patches/libhybris/`, applied by
  `scripts/build-libhybris.sh`. The smithay dmabuf probe is likewise in
  `deps/smithay-patches/smithay/`. To fold either into a fork, bump its
  pin in `deps/deps.list` and delete the patch.
