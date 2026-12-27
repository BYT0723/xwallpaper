/* Integration test: X11 fullscreen client auto-pauses covered wallpapers.
 * Uses root EWMH properties to fake a fullscreen client under Xvfb. */

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <glib.h>
#include <gtk/gtk.h>
#include <webkit2/webkit2.h>
#include <jsc/jsc.h>

#include <X11/Xlib.h>
#include <X11/Xatom.h>

#include "../harness.h"
#include "../../src/app.h"
#include "../../src/cli.h"
#include "../../src/x11.h"

static GtkWidget *find_web_toplevel(void) {
  GList *tops = gtk_window_list_toplevels();
  GtkWidget *found = NULL;
  for (GList *l = tops; l; l = l->next) {
    GList *ch = gtk_container_get_children(GTK_CONTAINER(l->data));
    for (GList *c = ch; c; c = c->next) {
      if (WEBKIT_IS_WEB_VIEW(c->data)) {
        found = GTK_WIDGET(l->data);
        break;
      }
    }
    g_list_free(ch);
    if (found)
      break;
  }
  g_list_free(tops);
  return found;
}

static GtkWidget *find_web_view(void) {
  GtkWidget *top = find_web_toplevel();
  if (!top)
    return NULL;
  GList *ch = gtk_container_get_children(GTK_CONTAINER(top));
  GtkWidget *found = NULL;
  for (GList *c = ch; c; c = c->next) {
    if (WEBKIT_IS_WEB_VIEW(c->data)) {
      found = GTK_WIDGET(c->data);
      break;
    }
  }
  g_list_free(ch);
  return found;
}

static void pump_gtk(Display *dpy, int secs) {
  gint64 deadline = g_get_monotonic_time() + (gint64)secs * 1000 * 1000;
  while (g_get_monotonic_time() < deadline) {
    g_main_context_iteration(NULL, FALSE);
    if (dpy)
      XSync(dpy, False);
    g_usleep(10000);
  }
}

static void poll_after_interval(XWApp *app) {
  usleep(600000);
  xw_app_dpms_poll(app);
}

typedef struct {
  int done;
  char *value;
} JsOut;

static void js_done_cb(GObject *o, GAsyncResult *r, gpointer ud) {
  JsOut *out = (JsOut *)ud;
  GError *e = NULL;
  JSCValue *v =
      webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(o), r, &e);
  if (v) {
    char *s = jsc_value_to_string(v);
    if (s) {
      out->value = g_strdup(s);
      g_free(s);
    }
    g_object_unref(v);
  }
  if (e)
    g_error_free(e);
  out->done = 1;
}

static int js_int(GtkWidget *view, const char *script) {
  JsOut out;
  memset(&out, 0, sizeof(out));
  webkit_web_view_evaluate_javascript(WEBKIT_WEB_VIEW(view), script, -1,
                                       NULL, NULL, NULL, js_done_cb, &out);
  gint64 deadline = g_get_monotonic_time() + 5 * 1000 * 1000;
  while (!out.done && g_get_monotonic_time() < deadline) {
    g_main_context_iteration(NULL, FALSE);
    g_usleep(10000);
  }
  int n = out.value ? atoi(out.value) : -1;
  g_free(out.value);
  return n;
}

static Window set_fullscreen_client(Display *dpy, int x, int y,
                                    unsigned int w, unsigned int h) {
  Window root = DefaultRootWindow(dpy);
  Window client = XCreateSimpleWindow(dpy, root, x, y, w, h, 0, 0, 0);
  Atom full = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
  Atom state = XInternAtom(dpy, "_NET_WM_STATE", False);
  Atom list = XInternAtom(dpy, "_NET_CLIENT_LIST", False);
  XChangeProperty(dpy, client, state, XA_ATOM, 32, PropModeReplace,
                  (unsigned char *)&full, 1);
  XMapWindow(dpy, client);
  XChangeProperty(dpy, root, list, XA_WINDOW, 32, PropModeReplace,
                  (unsigned char *)&client, 1);
  XSync(dpy, False);
  return client;
}

static void clear_fullscreen_client(Display *dpy, Window client) {
  Window root = DefaultRootWindow(dpy);
  Atom list = XInternAtom(dpy, "_NET_CLIENT_LIST", False);
  XChangeProperty(dpy, root, list, XA_WINDOW, 32, PropModeReplace, NULL, 0);
  XDestroyWindow(dpy, client);
  XSync(dpy, False);
}

