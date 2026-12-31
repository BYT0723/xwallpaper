# xwallpaper

> Lightweight X11 wallpaper daemon for image / video / web wallpapers — libmpv, WPE WebKit and imlib2 backends with a long-running resident daemon and a thin CLI.

`xwallpaper` sets **image, video and live web wallpapers** on bare X11 (i3, dwm, openbox, bspwm, …). It replaces the classic `xwinwrap + external player` workflow with embedded backends — no forked children, one desktop-type wrapper window per wallpaper, managed by a resident daemon you control with a thin CLI. Two binaries: `xwallpaperd` (the daemon, links the heavy backends) and `xwallpaper` (the CLI, links only libc so every invocation starts in <1ms).

```sh
xwallpaperd &                          # start the daemon once (stays resident)
xwallpaper set ~/wall.png              # image wallpaper (primary output)
xwallpaper set --video ~/clip.mp4 --mute # looping muted video wallpaper
xwallpaper set --web ~/page.html       # live web wallpaper
xwallpaper set -m HDMI-1 ~/portrait.mp4 --rotate 90   # per-output target
xwallpaper set --span 3840x1080+0+0 ~/pano.png       # one image across outputs (Wayland)
xwallpaper --list                      # what's running
xwallpaper clear                       # remove wallpapers (daemon stays)
xwallpaper exit                        # shut the daemon down
```

## Why

The previous setup — `xwinwrap` spawning a separate player per wallpaper — had two problems this project solves:

- **No fork+exec.** `mpv`, WPE WebKit, and `imlib2` are linked directly. One process owns every wallpaper window, so replacing a wallpaper swaps it in place with no cross-process kill/race.
- **Resident daemon.** A long-running `xwallpaperd` daemon owns all windows; the thin CLI client talks to it over a UNIX socket. `clear` keeps the daemon alive so the next `set` is instant. The CLI never spawns the daemon — start `xwallpaperd` yourself (from your session startup, a systemd user service, or a script).

Desktop icons and conky stay clickable: pointer events on the wallpaper window are forwarded to the root window.

## Features

| | |
|---|---|
| **Image** | imlib2 load/scale/tile — `fill`, `contain`, `stretch`, `tile` |
| **Video** | libmpv embedded (hardware decode, loop, mute/volume, static rotation, forced frame rate) |
| **Web** | WPE WebKit live page — direct DRI3/Present or EGL DMA-BUF presentation on X11 (Wayland web deferred) |
| **Web workaround** | `--no-accel` uses software SHM presentation instead of EGL/DMA-BUF |
| **Web media** | MPRIS media integration for WE web wallpapers — title, artist, artwork, playback state and timeline (MPD via `mpdris2-rs`) |
| **Targets** | primary output, `-m <output>` by xrandr name, `--all`, or an explicit `-g WxH+X+Y --name` rectangle |
| **Video extras** | `--rotate <0\|90\|180\|270>`, `--keybinds <keys>`, `--fps <n>`, `--mute --volume` |
| **Playback control** | key bindings on the focused wallpaper (video and web) plus `xwallpaper volume` / `mute` for scripts and WM bindings |
| **Window opts** | opacity, below, sticky, skip-taskbar, skip-pager, no-focus |
| **Desktop layer** | `_NET_WM_WINDOW_TYPE_DESKTOP` attach, sticky `_NET_WM_DESKTOP`, override-redirect |

### Web media integration

Web wallpapers that call Wallpaper Engine's
`wallpaperRegisterMediaProperties/Thumbnail/Playback/TimelineListener` APIs are
fed from the Linux session bus (MPRIS2), not from the page itself. The daemon
connects only while at least one web wallpaper has registered a media listener,
and shares one active-player snapshot across all web walls.

- Supported sources: any player that publishes MPRIS (`org.mpris.MediaPlayer2.*`),
  such as Spotify, Firefox/Chromium, VLC, mpv-mpris.
- **MPD** does not publish MPRIS itself: run `mpdris2-rs` (or `mpdris2`) in the
  same session. It exposes MPD as `org.mpris.MediaPlayer2.mpd`, including
  artwork obtained through MPD's `readpicture/albumart`.
- `Playing` beats `Paused`; when several players are active, the most recently
  active one wins. `playerctld` is ignored to avoid duplicate proxies.
