#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <X11/Xatom.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/dpms.h>
#include <glib.h>

#include "app.h"
#include "backends.h"
#include "state.h"
#include "web.h"
#include "web_wpe_settings.h"
#include "wl.h"
#include "x11.h"

struct XWApp {
  Display *dpy; /* X11 only (NULL on Wayland) */
  XWWindow **wins;
  XWBackend **backends;
  int nwins;
  int stop_requested;
  int uses_glib;
  int use_wayland;
#ifdef XW_HAVE_WAYLAND
  xw_wl_ctx *wl;
  XWWlWindow **wlwins;
#endif
  /* DPMS state (lazily probed; -1 power level = never polled yet) */
  int dpms_available;
  int dpms_queried;
  int dpms_power_level;
  uint64_t dpms_last_poll_ms;
  int fullscreen_dirty; /* root/client event queued an immediate rescan */
};

static XWApp *the_app = NULL;

static void apply_pause_to_window(XWApp *app, int idx, int force);

static XWBackend *make_backend(const XWConfig *cfg, XWError *err) {
  int k = cfg->backend_explicit;
  if (k < 0) {
    k = xw_cli_detect_backend(cfg->path);
    if (k < 0) {
      XW_ERROR_SET(err, 1, "cannot determine backend for '%.100s' "
                   "(use --image/--video/--web)", cfg->path);
      return NULL;
    }
  }
  switch (k) {
  case XW_BACKEND_IMAGE: return xw_image_backend_new();
  case XW_BACKEND_VIDEO: return xw_video_backend_new();
  case XW_BACKEND_WEB:   return xw_web_backend_new();
  default:
    XW_ERROR_SET(err, 1, "unknown backend kind %d", k);
    return NULL;
  }
}

static void fill_backend_opt(XWBackendOpt *opt, const XWConfig *cfg) {
  memset(opt, 0, sizeof(*opt));
  opt->type = cfg->backend_explicit < 0
                ? xw_cli_detect_backend(cfg->path)
                : cfg->backend_explicit;
  opt->path = cfg->path;
  opt->scale_mode = cfg->scale_mode;
  opt->mute = cfg->mute;
  opt->volume = cfg->volume;
  opt->rotate = cfg->rotate;
  opt->keybinds = cfg->keybinds[0] ? cfg->keybinds : NULL;
  opt->fps = cfg->fps;
  opt->audio_client_name = cfg->audio_client_name[0] ? cfg->audio_client_name : NULL;
  opt->no_accel = cfg->no_accel;
  opt->span = 0;
  opt->span_w = opt->span_h = 0;
  opt->span_ox = opt->span_oy = 0;
  if (cfg->target == XW_TARGET_SPAN && cfg->have_span) {
    opt->span = 1;
    opt->span_w = cfg->span_w;
    opt->span_h = cfg->span_h;
  }
}

static void capture_x11_flags(XWWindow *win, const XWConfig *cfg) {
  win->mute = cfg->mute;
  win->volume = cfg->volume;
  win->fps = cfg->fps;
  win->scale_mode = cfg->scale_mode;
  win->opacity = cfg->opacity;
  win->below = cfg->below;
  win->sticky = cfg->sticky;
  win->skip_taskbar = cfg->skip_taskbar;
  win->skip_pager = cfg->skip_pager;
  win->no_focus = cfg->no_focus;
  win->no_accel = cfg->no_accel;
  snprintf(win->keybinds, sizeof(win->keybinds), "%s", cfg->keybinds);
  snprintf(win->audio_client_name, sizeof(win->audio_client_name), "%s",
           cfg->audio_client_name);
}

#ifdef XW_HAVE_WAYLAND
static void capture_wl_flags(XWWlWindow *win, const XWConfig *cfg) {
  win->mute = cfg->mute;
  win->volume = cfg->volume;
  win->fps = cfg->fps;
  win->scale_mode = cfg->scale_mode;
  win->opacity = cfg->opacity;
  win->below = cfg->below;
  win->sticky = cfg->sticky;
  win->skip_taskbar = cfg->skip_taskbar;
  win->skip_pager = cfg->skip_pager;
  win->no_focus = cfg->no_focus;
  win->no_accel = cfg->no_accel;
  snprintf(win->keybinds, sizeof(win->keybinds), "%s", cfg->keybinds);
  snprintf(win->audio_client_name, sizeof(win->audio_client_name), "%s",
           cfg->audio_client_name);
}
#endif

/* Backend lifecycle dispatch: Wayland instances use the _wl slots.
 * stop/set_paused/retry need no dispatch (NULL-safe shared impls:
 * video touches only VideoBase, web/image ops are toolkit-level). */
static int backend_init(XWApp *app, XWBackend *b, void *win,
                        const XWBackendOpt *opt, XWError *err) {
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland) {
    if (!b->init_wl) {
      XW_ERROR_SET(err, 1, "%s backend not supported on Wayland", b->name);
      return -1;
    }
    return b->init_wl(b, (XWWlWindow *)win, opt, err);
  }
#else
  (void)app;
#endif
  return b->init(b, (XWWindow *)win, opt, err);
}

static int backend_start(XWApp *app, XWBackend *b) {
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland) {
    if (!b->start_wl)
      return -1;
    return b->start_wl(b);
  }
#else
  (void)app;
#endif
  return b->start(b);
}

static void backend_destroy(XWApp *app, XWBackend *b) {
  if (!b)
    return;
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland) {
    if (b->destroy_wl)
      b->destroy_wl(b);
    return;
  }
#else
  (void)app;
#endif
  b->destroy(b);
}

static int backend_reload(XWApp *app, XWBackend *b, const XWBackendOpt *opt,
                          XWError *err) {
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland)
    return b->reload_wl ? b->reload_wl(b, opt, err) : -1;
#else
  (void)app;
#endif
  return b->reload ? b->reload(b, opt, err) : -1;
}

static int backend_has_reload(XWApp *app, XWBackend *b) {
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland)
    return b->reload_wl != NULL;
#else
  (void)app;
#endif
  return b->reload != NULL;
}

/* Identity key of window i (output name or -g name). */
static const char *window_key_at(XWApp *app, int i) {
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland)
    return app->wlwins[i] ? app->wlwins[i]->output : "";
#endif
  return app->wins[i] ? app->wins[i]->output : "";
}
/* Find a window by its identity key. Windows are identified by output:
 * real outputs use the output name, -g windows use their --name.
 * Returns index or -1. */
static int find_window_by_key(XWApp *app, const char *key) {
  if (!key || !key[0])
    return -1;
  for (int i = 0; i < app->nwins; i++) {
    const char *output = window_key_at(app, i);
    if (output && output[0] && strcmp(output, key) == 0)
      return i;
  }
  return -1;
}

/* Resolve the identity key a config addresses: real outputs use the xrandr
 * name, -g windows use their --name. Returns "" if no key. */
static void window_key(const XWConfig *cfg, const char *resolved_output,
                       char *out, size_t n) {
  if (cfg->have_geom)
    snprintf(out, n, "%s", cfg->name);
  else if (cfg->target == XW_TARGET_OUTPUT || cfg->target == XW_TARGET_PRIMARY)
    snprintf(out, n, "%s", resolved_output[0] ? resolved_output : cfg->output);
  else
    out[0] = '\0';
}

/* remove window index i (destroy backend + window, compact arrays) */
static void remove_window(XWApp *app, int i) {
  backend_destroy(app, app->backends[i]);
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland) {
    if (app->wlwins[i])
      xw_wl_destroy_window(app->wlwins[i]);
    app->wlwins[i] = app->wlwins[app->nwins - 1];
    app->backends[i] = app->backends[app->nwins - 1];
    app->nwins--;
    return;
  }
#endif
  if (app->wins[i])
    xw_x11_destroy_window(app->wins[i]);
  app->wins[i] = app->wins[app->nwins - 1];
  app->backends[i] = app->backends[app->nwins - 1];
  app->nwins--;
}

#ifdef XW_HAVE_WAYLAND
/* resolve geometry on the active platform */
static int resolve_geometry(XWApp *app, const XWConfig *cfg,
                            int *x, int *y, unsigned int *w, unsigned int *h,
                            char *out_name) {
  if (app->use_wayland)
    return xw_wl_resolve_geometry(xw_wl_outputs(app->wl),
                                  xw_wl_output_count(app->wl), cfg,
                                  x, y, w, h, out_name);
  return xw_x11_resolve_geometry(app->dpy, cfg, x, y, w, h, out_name);
}

/* attach a backend to a fresh layer-shell window: make/init the backend,
 * fill window metadata, append to the window list. Destroys the window
 * on failure. Starting the backend is the caller's job. */
