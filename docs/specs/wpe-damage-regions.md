# Spec Delta: Direct Present damage regions for WPE web

Status: implemented

## Objective

Use the WPE damage rectangles passed to `WPEViewClass.render_buffer()` to limit
the X11 Present update to the area that changed, instead of presenting the
full window on every direct frame. This implements the `damage-regions` module
from the approved capability map and prepares the shared pending-frame path for
the follow-up `present-pacing` work.

The goal is to avoid unnecessary full-window Present work without changing
rendering correctness, fallback behavior, or buffer lifetime rules.

## Current Behavior

`docs/specs/wpe-dri3-present.md` implements direct DRI3/Present presentation
for compatible `WPEBufferDMABuf` frames. `xw_wpe_present_render_buffer()`
receives `damage_rects` and `n_damage_rects` from WPE but ignores both. Every
direct frame is submitted with `XCB_NONE` for both the Present `valid` and
`update` regions, so the whole window is updated at offset `(0, 0)`.

The EGL DMA-BUF path and SHM path also ignore damage rectangles and render the
full buffer. The direct path keeps a FIFO queue of pending frames, strong
references to the WPE view and buffer, an idle fence, an optional rendering
fence watch, and explicit-sync release-fence handling.

## Assumptions

1. Only the DRI3/Present direct path consumes damage rectangles. EGL and SHM
   presentation remain full-buffer paths.
2. A direct buffer still matches the current window dimensions, so the pixmap
   offset remains `(0, 0)`. Damage rectangles are relative to the pixmap and
   window origin.
3. Damage rectangles may be `NULL` or empty, may have non-positive width or
   height, may be negative, and may extend past or lie outside the window.
4. The direct path keeps existing fallback rules: unsupported buffers, layouts,
   formats, or failed Present submissions still fall back without corrupting
   the window or reusing a live buffer.
5. X Present regions are XFixes regions. The daemon will add the existing
   `xcb-xfixes` package to the daemon-only WPE build dependencies and document
   the corresponding development package in `README.md`. The CLI remains
   libc-only.
6. Damage regions are not accumulated or merged across frames in this module.
   Each queued frame keeps the clipped region supplied for that frame. Queue
   pacing and coalescing are handled by the following `present-pacing` module.

## New Behavior

- At direct-path initialization, query XFixes availability in addition to
  DRI3/Present. If XFixes is unavailable, keep the existing full-window direct
  path; do not disable direct presentation solely because damage regions
  cannot be used.
- For each direct frame, normalize the WPE damage rectangles against the
  current window bounds:
  - Ignore rectangles with non-positive width or height or that do not
    intersect the window.
  - Clip negative origins and overflowing edges to
    `[0, window_width] × [0, window_height]` using overflow-safe arithmetic.
  - If `damage_rects` is `NULL`, `n_damage_rects` is zero, no rectangle
    survives clipping, or the temporary rectangle list cannot be allocated,
    use the existing full-window behavior (`XCB_NONE` valid and update
    regions).
- When one or more valid clipped rectangles remain, create one XFixes region
  from them and use that same region as both the Present `valid-area` and
  `update-area`. This guarantees the server only reads and updates the area
  whose contents are known to be valid for the frame, while leaving other
  window pixels unchanged. The pixmap offset stays `(0, 0)`.
- Store the region with the pending frame and keep it alive until the frame is
  released, alongside its idle fence, pixmap, and WPE references. Destroy it
  when the frame completes, is discarded before submission, or is torn down.
  If region creation fails, destroy any partial resource and submit that frame
  with the full-window `XCB_NONE` regions.
- Keep the existing asynchronous FIFO submission, Present IdleNotify
  completion, explicit-sync fences, resize/hide discard rules, counters,
  diagnostics, and fallback behavior unchanged. No new CLI option or runtime
  configuration is introduced.

## Success Criteria

1. On a direct-capable Xorg server with a partial-damage WPE frame, the direct
   Present request uses clipped damage rectangles for both `valid-area` and
   `update-area`, and the visible window remains correct while direct-frame
   counters still advance.
2. Full-window or missing/invalid damage input uses `XCB_NONE` regions and
   preserves current behavior.
3. Negative, zero-sized, out-of-bounds, and overflowing rectangles are clipped
   safely or ignored; no invalid or empty region is submitted.
4. XFixes-region allocation, Present submission failure, and frame teardown
   release all X resources and never leave a stale region alive.
5. Existing fallback paths (EGL/SHM, `--no-accel`, `XW_WEB_DISABLE_DRI3=1`,
   fault injection) and resize/hide/show/teardown behavior remain unchanged.
6. Focused tests cover rectangle normalization and clipping (including boundary
   and overflow cases), and the existing web platform integration tests pass
   under Xvfb and on a live direct-capable Xorg session.
7. `make test`, `make test-xvfb`, `make check-client-libs`, and the normal build
   pass; the CLI remains free of heavy backend libraries.

## Boundaries

- Always: keep `xwallpaper` CLI libc-only; preserve EGL/SHM fallbacks; keep
  Present resource lifetimes safe; clip untrusted rectangle values before
  building X regions; keep existing explicit-sync and presentation behavior;
  run project gates before committing.
- Ask first: adding the `xcb-xfixes` daemon build dependency and updating the
  `README.md` package list (included in this delta for approval); adding any
  other dependency; exposing a new CLI/config option; changing explicit-sync
  or fallback policy.
- Never: link WPE/EGL/XCB/XFixes into `xwallpaper`; apply partial-damage
  regions to the EGL or SHM paths; submit an unclipped or empty damage region;
  destroy a region or pixmap while Present still needs it; commit build
  artifacts or secrets.

## Implementation Notes

- `xw_wpe_damage_normalize()` in `src/web_wpe_present.c` clips WPE damage
  rectangles with int64 arithmetic and returns XCB rectangles; it is exported
  through `src/web_wpe_platform.h` for focused boundary/overflow tests.
- Direct initialization queries XFixes without disabling the direct path when
  XFixes is unavailable. `xcb-xfixes` is a daemon-only WPE build dependency and
  `libxcb-xfixes0-dev` is listed in `README.md`.
- Each direct pending frame owns an XFixes region built from the normalized
  damage. The same region is passed as both Present `valid` and `update`;
  missing, full-window, invalid, or failed region creation uses `XCB_NONE`.
  Regions are destroyed in `xw_wpe_frame_release()` together with the idle
  fence, pixmap, and WPE references.
- Focused normalization tests cover NULL/empty input, invalid dimensions,
  non-positive/out-of-bounds rectangles, negative and overflowing clipping,
  mixed rectangles, and extreme int values. The focused Xvfb suite confirms
  fallback behavior; the live Xorg smoke test confirms the direct path still
  advances (`direct=2`, `explicit=1`, `pixel=006699`).

## Out of Scope (Deferred)

- Coalescing, accumulating, or merging damage across queued or dropped frames.
- Damage-driven buffer allocation or partial rendering; WPE still supplies the
  frame buffer and its damage list.
- Partial updates for EGL DMA-BUF or SHM presentation.
- Present pacing, queue bounds, MSC scheduling, and superseded-frame coalescing
  (`present-pacing`, which depends on this module).
- Client-side scaling, rotation, format conversion, or color management.
- Direct DRM/KMS scanout, Wayland web presentation, and multiple views per
  display/toplevel.
