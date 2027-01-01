# Spec: WPE WebKit web backend (WPEPlatform + direct buffer presentation) — V2

Status: implemented

## Objective

Replace the WebKitGTK/GtkWindow embedding path for web wallpapers with WPE
WebKit 2.54 and a small custom WPEPlatform implementation owned by
`xwallpaperd`. The daemon receives frames as `WPEBufferDMABuf` (or
`WPEBufferSHM` for software rendering) and presents them into the existing
`XWWindow` without a GTK window, GDK frame clock, or GDK composition layer.

V1 targets X11 only. WPE Wayland/layer-shell presentation is deferred; the
existing image/video Wayland paths stay unchanged. Success is functional
parity on X11 and a measured CPU reduction on the live `bd2-stage` wallpaper.
The thin `xwallpaper` CLI must stay libc-only.

## Assumptions

1. Arch package `wpewebkit 2.54.6-1` is available and installed; pkg-config
   names are `wpe-webkit-2.0` and `wpe-platform-2.0`.
2. WPEPlatform has no X11 or wlr-layer-shell built-in display, so the project
   owns a custom `WPEDisplay` / `WPEToplevel` / `WPEView` implementation bound
   to the existing `XWWindow`.
3. DMA-BUF presentation uses DRI3 + Present directly when the X server and
   buffer format/modifier are compatible, with the V1 EGLImage/X11 window
   fallback and SHM fallback otherwise. WPE explicit sync is supported when
   EGL native-fence export is available, with non-explicit fallback. Direct
   DRM/KMS scanout remains deferred.
4. One web view per wallpaper window; input method, clipboard, gamepad, and
   multiple views per toplevel are not required for noninteractive wallpapers.
5. Recorded decision: Wayland web support is deferred until the X11 WPE path
   works; do not block V1 on a layer-shell compositor test environment.

## Tech Stack

- C11, GLib/GObject/GIO, WPE WebKit 2.54 (`wpe-webkit-2.0`,
  `wpe-platform-2.0`), Mesa EGL/GLES, existing X11 and Wayland modules.
- WPEPlatform references:
  - <https://wpewebkit.org/reference/stable/wpe-platform-2.0/overview.html>
  - <https://wpewebkit.org/reference/stable/wpe-platform-2.0/tutorial-platform.html>
  - <https://wpewebkit.org/reference/stable/wpe-platform-2.0/class.View.html>
  - <https://wpewebkit.org/reference/stable/wpe-platform-2.0/class.Buffer.html>
  - <https://wpewebkit.org/reference/stable/wpe-platform-2.0/class.ScreenSyncObserver.html>
  - <https://wpewebkit.org/reference/stable/wpe-webkit-2.0/class.WebView.html>

## Commands

```
Build:      make
Unit:       make test
Integration: make test-xvfb
Wayland:    make test-wayland
CLI guard:  make check-client-libs
Debug:      make DEBUG=1
```

## Project Structure

- `src/web_wpe_platform.c/.h` and `src/web_wpe_platform_internal.h` — custom
  WPEPlatform display/view/input types bound to the X11 `XWWindow` surface,
  vblank/frame-sync observer, and lifecycle.
- `src/web_wpe_egl.c` — EGL X11 surface/context and DMA-BUF shader fallback.
- `src/web_wpe_present.c` — DRI3/Present direct presentation, async pending
  frames, explicit sync fences, and presentation counters.
- `src/web_wpe_settings.c` + `src/web_xsettings.c/.h` — system locale, theme,
  animation, and contrast settings forwarded to WPE, plus event-driven
  watchers (GSettings, XSettings, XDG portal, GTK `settings.ini`).
- `src/web.c` — port WebKitGTK calls to WPE WebKit equivalents; remove GTK/GDK
  window and `XReparentWindow`. The Wayland GTK/`gtk-layer-shell` web path is
  deferred with WPE Wayland.
- `src/backend.h`, `src/app.c`, `src/daemon.c` — drop GTK main-context
  assumptions if no other backend needs them; keep GLib pumping and DPMS pause.
- `Makefile` — daemon-only WPE packages replace `gtk+-3.0` /
  `webkit2gtk-4.1`; CLI link rule unchanged.
- `tests/integration/test_web*.c`, `test_fullscreen_pause.c` — remove GTK
  internals from lookups/pumping; add a focused WPE platform unit/integration
  test for buffer delivery, presentation, resize, pause, and SHM fallback.
- `docs/specs/wpe-web.md` — this spec; README dependency notes later.

## Code Style