static int attach_backend_wl(XWApp *app, const XWConfig *cfg, XWWlWindow *win,
                             const XWBackendOpt *opt, XWError *err) {
  XWBackend *tmpl = make_backend(cfg, err);
  if (!tmpl) {
    xw_wl_destroy_window(win);
    return -1;
  }
  XWBackend *b = malloc(sizeof(*b));
  if (!b) {
    xw_wl_destroy_window(win);
    XW_ERROR_SET(err, 1, "out of memory");
    return -1;
  }
  *b = *tmpl;
  b->priv = NULL;

  if (backend_init(app, b, win, opt, err) != 0) {
    free(b);
    xw_wl_destroy_window(win);
    return -1;
  }
  if (b->uses_glib)
    app->uses_glib = 1;
  win->type = opt->type;
  snprintf(win->path, sizeof(win->path), "%s", opt->path ? opt->path : "");
  win->rotation = cfg->rotate;
  capture_wl_flags(win, cfg);

  XWWlWindow **wlwins =
      realloc(app->wlwins, sizeof(XWWlWindow *) * (app->nwins + 1));
  XWBackend **backends =
      realloc(app->backends, sizeof(XWBackend *) * (app->nwins + 1));
  if (!wlwins || !backends) {
    backend_destroy(app, b);
    xw_wl_destroy_window(win);
    XW_ERROR_SET(err, 1, "out of memory");
    return -1;
  }
  app->wlwins = wlwins;
  app->backends = backends;
  app->wlwins[app->nwins] = win;
  app->backends[app->nwins] = b;
  app->nwins++;
  return 0;
}

/* create a fresh layer-shell window + backend for the given rect/output */
static int create_window_wl(XWApp *app, const XWConfig *cfg,
                            int x, int y, unsigned int w, unsigned int h,
                            const char *output, int is_geom, XWError *err) {
  XWWlWindow *win = xw_wl_create_window(app->wl, cfg, x, y, w, h, err);
  if (!win)
    return -1;
  if (output)
    snprintf(win->output, sizeof(win->output), "%s", output);
  win->is_geometry = is_geom;

  XWBackendOpt opt;
  fill_backend_opt(&opt, cfg);
  return attach_backend_wl(app, cfg, win, &opt, err);
}
#else
static int resolve_geometry(XWApp *app, const XWConfig *cfg,
                            int *x, int *y, unsigned int *w, unsigned int *h,
                            char *out_name) {
  return xw_x11_resolve_geometry(app->dpy, cfg, x, y, w, h, out_name);
}
#endif

/* create a fresh window + backend for the given rect/output */
static int create_window(XWApp *app, const XWConfig *cfg,
                         int x, int y, unsigned int w, unsigned int h,
                         const char *output, int is_geom, XWError *err) {
  XWWindow *win = xw_x11_create_window(app->dpy, cfg, x, y, w, h, err);
  if (!win)
    return -1;
  if (output)
    snprintf(win->output, sizeof(win->output), "%s", output);
  win->is_geometry = is_geom;

  XWBackend *tmpl = make_backend(cfg, err);
  if (!tmpl) {
    xw_x11_destroy_window(win);
    return -1;
  }
  XWBackend *b = malloc(sizeof(*b));
  if (!b) {
    xw_x11_destroy_window(win);
    XW_ERROR_SET(err, 1, "out of memory");
    return -1;
  }
  *b = *tmpl;
  b->priv = NULL;

  XWBackendOpt opt;
  fill_backend_opt(&opt, cfg);
  if (backend_init(app, b, win, &opt, err) != 0) {
    free(b);
    xw_x11_destroy_window(win);
    return -1;
  }
  if (b->uses_glib)
    app->uses_glib = 1;
  win->type = opt.type;
  snprintf(win->path, sizeof(win->path), "%s", opt.path ? opt.path : "");
  win->rotation = cfg->rotate;
  capture_x11_flags(win, cfg);

  app->wins = realloc(app->wins, sizeof(XWWindow *) * (app->nwins + 1));
  app->backends = realloc(app->backends, sizeof(XWBackend *) * (app->nwins + 1));
  if (!app->wins || !app->backends) {
    backend_destroy(app, b);
    xw_x11_destroy_window(win);
    XW_ERROR_SET(err, 1, "out of memory");
    return -1;
  }
  app->wins[app->nwins] = win;
  app->backends[app->nwins] = b;
  app->nwins++;
  return 0;
}

XWApp *xw_app_create(XWError *err) {
#ifdef XW_HAVE_WAYLAND
  /* WAYLAND_DISPLAY set means a Wayland session: commit to the layer-shell
   * path. Failures are fatal readable errors — never silently fall back
   * to X11 (an XWayland window would be invisible behind the compositor). */
  if (getenv("WAYLAND_DISPLAY")) {
    XWApp *app = calloc(1, sizeof(*app));
    if (!app) {
      XW_ERROR_SET(err, 1, "out of memory");
      return NULL;
    }
    app->wl = xw_wl_connect(err);
    if (!app->wl) {
      free(app);
      return NULL;
    }
    app->use_wayland = 1;
    app->dpms_power_level = -1;
    the_app = app;
    return app;
  }
#endif
  Display *dpy = xw_x11_open_display(err);
  if (!dpy)
    return NULL;
  XWApp *app = calloc(1, sizeof(*app));
  if (!app) {
    XW_ERROR_SET(err, 1, "out of memory");
    xw_x11_close_display(dpy);
    return NULL;
  }
  app->dpy = dpy;
  app->dpms_power_level = -1;
  the_app = app;
  xw_x11_select_randr_input(dpy);
  XSelectInput(dpy, DefaultRootWindow(dpy),
               SubstructureNotifyMask | PropertyChangeMask);
  return app;
}

#ifdef XW_HAVE_WAYLAND
/* one span piece: positioned surface + image backend rendering the crop.
 * Pieces never reuse surfaces (a fullscreen surface can't become a crop). */
static int create_span_piece(XWApp *app, const XWConfig *cfg,
                             const char *output, int rx, int ry,
                             unsigned int w, unsigned int h,
                             int span_ox, int span_oy, XWError *err) {
  int idx = find_window_by_key(app, output);
  if (idx >= 0)
    remove_window(app, idx);

  XWWlWindow *win = xw_wl_create_window_at(app->wl, output, rx, ry, w, h, err);
  if (!win)
    return -1;

  XWBackendOpt opt;
  fill_backend_opt(&opt, cfg);
  opt.span_ox = span_ox;
  opt.span_oy = span_oy;
  if (attach_backend_wl(app, cfg, win, &opt, err) != 0)
    return -1;
  XWBackend *b = app->backends[app->nwins - 1];
  if (backend_start(app, b) != 0) {
    remove_window(app, app->nwins - 1);
    XW_ERROR_SET(err, 1, "backend failed to start");
    return -1;
  }
  apply_pause_to_window(app, app->nwins - 1, 1);
  return 0;
}

/* --span: intersect the layout rect with each output, one positioned
 * image piece per intersection. Identity is the output name, so
 * clear/-m/--list/state keep working unchanged. */
static int app_set_span(XWApp *app, const XWConfig *cfg, XWError *err) {
  XWBackendOpt probe;
  fill_backend_opt(&probe, cfg);
  if (probe.type != XW_BACKEND_IMAGE) {
    XW_ERROR_SET(err, 1, "--span only supports image wallpapers");
    return -1;
  }
  if (!cfg->have_span || cfg->span_w == 0 || cfg->span_h == 0) {
    XW_ERROR_SET(err, 1, "--span requires a geometry (want WxH[+X+Y])");
    return -1;
  }
  int sx0 = cfg->span_x, sy0 = cfg->span_y;
  int sx1 = sx0 + (int)cfg->span_w, sy1 = sy0 + (int)cfg->span_h;
  int n = xw_wl_output_count(app->wl);
  const XWWlOutput *outs = xw_wl_outputs(app->wl);
  int made = 0;
  for (int i = 0; i < n; i++) {
    int ix0 = sx0 > outs[i].x ? sx0 : outs[i].x;
    int iy0 = sy0 > outs[i].y ? sy0 : outs[i].y;
    int ix1 = sx1 < outs[i].x + (int)outs[i].width
                  ? sx1
                  : outs[i].x + (int)outs[i].width;
    int iy1 = sy1 < outs[i].y + (int)outs[i].height
                  ? sy1
                  : outs[i].y + (int)outs[i].height;
    if (ix1 <= ix0 || iy1 <= iy0)
      continue;
    if (create_span_piece(app, cfg, outs[i].name, ix0 - outs[i].x,
                          iy0 - outs[i].y, (unsigned int)(ix1 - ix0),
                          (unsigned int)(iy1 - iy0), ix0 - sx0, iy0 - sy0,
                          err) != 0)
      return -1;
    made++;
  }
  if (made == 0) {
    XW_ERROR_SET(err, 1, "--span rect intersects no output "
                 "(use --list to see available outputs)");
    return -1;
  }
  return 0;
}

