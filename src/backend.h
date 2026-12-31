#ifndef XW_BACKEND_H
#define XW_BACKEND_H

#include <X11/Xlib.h>

#include "xw_err.h"

/* Forward decl: x11 module owns the concrete struct (XWWindow defined in x11.h) */
typedef struct XWWindow XWWindow;

/* Forward decl: wl module owns the concrete struct (XWWlWindow in wl.h).
 * Only pointers are used here, so no wayland headers leak into backends. */
typedef struct XWWlWindow XWWlWindow;

/* Backend kinds, matching --image/--video/--web */
enum {
  XW_BACKEND_IMAGE = 0,
  XW_BACKEND_VIDEO,
  XW_BACKEND_WEB,
};

/* Why a backend was auto-paused. XW_PAUSE_SCREEN may hide the window (DPMS
 * off); XW_PAUSE_FULLSCREEN keeps the last frame visible behind the
 * fullscreen client while freezing rendering. */
enum {
  XW_PAUSE_NONE = 0,
  XW_PAUSE_SCREEN = 1,
  XW_PAUSE_FULLSCREEN = 2,
};

/* Image scale modes */
enum {
  XW_SCALE_STRETCH = 0, /* fit exactly, ignore aspect */
  XW_SCALE_CONTAIN,     /* fit inside, keep aspect, letterbox */
  XW_SCALE_FILL,        /* cover, keep aspect, crop overflow */
  XW_SCALE_TILE,        /* repeat at native size */
};

typedef struct XWBackendOpt {
  int type;             /* one of XW_BACKEND_* */
  const char *path;     /* file path or URL (owned by caller) */
  /* image */
  int scale_mode;       /* one of XW_SCALE_* */
  /* video */
  int mute;
  double volume;        /* 0.0 .. 100.0 */
  int rotate;           /* 0/90/180/270 */
  const char *keybinds; /* mpv input.conf path, may be NULL */
  double fps;           /* target frame rate, 0 = auto */
  const char *audio_client_name; /* audio API client name, may be NULL */
  int no_accel;         /* web: 1 = hardware acceleration policy NEVER */
  /* span piece (--span WxH+X+Y split per output, image only):
   * scale the image against the whole span_w/h rect, then blit the piece
   * at (span_ox, span_oy). Ignored when span == 0. */
  int span;
  unsigned int span_w, span_h;
  int span_ox, span_oy;
} XWBackendOpt;

/* Backend lifecycle. app codes only against this interface.
 * init: create backend resources for one window (may open libs, NOT a new X display).
 * start: begin rendering/playback.
 * stop: pause/tear down runtime work but keep resources.
 * destroy: free everything. Must be safe to call after a failed init. */
typedef struct XWBackend XWBackend;
struct XWBackend {
  const char *name;
  void *priv;
  int uses_glib; /* backend requires the GLib main context to be pumped */
  int (*init)(XWBackend *b, XWWindow *win, const XWBackendOpt *opt, XWError *err);
  int (*start)(XWBackend *b);
  void (*stop)(XWBackend *b);
  void (*destroy)(XWBackend *b);
  /* optional: receive X events (Expose, ConfigureNotify) for this window.
   * Return 1 if consumed. Called by app's event loop. May be NULL. */
  int (*on_event)(XWBackend *b, XEvent *ev);
  /* optional: reuse this backend for a different file of the SAME type
   * (video -> video etc) without tearing the window down. Switching wallpapers
   * then only swaps the resource (mpv loadfile / image redraw / webkit load)
   * instead of re-creating the backend, which can block the single-threaded
   * daemon on GL/mpv context setup. May be NULL (falls back to destroy+init). */
  int (*reload)(XWBackend *b, const XWBackendOpt *opt, XWError *err);
  /* optional Wayland entry points (parallel to init/reload, taking the
   * layer-shell window). NULL = backend unavailable on Wayland; app then
   * errors instead of silently falling back. Added for wlr-layer-shell;
   * X11 path is untouched. */
  int (*init_wl)(XWBackend *b, XWWlWindow *win, const XWBackendOpt *opt, XWError *err);
  int (*reload_wl)(XWBackend *b, const XWBackendOpt *opt, XWError *err);
  /* start/destroy parallel slots: init_wl instances must use these
   * (X11 start/destroy reinterpret priv as the X11 ctx and touch X). */
  int (*start_wl)(XWBackend *b);
  void (*destroy_wl)(XWBackend *b);
  /* optional: user-property listing/override (web). list_props appends
   * "name\ttype\tvalue\n" lines, or "name\ttype\tvalue\tlabel\n" when
   * labels != 0; returns the count or -1. May be NULL (image/video have
   * no user properties). */
  int (*list_props)(XWBackend *b, char *out, size_t n, int labels);
  int (*set_prop)(XWBackend *b, const char *name, const char *value,
                  XWError *err);
  /* optional: drop all user-property overrides (memory + disk) and re-apply
   * project.json defaults to the live page. May be NULL. */
  int (*clear_props)(XWBackend *b, XWError *err);
  /* optional: runtime control of a live wallpaper, shared by the key
   * bindings and the volume/mute subcommands. name is one of "volume",
   * "mute", "pause", "seek", "rotate", "reload"; value carries its argument (which
   * may be empty, e.g. a mute toggle or a reload). Returns 0, or -1 when this backend
   * does not support that action. May be NULL (image has no audio). */
  int (*control)(XWBackend *b, const char *name, const char *value,
                 XWError *err);
  /* optional: read back a runtime control's authoritative value ("volume"
   * -> "0".."100", "mute" -> "0"/"1"). The daemon mirrors it into the
   * window/state so a control never diverges from the saved flags. May be
   * NULL (backend keeps no readable state). */
  int (*get_ctl)(XWBackend *b, const char *name, char *out, size_t n);
  /* optional: pause/resume rendering. mode is XW_PAUSE_*: SCREEN means
   * DPMS power-off (hide the window so rendering stops and the display
   * stays off); FULLSCREEN means covered by a fullscreen client (freeze the
   * last frame, keep the window mapped); NONE resumes. May be NULL (static
   * images need no pause). */
  void (*set_paused)(XWBackend *b, int mode);
  /* optional: 启动早期 GPU 未就绪时, 渲染资源可能建不起来 (mpv 的 Vulkan
   * swapchain 创建失败会丢掉 video track, 窗口在但画面黑)。此方法检测渲染
   * 是否健康, 需要重建时返回 1 并触发自愈 (mpv 重新 loadfile)。0 = 健康,
   * -1 = 不适用。用于 daemon 的启动自愈轮询。 */
  int (*retry)(XWBackend *b);
};

#endif /* XW_BACKEND_H */
