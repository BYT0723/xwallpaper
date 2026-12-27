/* Integration test: web backend DPMS freeze under Xvfb.
 * set_paused(1) (DPMS power-off) must hide the window (stop presenting so the
 * display stays off), hard-mute the view and pause page media; set_paused(0)
 * restores presentation and unmutes without clearing a manual user pause.
 * Media resume is selective: only elements that were actually playing before
 * the freeze are replayed, never every element in the page. The transient
 * `quiet` control mutes without pausing, so lock scripts do not cause a
 * batch replay on unlock. */

#include <stdio.h>
#include <string.h>
#include <glib.h>
#include <gtk/gtk.h>
#include <webkit2/webkit2.h>
#include <jsc/jsc.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include "../harness.h"
#include "../../src/backend.h"
#include "../../src/backends.h"
#include "../../src/x11.h"
#include "../../src/cli.h"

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

/* Pump the GTK main context (the pattern the daemon uses) for up to secs. */
static void pump_gtk(Display *dpy, int secs) {
  gint64 deadline = g_get_monotonic_time() + (gint64)secs * 1000 * 1000;
  while (g_get_monotonic_time() < deadline) {
    g_main_context_iteration(NULL, FALSE);
    if (dpy)
      XSync(dpy, False);
    g_usleep(10000);
  }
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

static char *run_js_sync(GtkWidget *view, const char *script) {
  JsOut out;
  memset(&out, 0, sizeof(out));
  webkit_web_view_evaluate_javascript(WEBKIT_WEB_VIEW(view), script, -1,
                                       NULL, NULL, NULL, js_done_cb, &out);
  gint64 deadline = g_get_monotonic_time() + 5 * 1000 * 1000;
  while (!out.done && g_get_monotonic_time() < deadline) {
    g_main_context_iteration(NULL, FALSE);
    g_usleep(10000);
  }
  return out.value; /* caller g_frees, may be NULL on timeout */
}

/* Read an integer JS expression (-1 on error). */
static int js_int(GtkWidget *view, const char *script) {
  char *s = run_js_sync(view, script);
  int n = s ? atoi(s) : -1;
  g_free(s);
  return n;
}

static int play_count_a(GtkWidget *view) {
  return js_int(view, "String(window.__playsA)");
}

static int play_count_b(GtkWidget *view) {
  return js_int(view, "String(window.__playsB)");
}

/* Two fake media elements: A is already playing when the freeze starts, B is
 * idle. `paused` is an own accessor so the shim sees the same state a real
 * element would report. The shim may invoke play once per tracked copy, so
 * callers compare relatively instead of asserting an absolute count. */
static const char kPage[] =
    "<html><body>"
    "<audio id=\"a\"></audio><audio id=\"b\"></audio>"
    "<script>window.__playsA=0;window.__playsB=0;"
    "function mk(id,counter){"
    "var e=document.getElementById(id);e.__p=true;"
    "Object.defineProperty(e,'paused',{configurable:true,"
    "get:function(){return e.__p;}});"
    "Object.defineProperty(e,'ended',{configurable:true,"
    "get:function(){return false;}});"
    "e.play=function(){window[counter]++;e.__p=false;"
    "return Promise.resolve();};"
    "e.pause=function(){e.__p=true;};"
    "return e;}"
    "window.__a=mk('a','__playsA');window.__b=mk('b','__playsB');"
    "window.__a.__p=false;"
    "</script>"
    "</body></html>";

static void test_web_dpms_freeze(void) {
  TEST_BEGIN("dpms pause hides window, mutes view and pauses media");
  XWError err, ctl;
  memset(&err, 0, sizeof(err));
  memset(&ctl, 0, sizeof(ctl));
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "webdpms");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webdir";

  XWBackend backend = *xw_web_backend_new();
  TEST_CHECK(backend.set_paused != NULL);
  if (!backend.set_paused) {
    xw_x11_destroy_window(win);
    return;
  }
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);

  GtkWidget *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (!view) {
    backend.destroy(&backend);
    xw_x11_destroy_window(win);
    return;
  }
  webkit_web_view_load_html(WEBKIT_WEB_VIEW(view), kPage, NULL);
  pump_gtk(dpy, 4);

  view = find_web_view();
  TEST_CHECK(view != NULL);
  if (!view) {
    backend.destroy(&backend);
    xw_x11_destroy_window(win);
    return;
  }

  /* freeze: window hidden, view hard-muted, media paused */
  backend.set_paused(&backend, 1);
  pump_gtk(dpy, 1);
  GtkWidget *top = find_web_toplevel();
  TEST_CHECK(top != NULL && !gtk_widget_get_visible(top));
  TEST_CHECK(webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));

  /* thaw: presentation back, view unmuted, only the element that was
   * playing before the freeze resumes; the idle one must stay untouched. */
  int a_before = play_count_a(view);
  int b_before = play_count_b(view);
  backend.set_paused(&backend, 0);
  pump_gtk(dpy, 1);
  top = find_web_toplevel();
  TEST_CHECK(top != NULL && gtk_widget_get_visible(top));
  TEST_CHECK(!webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));
  TEST_CHECK(play_count_a(view) > a_before);
  TEST_CHECK_EQ_INT(play_count_b(view), b_before);
  int a_resumed = play_count_a(view);

  /* a manual user pause survives a DPMS cycle: thaw must not replay */
  TEST_CHECK_EQ_INT(backend.control(&backend, "pause", "on", &ctl), 0);
  pump_gtk(dpy, 1);
  backend.set_paused(&backend, 1);
  pump_gtk(dpy, 1);
  top = find_web_toplevel();
  TEST_CHECK(top != NULL && !gtk_widget_get_visible(top));
  backend.set_paused(&backend, 0);
  pump_gtk(dpy, 1);
  top = find_web_toplevel();
  TEST_CHECK(top != NULL && gtk_widget_get_visible(top));
  TEST_CHECK_EQ_INT(play_count_a(view), a_resumed);
  TEST_CHECK_EQ_INT(backend.control(&backend, "pause", "off", &ctl), 0);
  pump_gtk(dpy, 1);

  /* quiet (lock-script transient mute): view muted but playback keeps
   * running and unmuting must not replay anything. */
  a_before = play_count_a(view);
  TEST_CHECK_EQ_INT(backend.control(&backend, "quiet", "on", &ctl), 0);
  pump_gtk(dpy, 1);
  top = find_web_toplevel();
  TEST_CHECK(top != NULL && gtk_widget_get_visible(top));
  TEST_CHECK(webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));
  TEST_CHECK_EQ_INT(js_int(view, "String(window.__a.__p?1:0)"), 0);
  TEST_CHECK_EQ_INT(backend.control(&backend, "quiet", "off", &ctl), 0);
  pump_gtk(dpy, 1);
  TEST_CHECK(!webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));
  TEST_CHECK_EQ_INT(play_count_a(view), a_before);

  /* switching wallpapers mid-freeze: the fresh view must stay frozen
   * (muted + hidden) instead of playing unmuted behind the lock screen.
   * No volume/mute touched yet (ctl_started==0), so without a dpms-aware
   * LOAD_FINISHED push the new page would play audibly while hidden. */
  backend.set_paused(&backend, 1);
  pump_gtk(dpy, 1);
  {
    XWBackendOpt opt2;
    memset(&opt2, 0, sizeof(opt2));
    opt2.type = XW_BACKEND_WEB;
    opt2.path = "tests/data/wepropset";
    TEST_CHECK_EQ_INT(backend.reload(&backend, &opt2, &err), 0);
  }
  pump_gtk(dpy, 4);
  view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    top = find_web_toplevel();
    TEST_CHECK(top != NULL && !gtk_widget_get_visible(top));
    TEST_CHECK(webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));
  }
  backend.set_paused(&backend, 0);
  pump_gtk(dpy, 1);

  /* a manual user mute survives a DPMS cycle: thaw must restore the
   * view mute flag to ctl_muted (and keep the JS level muted) */
  TEST_CHECK_EQ_INT(backend.control(&backend, "mute", "on", &ctl), 0);
  pump_gtk(dpy, 1);
  backend.set_paused(&backend, 1);
  pump_gtk(dpy, 1);
  top = find_web_toplevel();
  TEST_CHECK(top != NULL && !gtk_widget_get_visible(top));
  view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view)
    TEST_CHECK(webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));
  backend.set_paused(&backend, 0);
  pump_gtk(dpy, 1);
  top = find_web_toplevel();
  TEST_CHECK(top != NULL && gtk_widget_get_visible(top));
  view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    TEST_CHECK(webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));
    {
      char *m = run_js_sync(
          view, "String(window.__xwCtl&&window.__xwCtl.muted)");
      TEST_CHECK(m != NULL && strcmp(m, "true") == 0);
      g_free(m);
    }
  }
  TEST_CHECK_EQ_INT(backend.control(&backend, "mute", "off", &ctl), 0);
  pump_gtk(dpy, 1);

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