/* Wayland set: one layer-shell surface per output (ALL) or a single
 * target. Mirrors the X11 flow: same-type reload in place, else rebuild. */
static int app_set_wl(XWApp *app, const XWConfig *cfg, XWError *err) {
  if (cfg->target == XW_TARGET_SPAN)
    return app_set_span(app, cfg, err);
  if (cfg->target == XW_TARGET_ALL) {
    xw_app_clear_all(app);
    int n = xw_wl_output_count(app->wl);
    for (int i = 0; i < n; i++) {
      const XWWlOutput *o = &xw_wl_outputs(app->wl)[i];
      if (create_window_wl(app, cfg, o->x, o->y, o->width, o->height,
                           o->name, 0, err) != 0)
        return -1;
    }
    if (app->nwins == 0) {
      XW_ERROR_SET(err, 1, "no connected outputs found");
      return -1;
    }
    for (int i = 0; i < app->nwins; i++) {
      if (backend_start(app, app->backends[i]) != 0) {
        XW_ERROR_SET(err, 1, "backend failed to start");
        return -1;
      }
      apply_pause_to_window(app, i, 1);
    }
    return 0;
  }

  int x, y;
  unsigned int w, h;
  char name[XW_WL_OUTPUT_NAME_LEN] = {0};
  if (resolve_geometry(app, cfg, &x, &y, &w, &h, name) != 0) {
    XW_ERROR_SET(err, 1, "cannot resolve output '%s' "
                 "(use --list to see available outputs)", cfg->output);
    return -1;
  }

  char lookup[XW_WL_OUTPUT_NAME_LEN] = {0};
  window_key(cfg, name, lookup, sizeof(lookup));
  int idx = find_window_by_key(app, lookup);

  if (idx >= 0) {
    XWBackendOpt opt;
    fill_backend_opt(&opt, cfg);
    XWBackend *old = app->backends[idx];
    if (old && backend_has_reload(app, old) &&
        app->wlwins[idx]->type == opt.type) {
      if (backend_reload(app, old, &opt, err) != 0)
        return -1;
      app->wlwins[idx]->type = opt.type;
      snprintf(app->wlwins[idx]->path, sizeof(app->wlwins[idx]->path), "%s",
               opt.path ? opt.path : "");
      app->wlwins[idx]->rotation = cfg->rotate;
      capture_wl_flags(app->wlwins[idx], cfg);
      apply_pause_to_window(app, idx, 1);
      return 0;
    }
    backend_destroy(app, old);

    XWBackend *tmpl = make_backend(cfg, err);
    if (!tmpl)
      return -1;
    XWBackend *b = malloc(sizeof(*b));
    if (!b) {
      XW_ERROR_SET(err, 1, "out of memory");
      return -1;
    }
    *b = *tmpl;
    b->priv = NULL;
    fill_backend_opt(&opt, cfg);
    if (backend_init(app, b, app->wlwins[idx], &opt, err) != 0) {
      free(b);
      return -1;
    }
    if (b->uses_glib)
      app->uses_glib = 1;
    app->backends[idx] = b;
    app->wlwins[idx]->type = opt.type;
    snprintf(app->wlwins[idx]->path, sizeof(app->wlwins[idx]->path), "%s",
             opt.path ? opt.path : "");
    app->wlwins[idx]->rotation = cfg->rotate;
    capture_wl_flags(app->wlwins[idx], cfg);
    if (backend_start(app, b) != 0) {
      backend_destroy(app, b);
      app->backends[idx] = NULL;
      XW_ERROR_SET(err, 1, "backend failed to start");
      return -1;
    }
    apply_pause_to_window(app, idx, 1);
    return 0;
  }

  const char *out;
  if (cfg->have_geom)
    out = cfg->name[0] ? cfg->name : NULL;
  else
    out = name[0] ? name : NULL;
  if (create_window_wl(app, cfg, x, y, w, h, out, cfg->have_geom, err) != 0)
    return -1;
  if (backend_start(app, app->backends[app->nwins - 1]) != 0) {
    remove_window(app, app->nwins - 1);
    XW_ERROR_SET(err, 1, "backend failed to start");
    return -1;
  }
  apply_pause_to_window(app, app->nwins - 1, 1);
  return 0;
}
#endif

int xw_app_set(XWApp *app, const XWConfig *cfg, XWError *err) {
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland)
    return app_set_wl(app, cfg, err);
#endif
  if (cfg->target == XW_TARGET_SPAN) {
    XW_ERROR_SET(err, 1, "--span is only supported on Wayland");
    return -1;
  }
  if (cfg->target == XW_TARGET_ALL) {
    /* replace all windows: one per connected output */
    xw_app_clear_all(app);
    Window root = RootWindow(app->dpy, DefaultScreen(app->dpy));
    XRRScreenResources *res = XRRGetScreenResourcesCurrent(app->dpy, root);
    if (!res) {
      XW_ERROR_SET(err, 1, "xrandr: no outputs");
      return -1;
    }
    for (int i = 0; i < res->noutput; i++) {
      XRROutputInfo *oi = XRRGetOutputInfo(app->dpy, res, res->outputs[i]);
      if (!oi)
        continue;
      if (oi->crtc && oi->connection == RR_Connected) {
        XRRCrtcInfo *ci = XRRGetCrtcInfo(app->dpy, res, oi->crtc);
        if (ci) {
          if (create_window(app, cfg, ci->x, ci->y, ci->width, ci->height,
                            oi->name, 0, err) != 0) {
            XRRFreeCrtcInfo(ci);
            XRRFreeOutputInfo(oi);
            XRRFreeScreenResources(res);
            return -1;
          }
          XRRFreeCrtcInfo(ci);
        }
      }
      XRRFreeOutputInfo(oi);
    }
    XRRFreeScreenResources(res);
    if (app->nwins == 0) {
      XW_ERROR_SET(err, 1, "no connected outputs found");
      return -1;
    }
    for (int i = 0; i < app->nwins; i++) {
      if (backend_start(app, app->backends[i]) != 0) {
        XW_ERROR_SET(err, 1, "backend failed to start");
        return -1;
      }
      apply_pause_to_window(app, i, 1);
    }
    return 0;
  }

  /* single window: output or geom (primary resolves to its output name) */
  int x, y;
  unsigned int w, h;
  char name[XW_OUTPUT_NAME_LEN] = {0};
  if (xw_x11_resolve_geometry(app->dpy, cfg, &x, &y, &w, &h, name) != 0) {
    XW_ERROR_SET(err, 1, "cannot resolve output '%s' "
                 "(use --list to see available outputs)", cfg->output);
    return -1;
  }

  char lookup[XW_OUTPUT_NAME_LEN] = {0};
  window_key(cfg, name, lookup, sizeof(lookup));
  int idx = find_window_by_key(app, lookup);

  if (idx >= 0) {
    /* 同类型切换: 复用 backend 只换资源 (mpv loadfile / 图片重绘 / webkit 加载),
     * 避免 destroy+init 重建 GL/mpv 上下文 — 后者在单线程 daemon 里可能阻塞
     * 整个事件循环 (表现为切换壁纸卡死)。 */
    XWBackendOpt opt;
    fill_backend_opt(&opt, cfg);
    XWBackend *old = app->backends[idx];
    if (old && backend_has_reload(app, old) &&
        app->wins[idx]->type == opt.type) {
      if (backend_reload(app, old, &opt, err) != 0)
        return -1; /* 失败保留旧壁纸, 窗口元数据也保持旧值 */
      app->wins[idx]->type = opt.type;
      snprintf(app->wins[idx]->path, sizeof(app->wins[idx]->path), "%s",
               opt.path ? opt.path : "");
      app->wins[idx]->rotation = cfg->rotate;
      capture_x11_flags(app->wins[idx], cfg);
      apply_pause_to_window(app, idx, 1);
      return 0;
    }
    /* 不同类型才销毁重建 */
    backend_destroy(app, old);

    XWBackend *tmpl = make_backend(cfg, err);
    if (!tmpl)
      return -1;
    XWBackend *b = malloc(sizeof(*b));
    if (!b) {
      XW_ERROR_SET(err, 1, "out of memory");
      return -1;
    }
    *b = *tmpl;
    b->priv = NULL;
    fill_backend_opt(&opt, cfg);
    if (backend_init(app, b, app->wins[idx], &opt, err) != 0) {
      free(b);
      return -1;
    }
    if (b->uses_glib)
      app->uses_glib = 1;
    app->backends[idx] = b;
    app->wins[idx]->type = opt.type;
    snprintf(app->wins[idx]->path, sizeof(app->wins[idx]->path), "%s",
             opt.path ? opt.path : "");
    app->wins[idx]->rotation = cfg->rotate;
    capture_x11_flags(app->wins[idx], cfg);
    if (backend_start(app, b) != 0) {
      backend_destroy(app, b);
      app->backends[idx] = NULL;
      XW_ERROR_SET(err, 1, "backend failed to start");
      return -1;
    }
    apply_pause_to_window(app, idx, 1);
    return 0;
  }

  /* no existing window: create one. -g windows carry their --name as the
   * identity (win->output); real outputs carry the xrandr name. */
  const char *out;
  if (cfg->have_geom)
    out = cfg->name[0] ? cfg->name : NULL;
  else
    out = name[0] ? name : NULL;
  if (create_window(app, cfg, x, y, w, h, out, cfg->have_geom, err) != 0)
    return -1;
  if (backend_start(app, app->backends[app->nwins - 1]) != 0) {
    remove_window(app, app->nwins - 1);
    XW_ERROR_SET(err, 1, "backend failed to start");
    return -1;
  }
  apply_pause_to_window(app, app->nwins - 1, 1);
  return 0;
}