static Window map_override_window(Display *dpy, int x, int y,
                                  unsigned int w, unsigned int h,
                                  const char *type_atom) {
  Window root = DefaultRootWindow(dpy);
  XSetWindowAttributes attrs;
  memset(&attrs, 0, sizeof(attrs));
  attrs.override_redirect = True;
  attrs.background_pixel = BlackPixel(dpy, DefaultScreen(dpy));
  Window win = XCreateWindow(dpy, root, x, y, w, h, 0,
                             DefaultDepth(dpy, DefaultScreen(dpy)),
                             InputOutput, DefaultVisual(dpy, DefaultScreen(dpy)),
                             CWOverrideRedirect | CWBackPixel, &attrs);
  if (type_atom) {
    Atom type = XInternAtom(dpy, type_atom, False);
    Atom wt = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
    XChangeProperty(dpy, win, wt, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&type, 1);
  }
  XMapWindow(dpy, win);
  XSync(dpy, False);
  return win;
}

static void drain_x_events(XWApp *app, Display *dpy) {
  XSync(dpy, False);
  while (XPending(dpy) > 0) {
    XEvent ev;
    XNextEvent(dpy, &ev);
    xw_app_handle_event(app, &ev);
  }
}

static int web_muted(void) {
  GtkWidget *view = find_web_view();
  return view && webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view));
}