static void test_audio_context_pause(void) {
  TEST_BEGIN("pause suspends running AudioContext and resumes only it");
  XWError err;
  memset(&err, 0, sizeof(err));
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "webactx");
  cfg.geom_x = 0;
  cfg.geom_y = 0;
  cfg.geom_w = 400;
  cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webdir";
  XWBackend backend = *xw_web_backend_new();
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  GtkWidget *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    static const char page[] =
        "<html><body><script>"
        "window.__susp=0;window.__res=0;"
        "window.__c1=new AudioContext();"
        "window.__r1=1;"
        "Object.defineProperty(window.__c1,'state',{configurable:true,"
        "get:function(){return window.__r1?'running':'suspended';}});"
        "window.__c1.suspend=function(){window.__susp++;window.__r1=0;"
        "return Promise.resolve();};"
        "window.__c1.resume=function(){window.__res++;window.__r1=1;"
        "return Promise.resolve();};"
        "window.__c2=new AudioContext();"
        "window.__r2=0;"
        "Object.defineProperty(window.__c2,'state',{configurable:true,"
        "get:function(){return window.__r2?'running':'suspended';}});"
        "window.__c2.suspend=function(){window.__susp+=100;"
        "return Promise.resolve();};"
        "window.__c2.resume=function(){window.__res+=100;"
        "return Promise.resolve();};"
        "</script></body></html>";
    webkit_web_view_load_html(WEBKIT_WEB_VIEW(view), page, NULL);
    pump_gtk(dpy, 4);
    backend.set_paused(&backend, 1);
    pump_gtk(dpy, 1);
    TEST_CHECK_EQ_INT(js_int(view, "String(window.__susp)"), 1);
    backend.set_paused(&backend, 0);
    pump_gtk(dpy, 1);
    TEST_CHECK_EQ_INT(js_int(view, "String(window.__res)"), 1);
  }
  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

int main(void) {
  TEST_SUITE("web dpms freeze (Xvfb)");
  test_web_dpms_freeze();
  test_audio_context_pause();
  TEST_SUMMARY();
}