/* Platform state path (defined below with the other state helpers). */
static int app_state_path(XWApp *app, char *out, size_t n);

/* 显式 clear 才算遗忘: 删除目标的 keep=0 记忆, keep=1 的 last 保留 */
static void forget_current_state(XWApp *app, const char *name) {
  char path[1024];
  if (app_state_path(app, path, sizeof(path)) == 0)
    xw_state_drop_current(path, name);
}

int xw_app_clear(XWApp *app, const XWConfig *cfg, XWError *err) {
  (void)err;
  if (cfg->target == XW_TARGET_ALL) {
    if (!cfg->keep)
      forget_current_state(app, NULL);
    xw_app_clear_all(app);
    return 0;
  }
  /* resolve the output name so PRIMARY matches the actual primary output */
  char key[XW_OUTPUT_NAME_LEN] = {0};
  if (cfg->have_geom) {
    snprintf(key, sizeof(key), "%s", cfg->name);
  } else {
    int x, y;
    unsigned int w, h;
    char name[XW_OUTPUT_NAME_LEN] = {0};
    if (resolve_geometry(app, cfg, &x, &y, &w, &h, name) == 0)
      window_key(cfg, name, key, sizeof(key));
    else
      snprintf(key, sizeof(key), "%s", cfg->output);
  }
  if (!cfg->keep)
    forget_current_state(app, key);
  int idx = find_window_by_key(app, key);
  if (idx >= 0)
    remove_window(app, idx);
  return 0;
}

int xw_app_clear_all(XWApp *app) {
  while (app->nwins > 0)
    remove_window(app, 0);
  return 0;
}

/* Rebuild one state entry as a live window (defined below, reused by
 * reconfigure to restore remembers on newly-appeared outputs). */
static int restore_entry(XWApp *app, const XWStateEntry *e);

/* Move/resize a window to the given rect, no-op when already there. */
static void move_window_if_changed(XWApp *app, XWWindow *win,
                                   int x, int y, unsigned int w,
                                   unsigned int h) {
  if (x != win->x || y != win->y || w != win->width || h != win->height) {
    XMoveResizeWindow(app->dpy, win->win, x, y, w, h);
    win->x = x;
    win->y = y;
    win->width = w;
    win->height = h;
  }
}

int xw_app_reconfigure(XWApp *app, XWError *err) {
  (void)err;
  if (!app)
    return -1;
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland)
    return 0;
#endif
  if (!app->dpy)
    return -1;
  for (int i = app->nwins - 1; i >= 0; i--) {
    XWWindow *win = app->wins[i];
    if (!win) {
      remove_window(app, i);
      continue;
    }
    if (win->is_geometry) {
      /* -g 窗口按名跟随: 输出同名贴新几何, Screen 贴全屏包围盒,
       * grp_* 保持不动 (多屏并集, daemon 无法推导), 其余视为过期删除。 */
      if (strcmp(win->output, "Screen") == 0) {
        int sx = 0, sy = 0;
        unsigned int sw = 0, sh = 0;
        if (xw_x11_screen_bbox(app->dpy, &sx, &sy, &sw, &sh) != 0) {
          remove_window(app, i);
          continue;
        }
        move_window_if_changed(app, win, sx, sy, sw, sh);
      } else if (strncmp(win->output, "grp_", 4) == 0) {
        continue;
      } else if (win->output[0]) {
        int gx = 0, gy = 0;
        unsigned int gw = 0, gh = 0;
        if (xw_x11_resolve_output(app->dpy, win->output, &gx, &gy, &gw,
                                  &gh) != 0) {
          remove_window(app, i);
          continue;
        }
        move_window_if_changed(app, win, gx, gy, gw, gh);
      } else {
        remove_window(app, i);
      }
      continue;
    }
    if (!win->output[0]) {
      remove_window(app, i);
      continue;
    }
    int x = 0, y = 0;
    unsigned int w = 0, h = 0;
    if (xw_x11_resolve_output(app->dpy, win->output, &x, &y, &w, &h) != 0) {
      remove_window(app, i);
      continue;
    }
    move_window_if_changed(app, win, x, y, w, h);
  }
  /* 新出现的输出 (已连接但无活跃窗口): 有 state 记忆则恢复 — 普通 set 的
   * keep=0 与 clear --keep 的 keep=1 都算; 同名重复时 keep=1 优先。 */
  {
    char conn[32][XW_OUTPUT_NAME_LEN];
    int nconn = xw_x11_connected_outputs(app->dpy, conn, 32);
    if (nconn > 32)
      nconn = 32;
    char path[1024];
    XWStateEntry entries[XW_STATE_MAX_ENTRIES];
    int count = 0;
    if (app_state_path(app, path, sizeof(path)) == 0 &&
        xw_state_load(path, entries, XW_STATE_MAX_ENTRIES, &count) == 0) {
      for (int j = 0; j < nconn; j++) {
        if (find_window_by_key(app, conn[j]) >= 0)
          continue;
        int pick = -1;
        for (int k = 0; k < count; k++) {
          if (strcmp(entries[k].name, conn[j]) != 0)
            continue;
          if (entries[k].keep) {
            pick = k;
            break;
          }
          if (pick < 0)
            pick = k;
        }
        if (pick >= 0)
          restore_entry(app, &entries[pick]);
      }
    }
  }
  XFlush(app->dpy);
  return xw_app_save_state(app);
}

void xw_app_stop(XWApp *app) {
  app->stop_requested = 1;
}

int xw_app_stopped(XWApp *app) {
  return app->stop_requested;
}

int xw_app_window_count(XWApp *app) {
  return app->nwins;
}

XWWindow *xw_app_window(XWApp *app, int i) {
  if (!app || i < 0 || i >= app->nwins)
    return NULL;
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland)
    return NULL;
#endif
  return app->wins[i];
}

int xw_app_use_wayland(XWApp *app) {
  if (!app)
    return 0;
#ifdef XW_HAVE_WAYLAND
  return app->use_wayland;
#else
  return 0;
#endif
}

int xw_app_wayland_fd(XWApp *app) {
  if (!app)
    return -1;
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland)
    return xw_wl_get_fd(app->wl);
#endif
  return -1;
}

void xw_app_wayland_dispatch(XWApp *app) {
  if (!app)
    return;
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland)
    xw_wl_dispatch(app->wl);
#endif
}

XWWlWindow *xw_app_wl_window(XWApp *app, int i) {
  if (!app || i < 0 || i >= app->nwins)
    return NULL;
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland)
    return app->wlwins[i];
#endif
  return NULL;
}

Display *xw_app_display(XWApp *app) {
  return app->dpy;
}

int xw_app_window_info(XWApp *app, int i, XWWindowInfo *info) {
  if (!app || !info || i < 0 || i >= app->nwins)
    return -1;
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland) {
    XWWlWindow *win = app->wlwins[i];
    if (!win)
      return -1;
    info->type = win->type;
    info->output = win->output;
    info->path = win->path;
    info->rotation = win->rotation;
    info->is_geometry = win->is_geometry;
    info->x = win->x;
    info->y = win->y;
    info->w = win->width;
    info->h = win->height;
    info->mute = win->mute;
    info->volume = win->volume;
    info->fps = win->fps;
    info->scale_mode = win->scale_mode;
    info->opacity = win->opacity;
    info->below = win->below;
    info->sticky = win->sticky;
    info->skip_taskbar = win->skip_taskbar;
    info->skip_pager = win->skip_pager;
    info->no_focus = win->no_focus;
    info->no_accel = win->no_accel;
    info->keybinds = win->keybinds;
    info->audio_client_name = win->audio_client_name;
    return 0;
  }
