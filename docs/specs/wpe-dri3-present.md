# Spec Delta: Direct X11 DMA-BUF presentation (DRI3 + Present)

Status: implemented

## Objective

Implement Option B for the X11 WPE web backend: present compatible
`WPEBufferDMABuf` frames directly as DRI3 pixmaps through X11 PresentPixmap,
without drawing them through the client GLES shader or calling
`eglSwapBuffers`. Keep the existing EGL path (Option A) and SHM path as
fallbacks.

The goal is to remove the daemon's client-side GL copy/swap from the
presentation path, not to lower `WPEWebProcess` rendering cost or bypass the
X server/compositor. Direct scanout remains outside the X11 client's control.

## Current Behavior

`docs/specs/wpe-web.md` V1 imports DMA-BUF buffers with
`wpe_buffer_import_to_egl_image()`, draws them with a GLES2 shader into an EGL
X11 window surface, and presents with `eglSwapBuffers()` (swap interval 1).
SHM buffers go through `XPutImage`. On EGL init failure the display falls back
to SHM.

## Assumptions

1. V1 supports X11 only. It requires a server with DRI3 `PixmapFromBuffers`
   (multi-plane/modifier import) and Present support, plus compatible DMA-BUF
   formats/modifiers. Servers without those capabilities keep Option A/SHM.
2. The existing Xlib connection is reused through `XGetXCBConnection()`;
   Xlib continues to own event handling. No second X connection or display is
   opened.
3. V1 supports the window visual/format combinations already used by the
   backend: DRM `XRGB8888` for a 24-bit visual and `ARGB8888` for a 32-bit
   ARGB visual. Unsupported formats or plane layouts fall back.
4. Present submission is asynchronous and event-driven: up to two submitted
   frames may be in flight (one complete awaiting IdleNotify plus one queued
   for the next refresh) while the latest unsubmitted frame may be coalesced;
   CompleteNotify drives submission pacing. An X Sync idle fence remains per
   in-flight frame for safe teardown drain.
5. WPE explicit sync is enabled when DRI3/Present direct presentation and EGL
   native-fence export (`EGL_ANDROID_native_fence_sync`) are available. A WPE
   rendering sync_file fd is watched through GLib and gates Present
   submission; buffer release carries a signaled EGL native-fence sync_file
   fd. Otherwise buffers are waited/released through the non-explicit path.
6. Dependencies are daemon-only libraries (`xcb-dri3`, `xcb-present`,
   `xcb-sync`, `x11-xcb`, `xpresent`, with their existing transitive
   packages). The thin `xwallpaper` CLI stays libc-only.

## New Behavior

- At display connect, query DRI3 and Present capability/versions and enable
  the direct path only when the required requests are available. Failure to
  enable it is a normal condition and leaves Option A/SHM untouched.
- In `xw_wpe_view_render_buffer`, for an eligible DMA-BUF:
  1. Validate the buffer dimensions, format, visual/depth/bpp, plane count,
     strides, offsets, and fds.
  2. Create a DRI3 pixmap referencing the DMA-BUF planes/modifier.
  3. Queue the frame in the direct pending path when the buffer dimensions
     match the window (mismatched sizes fall back). Up to two submitted frames
     may be in flight; superseded unsubmitted frames are released and promote
     the surviving frame to full-window. If the buffer has a rendering fence,
     wait for the sync_file fd asynchronously through a GLib fd watch before
     submitting `PresentPixmap`; otherwise submit when CompleteNotify creates
     the next pipeline slot.
  4. Submit `PresentPixmap` without blocking the main loop, using the last
     completed MSC + 1 as `target_msc` when CompleteNotify is available.
     Handle CompleteNotify and IdleNotify through the XPresent GenericEvent
     path; CompleteNotify marks the prior frame complete and triggers the next
     submission, while on IdleNotify destroy the pixmap and idle fence, set an
     EGL
     native-fence release fence when explicit sync is enabled, call
     `wpe_view_buffer_rendered` and `wpe_view_buffer_released`, and increment
     counters.
  5. Increment both the DMA-BUF frame counter and a separate direct-frame
     counter. No client GLES draw or `eglSwapBuffers` occurs for that frame.
- If capability detection, buffer validation, pixmap creation, or Present
  submission fails before the buffer is handed to the server, destroy any
  partial resources and fall back to the existing EGL path (or SHM), leaving
  the WPE buffer usable. The optional direct path must not make an otherwise
  renderable wallpaper fail.
