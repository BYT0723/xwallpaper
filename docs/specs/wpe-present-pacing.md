# Spec Delta: Present pacing for the WPE web backend

Status: implemented

## Objective

Bound direct DRI3/Present work and pace direct submissions to display refresh
using Present completion timing. The `present-pacing` module implements the
second approved capability in the WPE direct-path roadmap and depends on
`damage-regions` (`docs/specs/wpe-damage-regions.md`).

Today a slow or bursty page can queue arbitrarily many ready direct frames and
submit all of them immediately. Under sustained load this grows memory and
input latency and lets the X server schedule superseded frames. The direct
path should pipeline up to two submitted frames (one complete awaiting
IdleNotify plus one queued for the next refresh), keep at most one unsubmitted
latest frame, and drop superseded unsubmitted work instead of blocking the
main loop.

## Current Behavior

- `xw_wpe_submit_ready()` iterates the pending FIFO and submits every ready
  unsubmitted frame in one pass. Each `PresentPixmap` uses `target_msc = 0`,
  `divisor = 0`, and `remainder = 0`, so the server presents as soon as it can.
- `xw_wpe_present_init()` selects only `PresentIdleNotifyMask`. IdleNotify
  matches the pending frame serial, releases the frame, and triggers another
  submission pass.
- `xw_wpe_render_direct()` appends every direct DMA-BUF frame to the FIFO.
  There is no bound on submitted in-flight frames or unsubmitted waiting
  frames, and older unsubmitted frames are not coalesced.
- Damage regions from `damage-regions` are attached to each pending frame.
  Existing resize/hide discard, render-fence timeout, Present fault fallback,
  explicit sync release fences, drain, and counters must continue to work.
- `src/web.c` parses Present GenericEvents once across all web contexts and
  dispatches window/serial events without stealing events for another
  wallpaper window.

## New Behavior

### Queue bounds and superseded frames

- The direct path allows at most **two submitted frames** (one may be complete
  and awaiting IdleNotify while the other is queued for the next refresh) and
  at most **one unsubmitted frame**. A new submitted frame is allowed only when
  no submitted frame is still waiting for CompleteNotify.
- A submitted frame remains owned by Present until IdleNotify; it is never
  dropped or released early.
- When a new direct frame is ready to queue and an unsubmitted frame already
  exists (whether ready or still waiting on its WPE rendering fence), release
  the older unsubmitted frame through the existing frame-release path:
  cancel GLib fence sources, close or transfer its rendering fence as the
  existing release fence does, and mark its WPE buffer rendered/released.
- If any unsubmitted frame was dropped while replacing it, the surviving new
  frame is forced to full-window Present regions (`XCB_NONE` for both valid
  and update). This conservatively preserves the dropped frame's damage
  without accumulating or merging rectangles.
- New direct frames arriving while both submitted slots are occupied replace
  the unsubmitted slot as above and wait without blocking. CompleteNotify
  advances the pipeline when the current frame completes; IdleNotify frees
  its submitted slot.
- Submissions are triggered only from existing event callbacks: frame arrival,
  WPE rendering-fence readiness, CompleteNotify, and IdleNotify. No blocking
  waits or timers are added to the main loop.

### Present MSC pacing and event routing

- Direct initialization selects both `PresentCompleteNotifyMask` and
  `PresentIdleNotifyMask` on the display window. If selecting the combined
  mask fails, fall back to the existing IdleNotify-only direct path without
  disabling direct presentation. No new dependency or configuration option is
  introduced; XPresent is already linked.
- CompleteNotify for a Pixmap event updates the display's last completed MSC
  monotonically, marks the matching submitted frame complete, and triggers the
  next submission before IdleNotify arrives. CompleteNotify does not release
  the WPE buffer; IdleNotify remains the release trigger.
- When a last completed MSC has been observed, the next `PresentPixmap` uses
  `target_msc = last_completed_msc + 1`, with `divisor = 0` and
  `remainder = 0`. Before any completion is observed, `target_msc` remains 0
  (present as soon as possible).
- CompleteNotify events are matched and routed to the correct `XWWpeDisplay`
  in the existing one-pass GenericEvent path in `src/web.c`, including the
  window check for multiple web wallpaper windows. IdleNotify routing and
  release ordering are preserved.

### Resources and compatibility

- Pending frames keep the existing strong WPE view/buffer references, pixmap,
  optional XFixes region, idle fence, rendering fence, and GLib sources.
  Superseded unsubmitted frames release every resource exactly once; their
  WPE buffers are released with the existing explicit-sync release-fence rule.