#endif
  XWWindow *win = app->wins[i];
  if (!win)
    return -1;
  info->type = win->type;
  info->output = win->output;
  info->path = win->path;
  info->rotation = win->rotation;
  info->is_geometry = win->is_geometry;
  info->x = win->x;
  info->y = win->y;
  info->w = win->width;
  info->h = win->height;
  info->mute = win->mute;
  info->volume = win->volume;
  info->fps = win->fps;
  info->scale_mode = win->scale_mode;
  info->opacity = win->opacity;
  info->below = win->below;
  info->sticky = win->sticky;
  info->skip_taskbar = win->skip_taskbar;
  info->skip_pager = win->skip_pager;
  info->no_focus = win->no_focus;
  info->no_accel = win->no_accel;
  info->keybinds = win->keybinds;
  info->audio_client_name = win->audio_client_name;
  return 0;
}

/* 是否存在会持续出帧的渲染后端 (实现了 set_paused, 如 video)。有则 daemon
 * 事件循环必须保持 500ms 节拍轮询 DPMS, 才能在熄屏时暂停它防止点亮显示器。 */
int xw_app_dpms_watch_required(XWApp *app) {
  for (int i = 0; i < app->nwins; i++)
    if (app->backends[i] && app->backends[i]->set_paused)
      return 1;
  return 0;
}

/* Feed a key press to the focused wallpaper's bindings: the key is
 * normalised the same way the file spells it, looked up, and turned into the
 * backend control action it names. Returns 1 when a binding consumed it.
 * An action this backend cannot do is silently ignored — a keypress must
 * never surface an error. */
static int dispatch_key(XWWindow *win, XWBackend *b, XEvent *ev) {
  char base[XW_BIND_KEY_MAX], key[XW_BIND_KEY_MAX], name[32], value[64];
  const XWBind *bind;
  const char *sym;
  KeySym ks = NoSymbol;
  XComposeStatus cs;
  if (!win || win->nbinds <= 0)
    return 0;
  memset(&cs, 0, sizeof(cs));
  XLookupString(&ev->xkey, NULL, 0, &ks, &cs);
  sym = ks != NoSymbol ? XKeysymToString(ks) : NULL;
  if (!sym || xw_keybinds_norm_key(sym, base, sizeof(base)) != 0)
    return 0;
  if (ev->xkey.state & ControlMask) {
    if (snprintf(key, sizeof(key), "Ctrl+%s", base) >= (int)sizeof(key))
      return 0;
    bind = xw_keybinds_find(win->binds, win->nbinds, key);
    if (!bind)
      return 0;
  } else {
    bind = xw_keybinds_find(win->binds, win->nbinds, base);
  }
  if (!bind ||
      xw_keybinds_to_action(bind, name, sizeof(name), value, sizeof(value)) != 0)
    return 0;
  if (b && b->control) {
    XWError err;
    memset(&err, 0, sizeof(err));
    (void)b->control(b, name, value, &err);
  }
  return 1;
}

int xw_app_handle_event(XWApp *app, XEvent *ev) {
  if (xw_wpe_settings_handle_xevent(ev))
    return 1;
  if (app && ev && ev->type == GenericEvent) {
    for (int i = 0; i < app->nwins; i++) {
      if (app->backends[i] && app->backends[i]->on_event &&
          app->backends[i]->on_event(app->backends[i], ev))
        return 1;
    }
    return 0;
  }
  if (app && app->dpy) {
    Window root = DefaultRootWindow(app->dpy);
    if (ev->xany.window == root) {
      app->fullscreen_dirty = 1;
      return 1;
    }
    if (ev->type == PropertyNotify &&
        (ev->xproperty.atom ==
             XInternAtom(app->dpy, "_NET_WM_STATE", False) ||
         ev->xproperty.atom ==
             XInternAtom(app->dpy, "_NET_WM_DESKTOP", False) ||
         ev->xproperty.atom ==
             XInternAtom(app->dpy, "_NET_WM_WINDOW_TYPE", False))) {
      app->fullscreen_dirty = 1;
      return 1;
    }
  }
  for (int i = 0; i < app->nwins; i++) {
    XWWindow *win = app->wins[i];
    if (win && ev->xany.window == win->win) {
      if (ev->type == KeyPress)
        dispatch_key(win, app->backends[i], ev);
      xw_x11_handle_event(win, ev);
      if (app->backends[i] && app->backends[i]->on_event)
        app->backends[i]->on_event(app->backends[i], ev);
      return 1;
    }
  }
  return 0;
}

/* Resolve the backend addressed by a props command (primary resolves to
 * the primary output, -m names an output or -g name). */