- Unsupported formats/modifiers or per-frame failures (including a rejected
  pixmap/Present request) fall back per frame. Capability checks run once at
  display connect and leave the direct path disabled when unavailable. A
  rendering fence wait that exceeds 1s counts a timeout, disables the direct
  path, releases the WPE buffer with no release fence, and falls back to
  EGL/SHM for subsequent frames.
- Resize, hide/show, `--no-accel`, pause/resume, and teardown keep working.
  Resize/hide discard not-yet-submitted waiting frames; submitted frames
  complete through Present IdleNotify. Teardown waits for or safely cancels
  pending presents and destroys all pixmaps, fences, and XCB resources; no
  buffer is released while still in use by Present.
- Existing counters keep their meaning: DMA-BUF frames still increment the
  DMA-BUF counter; SHM frames still increment the SHM counter. The new direct
  counter reports only frames that used DRI3 + Present, and a separate EGL
  counter reports DMA-BUF frames presented through Option A. Present/fence
  wait timeouts are counted separately.
- Runtime diagnostics log the selected path once at connect, the first
  per-frame fallback reason (for example unsupported format, size mismatch,
  DRI3 pixmap rejection, or fence timeout), the first completed direct frame,
  and final frame/timeout totals on display teardown. `XW_WEB_DISABLE_DRI3=1`
  forces the fallback path for debugging and A/B comparisons.

## Success Criteria

1. On X11 with DRI3/Present and a compatible DMA-BUF wallpaper, the direct
   path presents the correct visible frame with `present_direct_frames > 0`
   and no EGL draw/swap for those frames.
2. On Xvfb and on servers without the required extensions, direct
   presentation is disabled and the existing fallback path renders the same
   content; direct-frame count stays zero.
3. `make test`, `make test-xvfb`, and `make check-client-libs` pass. Existing
   web integration tests (including `test_web_no_accel_policy` and
   `test_web_wpe_platform`) remain green, with added fallback and format/layout
   validation coverage.
4. `--no-accel` still uses SHM exclusively. SHM presentation, storage,
   audio/media, pointer input, pause/DPMS, and teardown behavior are
   unchanged.
5. Unsupported formats/modifiers, bad plane layouts, missing fds, and failed
   DRI3/Present requests fall back without crashing, leaking X resources,
   corrupting the frame, or reusing a buffer before Present completes.
6. Resize and hide/show work during direct presentation, and display/backend
   teardown releases all pending buffers and X resources.
7. A real Xorg + GPU benchmark with the live wallpaper records `xwallpaperd`
   and `WPEWebProcess` CPU for Option A vs Option B; Option B must not regress
   total CPU and should reduce daemon CPU. Record the result in
   `docs/specs/wpe-web.md` before folding this delta in.

## Boundaries

- Always: keep `xwallpaper` CLI libc-only; preserve Option A EGL and SHM
  fallbacks; release buffers/pixmaps/fences in the right order; keep Xlib
  event ownership; keep existing X11/Wayland image/video behavior untouched;
  run all three project gates before committing.
- Ask first: adding dependencies beyond the listed XCB/XPresent packages;
  changing packaging/README runtime dependencies; exposing new
  configuration/CLI options; changing the WPE explicit-sync policy.
- Never: link WPE/EGL/XCB into `xwallpaper`; remove or bypass fallbacks; use
  Present as an unconditional hard dependency; destroy a pixmap or release a
  WPE buffer before server completion; commit build artifacts or secrets.

## Out of Scope (Deferred)

- Separate presentation thread / off-main-thread callbacks.
- DRI3 1.0 single-plane-only older-server support (those servers use Option
  A/SHM unless the multi-plane+modifier path is available).
- Client-side scaling, rotation, format conversion, or color management
  (partial-damage Present regions are implemented in
  `docs/specs/wpe-damage-regions.md`).
- Direct DRM/KMS scanout or forcing Xorg/compositor bypass; Wayland web
  presentation; video backend presentation reuse.
- Multiple views per display/toplevel.

## Implementation Notes

- Capability detection queries DRI3/Present and requires DRI3 >= 1.2 for
  `PixmapFromBuffers`; it runs on the shared Xlib connection via
  `XGetXCBConnection()`.
- Direct buffers must be `DRM_FORMAT_XRGB8888` on 24-bit windows or
  `DRM_FORMAT_ARGB8888` on 32-bit ARGB windows, with dimensions matching the
  window. Plane 0 must meet the minimum row stride; auxiliary planes (for
  example metadata planes used by a modifier) only need a valid fd and stride.
- The WPE buffer's fds are duplicated before `PixmapFromBuffers`, because XCB
  takes ownership of and closes the fds it sends.
