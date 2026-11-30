# Spec: Web wallpaper `--no-accel` (WebKitGTK 2.54 stale-frame workaround) — V1

Status: approved (user directive, 2026-11-30)

## Objective

Give a single web wallpaper a way to avoid the WebKitGTK 2.54 Skia-compositor
stale-frame flicker **without** the global legacy-compositor pin that made
`mix-blend-mode` pages ~45% darker.

- Default stays the Skia compositor: correct colors, full speed.
- `xwallpaper set --web --no-accel <path>` disables accelerated compositing
  for that view (`WebKitHardwareAccelerationPolicy.NEVER`): CSS transitions
  stop being compositor animations, so the stale-frame bug cannot occur, and
  blend modes are painted by the software path (correct pixels). Cost: higher
  web-process CPU (measured +16 points on the 2560x1440 bd2-stage wallpaper).
- The choice persists in the state file and survives daemon restart/restore.

## Background

- Upstream: bugs.webkit.org 326841 / 327524, fixed on WebKit main by
  57e694a112 (AcceleratedAnimations), not backported to 2.54.x.
- The pin from 47b0447 (`WEBKIT_USE_SKIA_FOR_COMPOSITION=0` on 2.54) selects
  TextureMapper, which composites `mix-blend-mode: screen` + `opacity` layers
  as normal alpha: the bd2-stage foreground light dims the whole frame to
  0.554x (measured 4.38 vs 7.95 mean luminance, source 7.95).
- Reproduced the flicker on this machine: after switching web wallpapers and
  changing the MPD track, the frame alternates between two fixed states.

## Commands

```
make                    # build both binaries
make test               # unit tests
make test-xvfb          # integration tests (xvfb-run)
make check-client-libs  # CLI must stay free of heavy libs
```

## Project Structure

- `src/cli.[ch]` — option parsing, `XWConfig`
- `src/proto.[ch]` / `src/daemon.c` — wire encoding/decoding of `set`
- `src/state.[ch]` — persisted per-wallpaper flags
- `src/app.[ch]` — window flags, state export/import, backend opt
- `src/backend.h` — `XWBackendOpt`
- `src/web.c` — WebKit view/policy
- `tests/test_cli.c`, `tests/test_client.c`, `tests/test_state.c`,
  `tests/integration/test_web.c`

## New Behavior

1. `47b0447`'s `xw_web_pin_compositor_env()` and its call are removed; the
   daemon no longer touches `WEBKIT_USE_SKIA_FOR_COMPOSITION`.
2. `xwallpaper set --web --no-accel <path>` sets `no_accel=1` in the config.
3. `no_accel=1` travels over the existing `set` message (new optional key),
   is stored in the window info and the state line (new trailing column,
   default 0 for old lines), and is applied to the WebKit settings.
4. Without the flag the policy is `ALWAYS` (hardware acceleration on; WebKit
   deprecated its `ON_DEMAND` alias to the same value), so unrelated
   wallpapers are unaffected. Toggling `--no-accel` on the same wallpaper
   rebuilds the view so the setting cannot be half-applied.

## Success Criteria

- `WEBKIT_USE_SKIA_FOR_COMPOSITION` is never set by the daemon.
- `--no-accel` round-trips CLI → proto → daemon → state → restore.
- With `no_accel=1` the view's hardware acceleration policy is `NEVER`;
  by default it is `ALWAYS` (acceleration on).
- Old state lines (no `no_accel` column) still load with `no_accel=0`.
- `make test`, `make test-xvfb`, `make check-client-libs` pass.
- README documents the flag and why it exists.

## Boundaries

- Always: keep the protocol backward compatible (unknown keys are ignored by
  older daemons; missing key = 0).
- Never: make `--no-accel` the default, or re-introduce an automatic
  compositor pin.
- Ask first: changing the default policy, porting the web backend to GTK4.

## Out of Scope (Deferred)

- Auto-detecting flickering pages.
- Patching/rebuilding WebKitGTK.
- A UI toggle for the option.

## Revisit (record)

When WebKitGTK **2.56** ships (expected 2027-03, first stable series with
57e694a112):

1. Re-test the 2.54 repro (switch web wallpaper back, change MPD track) with
   the default Skia compositor and no `--no-accel`.
2. If clean, remove the workaround guidance from README, and consider
   deprecating/removing `--no-accel` (or keep it as a CPU-saving escape hatch
   for software rendering only).
3. Also re-check the `mix-blend-mode` rendering with the default compositor
   (the 0.554x dim must not return).