static int props_backend(XWApp *app, const XWConfig *cfg, XWError *err) {
  int x, y;
  unsigned int w, h;
  char resolved[XW_OUTPUT_NAME_LEN] = {0};
  char key[XW_OUTPUT_NAME_LEN] = {0};
  if (!app || !cfg) {
    XW_ERROR_SET(err, 1, "invalid args");
    return -1;
  }
#ifdef XW_HAVE_WAYLAND
  if (resolve_geometry(app, cfg, &x, &y, &w, &h, resolved) != 0) {
#else
  if (xw_x11_resolve_geometry(app->dpy, cfg, &x, &y, &w, &h, resolved) != 0) {
#endif
    XW_ERROR_SET(err, 1, "cannot resolve output (use --list to see outputs)");
    return -1;
  }
  window_key(cfg, resolved, key, sizeof(key));
  return find_window_by_key(app, key);
}

int xw_app_list_props(XWApp *app, const XWConfig *cfg, char *out, size_t n,
                      XWError *err) {
  int idx = props_backend(app, cfg, err);
  XWBackend *b;
  if (idx < 0) {
    if (err && !err->code)
      XW_ERROR_SET(err, 1, "no wallpaper on that output");
    return -1;
  }
  b = app->backends[idx];
  if (!b || !b->list_props) {
    XW_ERROR_SET(err, 1, "that wallpaper has no user properties");
    return -1;
  }
  return b->list_props(b, out, n, cfg->labels);
}

int xw_app_set_prop(XWApp *app, const XWConfig *cfg, const char *name,
                    const char *value, XWError *err) {
  int idx = props_backend(app, cfg, err);
  XWBackend *b;
  if (idx < 0) {
    if (err && !err->code)
      XW_ERROR_SET(err, 1, "no wallpaper on that output");
    return -1;
  }
  b = app->backends[idx];
  if (!b || !b->set_prop) {
    XW_ERROR_SET(err, 1, "that wallpaper has no user properties");
    return -1;
  }
  return b->set_prop(b, name, value, err);
}

int xw_app_clear_props(XWApp *app, const XWConfig *cfg, XWError *err) {
  int idx = props_backend(app, cfg, err);
  XWBackend *b;
  if (idx < 0) {
    if (err && !err->code)
      XW_ERROR_SET(err, 1, "no wallpaper on that output");
    return -1;
  }
  b = app->backends[idx];
  if (!b || !b->clear_props) {
    XW_ERROR_SET(err, 1, "that wallpaper has no user properties");
    return -1;
  }
  return b->clear_props(b, err);
}

/* Mirror a successful volume/mute control back into the window flags so a
 * later save (or the next restore) cannot resurrect the pre-control value:
 * that is what used to bring restored wallpapers back silent. */
static void mirror_ctl_to_window(XWApp *app, int idx, XWBackend *b,
                                 const char *name) {
  char got[32];
  if (!app || idx < 0 || idx >= app->nwins || !app->wins[idx] || !b ||
      !b->get_ctl)
    return;
  if (strcmp(name, "volume") != 0 && strcmp(name, "mute") != 0)
    return;
  if (b->get_ctl(b, name, got, sizeof(got)) != 0)
    return;
  if (strcmp(name, "volume") == 0)
    app->wins[idx]->volume = atof(got);
  else
    app->wins[idx]->mute = atoi(got);
}

static int ctl_persisted(const char *name) {
  return strcmp(name, "volume") == 0 || strcmp(name, "mute") == 0;
}

int xw_app_control(XWApp *app, const XWConfig *cfg, const char *name,
                   const char *value, XWError *err) {
  int idx;
  XWBackend *b;
  if (!app || !cfg || !name || !name[0]) {
    XW_ERROR_SET(err, 1, "invalid args");
    return -1;
  }
  if (cfg->target == XW_TARGET_ALL) {
    XWError first;
    int i, hit = 0, ok = 0;
    memset(&first, 0, sizeof(first));
    for (i = 0; i < app->nwins; i++) {
      XWError e;
      memset(&e, 0, sizeof(e));
      b = app->backends[i];
      if (!b)
        continue;
      hit++;
      if (b->control && b->control(b, name, value, &e) == 0) {
        ok++;
        mirror_ctl_to_window(app, i, b, name);
      } else if (!first.msg[0]) {
        first = e;
      }
    }
    if (ok > 0) {
      if (ctl_persisted(name))
        xw_app_save_state(app);
      return 0;
    }
    if (!hit)
      XW_ERROR_SET(err, 1, "no wallpapers to control");
    else if (first.msg[0])
      XW_ERROR_SET(err, 1, "%s", first.msg);
    else
      XW_ERROR_SET(err, 1, "no wallpaper supports '%s'", name);
    return -1;
  }
  idx = props_backend(app, cfg, err);
  if (idx < 0) {
    if (err && !err->code)
      XW_ERROR_SET(err, 1, "no wallpaper on that output");
    return -1;
  }
  b = app->backends[idx];
  if (!b || !b->control) {
    XW_ERROR_SET(err, 1, "that wallpaper does not support '%s'", name);
    return -1;
  }
  {
    int r = b->control(b, name, value, err);
    if (r == 0 && b->get_ctl) {
      mirror_ctl_to_window(app, idx, b, name);
      if (ctl_persisted(name))
        xw_app_save_state(app);
    }
    return r;
  }
}

#define DPMS_POLL_INTERVAL_MS 500

/* 锁屏脚本会 SIGSTOP 整个 daemon, 熄屏/亮屏的往返恰好落在冻结期内;
 * 恢复后 power_level 看似没变, 但隐藏中的 WebKit 仍需一次显式重放
 * 才能继续媒体。monotonic 时间出现远超轮询节拍的跳变, 说明中间被
 * 冻结/挂起过, 此时即使电平没变也强制重放一次当前状态。web 端只恢复
 * 冻结前确实在播的元素, 用户手动 pause/mute 由后端各自保持。 */
#define DPMS_RESYNC_GAP_MS 3000

static uint64_t now_monotonic_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static int ignore_x_error(Display *dpy, XErrorEvent *ev) {
  (void)dpy;
  (void)ev;
  return 0;
}

static int get_u32_prop(Display *dpy, Window w, Atom prop, unsigned long *out) {
  Atom type;
  int format;
  unsigned long nitems, after;
  unsigned char *data = NULL;
  int ok = 0;
  if (XGetWindowProperty(dpy, w, prop, 0, 1, False, XA_CARDINAL, &type,
                         &format, &nitems, &after, &data) == Success &&
      data) {
    if (format == 32 && nitems >= 1) {
      *out = *(unsigned long *)data;
      ok = 1;
    }
    XFree(data);
  }
  return ok;
}

static int window_has_fullscreen_state(Display *dpy, Window client) {
  Atom a_state = XInternAtom(dpy, "_NET_WM_STATE", False);
  Atom a_full = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
  Atom type;
  int format;
  unsigned long nitems, after;
  unsigned char *data = NULL;
  int fullscreen = 0;
  if (XGetWindowProperty(dpy, client, a_state, 0, 1024, False, XA_ATOM,
                         &type, &format, &nitems, &after, &data) == Success &&
      data && format == 32 && type == XA_ATOM) {
    unsigned long *atoms = (unsigned long *)data;
    for (unsigned long i = 0; i < nitems; i++)
      if (atoms[i] == (unsigned long)a_full) {
        fullscreen = 1;
        break;
      }
  }
  if (data)
    XFree(data);
  return fullscreen;
}

static int window_type_excluded(Display *dpy, Window client) {
  static const char *const excluded[] = {
      "_NET_WM_WINDOW_TYPE_DESKTOP", "_NET_WM_WINDOW_TYPE_DOCK",
      "_NET_WM_WINDOW_TYPE_TOOLBAR", "_NET_WM_WINDOW_TYPE_NOTIFICATION",
      "_NET_WM_WINDOW_TYPE_TOOLTIP", "_NET_WM_WINDOW_TYPE_MENU",
      "_NET_WM_WINDOW_TYPE_SPLASH"};
  Atom a_type = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
  Atom type;
  int format;
  unsigned long nitems, after;
  unsigned char *data = NULL;
  int excluded_flag = 0;
  if (XGetWindowProperty(dpy, client, a_type, 0, 32, False, XA_ATOM, &type,
                         &format, &nitems, &after, &data) == Success &&
      data && format == 32 && type == XA_ATOM) {
    unsigned long *atoms = (unsigned long *)data;
    for (unsigned long i = 0; i < nitems && !excluded_flag; i++) {
      for (size_t j = 0; j < sizeof(excluded) / sizeof(excluded[0]); j++) {
        if (atoms[i] ==
            (unsigned long)XInternAtom(dpy, excluded[j], False)) {
          excluded_flag = 1;
          break;
        }
      }
    }
  }
  if (data)
    XFree(data);
  return excluded_flag;
}

static int window_covers_rect(Display *dpy, Window root, Window w,
                              XWWindow *win) {
  XWindowAttributes attrs;
  if (!XGetWindowAttributes(dpy, w, &attrs) ||
      attrs.map_state != IsViewable || attrs.width == 0 ||
      attrs.height == 0)
    return 0;
  Window child;
  int rx, ry;
  if (!XTranslateCoordinates(dpy, w, root, 0, 0, &rx, &ry, &child))
    return 0;
  long cw = (long)attrs.width + 2L * attrs.border_width;
  long ch = (long)attrs.height + 2L * attrs.border_width;
  return (long)rx <= win->x && (long)ry <= win->y &&
         (long)rx + cw >= (long)win->x + (long)win->width &&
         (long)ry + ch >= (long)win->y + (long)win->height;
}

static Window root_ancestor(Display *dpy, Window root, Window w) {
  Window cur = w;
  for (int depth = 0; depth < 64 && cur && cur != root; depth++) {
    Window troot, parent, *children = NULL;
    unsigned int n = 0;
    if (!XQueryTree(dpy, cur, &troot, &parent, &children, &n))
      return 0;
    if (children)
      XFree(children);
    if (!parent || parent == cur)
      return 0;
    if (parent == root)
      return cur;
    cur = parent;
  }
  return 0;
}

static int root_index_of(Window *children, unsigned int n, Window w) {
  for (unsigned int i = 0; i < n; i++)
    if (children[i] == w)
      return (int)i;
  return -1;
}

static int root_child_is_managed(Display *dpy, Window root, Window child,
                                 unsigned long *clients,
                                 unsigned long nclients) {
  for (unsigned long i = 0; i < nclients; i++) {
    Window c = (Window)clients[i];
    if (c && root_ancestor(dpy, root, c) == child)
      return 1;
  }
  return 0;
}

static int on_current_desktop(Display *dpy, Window w, int have_current,
                              unsigned long current_desktop,
                              Atom a_wmdesk) {
  if (!have_current)
    return 1;
  unsigned long desk = 0;
  if (get_u32_prop(dpy, w, a_wmdesk, &desk) && desk != current_desktop &&
      desk != 0xFFFFFFFFul)
    return 0;
  return 1;
}

/* True when a mapped, current-desktop window covers the whole wallpaper rect.
 * Managed EWMH clients are checked via _NET_CLIENT_LIST (fullscreen state or
 * geometry fallback); override-redirect/unmanaged root children above the
 * wallpaper are checked by stacking geometry. Sticky clients and windows on
 * the current desktop count; docks/desktop panels and windows below the
 * wallpaper are ignored. */
static int fullscreen_covers_window(Display *dpy, XWWindow *win) {
  if (!dpy || !win || win->width == 0 || win->height == 0)
    return 0;
  Window root = DefaultRootWindow(dpy);
  Atom a_list = XInternAtom(dpy, "_NET_CLIENT_LIST", False);
  Atom a_cur = XInternAtom(dpy, "_NET_CURRENT_DESKTOP", False);
  Atom a_wmdesk = XInternAtom(dpy, "_NET_WM_DESKTOP", False);

  XErrorHandler old_handler = XSetErrorHandler(ignore_x_error);
  int covered = 0;
  unsigned long current_desktop = 0xFFFFFFFFul;
  int have_current = get_u32_prop(dpy, root, a_cur, &current_desktop);

  Window troot, parent, *root_children = NULL;
  unsigned int nroot = 0;
  int have_tree =
      XQueryTree(dpy, root, &troot, &parent, &root_children, &nroot) != 0;
  Window wall_top = have_tree ? root_ancestor(dpy, root, win->win) : 0;
  int wall_idx = wall_top ? root_index_of(root_children, nroot, wall_top) : -1;

  Atom type;
  int format;
  unsigned long nitems, after;
  unsigned char *data = NULL;
  int got_list = XGetWindowProperty(dpy, root, a_list, 0, 1024, False,
                                    XA_WINDOW, &type, &format, &nitems,
                                    &after, &data) == Success;
  unsigned long *clients = NULL;
  unsigned long nclients = 0;
  if (got_list && data && format == 32 && type == XA_WINDOW) {
    clients = (unsigned long *)data;
    nclients = nitems;
  }

  if (have_tree && wall_idx >= 0 && clients) {
    for (unsigned long i = 0; i < nclients && !covered; i++) {
      Window client = (Window)clients[i];
      if (!client || client == win->win || client == root)
        continue;
      XSelectInput(dpy, client, PropertyChangeMask);
      if (!on_current_desktop(dpy, client, have_current, current_desktop,
                              a_wmdesk))
        continue;
      Window ctop = root_ancestor(dpy, root, client);
      int cidx = ctop ? root_index_of(root_children, nroot, ctop) : -1;
      if (cidx <= wall_idx)
        continue;
      int ewmh_full = window_has_fullscreen_state(dpy, client);
      if (!ewmh_full && window_type_excluded(dpy, client))
        continue;
      if (window_covers_rect(dpy, root, client, win))
        covered = 1;
    }
  }

  if (have_tree && wall_idx >= 0) {
    for (unsigned int i = (unsigned int)wall_idx + 1; i < nroot && !covered;
         i++) {
      Window child = root_children[i];
      if (!child || child == root || child == win->win)
        continue;
      if (clients && root_child_is_managed(dpy, root, child, clients,
                                           nclients))
        continue;
      if (!on_current_desktop(dpy, child, have_current, current_desktop,
                              a_wmdesk))
        continue;
      if (window_type_excluded(dpy, child))
        continue;
      if (window_covers_rect(dpy, root, child, win))
        covered = 1;
    }
  }

  if (data)
    XFree(data);
  if (root_children)
    XFree(root_children);
  XSync(dpy, False);
  XSetErrorHandler(old_handler);
  return covered;
}

/* Distribute the current auto-pause state to one backend. Newly created
 * backends must start paused if the display is off or a fullscreen client
 * already covers them, otherwise they keep presenting frames until the next
 * state change. */
static void apply_pause_to_window(XWApp *app, int idx, int force) {
  if (!app || idx < 0 || idx >= app->nwins)
    return;
  XWBackend *b = app->backends[idx];
  if (!b || !b->set_paused)
    return;
  int dpms_off = app->dpms_power_level >= 0 &&
                 app->dpms_power_level != DPMSModeOn;
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland) {
    if (app->dpms_power_level >= 0)
      b->set_paused(b, dpms_off ? XW_PAUSE_SCREEN : XW_PAUSE_NONE);
    return;
  }
#endif
  XWWindow *win = app->wins ? app->wins[idx] : NULL;
  if (!win)
    return;
  int fullscreen = app->dpy ? fullscreen_covers_window(app->dpy, win) : 0;
  int mode = dpms_off ? XW_PAUSE_SCREEN
                      : (fullscreen ? XW_PAUSE_FULLSCREEN : XW_PAUSE_NONE);
  int prev = win->pause_mode;
  win->pause_mode = mode;
  if (!force && mode == prev)
    return;
  if (force && app->dpms_power_level < 0 && mode == XW_PAUSE_NONE &&
      prev == XW_PAUSE_NONE)
    return;
  b->set_paused(b, mode);
}

