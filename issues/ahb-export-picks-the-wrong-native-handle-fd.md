# ahb_export picks the wrong native_handle_t fd

`compositor/src/ahb_export.rs:106` takes `native_handle_t.data[0]` as the
backing dmabuf and comments that the other fds are "gralloc bookkeeping,
not memory". On this device that is backwards: `data[0]` is the
bookkeeping and `data[1]` is the memory.

Measured two independent ways on the Motorola Edge 40 Neo (MediaTek
mt6879 gralloc), both for `AHardwareBuffer_allocate` — the exact API this
path consumes:

- `tests/apps/tawc-ahb-handle-test` (rootfs, libhybris), across
  `FORMAT_BLOB` (the host-visible case that is this path's only caller),
  RGBA GPU-only and RGBA GPU+CPU.
- `tests/apps/tawc-app-egl-probe` stage 3 (NDK, in the app process under
  `untrusted_app`).

Both give the same `numFds=3` layout:

```
data[0] = anon_inode:gralloc_extra   metadata, lseek fails
data[1] = /dmabuf:Gralloc            the pixels, exact requested size
data[2] = /dev/ashmem<uuid>          gralloc bookkeeping
```

So the exported fd is gralloc's metadata inode, not the buffer. `lseek`
on it fails, which is a cheap way to tell the two apart, but the reliable
test is `readlink("/proc/self/fd/<n>")` — pick the fd gralloc names
`dmabuf`, not a fixed index.

Only the gfxstream/kumquat path reaches this code, which is why nothing
has visibly broken: the shipped `android_wlegl` path is unaffected
because `compositor/native/wlegl_import.c` passes the whole handle to
`AHardwareBuffer_createFromHandle` and lets gralloc sort it out.

The original comment was not wrong when written — it was checked for
`hybris_gralloc_allocate`, not for `AHardwareBuffer_allocate`, and the
two do not produce the same handle layout here.

Fix: select the fd by reading `/proc/self/fd/<n>` and matching the
dmabuf target, and error out rather than shipping a metadata fd if no fd
matches. Note that the layout is vendor-specific, so any index-based
rule — `data[1]` included — is the same bug with a different constant.