Keep existing `xw_web_*` / `XW*` conventions and return style. Platform GObject
types follow GLib naming and WPEPlatform virtual methods:

```c
static gboolean xw_wpe_view_render_buffer(WPEView *view, WPEBuffer *buffer,
                                          const WPERectangle *damage,
                                          guint n_damage, GError **error) {
  /* import WPEBuffer -> EGLImage/SHM, present on bound window, then
     wpe_view_buffer_rendered(); release after presentation completes. */
  return TRUE;
}
```

Use WPEPlatform documentation signatures directly; keep comments only for
non-obvious lifetime/sync rules.

## Testing Strategy

- Unit: window binding, geometry/resize mapping, buffer type dispatch and
  release state with injected fake buffers where possible.
- Integration (Xvfb): render `tests/data/page.html` and existing web dir via WPE
  platform, assert non-black pixels, no GTK window, pause hides/mutes, resume
  repaints, `--no-accel` uses SHM path, reload/replacement works.
- Existing X11 web integration coverage must remain green for storage, props,
  audio/media, noninteractive, and DPMS/fullscreen pause. Existing Wayland
  image/video coverage stays unchanged; Wayland web is deferred.
- Manual benchmark on DWM with live `bd2-stage`: record 60s average CPU of
  `xwallpaperd` and `WebKitWebProcess`; compare with WebKitGTK baseline
  (~5.4% daemon, ~17.4% WebProcess). Also verify idle static web page has no
  busy loop.

## Boundaries

- Always: keep CLI libc-only (`make check-client-libs`); keep socket protocol
  and state format backward compatible; keep existing X11/Wayland image/video
  behavior untouched; release WPE buffers and fences correctly.
- Ask first: replacing `gtk+-3.0`/`webkit2gtk-4.1` in the default build before
  the WPE path passes integration tests; changing default display selection;
  changing dependencies beyond `wpewebkit`/GLib/EGL already used.
- Never: link WPE into `xwallpaper`; reintroduce an external browser process;
  sacrifice DPMS/fullscreen pause; commit generated build artifacts.

## Success Criteria

1. On X11, `xwallpaperd` shows web wallpapers without creating a GTK/GDK
   window; frames arrive through WPEPlatform and are presented to the existing
   wallpaper window.
2. Existing `make test`, `make test-xvfb`, and `make check-client-libs` pass;
   existing Wayland image/video behavior is untouched. Wayland web is deferred.
3. X11 feature parity for dir/HTTP loading, storage migration, user properties,
   audio/media shims, noninteractive behavior, mute/volume/pause/reload,
   DPMS-off hide and fullscreen freeze, `--no-accel` (SHM), set/clear/exit.
4. On the live `bd2-stage` benchmark, `xwallpaperd` CPU is lower than the
   WebKitGTK baseline and total `xwallpaperd + WebKitWebProcess` CPU is lower;
   static web idle stays near 0% with no busy loop. Record numbers in the PR.
5. Remove GTK/GDK/gtk-layer-shell from the web path (and from daemon link deps
   if no remaining user).

## Out of Scope (Deferred)

- Lowering `WebKitWebProcess` per-frame rendering cost.
- FPS cap / rAF throttling, native GL renderer for `bd2-stage`, or pre-rendered
  video.
- Wayland web backend (WPE custom platform / layer-shell presentation and the
  current WebKitGTK/`gtk-layer-shell` web path): deferred until X11 is done;
  V1 removes the GTK web dependency and X11 is the only web platform.
- DRM/KMS scanout and multi-view toplevels.
- Input method, clipboard, gamepad, and full keyboard/internal-page input parity (basic pointer move/click/wheel is forwarded).

## Implementation Notes