void xw_app_dpms_poll(XWApp *app) {
  if (!app)
    return;
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland)
    return; /* no DPMS on Wayland (ext-idle-notify is future work) */
#endif
  if (!app->dpy)
    return;
  if (!app->dpms_queried) {
    app->dpms_queried = 1;
    /* libXext's DPMSQueryExtension writes both bases unconditionally —
     * pass real locals, never NULL */
    int ev_base, err_base;
    app->dpms_available =
        DPMSQueryExtension(app->dpy, &ev_base, &err_base);
  }
  uint64_t now = now_monotonic_ms();
  uint64_t gap = now - app->dpms_last_poll_ms;
  int due = gap >= DPMS_POLL_INTERVAL_MS;
  int force = 0;
  if (due) {
    app->dpms_last_poll_ms = now;
    if (app->dpms_available) {
      int resync = app->dpms_power_level >= 0 && gap > DPMS_RESYNC_GAP_MS;
      CARD16 power_level;
      BOOL state;
      if (DPMSInfo(app->dpy, &power_level, &state) &&
          (power_level != app->dpms_power_level || resync)) {
        app->dpms_power_level = power_level;
        force = 1;
      }
    }
  }
  if (!due && !app->fullscreen_dirty)
    return;
  app->fullscreen_dirty = 0;
  /* every powered-off mode (standby/suspend/off) and every fullscreen client
   * covering a wallpaper must stop presenting */
  for (int i = 0; i < app->nwins; i++)
    apply_pause_to_window(app, i, force);
}

static void pump_glib(void) {
  /* non-blocking: drain sources that are ready now */
  g_main_context_iteration(NULL, FALSE);
}

void xw_app_tick(void) {
  xw_web_we_tick();
  xw_web_media_tick();
}

/* WE audio wallpapers need their 20Hz fan-out tick; media needs prompt
 * MPRIS dispatch and 1Hz timeline pushes. Idle loops poll at 100ms. */
static int app_poll_timeout_ms(void) {
  if (xw_web_we_want() || xw_web_media_want())
    return 50;
  return 100;
}