- Partial damage regions continue to be used for frames that were not
  superseded. Full-window fallback remains for missing/invalid/full-window
  damage, XFixes absence/failure, and frames promoted due to coalescing.
- Existing resize/hide discard, render-fence timeout fallback, Present failure
  cleanup, explicit sync wait/release counters, drain, frame counters, and
  EGL/SHM fallback paths remain behaviorally unchanged.

## Success Criteria

1. Synthetic burst tests prove direct pending frames never exceed two
   submitted plus one unsubmitted, and bursts drop/release superseded
   unsubmitted frames without blocking or leaking WPE buffers, pixmaps,
   fences, XFixes regions, or fds.
2. Dropping an unsubmitted frame forces the surviving frame's Present request
   to use full-window `XCB_NONE` valid/update regions; frames without
   supersession retain their clipped damage region.
3. CompleteNotify is selected, routed per window, and triggers the next
   submission before IdleNotify; the next Present request uses
   `last_complete_msc + 1`, while IdleNotify remains the only release trigger.
   Completion events for another window do not affect this display.
4. If CompleteNotify selection is unavailable, direct presentation still runs
   with IdleNotify-only selection and `target_msc = 0`.
5. Existing damage, explicit-sync, fallback, fault-injection, lifecycle, and
   drain tests continue to pass, with no resource leaks.
6. Focused Xvfb integration tests pass and live Xorg smoke confirms direct
   presentation advances with correct pixels. Full gates pass: `make`,
   `make test`, `make test-xvfb`, `make check-client-libs`; the CLI remains
   free of heavy backend libraries.

## Boundaries

- Always: keep Present submission event-driven and nonblocking; preserve
  fallback paths, resource lifetime, release-fence ordering, multi-window
  event routing, and existing project gates.
- Ask first: any new dependency, build flag, public interface, CLI option, or
  configuration knob; any change to explicit-sync semantics beyond preserving
  current behavior.
- Never: link heavy backend libraries into `xwallpaper`; block the main loop
  waiting for Present completion; release a submitted frame before IdleNotify;
  lose damage from a dropped frame; leak or double-free WPE buffers, pixmaps,
  fences, regions, or fds; commit build artifacts or secrets.

## Implementation Notes

- `xw_wpe_queue_frame()` releases any unsubmitted pending frame through
  `xw_wpe_frame_release()`, increments the superseded counter, sets
  `force_full` on the surviving frame, and appends it to the pending list.
  `force_full` destroys any region and submits with `XCB_NONE` valid/update
  regions; unsuperseded frames retain their damage region.
- `xw_wpe_submit_ready()` allows up to two submitted frames and submits the
  first ready unsubmitted candidate only when no submitted frame is still
  waiting for CompleteNotify. It records the last target MSC, full-window
  flag, and submitted serial. `PresentCompleteNotifyMask |
  PresentIdleNotifyMask` is selected at direct init; if combined selection
  fails or the test hook forces failure, it falls back to IdleNotify-only with
  `target_msc = 0` and one submitted frame at a time. Pixmap CompleteNotify
  updates the last completed MSC monotonically, marks the matching submitted
  frame complete, and triggers `xw_wpe_submit_ready()`; IdleNotify releases the
  submitted frame and then calls `xw_wpe_submit_ready()`. Late or duplicate
  completion events update only matching submitted frames and never release
  buffers.
- The one-pass Present GenericEvent routing in `src/web.c` dispatches both
  CompleteNotify and IdleNotify per window. Focused Xvfb tests cover the
  fallback selection path; live Xorg verifies
  `case pacing: pending=0 direct=3 submitted=0 superseded=1 target_msc=502
  full=1` and `case complete-fallback: complete_ok=0`, while existing direct
  checks still
  report `direct=2 explicit=1 wait_fences=2 release_fences=2 pixel=006699`.
  No new dependency, CLI option, or configuration knob was added.

## Out of Scope (Deferred)

- Accumulating, unioning, or merging damage across queued or dropped frames;
  supersession promotes the surviving frame to full-window instead.
- Pacing the EGL or SHM fallback paths; only the direct DRI3/Present path is
  paced.
- A separate presentation thread or off-main-thread rendering.
- Changing the WPE sync observer, refresh rate, buffer format negotiation,
  client-side scaling/rotation/color management, DRM/KMS scanout, Wayland,
  or multi-view composition.
