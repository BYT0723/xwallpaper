#ifndef XW_X11_H
#define XW_X11_H

#include <X11/Xlib.h>

#include "backend.h"
#include "cli.h"
#include "keybinds.h"
#include "xw_err.h"

/* One desktop wallpaper window. Owned by the x11 module, shared with backends.
 * The x11 module holds a single X connection for all windows. */
typedef struct XWWindow {
  Display *dpy;           /* shared X connection (owned by x11 module) */
  Window root;            /* root or vroot/desktop-layer parent */
  Window desktop_layer;   /* 0 if none found */
  Window win;             /* the wallpaper window */
  int screen;

  int x, y;               /* window geometry */
  unsigned int width, height;
  int has_argb;
  Visual *visual;
  Colormap colormap;

  char output[64];        /* xrandr output name, "" if geometry-only */
  int is_geometry;        /* window placed by explicit -g, not an output */

  /* current backend info (for --list), filled by app */
  int type;               /* XW_BACKEND_* */
  char path[1024];
  int rotation;           /* video rotation 0/90/180/270 (for --list & state) */
  int pause_mode;         /* XW_PAUSE_*: DPMS off or fullscreen client */

  /* backend flags snapshot (from cfg at set), persisted to state so
   * restore rebuilds the wallpaper exactly as it was set */
  int mute;
  double volume;          /* 0..100 */
  double fps;             /* 0 = auto */
  int scale_mode;         /* XW_SCALE_* */
  double opacity;         /* 0..1 */
  int below, sticky, skip_taskbar, skip_pager, no_focus;
  int no_accel;               /* web: software compositing */
  char keybinds[1024];        /* key file path, "" = none given */
  /* key bindings parsed from that file (or the default location); the
   * daemon dispatches them to this window's backend while it has focus */
  XWBind binds[XW_KEYBINDS_MAX];
  int nbinds;                 /* 0 = none loaded */
  char audio_client_name[64]; /* audio API client name */

  /* callback: pointer events forwarded to root (installed by x11) */
  void *user_data;
} XWWindow;

/* Resolve the geometry for a wallpaper window from config + current XRandR state.
 *   - TARGET_GEOM: use cfg geometry verbatim.
 *   - TARGET_OUTPUT: look up output name; on success fill rect; error if unknown.
 *   - TARGET_ALL: (handled by caller) this fills the primary output.
 *   - TARGET_PRIMARY: primary output.
 * Returns 0 on success, -1 on error (unknown output, no outputs).
 * On success writes rect into *x,*y,*w,*h and copies the output name into
 * out_name (caller provides XW_OUTPUT_NAME_LEN bytes). */
#define XW_OUTPUT_NAME_LEN 64
int xw_x11_resolve_geometry(Display *dpy, const XWConfig *cfg,
                            int *x, int *y, unsigned int *w, unsigned int *h,
                            char *out_name);

/* Create a desktop wallpaper window at the given geometry.
 * Applies desktop-layer placement, window-type/state props, opacity, flags.
 * Returns the XWWindow or NULL with err set. */
XWWindow *xw_x11_create_window(Display *dpy, const XWConfig *cfg,
                               int x, int y, unsigned int w, unsigned int h,
                               XWError *err);

/* Destroy a window (not the shared display). */
void xw_x11_destroy_window(XWWindow *win);

/* Open the shared X display. Call once per process. */
Display *xw_x11_open_display(XWError *err);

/* Close the shared X display (call at process exit). */
void xw_x11_close_display(Display *dpy);

/* Enumerate xrandr outputs: prints "name WxH+X+Y" lines to out.
 * Used by --list and error messages. */
void xw_x11_list_outputs(Display *dpy, FILE *out);

/* Subscribe the root window to RandR layout notifications.
 * Returns 0 on success, -1 when RandR is unavailable. */
int xw_x11_select_randr_input(Display *dpy);

/* RandR event base for this display (-1 when unavailable).
 * daemon adds it to RRScreenChangeNotify / RRNotify to detect layout change. */
int xw_x11_randr_event_base(Display *dpy);

/* Re-resolve one connected output by name. Returns 0 with rect on success,
 * -1 when disconnected/unknown. Used by reconfigure to follow moves. */
int xw_x11_resolve_output(Display *dpy, const char *name,
                           int *x, int *y, unsigned int *w, unsigned int *h);

/* Bounding box over all connected outputs. Returns 0 on success,
 * -1 when no outputs. Used to re-fit the full-screen "Screen" window. */
int xw_x11_screen_bbox(Display *dpy,
                       int *x, int *y, unsigned int *w, unsigned int *h);

/* List connected output names. Returns the total count (only the first
 * max names are stored). Used to spot newly-appeared outputs. */
int xw_x11_connected_outputs(Display *dpy, char names[][XW_OUTPUT_NAME_LEN],
                              int max);

/* Handle an X event for this window. Returns 1 if the event was consumed. */
int xw_x11_handle_event(XWWindow *win, XEvent *ev);

#endif /* XW_X11_H */