- Capability detection selects XPresent input for CompleteNotify and
  IdleNotify events (falling back to IdleNotify-only if combined selection
  fails) and stores the extension opcode. GenericEvent routing in
  `app.c`/`web.c` parses the event cookie once and dispatches by window/serial,
  so multiple web wallpapers do not consume each other's completion events.
- Each pending frame keeps strong references to the WPE view and buffer, the
  DRI3 pixmap, an optional XFixes damage region, an X Sync idle fence, and
  (when waiting) the WPE rendering sync_file fd plus its GLib source. Partial
  damage from WPE is clipped and used for both Present valid/update areas when
  XFixes is available; missing or full-window damage falls back to `XCB_NONE`.
  The direct queue keeps at most two submitted frames and one unsubmitted
  latest frame; CompleteNotify advances the submitted pipeline and
  superseding the unsubmitted frame releases it and forces the survivor to
  full-window. Idle completion or teardown removes the GLib source, closes any
  waiting fd, destroys the idle fence/region/pixmap, sets the WPE release
  fence before `wpe_view_buffer_released`, and unrefs the frame.
- WPE explicit sync advertises `use_explicit_sync` only when DRI3/Present
  direct presentation and `EGL_ANDROID_native_fence_sync` /
  `eglDupNativeFenceFDANDROID` are available and `--no-accel` is off.
  Rendering sync_file fds are watched via `g_unix_fd_add_full` (the daemon
  loop already polls GLib fds); release fences are signaled EGL native-fence
  sync_file fds created with `eglCreateSync(EGL_SYNC_NATIVE_FENCE_ANDROID,
  fd=-1)` and `eglDupNativeFenceFDANDROID`. DRI3 FenceFromFD is not used
  because it expects xshmfence, not sync_file.
- Observability/testing coverage: `test_web_wpe_platform` runs SHM,
  normal DMA-BUF, and `XW_WEB_DISABLE_DRI3=1` cases on all servers; on a
  direct-capable Xorg it also injects Present/pixmap failures, a stalled
  rendering fence, and bounded pacing/coalescing with CompleteNotify MSC
  fallback to verify reason reporting, timeout accounting, and release
  behavior. All cases assert direct/EGL/SHM counter invariants and repeat
  resize and hide/show cycles. Existing DPMS/fullscreen-pause tests cover
  pause/resume teardown paths.
- Verified under Xvfb: direct path stays disabled (`direct=0`, `explicit=0`)
  and EGL/SHM fallback passes all existing tests. Verified on the live Xorg
  session (DRI3 1.2 + Present): `test_web_wpe_platform` reports
  `case dma: frames=2 dma=2 shm=0 direct=2 egl=0 timeouts=0 dri3=1 present=1
  explicit=1 wait_fences=2 release_fences=2 pixel=006699`; the disabled case
  reports `direct=0 egl=1 fallback=disabled by XW_WEB_DISABLE_DRI3`; the fault
  cases report `fallback=Present submission failed` with zero timeouts and
  `fallback=render fence timeout` with one timeout, both with `direct=0` and
  an EGL fallback frame.
- Live Option A vs Option B CPU benchmark on Xorg + GPU with DWM/picom,
  `bd2-stage`, isolated XDG directories, 60s average per run:

  | Geometry | Mode | Daemon CPU | WPE CPU | Total CPU | Frames | Timeouts |
  | --- | --- | ---: | ---: | ---: | ---: | ---: |
  | 2560x1440 | Option A EGL | 4.05% | 15.46% | 19.53% | 1942 EGL | 0 |
  | 2560x1440 | Option B direct | 3.53% | 15.51% | 19.05% | 1946 direct | 0 |
  | 1920x1080 | Option A EGL | 3.80% | 14.93% | 18.73% | 1952 EGL | 0 |
  | 1920x1080 | Option B direct | 3.57% | 15.11% | 18.68% | 1940 direct | 0 |
  | 3840x2160 | Option A EGL | 4.05% | 18.80% | 22.85% | 1942 EGL | 0 |
  | 3840x2160 | Option B direct | 3.63% | 18.85% | 22.48% | 1941 direct | 0 |

  Option B reduces `xwallpaperd` CPU by 0.10-0.52 percentage points and keeps
  total CPU within 0.05 points of Option A (slightly lower at all tested
  sizes), with no Present/fence timeouts. The WPE renderer dominates total
  cost, so the gain is modest as expected.

## Open Questions

None for V1. Real Xorg + GPU verification is required because Xvfb cannot
exercise the direct path; Xvfb coverage verifies capability fallback and
resource safety only.