static void test_fullscreen_pauses_web(void) {
  TEST_BEGIN("fullscreen client auto-pauses and resumes covered web wallpaper");
  XWError err;
  memset(&err, 0, sizeof(err));
  XWApp *app = xw_app_create(&err);
  TEST_CHECK(app != NULL);
  if (!app)
    return;
  Display *dpy = xw_app_display(app);
  TEST_CHECK(dpy != NULL);
  if (!dpy) {
    xw_app_destroy(app);
    return;
  }

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.command = XW_CMD_SET;
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "fsweb");
  cfg.geom_x = 100;
  cfg.geom_y = 100;
  cfg.geom_w = 400;
  cfg.geom_h = 300;
  cfg.opacity = 1.0;
  cfg.backend_explicit = XW_BACKEND_WEB;
  snprintf(cfg.path, sizeof(cfg.path), "tests/data/webdir");

  TEST_CHECK_EQ_INT(xw_app_set(app, &cfg, &err), 0);
  pump_gtk(dpy, 4);
  GtkWidget *top = find_web_toplevel();
  TEST_CHECK(top != NULL && gtk_widget_get_visible(top));

  GtkWidget *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    static const char page[] =
        "<html><head><style>"
        "@keyframes __spin{from{transform:rotate(0)}to{transform:rotate(360deg)}}"
        "#spin{animation:__spin 1s linear infinite}"
        "</style></head><body><div id=spin>x</div><script>"
        "window.__raf=0;window.__tick=0;"
        "(function f(){window.__raf++;requestAnimationFrame(f);})();"
        "setInterval(function(){window.__tick++;},50);"
        "</script></body></html>";
    webkit_web_view_load_html(WEBKIT_WEB_VIEW(view), page, NULL);
    pump_gtk(dpy, 3);
  }

  Window client = set_fullscreen_client(dpy, 0, 0, 1920, 1080);
  poll_after_interval(app);
  pump_gtk(dpy, 1);
  top = find_web_toplevel();
  TEST_CHECK(top != NULL && gtk_widget_get_visible(top));
  view = find_web_view();
  TEST_CHECK(view != NULL && webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));
  if (view) {
    int raf1 = js_int(view, "String(window.__raf)");
    int tick1 = js_int(view, "String(window.__tick)");
    TEST_CHECK(raf1 > 0 && tick1 > 0);
    pump_gtk(dpy, 1);
    TEST_CHECK_EQ_INT(js_int(view, "String(window.__raf)"), raf1);
    TEST_CHECK_EQ_INT(js_int(view, "String(window.__tick)"), tick1);
    int state = js_int(view,
        "String(document.getAnimations&&document.getAnimations().length"
        "&&document.getAnimations()[0].playState==='paused'?1:0)");
    TEST_CHECK_EQ_INT(state, 1);
  }

  clear_fullscreen_client(dpy, client);
  poll_after_interval(app);
  pump_gtk(dpy, 1);
  top = find_web_toplevel();
  TEST_CHECK(top != NULL && gtk_widget_get_visible(top));
  view = find_web_view();
  TEST_CHECK(view != NULL && !webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));
  if (view) {
    int raf1 = js_int(view, "String(window.__raf)");
    int tick1 = js_int(view, "String(window.__tick)");
    pump_gtk(dpy, 1);
    TEST_CHECK(js_int(view, "String(window.__raf)") > raf1);
    TEST_CHECK(js_int(view, "String(window.__tick)") > tick1);
    TEST_CHECK_EQ_INT(js_int(view,
        "String(document.getAnimations&&document.getAnimations().length"
        "&&document.getAnimations()[0].playState==='running'?1:0)"), 1);
  }

  client = set_fullscreen_client(dpy, 0, 0, 1920, 1080);
  poll_after_interval(app);

  /* a wallpaper created during fullscreen starts paused, visible and frozen */
  TEST_CHECK_EQ_INT(xw_app_clear_all(app), 0);
  TEST_CHECK_EQ_INT(xw_app_set(app, &cfg, &err), 0);
  pump_gtk(dpy, 4);
  top = find_web_toplevel();
  TEST_CHECK(top != NULL && gtk_widget_get_visible(top));
  view = find_web_view();
  TEST_CHECK(view != NULL && webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));

  clear_fullscreen_client(dpy, client);
  poll_after_interval(app);
  pump_gtk(dpy, 1);
  top = find_web_toplevel();
  TEST_CHECK(top != NULL && gtk_widget_get_visible(top));
  view = find_web_view();
  TEST_CHECK(view != NULL && !webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));

  /* root geometry fallback: an override-redirect fullscreen window with no
   * EWMH state or client-list entry pauses via immediate root-event scan */
  xw_app_dpms_poll(app);
  Window geo = map_override_window(dpy, 0, 0, 1920, 1080, NULL);
  drain_x_events(app, dpy);
  xw_app_dpms_poll(app);
  pump_gtk(dpy, 1);
  TEST_CHECK(web_muted());
  XDestroyWindow(dpy, geo);
  drain_x_events(app, dpy);
  xw_app_dpms_poll(app);
  pump_gtk(dpy, 1);
  TEST_CHECK(!web_muted());

  /* the same geometry is still found by the 500ms polling fallback when no
   * root events are dispatched */
  xw_app_dpms_poll(app);
  Window geo_poll = map_override_window(dpy, 0, 0, 1920, 1080, NULL);
  usleep(600000);
  xw_app_dpms_poll(app);
  pump_gtk(dpy, 1);
  TEST_CHECK(web_muted());
  XDestroyWindow(dpy, geo_poll);
  drain_x_events(app, dpy);
  xw_app_dpms_poll(app);
  pump_gtk(dpy, 1);
  TEST_CHECK(!web_muted());

  /* excluded window types and windows below the wallpaper do not pause it */
  xw_app_dpms_poll(app);
  Window dock = map_override_window(dpy, 0, 0, 1920, 1080,
                                    "_NET_WM_WINDOW_TYPE_DOCK");
  drain_x_events(app, dpy);
  xw_app_dpms_poll(app);
  pump_gtk(dpy, 1);
  TEST_CHECK(!web_muted());
  XDestroyWindow(dpy, dock);
  drain_x_events(app, dpy);

  Window below = map_override_window(dpy, 0, 0, 1920, 1080, NULL);
  XLowerWindow(dpy, below);
  drain_x_events(app, dpy);
  xw_app_dpms_poll(app);
  pump_gtk(dpy, 1);
  TEST_CHECK(!web_muted());
  XDestroyWindow(dpy, below);
  drain_x_events(app, dpy);

  /* managed borderless window without an EWMH fullscreen state pauses when its
   * rect covers the wallpaper; switching it onto the current desktop is
   * picked up from the client's _NET_WM_DESKTOP PropertyNotify */
  Window root = DefaultRootWindow(dpy);
  Atom cur = XInternAtom(dpy, "_NET_CURRENT_DESKTOP", False);
  Atom wmdesk = XInternAtom(dpy, "_NET_WM_DESKTOP", False);
  unsigned long desk0 = 0, desk1 = 1;
  XChangeProperty(dpy, root, cur, XA_CARDINAL, 32, PropModeReplace,
                  (unsigned char *)&desk0, 1);
  xw_app_dpms_poll(app);
  Window managed = XCreateSimpleWindow(dpy, root, 0, 0, 1920, 1080, 0, 0, 0);
  XChangeProperty(dpy, managed, wmdesk, XA_CARDINAL, 32, PropModeReplace,
                  (unsigned char *)&desk1, 1);
  Atom list = XInternAtom(dpy, "_NET_CLIENT_LIST", False);
  XChangeProperty(dpy, root, list, XA_WINDOW, 32, PropModeReplace,
                  (unsigned char *)&managed, 1);
  XMapWindow(dpy, managed);
  drain_x_events(app, dpy);
  xw_app_dpms_poll(app);
  TEST_CHECK(!web_muted());
  XChangeProperty(dpy, managed, wmdesk, XA_CARDINAL, 32, PropModeReplace,
                  (unsigned char *)&desk0, 1);
  drain_x_events(app, dpy);
  xw_app_dpms_poll(app);
  TEST_CHECK(web_muted());
  clear_fullscreen_client(dpy, managed);
  drain_x_events(app, dpy);
  xw_app_dpms_poll(app);
  pump_gtk(dpy, 1);
  TEST_CHECK(!web_muted());

  xw_app_destroy(app);
}

int main(void) {
  TEST_SUITE("fullscreen pause (Xvfb)");
  test_fullscreen_pauses_web();
  TEST_SUMMARY();
}