- Presentation path: DRI3/Present (option B, delta
  `docs/specs/wpe-dri3-present.md`) presents compatible `WPEBufferDMABuf`
  frames as DRI3 pixmaps without client GLES draw/swap. Present submission is
  asynchronous and event-driven: up to two submitted frames are pipelined by
  CompleteNotify while the latest unsubmitted frame may be coalesced, and
  CompleteNotify MSC paces target presentation; teardown drains idle fences
  (`docs/specs/wpe-present-pacing.md`). WPE damage rectangles are clipped and
  used as both Present valid/update regions through XFixes when available,
  with full-window fallback otherwise
  (`docs/specs/wpe-damage-regions.md`). WPE explicit sync watches rendering
  sync_file fds through GLib and attaches signaled EGL native-fence release
  fds when `EGL_ANDROID_native_fence_sync` is available. Unsupported formats,
  modifiers, visuals, mismatched buffer sizes, or missing DRI3 >= 1.2 /
  Present capability fall back to option A: DMA-BUF frames are imported with
  `wpe_buffer_import_to_egl_image()` and drawn with a small GLES2 shader into
  an EGL window surface created on the existing `XWWindow`; EGL config is
  matched to the window visual via `EGL_NATIVE_VISUAL_ID`. SHM frames use
  `XPutImage` directly into the wallpaper window. The daemon logs the selected
  presentation path, first fallback reason, first direct frame, and final
  frame/timeout counters; `XW_WEB_DISABLE_DRI3=1` forces the fallback path for
  debugging and A/B tests. A stalled rendering fence or failed Present
  submission disables the direct path, records a timeout/fallback reason, and
  releases the buffer safely before falling back to EGL/SHM.
- EGL display lifetime is process-wide: per-view displays share the EGLDisplay
  and never call `eglTerminate()` on teardown, so WPE WebKit's renderer can
  switch views and support multiple simultaneous web windows.
- WPE WebKit selects its renderer mode once per process from the first
  WebView. `--no-accel` is therefore implemented per view by disabling the
  `AcceleratedCompositing` and `HardwareAcceleration` WebKit features, which
  makes WebKit deliver `WPEBufferSHM` to the platform even while EGL remains
  available for other views.
- `WPEScreenSyncObserver` runs a 60Hz secondary thread that invokes the base
  callback dispatcher; stop handles being called from the sync thread itself.
- System locale/theme/preferences: each `WebKitWebContext` gets preferred
  languages from the effective POSIX message locale (`LC_ALL` >
  `LC_MESSAGES` > `LANG`, normalized to a BCP47 tag), matching WebKitGTK
  defaults. The custom display reports a mouse input device (so `(hover:
  hover)` / `(pointer: fine)` match a desktop browser) and fills
  `WPE_SETTING_DARK_MODE`, `REDUCED_MOTION`, `INTERFACE_CONTRAST`,
  `FONT_NAME`, `FONT_ANTIALIAS`, `FONT_HINTING_STYLE` and
  `FONT_SUBPIXEL_LAYOUT` from `GTK_THEME`, GSettings, XSettings (`Net/ThemeName`),
  the XDG appearance portal, or GTK `settings.ini` before creating the
  WebView. Changes are watched without polling: GSettings `changed` signals,
  XSettings property/selection events through XFixes, portal
  `SettingChanged`, and `GFileMonitor` on the GTK config directories. Events
  are debounced and reapplied to every active WPE display, so pages receive
  `prefers-color-scheme` changes without a reload.
- X11 pointer input: the wallpaper window selects button/motion events and
  `web_on_event` translates them to `WPEEvent` pointer move/enter/leave,
  button press/release and wheel scroll events sent to the `WPEView`. X11
  forwarding still mirrors pointer/button events to the root window so
  desktop click-through keeps working.
- WPE WebKit 2.54 stores localStorage under
  `storage/<hash>/<hash>/LocalStorage/localstorage.sqlite3` with a salted
  origin hash. Origin-port migration handles this layout (patching the
  serialized origin) and keeps the legacy flat-layout fallback.
- Measured on the live DWM session with `bd2-stage` at 2560x1440 while the
  old daemon was still running for a same-session baseline: old `xwallpaperd`
  ~9.0% + `WebKitWebProcess` ~15.1% (total ~24.1%); WPE `xwallpaperd` ~3.9% +
  `WPEWebProcess` ~18.0% (total ~21.8%). An isolated static web wallpaper under
  Xvfb measured 0.00% daemon-tree idle CPU.
- Option B benchmark against Option A on the live Xorg + GPU session with
  DWM/picom (`bd2-stage`, isolated XDG dirs, 60s averages): at 2560x1440,
  Option A `xwallpaperd` 4.05% / WPE 15.46% / total 19.53% vs Option B 3.53% /
  15.51% / 19.05%; at 1920x1080, 3.80% / 14.93% / 18.73% vs 3.57% / 15.11% /
  18.68%; at 3840x2160, 4.05% / 18.80% / 22.85% vs 3.63% / 18.85% / 22.48%.
  All runs had zero Present/fence timeouts; detailed counts are in
  `docs/specs/wpe-dri3-present.md`.

## Open Questions

- EGL config/visual compatibility with non-default/ARGB X11 visuals on live
  compositors: default 24-bit visual is verified on Xvfb; unsupported visuals
  fall back to SHM.