- Local `file://` artwork is embedded as a `data:` URL; remote `http(s)` artwork
  is passed to the page as a URL. Local and embedded artwork also gets
  `primaryColor`, `secondaryColor`, `tertiaryColor`, `textColor` and
  `highContrastColor` derived from the image; remote artwork keeps them empty.
- Read-only: xwallpaper never controls the player; page-local `<audio>/<video>`
  control remains the existing key binding/`xwallpaper pause|seek` path.

## Install

Dependencies per distro (X11, `libx11`/`libxrandr`/`libxrender` and a C toolchain are assumed present):

**Arch**

```sh
sudo pacman -S --needed base-devel imlib2 mpv wpewebkit gdk-pixbuf2 json-c
```

> `libmpv` is provided by the `mpv` package on Arch (there is no separate package).

**Debian / Ubuntu**

```sh
sudo apt install build-essential pkg-config \
  libimlib2-dev libmpv-dev libwpewebkit-2.0-dev \
  libegl-dev libgles-dev libgdk-pixbuf-2.0-dev libjson-c-dev \
  libx11-xcb-dev libxcb-dri3-dev libxcb-present-dev libxcb-sync-dev \
  libxcb-xfixes0-dev libxpresent-dev
```

> `libmpv-dev` is a standalone package and does not pull in the `mpv` player binary.
> If the build reports missing X11 headers, also install `libx11-dev libxrandr-dev libxrender-dev`.

Optional, for `make test-xvfb`: `xorg-server-xvfb` (Arch) / `xvfb` (Debian/Ubuntu).

Build and install:

```sh
make            # produces ./xwallpaper
make test       # unit tests (no X required)
make test-xvfb  # integration tests under Xvfb (if available)
sudo make install            # PREFIX=/usr/local by default
sudo make install PREFIX=/usr DESTDIR=...  # override locations
```

## Usage

Start the daemon once (it stays resident until `xwallpaper exit`):

```sh
xwallpaperd &
```

Then control it from the CLI:

```
xwallpaper set [--image|--video|--web] [target] [opts] <path>
xwallpaper clear [-m <name|output>]
xwallpaper --list
xwallpaper --list-properties [--labels] [-m <output>]  # web user properties
xwallpaper --set-property <name=value> [-m <output>]
xwallpaper exit
```

Wayland sessions (wlr-layer-shell compositors: sway/Hyprland/labwc/niri/…)
run the same commands; the daemon picks the Wayland path automatically
when `WAYLAND_DISPLAY` is set. Two Wayland notes:

- `-g` creates a single unbound surface (the compositor picks the output) —
  it does not span outputs like on X11. For one image stretched across
  outputs use `--span WxH+X+Y <image>` (image only; layout coordinates,
  one window per intersected output, addressable by output name).
- GNOME does not support wlr-layer-shell: the daemon exits with
  `compositor does not support wlr-layer-shell`.
- Default target is the largest output (Wayland has no primary designation).

If the daemon is not running, the CLI errors with `daemon not running, start xwallpaperd first`. The backend is chosen by file extension unless forced with `--image`/`--video`/`--web`; a directory is treated as a web wallpaper.

Target selection:

- `(default)` — primary output
- `-m <output>` — one xrandr output by name (`DP-1`, `HDMI-1`, …)
- `--all` — every output
- `-g WxH+X+Y --name <n>` — an explicit rectangle window, name required

Video options:

- `--rotate <0|90|180|270>` — static rotation, e.g. portrait clips on landscape screens
- `--fps <number>` — re-sample playback to this frame rate (drops frames; keeps speed; lower = less CPU/GPU)
- `--mute` / `--volume <0-100>` — audio control

Web options:

- `--no-accel` — use the software SHM presentation path instead of
  EGL/DMA-BUF. Use it for a wallpaper that flickers or when EGL presentation
  is unsuitable; it costs more CPU. The flag is stored with the wallpaper and
  survives a daemon restart.
- `XW_WEB_DISABLE_DRI3=1` — force the web backend to skip DRI3/Present direct
  presentation and use its EGL/SHM fallback. Useful for debugging and A/B
  comparisons; the daemon logs the selected path, first fallback reason, and
  frame totals on teardown.