int xw_app_run(XWApp *app) {
#ifdef XW_HAVE_WAYLAND
  if (app->use_wayland) {
    int wfd = xw_wl_get_fd(app->wl);
    while (!app->stop_requested) {
      if (app->uses_glib)
        pump_glib();
      xw_app_tick();

      struct pollfd pfd = {wfd, POLLIN, 0};
      int r = poll(&pfd, 1, app_poll_timeout_ms());

      if (r < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      /* non-blocking: collects frame/configure events, flushes commits */
      xw_wl_dispatch(app->wl);
    }
    return 0;
  }
#endif
  int xfd = ConnectionNumber(app->dpy);

  while (!app->stop_requested) {
    if (app->uses_glib)
      pump_glib();
    xw_app_dpms_poll(app);
    xw_app_tick();

    struct pollfd pfd = {xfd, POLLIN, 0};
    int r = poll(&pfd, 1, app_poll_timeout_ms());

    if (r < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (!(pfd.revents & POLLIN))
      continue;

    while (XPending(app->dpy) > 0 && !app->stop_requested) {
      XEvent ev;
      XNextEvent(app->dpy, &ev);
      xw_app_handle_event(app, &ev);
    }
  }
  return 0;
}

XWApp *xw_app_get(void) {
  return the_app;
}

void xw_app_destroy(XWApp *app) {
  if (!app)
    return;
  xw_app_clear_all(app);
  free(app->backends);
  free(app->wins);
#ifdef XW_HAVE_WAYLAND
  free(app->wlwins);
  if (app->wl)
    xw_wl_disconnect(app->wl);
#endif
  if (app->dpy)
    xw_x11_close_display(app->dpy);
  if (the_app == app)
    the_app = NULL;
  free(app);
}

/* ------------------------------------------------------------------ *
 *  Persistent per-name state
 * ------------------------------------------------------------------ */

/* snapshot entry i regardless of platform */
static void entry_from_index(XWApp *app, XWStateEntry *e, int i, int keep) {
  XWWindowInfo wi;
  memset(e, 0, sizeof(*e));
  if (xw_app_window_info(app, i, &wi) != 0)
    return;
  snprintf(e->name, sizeof(e->name), "%s",
           wi.output[0] ? wi.output : "unnamed");
  e->type = wi.type;
  snprintf(e->path, sizeof(e->path), "%s", wi.path);
  e->rotation = wi.rotation;
  /* output 条目写 '-' 并按名字重解析; -g 条目保留几何 */
  e->have_geom = wi.is_geometry ? 1 : 0;
  e->x = wi.x;
  e->y = wi.y;
  e->w = wi.w;
  e->h = wi.h;
  e->keep = keep;
  e->mute = wi.mute;
  e->volume = wi.volume;
  e->fps = wi.fps;
  e->scale_mode = wi.scale_mode;
  e->opacity = wi.opacity;
  e->below = wi.below;
  e->sticky = wi.sticky;
  e->skip_taskbar = wi.skip_taskbar;
  e->skip_pager = wi.skip_pager;
  e->no_focus = wi.no_focus;
  e->no_accel = wi.no_accel;
  snprintf(e->keybinds, sizeof(e->keybinds), "%s",
           wi.keybinds ? wi.keybinds : "");
  snprintf(e->audio_client_name, sizeof(e->audio_client_name), "%s",
           wi.audio_client_name ? wi.audio_client_name : "");
}

/* 平台相关的状态文件: Wayland 用 state-wayland (monitor 命名空间与
 * xrandr 不一致，共用会贴错屏)。X11-only 构建下恒走旧路径。 */
static int app_state_path(XWApp *app, char *out, size_t n) {
#ifdef XW_HAVE_WAYLAND
  if (app && app->use_wayland)
    return xw_state_path_for(1, out, n);
#else
  (void)app;
#endif
  return xw_state_path(out, n);
}

int xw_app_save_state(XWApp *app) {
  char path[1024];
  if (app_state_path(app, path, sizeof(path)) != 0)
    return -1;

  /* 无活跃窗口的旧条目: keep=1 last 始终保留; keep=0 只有真实输出
   * (have_geom=0) 才作为跨热插拔记忆保留, -g 野名仍按旧规则丢弃。 */
  XWStateEntry old[XW_STATE_MAX_ENTRIES];
  int on = 0;
  xw_state_load(path, old, XW_STATE_MAX_ENTRIES, &on);

  XWStateEntry out[XW_STATE_MAX_ENTRIES];
  int n = 0;
  for (int i = 0; i < app->nwins && n < XW_STATE_MAX_ENTRIES; i++) {
    entry_from_index(app, &out[n], i, 0);
    n++;
  }
  for (int i = 0; i < on && n < XW_STATE_MAX_ENTRIES; i++) {
    if (find_window_by_key(app, old[i].name) >= 0)
      continue;
    if (!old[i].keep && old[i].have_geom)
      continue;
    int dup = -1;
    for (int j = 0; j < n; j++)
      if (strcmp(out[j].name, old[i].name) == 0) {
        dup = j;
        break;
      }
    if (dup >= 0) {
      if (old[i].keep)
        out[dup] = old[i];
      continue;
    }
    out[n++] = old[i];
  }
  return xw_state_save(path, out, n);
}

int xw_app_keep(XWApp *app, const char *name) {
  char path[1024];
  if (app_state_path(app, path, sizeof(path)) != 0)
    return -1;
  int idx = find_window_by_key(app, name);
  if (idx < 0)
    return 0; /* nothing to keep */
  XWStateEntry e;
  entry_from_index(app, &e, idx, 1);
  return xw_state_upsert(path, &e);
}

int xw_app_keep_all(XWApp *app) {
  int r = 0;
  for (int i = 0; i < app->nwins; i++) {
    const char *output = window_key_at(app, i);
    if (output[0] && xw_app_keep(app, output) != 0)
      r = -1;
  }
  return r;
}

/* 重建一个状态条目为活跃窗口。
 * 优先把 name 当作 xrandr output 解析 (几何实时), 失败再回退保存的 geom
 * (grp_* / Screen 这类 -g 窗口)。返回 0 成功或跳过, -1 失败。 */
static int restore_entry(XWApp *app, const XWStateEntry *e) {
  if (getenv("XW_DEBUG_DAEMON"))
    fprintf(stderr, "xwallpaperd: restore: %s type=%d path=%s\n", e->name,
            e->type, e->path);
  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.command = XW_CMD_SET;
  cfg.backend_explicit = e->type;
  /* 与 CLI set 默认一致: memset(0) 会漏掉 opacity/scale_mode/volume 等,
   * 尤其 opacity=0 会让窗口被设 _NET_WM_WINDOW_OPACITY=0 → 合成器下全透明。
   * 回填状态文件里保存的 flags; 旧 6 字段行缺失时 entry 已由 parse 端补
   * 默认 (mute 经哨兵 -1 由 xw_state_effective_mute 规范为 video→1)。 */
  cfg.scale_mode = e->scale_mode;
  cfg.volume = e->volume;
  cfg.opacity = e->opacity;
  cfg.fps = e->fps;
  cfg.mute = xw_state_effective_mute(e);
  cfg.below = e->below;
  cfg.sticky = e->sticky;
  cfg.skip_taskbar = e->skip_taskbar;
  cfg.skip_pager = e->skip_pager;
  cfg.no_focus = e->no_focus;
  cfg.no_accel = e->no_accel;
  snprintf(cfg.keybinds, sizeof(cfg.keybinds), "%s", e->keybinds);
  snprintf(cfg.audio_client_name, sizeof(cfg.audio_client_name), "%s",
           e->audio_client_name[0] ? e->audio_client_name : "xwallpaper");
  snprintf(cfg.path, sizeof(cfg.path), "%s", e->path);
  cfg.rotate = e->rotation;

  cfg.target = XW_TARGET_OUTPUT;
  /* %.*s: 显式边界 (最多读 sizeof(e->name)-1), 避免 %s 触发
   * -Wformat-truncation 保守告警 (目标 output[64] 恰好容纳) */
  snprintf(cfg.output, sizeof(cfg.output), "%.*s", (int)sizeof(e->name) - 1,
           e->name);
  int x, y;
  unsigned int w, h;
  char oname[XW_OUTPUT_NAME_LEN];
  const char *mode = "output";
  if (resolve_geometry(app, &cfg, &x, &y, &w, &h, oname) != 0 ||
      !oname[0]) {
    if (!e->have_geom) {
      if (getenv("XW_DEBUG_DAEMON"))
        fprintf(stderr,
                "xwallpaperd: restore: %s skip (not an output, no saved geom)\n",
                e->name);
      return 0; /* 既非 output 也无保存几何: 跳过 */
    }
    mode = "geom";
    cfg.target = XW_TARGET_GEOM;
    cfg.have_geom = 1;
    cfg.geom_x = e->x;
    cfg.geom_y = e->y;
    cfg.geom_w = e->w;
    cfg.geom_h = e->h;
    snprintf(cfg.name, sizeof(cfg.name), "%.*s", (int)sizeof(e->name) - 1,
             e->name);
  }
  XWError err;
  memset(&err, 0, sizeof(err));
  int r = xw_app_set(app, &cfg, &err);
  if (r == 0 && cfg.mute)
    fprintf(stderr,
            "xwallpaperd: %s restored muted (mute off: xwallpaper mute off -m %s)\n",
            e->name, e->name);
  if (getenv("XW_DEBUG_DAEMON"))
    fprintf(stderr, "xwallpaperd: restore: %s %s %s (%s)\n", e->name, mode,
            r == 0 ? "ok" : "FAIL", r == 0 ? "" : err.msg);
  return r == 0 ? 0 : -1;
}

/* keep_flag 为 0 时重建当前窗口 (启动恢复), 为 1 时重建 kept last (restore
 * 命令)。两者共享同一恢复流程, 仅过滤条件与是否回写快照不同。 */
static int restore_entries(XWApp *app, int keep_flag) {
  char path[1024];
  if (app_state_path(app, path, sizeof(path)) != 0)
    return -1;
  XWStateEntry entries[XW_STATE_MAX_ENTRIES];
  int count = 0;
  if (xw_state_load(path, entries, XW_STATE_MAX_ENTRIES, &count) != 0) {
    if (getenv("XW_DEBUG_DAEMON"))
      fprintf(stderr, "xwallpaperd: restore: no usable state file (%s)\n",
              path);
    return 0; /* 无可用状态 */
  }
  if (getenv("XW_DEBUG_DAEMON"))
    fprintf(stderr, "xwallpaperd: restore: keep=%d path=%s entries=%d\n",
            keep_flag, path, count);
  for (int i = 0; i < count; i++) {
    if (entries[i].keep != keep_flag)
      continue;
    if (find_window_by_key(app, entries[i].name) >= 0) {
      if (getenv("XW_DEBUG_DAEMON"))
        fprintf(stderr,
                "xwallpaperd: restore: %s skip (already an active window)\n",
                entries[i].name);
      continue; /* 已是活跃窗口 */
    }
    restore_entry(app, &entries[i]);
  }
  if (keep_flag)
    return xw_app_save_state(
        app); /* 活跃窗口变 keep=0, 未恢复的 keep 条目保持 keep=1 */
  return 0;
}

int xw_app_restore_startup(XWApp *app) { return restore_entries(app, 0); }

int xw_app_restore_pending(XWApp *app) {
  char path[1024];
  if (app_state_path(app, path, sizeof(path)) != 0)
    return 0;
  XWStateEntry entries[XW_STATE_MAX_ENTRIES];
  int count = 0;
  if (xw_state_load(path, entries, XW_STATE_MAX_ENTRIES, &count) != 0)
    return 0;
  int pending = 0;
  for (int i = 0; i < count; i++)
    if (entries[i].keep == 0 && find_window_by_key(app, entries[i].name) < 0)
      pending++;
  return pending;
}

int xw_app_restore_kept(XWApp *app) { return restore_entries(app, 1); }

int xw_app_retry_backends(XWApp *app) {
  if (!app)
    return 0;
  int n = 0;
  for (int i = 0; i < app->nwins; i++) {
    XWBackend *b = app->backends[i];
    if (b && b->retry && b->retry(b) > 0)
      n++;
  }
  return n;
}