See `xwallpaper --help` for the full list.

## Key bindings and playback control

`--keybinds <file>` names an mpv `input.conf`-style file. The **daemon** parses
it and acts on it, so it works for every backend — including web pages, which
have no mpv to read it. Without `--keybinds` the daemon looks for
`$XDG_CONFIG_HOME/xwallpaper/keys`, else `~/.config/xwallpaper/keys`.

Keys go to the wallpaper window that has focus, so with several screens you
control the one the pointer is on and nothing else.

```
l seek  5          # video: forward 5s (web: page media)
h seek -5
9 add volume -2    # every backend: -2 of 100
0 add volume 2
- cycle mute       # toggle
= cycle pause      # video pauses playback, web pauses page media
r cycle_values video-rotate 90 180 270 0
Ctrl+r reload      # web: refresh the page, like a browser (other backends ignore)
```

The same actions are available as subcommands, which is what a window manager
binding wants (a wallpaper window never *keeps* focus, so binding the keys in
dwm/dwl is often the nicer choice):

```sh
xwallpaper volume +2          # relative; also -2, or an absolute 50
xwallpaper mute               # bare = toggle; also on|off
xwallpaper quiet on --all     # web: transient mute, no pause, not saved
xwallpaper volume -m DP-1 +2  # one output; --all for every one
```

`quiet` is for lock scripts: it silences web pages without pausing their media,
so unlocking does not replay queued/one-shot sounds. Unlike `mute`, it is never
written to the state file, so it cannot overwrite the user's saved mute state.

For dwm's `config.h`:

```c
{ MODKEY,            XK_0,     spawn, SHCMD("xwallpaper volume +2") },
{ MODKEY,            XK_9,     spawn, SHCMD("xwallpaper volume -2") },
{ MODKEY,            XK_minus, spawn, SHCMD("xwallpaper mute") },
```

For a **web** wallpaper the level is a multiplier on the page's own audio
(`100` = exactly as the page mixes it, `0` = silent) rather than an absolute
value, because the page has its own mixing and keeps re-applying it; for video
it is absolute. `0` silences every backend either way.

An action a backend cannot do is ignored when it comes from a key press, and
reported when it comes from the CLI (`that wallpaper does not support 'rotate'`).

Every successful key/CLI action also shows a short OSD line in the wallpaper
window (`Volume: 62%`, `Mute: on`, `Paused`/`Playing`, `Seek +5s`, …), which
fades after ~1.5s; unsupported actions show nothing.

## How it works

- **Two binaries, thin CLI.** `xwallpaperd` owns all wallpaper windows and links the heavy backends; `xwallpaper` (the CLI) links only libc and talks to the daemon over a UNIX socket at `$XDG_RUNTIME_DIR/xwallpaper.sock`. The daemon must be started separately; the CLI never spawns it, so every CLI invocation is instant.
- **Desktop wrapper window.** Each wallpaper is an `override_redirect` window attached under the `_NET_WM_WINDOW_TYPE_DESKTOP` layer, lowered, made sticky and below — it behaves as a proper desktop backdrop.
- **Single event loop.** `app` runs one `poll()` over the X connection fd and the GLib main-context fds; mpv self-renders via `--wid` on its own thread, and WPE WebKit presents frames into the wallpaper X window.
- **Backend interface.** `image`/`video`/`web` implement a common `XWBackend` (`init/start/stop/destroy`, plus optional `set_paused`/`reload`/`list_props`/`set_prop`/`control`); the app swaps backends per window in place.

```
xwallpaper (cli) ──→ client ──→ daemon (xwallpaperd) ──→ app ──→ x11
                                     ↑
                 image / video / web ─┘
```

## Testing

```sh
make test               # unit: cli parsing, geometry, protocol encode/decode
make test-xvfb          # integration: X11 window/desktop-layer, backend lifecycle under Xvfb
make check-client-libs  # regression: CLI must not link the heavy backend libs
```

Pure-logic modules are tested without an X server; integration tests run under `xvfb-run` (skipped when absent). No external test framework — plain C assert harness.

## License

MIT — see [LICENSE](LICENSE).

## Related

- [xwinwrap](https://github.com/ikoinoba/xwinwrap) — the original wrapper this project replaces.
