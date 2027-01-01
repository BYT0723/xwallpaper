/* Integration test: web backend under Xvfb.
 * Verifies webkit actually paints into the wallpaper window: creates the
 * app window, loads a wallpaper *directory* (file:// index.html with the
 * file-access switches on, exercising module + fetch + css subresources),
 * pumps the GTK context (the pattern the daemon uses), then samples a pixel. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <glib.h>
#include <wpe/webkit.h>
#include <jsc/jsc.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include "../harness.h"
#include "../../src/backend.h"
#include "../../src/backends.h"
#include "../../src/props_store.h"
#include "../../src/web.h"
#include "../../src/web_wpe_settings.h"
#include "../../src/x11.h"
#include "../../src/cli.h"

static void isolate_props_state(void) {
  static int seq = 0;
  char dir[256], cmd[512];
  snprintf(dir, sizeof(dir), "/tmp/opencode/xw-integ-%d-%d", (int)getpid(), seq++);
  snprintf(cmd, sizeof(cmd), "rm -rf %s; mkdir -p %s", dir, dir);
  (void)system(cmd);
  setenv("XDG_STATE_HOME", dir, 1);
  xw_web_cache_clear_for_tests();
}

/* Integration runs used to write WebKit storage into the real
 * ~/.local/share/xwallpaper: isolate it once, before any test asks GLib for
 * the user dirs (g_get_user_data_dir caches the value). */
static void isolate_web_user_dirs(void) {
  char dir[256], data[300], cache[300];
  snprintf(dir, sizeof(dir), "/tmp/opencode/xw-integ-user-%d", (int)getpid());
  snprintf(data, sizeof(data), "%s/data", dir);
  snprintf(cache, sizeof(cache), "%s/cache", dir);
  g_mkdir_with_parents(data, 0700);
  g_mkdir_with_parents(cache, 0700);
  setenv("XDG_DATA_HOME", data, 1);
  setenv("XDG_CACHE_HOME", cache, 1);
}

static WebKitWebView *find_web_view(void) {
  return (WebKitWebView *)xw_web_view_for_tests(NULL);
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

static void test_context_menu_blocked(void) {
  TEST_BEGIN("right-click context menu is suppressed");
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
  snprintf(cfg.name, sizeof(cfg.name), "webmenu");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webdir";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    guint sig = g_signal_lookup("context-menu", WEBKIT_TYPE_WEB_VIEW);
    TEST_CHECK(sig != 0);
    if (sig) {
      gulong h = g_signal_handler_find(view, G_SIGNAL_MATCH_ID, sig,
                                       0, NULL, NULL, NULL);
      TEST_CHECK(h != 0); /* our blocker must be wired */
    }
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* --no-accel exists because WebKitGTK 2.54's Skia compositor can re-present a
 * stale frame around CSS transitions (bugs.webkit.org 326841 / 327524). The
 * flag turns compositing off for that view, which removes the compositor
 * animations and lets the software path paint blend modes correctly; the
 * default stays ON_DEMAND so unrelated wallpapers keep the Skia path. */
static void test_web_no_accel_policy(void) {
  TEST_BEGIN("web --no-accel uses SHM presentation");

  for (int want = 1; want >= 0; want--) {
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
    snprintf(cfg.name, sizeof(cfg.name), "webaccel%d", want);
    cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

    XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
    TEST_CHECK(win != NULL);
    if (!win)
      return;

    XWBackendOpt opt;
    memset(&opt, 0, sizeof(opt));
    opt.type = XW_BACKEND_WEB;
    opt.path = "tests/data/webdir";
    opt.no_accel = want;

    XWBackend *tmpl = xw_web_backend_new();
    XWBackend backend = *tmpl;
    TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
    TEST_CHECK_EQ_INT(backend.start(&backend), 0);
    pump_gtk(dpy, 3);
    if (want) {
      TEST_CHECK(xw_web_shm_frames_for_tests(&backend) > 0);
      TEST_CHECK_EQ_INT(xw_web_dma_frames_for_tests(&backend), 0);
    } else {
      TEST_CHECK(xw_web_dma_frames_for_tests(&backend) > 0);
      TEST_CHECK_EQ_INT(xw_web_shm_frames_for_tests(&backend), 0);
    }
    backend.destroy(&backend);
    xw_x11_destroy_window(win);
  }
}

/* Legacy playbin's on-disk buffering (downloadbuffer) deadlocks on
 * video-only webm: the whole file downloads before playback starts, then
 * GStreamer reports 3% buffered forever, WebKit pauses "for buffering" and
 * the page never gets its 'playing' event (wallpaper frozen on the loading
 * hint). The backend pins playbin3 in the environment before the WebProcess
 * spawns, which sidesteps that path. Before that pin the variable is absent
 * and this test fails. */
static void test_web_gst_playbin3_pinned(void) {
  XWError err;
  Display *dpy;
  XWConfig cfg;
  XWWindow *win;
  XWBackendOpt opt;
  XWBackend backend;

  TEST_BEGIN("web backend pins playbin3 and transient pulse props");
  unsetenv("WEBKIT_GST_USE_PLAYBIN3");
  setenv("PULSE_PROP", "existing=1", 1);
  memset(&err, 0, sizeof(err));
  dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "webgst");
  cfg.geom_w = 400;
  cfg.geom_h = 300;
  win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webdir";
  backend = *xw_web_backend_new();
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);

  const char *v = getenv("WEBKIT_GST_USE_PLAYBIN3");
  TEST_CHECK(v != NULL && strcmp(v, "1") == 0);
  v = getenv("PULSE_PROP");
  TEST_CHECK(v != NULL &&
             strcmp(v, "existing=1\nstate.restore-props=false") == 0);

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

static void test_web_paints(void) {
  TEST_BEGIN("web backend paints non-black pixels");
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
  snprintf(cfg.name, sizeof(cfg.name), "webtest");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webdir"; /* index.html: module + fetch paint #006699 */

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);

  /* pump GTK + let webkit render for up to ~3s */
  pump_gtk(dpy, 3);
  XSync(dpy, False);

  /* sample the center pixel; page bg is #006699 so blue should dominate */
  XImage *img = XGetImage(dpy, win->win, 200, 150, 1, 1, AllPlanes, ZPixmap);
  TEST_CHECK(img != NULL);
  if (img) {
    unsigned long px = XGetPixel(img, 0, 0);
    XFree(img);
    int r = (px >> 16) & 0xff;
    int g = (px >> 8) & 0xff;
    int b = px & 0xff;
    TEST_CHECK(b > 100 && b > r && b > g); /* blue-dominant = page bg */
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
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

static char *run_js_sync(WebKitWebView *view, const char *script) {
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

static void test_storage_persistent(void) {
  TEST_BEGIN("web storage is persistent and per-wallpaper isolated");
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
  snprintf(cfg.name, sizeof(cfg.name), "webstore");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webdir";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);

  pump_gtk(dpy, 3);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    WebKitNetworkSession *sess = webkit_web_view_get_network_session(view);
    /* ephemeral sessions keep localStorage in memory only: wallpaper
     * settings would reset on every daemon restart. Must be disk-backed. */
    TEST_CHECK(!webkit_network_session_is_ephemeral(sess));
    WebKitWebsiteDataManager *man =
        webkit_network_session_get_website_data_manager(sess);
    const char *datadir =
        webkit_website_data_manager_get_base_data_directory(man);
    /* per-wallpaper isolation: must not be the shared default location */
    TEST_CHECK(datadir != NULL && strstr(datadir, "xwallpaper") != NULL);

    char *stored = run_js_sync(view,
        "try{localStorage.setItem('xw-test','42');"
        "localStorage.getItem('xw-test');}catch(e){'JSERR:'+e}");
    TEST_CHECK_EQ_STR(stored ? stored : "(null)", "42");
    g_free(stored);
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* Wallpaper de-interaction: author grab cursors / draggable nodes must not
 * leak browser affordances into the desktop. Passive input (mousemove,
 * clicks, rAF) stays alive. */
static void test_wallpaper_noninteractive(void) {
  TEST_BEGIN("web wallpaper suppresses drag/select/grab cursor");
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
  snprintf(cfg.name, sizeof(cfg.name), "webnointeract");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webdir";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (!view) {
    backend.destroy(&backend);
    xw_x11_destroy_window(win);
    return;
  }
  webkit_web_view_load_html(
      WEBKIT_WEB_VIEW(view),
      "<html><body>"
      "<div id=\"t\" draggable=\"true\" style=\"cursor:grab\">drag me</div>"
      "</body></html>",
      NULL);
  pump_gtk(dpy, 3);

  char *style = run_js_sync(view,
      "(function(){var el=document.getElementById('t');"
      "if(!el)return 'NOEL';"
      "var cs=getComputedStyle(el);"
      "return cs.getPropertyValue('-webkit-user-select')+'|'"
      "+cs.getPropertyValue('user-select')+'|'+cs.userSelect+'|'"
      "+cs.getPropertyValue('cursor');"
      "})()");
  TEST_CHECK(style != NULL && strstr(style, "none") != NULL);
  TEST_CHECK(style != NULL && strstr(style, "default") != NULL);
  TEST_CHECK(style == NULL || strstr(style, "grab") == NULL);
  g_free(style);

  char *drag = run_js_sync(view,
      "(function(){var el=document.getElementById('t');"
      "var e=new Event('dragstart',{bubbles:true,cancelable:true});"
      "el.dispatchEvent(e);return e.defaultPrevented?'1':'0';})()");
  TEST_CHECK_EQ_STR(drag ? drag : "(null)", "1");
  g_free(drag);

  char *sel = run_js_sync(view,
      "(function(){"
      "var e=new Event('selectstart',{bubbles:true,cancelable:true});"
      "document.dispatchEvent(e);return e.defaultPrevented?'1':'0';})()");
  TEST_CHECK_EQ_STR(sel ? sel : "(null)", "1");
  g_free(sel);

  /* passive input must survive: mousemove listeners still fire */
  char *move = run_js_sync(view,
      "(function(){window.__moved='0';"
      "document.addEventListener('mousemove',function(){window.__moved='1';});"
      "document.dispatchEvent(new Event('mousemove',{bubbles:true}));"
      "return window.__moved;})()");
  TEST_CHECK_EQ_STR(move ? move : "(null)", "1");
  g_free(move);

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* Wallpaper Engine emulation: after load, general.properties from the
 * sibling project.json must reach applyUserProperties (many WE pages only
 * apply background/sizes/colors there). The fixture listener echoes the
 * received value into the title. */
static void test_we_properties_delivered(void) {
  TEST_BEGIN("WE project.json properties reach applyUserProperties");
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
  snprintf(cfg.name, sizeof(cfg.name), "weprops");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/weprops";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);

  pump_gtk(dpy, 6);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL && strstr(title, "WE:cover") != NULL);
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* Runtime audio control: WebKitGTK has no volume API, so the injected shim
 * must drive media elements and Web Audio graphs from inside the page. The
 * fixture has both an <audio> element and an AudioContext wired straight to
 * its destination, which is what a wallpaper using Web Audio does. */
/* Effective (native) level of a media element, which is what actually
 * reaches the audio device - as opposed to the level the page believes it
 * set. Two decimals because the master is applied as a multiplier. */
static char *js_vol(WebKitWebView *view, const char *expr) {
  char js[256];
  snprintf(js, sizeof(js),
           "(function(){try{return window.__xwCtlRaw(%s).toFixed(2);}"
           "catch(e){return 'err';}})()",
           expr);
  return run_js_sync(view, js);
}

static void test_audio_control(void) {
  XWError err, ctl;
  Display *dpy;
  XWConfig cfg;
  XWWindow *win;
  XWBackendOpt opt;
  XWBackend backend;
  WebKitWebView *view;
  char *s;
  int i;

  TEST_BEGIN("volume/mute reach media elements and Web Audio graphs");
  memset(&err, 0, sizeof(err));
  memset(&ctl, 0, sizeof(ctl));
  dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "wectl");
  cfg.geom_w = 400;
  cfg.geom_h = 300;
  win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/weaudioctl";
  opt.volume = 100.0;
  backend = *xw_web_backend_new();
  if (backend.init(&backend, win, &opt, &err) != 0 || !backend.control) {
    TEST_FAIL("web init: %s", err.msg);
    if (win)
      xw_x11_destroy_window(win);
    return;
  }
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 8);

  view = find_web_view();
  TEST_CHECK(view != NULL);
  if (!view) {
    backend.destroy(&backend);
    xw_x11_destroy_window(win);
    return;
  }
  /* Long-lived wallpapers must not retain WebKit's page/image cache: the
   * default browser cache grew with every character visited. */
  TEST_CHECK_EQ_INT(
      webkit_web_context_get_cache_model(
          webkit_web_view_get_context(WEBKIT_WEB_VIEW(view))),
      WEBKIT_CACHE_MODEL_DOCUMENT_VIEWER);

  /* Nothing is pushed before the user turns the volume: a page's own level
   * must be left exactly as it is. The detached elements are played first so
   * the play() hook has seen them. */
  s = run_js_sync(view, "String(window.__xwCtl.started)");
  TEST_CHECK(s != NULL && strcmp(s, "false") == 0);
  g_free(s);
  /* Detached elements must be held weakly. A strong list kept every
   * `new Audio()` alive for the whole session (one per voice line for
   * bd2-stage), which grew memory and made web_destroy tear down hundreds
   * of media pipelines. */
  s = run_js_sync(
      view,
      "String(window.__xwCtl.els.length>0&&window.__xwCtl.els.every("
      "function(r){return r&&typeof r.deref==='function';}))");
  TEST_CHECK(s != NULL && strcmp(s, "true") == 0);
  g_free(s);
  g_free(run_js_sync(view, "window.detPlay();window.det2Play();0"));
  s = js_vol(view, "window.det");
  TEST_CHECK(s != NULL && strcmp(s, "0.50") == 0);
  g_free(s);

  TEST_CHECK_EQ_INT(backend.control(&backend, "volume", "50", &ctl), 0);
  pump_gtk(dpy, 3);
  /* in-DOM element, the detached BGM the page levels itself, and a detached
   * element the page never touches */
  s = js_vol(view, "document.getElementById('a')");
  TEST_CHECK(s != NULL && strcmp(s, "0.50") == 0);
  g_free(s);
  s = js_vol(view, "window.det");
  TEST_CHECK(s != NULL && strcmp(s, "0.25") == 0);
  g_free(s);
  s = js_vol(view, "window.det2");
  TEST_CHECK(s != NULL && strcmp(s, "0.50") == 0);
  g_free(s);
  s = run_js_sync(view, "String(window.__xwCtl.gains.length)");
  TEST_CHECK(s != NULL && strcmp(s, "1") == 0);
  g_free(s);
  s = run_js_sync(view, "String(window.__xwCtl.gains[0].gain.value)");
  TEST_CHECK(s != NULL && strcmp(s, "0.5") == 0);
  g_free(s);

  /* Mute must survive the page re-syncing its own BGM level (the fixture
   * does that every 50ms, exactly like the real wallpapers), which is why
   * the level is composed on write instead of assigned once. */
  TEST_CHECK_EQ_INT(backend.control(&backend, "mute", "toggle", &ctl), 0);
  pump_gtk(dpy, 3);
  s = js_vol(view, "document.getElementById('a')");
  TEST_CHECK(s != NULL && strcmp(s, "0.00") == 0);
  g_free(s);
  s = js_vol(view, "window.det");
  TEST_CHECK(s != NULL && strcmp(s, "0.00") == 0);
  g_free(s);
  s = js_vol(view, "window.det2");
  TEST_CHECK(s != NULL && strcmp(s, "0.00") == 0);
  g_free(s);
  s = run_js_sync(view, "String(window.__xwCtl.gains[0].gain.value)");
  TEST_CHECK(s != NULL && strcmp(s, "0") == 0);
  g_free(s);
  /* the page still reads back the level it set, not the composed one */
  s = run_js_sync(view, "String(window.det.volume)");
  TEST_CHECK(s != NULL && strcmp(s, "0.5") == 0);
  g_free(s);

  TEST_CHECK_EQ_INT(backend.control(&backend, "mute", "off", &ctl), 0);
  pump_gtk(dpy, 3);
  s = js_vol(view, "window.det");
  TEST_CHECK(s != NULL && strcmp(s, "0.25") == 0);
  g_free(s);

  /* a relative step scales from the last level */
  TEST_CHECK_EQ_INT(backend.control(&backend, "volume", "+10", &ctl), 0);
  pump_gtk(dpy, 3);
  s = js_vol(view, "window.det");
  TEST_CHECK(s != NULL && strcmp(s, "0.30") == 0);
  g_free(s);

  /* what a web page cannot do fails honestly */
  TEST_CHECK_EQ_INT(backend.control(&backend, "rotate", "cycle", &ctl), -1);
  TEST_CHECK_EQ_INT(backend.control(&backend, "volume", "abc", &ctl), -1);
  TEST_CHECK_EQ_INT(backend.control(&backend, "mute", "bogus", &ctl), -1);

  /* the level survives a navigation: reload and read it back */
  webkit_web_view_reload(WEBKIT_WEB_VIEW(view));
  for (i = 0; i < 20; i++)
    pump_gtk(dpy, 2);
  s = js_vol(view, "window.det");
  TEST_CHECK(s != NULL && strcmp(s, "0.30") == 0);
  g_free(s);

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* A wallpaper.keys press only reaches the daemon if nothing nested in the
 * wallpaper window consumes it. WPE presents frames directly into the X11
 * wallpaper window, so there must be no child window under it. */
static void test_keys_not_swallowed(void) {
  XWError err;
  Display *dpy;
  XWConfig cfg;
  XWWindow *win;
  XWBackendOpt opt;
  XWBackend backend;
  unsigned int nchildren = 1;
  Window rroot = 0, rparent = 0, *children = NULL;

  TEST_BEGIN("web presentation leaves no nested window swallowing keys");
  memset(&err, 0, sizeof(err));
  dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "wkeys");
  cfg.geom_w = 400;
  cfg.geom_h = 300;
  win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/weaudioctl";
  opt.volume = 100.0;
  backend = *xw_web_backend_new();
  if (backend.init(&backend, win, &opt, &err) != 0) {
    TEST_FAIL("web init: %s", err.msg);
    xw_x11_destroy_window(win);
    return;
  }
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 4);

  TEST_CHECK(find_web_view() != NULL);
  XSync(dpy, False);
  if (XQueryTree(dpy, win->win, &rroot, &rparent, &children, &nchildren)) {
    if (children)
      XFree(children);
    TEST_CHECK_EQ_INT(nchildren, 0);
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

static int run_language_theme_case(const char *lc_all, const char *gtk_theme,
                                   const char *enable_anim,
                                   const char *gtk_theme_name,
                                   const char *expected) {
  char cfgroot[128], cfgdir[160], cfgfile[192];
  snprintf(cfgroot, sizeof(cfgroot), "/tmp/opencode/xw-langcfg-%d",
           (int)getpid());
  snprintf(cfgdir, sizeof(cfgdir), "%s/gtk-3.0", cfgroot);
  g_mkdir_with_parents(cfgdir, 0700);
  snprintf(cfgfile, sizeof(cfgfile), "%s/settings.ini", cfgdir);
  FILE *f = fopen(cfgfile, "w");
  if (f) {
    fprintf(f, "[Settings]\ngtk-enable-animations=%s\ngtk-theme-name=%s\n",
            enable_anim, gtk_theme_name);
    fclose(f);
  }
  setenv("XDG_CONFIG_HOME", cfgroot, 1);
  unsetenv("DBUS_SESSION_BUS_ADDRESS");

  XWError err;
  memset(&err, 0, sizeof(err));
  Display *dpy = xw_x11_open_display(&err);
  if (!dpy)
    return 1;
  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "weblocale");
  cfg.geom_x = 0;
  cfg.geom_y = 0;
  cfg.geom_w = 400;
  cfg.geom_h = 300;
  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  if (!win) {
    XCloseDisplay(dpy);
    return 1;
  }
  setenv("LC_ALL", lc_all, 1);
  setenv("GTK_THEME", gtk_theme, 1);

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webdir";
  XWBackend backend = *xw_web_backend_new();
  if (backend.init(&backend, win, &opt, &err) != 0) {
    fprintf(stderr, "web init failed: %s\n", err.msg);
    xw_x11_destroy_window(win);
    XCloseDisplay(dpy);
    return 1;
  }
  WebKitWebView *view = find_web_view();
  int ok = 0;
  if (view) {
    webkit_web_view_load_html(WEBKIT_WEB_VIEW(view),
        "<html><body><script>"
        "document.title=navigator.language+'|'+navigator.languages.join(',')+"
        "'|'+Intl.DateTimeFormat().resolvedOptions().locale+'|'+"
        "(matchMedia('(prefers-color-scheme: dark)').matches?'dark':'light')+"
        "'|'+(matchMedia('(hover: hover)').matches?1:0)+"
        "'|'+(matchMedia('(pointer: fine)').matches?1:0)+"
        "'|'+(matchMedia('(prefers-reduced-motion: reduce)').matches?1:0)+"
        "'|'+(matchMedia('(prefers-contrast: more)').matches?1:0);"
        "</script></body></html>", NULL);
    pump_gtk(dpy, 2);
    const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    if (title && strcmp(title, expected) == 0)
      ok = 1;
    else
      fprintf(stderr, "lang/theme: expected '%s', got '%s'\n", expected,
              title ? title : "(null)");
  }
  backend.destroy(&backend);
  xw_x11_destroy_window(win);
  XCloseDisplay(dpy);
  return ok ? 0 : 1;
}

static void set_xsettings_theme(Display *dpy, Window owner, const char *theme) {
  const char *key = "Net/ThemeName";
  size_t key_len = strlen(key);
  size_t name_pad = (key_len + 3) & ~(size_t)3;
  size_t val_len = strlen(theme);
  size_t val_pad = (val_len + 3) & ~(size_t)3;
  size_t len = 12 + 4 + name_pad + 4 + 4 + val_pad;
  unsigned char *buf = calloc(1, len);
  if (!buf)
    return;
  buf[0] = 0;
  uint32_t serial = 1, count = 1, vlen = (uint32_t)val_len;
  memcpy(buf + 4, &serial, 4);
  memcpy(buf + 8, &count, 4);
  size_t pos = 12;
  buf[pos] = 1;
  uint16_t klen = (uint16_t)key_len;
  memcpy(buf + pos + 2, &klen, 2);
  pos += 4;
  memcpy(buf + pos, key, key_len);
  pos += name_pad;
  memcpy(buf + pos, &serial, 4);
  pos += 4;
  memcpy(buf + pos, &vlen, 4);
  pos += 4;
  memcpy(buf + pos, theme, val_len);
  Atom atom = XInternAtom(dpy, "_XSETTINGS_SETTINGS", False);
  XChangeProperty(dpy, owner, atom, atom, 8, PropModeReplace, buf,
                  (int)len);
  XSync(dpy, False);
  free(buf);
}

static int pump_until_title(Display *dpy, WebKitWebView *view,
                            const char *want, int secs) {
  gint64 deadline = g_get_monotonic_time() + (gint64)secs * 1000 * 1000;
  while (g_get_monotonic_time() < deadline) {
    while (XPending(dpy) > 0) {
      XEvent ev;
      XNextEvent(dpy, &ev);
      xw_wpe_settings_handle_xevent(&ev);
    }
    g_main_context_iteration(NULL, FALSE);
    XSync(dpy, False);
    const char *title = webkit_web_view_get_title(view);
    if (title && strcmp(title, want) == 0)
      return 1;
    g_usleep(10000);
  }
  return 0;
}

static int run_live_xsettings_case(void) {
  char cfgroot[128];
  snprintf(cfgroot, sizeof(cfgroot), "/tmp/opencode/xw-livecfg-%d",
           (int)getpid());
  g_mkdir_with_parents(cfgroot, 0700);
  setenv("XDG_CONFIG_HOME", cfgroot, 1);
  unsetenv("DBUS_SESSION_BUS_ADDRESS");
  unsetenv("GTK_THEME");

  XWError err;
  memset(&err, 0, sizeof(err));
  Display *dpy = xw_x11_open_display(&err);
  if (!dpy)
    return 1;
  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "weblive");
  cfg.geom_x = 0;
  cfg.geom_y = 0;
  cfg.geom_w = 400;
  cfg.geom_h = 300;
  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  if (!win) {
    XCloseDisplay(dpy);
    return 1;
  }
  Window mgr = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 1, 1,
                                   0, 0, 0);
  Atom sel = XInternAtom(dpy, "_XSETTINGS_S0", False);
  XSetSelectionOwner(dpy, sel, mgr, CurrentTime);
  set_xsettings_theme(dpy, mgr, "WhiteSur-Light");

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webdir";
  XWBackend backend = *xw_web_backend_new();
  if (backend.init(&backend, win, &opt, &err) != 0) {
    fprintf(stderr, "web init failed: %s\n", err.msg);
    XDestroyWindow(dpy, mgr);
    xw_x11_destroy_window(win);
    XCloseDisplay(dpy);
    return 1;
  }
  WebKitWebView *view = (WebKitWebView *)xw_web_view_for_tests(NULL);
  int ok = 0;
  if (view) {
    webkit_web_view_load_html(
        view,
        "<html><body><script>"
        "function q(){return matchMedia('(prefers-color-scheme: dark)')"
        ".matches?'dark':'light'}"
        "document.title='init:'+q();"
        "matchMedia('(prefers-color-scheme: dark)').addEventListener("
        "'change',function(){document.title='changed:'+q()});"
        "</script></body></html>",
        NULL);
    if (pump_until_title(dpy, view, "init:light", 3)) {
      set_xsettings_theme(dpy, mgr, "WhiteSur-Dark");
      if (pump_until_title(dpy, view, "changed:dark", 3)) {
        set_xsettings_theme(dpy, mgr, "WhiteSur-Light");
        if (pump_until_title(dpy, view, "changed:light", 3))
          ok = 1;
      }
    }
    if (!ok) {
      const char *title = webkit_web_view_get_title(view);
      fprintf(stderr, "live xsettings: unexpected title '%s'\n",
              title ? title : "(null)");
    }
  }
  backend.destroy(&backend);
  XDestroyWindow(dpy, mgr);
  xw_x11_destroy_window(win);
  XCloseDisplay(dpy);
  return ok ? 0 : 1;
}

static void test_web_live_xsettings_theme(void) {
  TEST_BEGIN("web updates prefers-color-scheme on live XSettings change");
  pid_t pid = fork();
  if (pid < 0) {
    TEST_FAIL("fork failed");
    return;
  }
  if (pid == 0) {
    int rc = run_live_xsettings_case();
    fflush(stdout);
    fflush(stderr);
    _exit(rc);
  }
  int status = 0;
  if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
      WEXITSTATUS(status) != 0)
    TEST_FAIL("live xsettings case failed");
}

static void write_gtk3_theme(const char *cfgroot, const char *theme) {
  char dir[256], path[320];
  snprintf(dir, sizeof(dir), "%s/gtk-3.0", cfgroot);
  g_mkdir_with_parents(dir, 0700);
  snprintf(path, sizeof(path), "%s/settings.ini", dir);
  g_file_set_contents(path, theme, -1, NULL);
}

static int run_live_config_case(void) {
  char cfgroot[128];
  snprintf(cfgroot, sizeof(cfgroot), "/tmp/opencode/xw-livefile-%d",
           (int)getpid());
  g_mkdir_with_parents(cfgroot, 0700);
  write_gtk3_theme(
      cfgroot,
      "[Settings]\ngtk-theme-name=WhiteSur-Light\n");
  setenv("XDG_CONFIG_HOME", cfgroot, 1);
  unsetenv("DBUS_SESSION_BUS_ADDRESS");
  unsetenv("GTK_THEME");

  XWError err;
  memset(&err, 0, sizeof(err));
  Display *dpy = xw_x11_open_display(&err);
  if (!dpy)
    return 1;
  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "webfile");
  cfg.geom_x = 0;
  cfg.geom_y = 0;
  cfg.geom_w = 400;
  cfg.geom_h = 300;
  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  if (!win) {
    XCloseDisplay(dpy);
    return 1;
  }
  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webdir";
  XWBackend backend = *xw_web_backend_new();
  if (backend.init(&backend, win, &opt, &err) != 0) {
    fprintf(stderr, "web init failed: %s\n", err.msg);
    xw_x11_destroy_window(win);
    XCloseDisplay(dpy);
    return 1;
  }
  WebKitWebView *view = (WebKitWebView *)xw_web_view_for_tests(NULL);
  int ok = 0;
  if (view) {
    webkit_web_view_load_html(
        view,
        "<html><body><script>"
        "function q(){return matchMedia('(prefers-color-scheme: dark)')"
        ".matches?'dark':'light'}"
        "document.title='init:'+q();"
        "matchMedia('(prefers-color-scheme: dark)').addEventListener("
        "'change',function(){document.title='changed:'+q()});"
        "</script></body></html>",
        NULL);
    if (pump_until_title(dpy, view, "init:light", 3)) {
      write_gtk3_theme(
          cfgroot,
          "[Settings]\ngtk-theme-name=WhiteSur-Dark\n");
      if (pump_until_title(dpy, view, "changed:dark", 3)) {
        write_gtk3_theme(
            cfgroot,
            "[Settings]\ngtk-theme-name=WhiteSur-Light\n");
        if (pump_until_title(dpy, view, "changed:light", 3))
          ok = 1;
      }
    }
    if (!ok) {
      const char *title = webkit_web_view_get_title(view);
      fprintf(stderr, "live settings.ini: unexpected title '%s'\n",
              title ? title : "(null)");
    }
  }
  backend.destroy(&backend);
  xw_x11_destroy_window(win);
  XCloseDisplay(dpy);
  return ok ? 0 : 1;
}

static void test_web_live_settings_ini_theme(void) {
  TEST_BEGIN("web updates prefers-color-scheme on live settings.ini change");
  pid_t pid = fork();
  if (pid < 0) {
    TEST_FAIL("fork failed");
    return;
  }
  if (pid == 0) {
    int rc = run_live_config_case();
    fflush(stdout);
    fflush(stderr);
    _exit(rc);
  }
  int status = 0;
  if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
      WEXITSTATUS(status) != 0)
    TEST_FAIL("live settings.ini case failed");
}

static int run_live_gsettings_case(void) {
  char cfgroot[128];
  snprintf(cfgroot, sizeof(cfgroot), "/tmp/opencode/xw-livegs-%d",
           (int)getpid());
  g_mkdir_with_parents(cfgroot, 0700);
  setenv("XDG_CONFIG_HOME", cfgroot, 1);
  unsetenv("GTK_THEME");
  unsetenv("DBUS_SESSION_BUS_ADDRESS");
  setenv("GSETTINGS_BACKEND", "memory", 1);
  GSettings *iface = g_settings_new("org.gnome.desktop.interface");
  if (!iface)
    return 1;
  g_settings_set_string(iface, "color-scheme", "prefer-light");

  XWError err;
  memset(&err, 0, sizeof(err));
  Display *dpy = xw_x11_open_display(&err);
  if (!dpy) {
    g_object_unref(iface);
    return 1;
  }
  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "webgs");
  cfg.geom_x = 0;
  cfg.geom_y = 0;
  cfg.geom_w = 400;
  cfg.geom_h = 300;
  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  if (!win) {
    g_object_unref(iface);
    XCloseDisplay(dpy);
    return 1;
  }
  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webdir";
  XWBackend backend = *xw_web_backend_new();
  if (backend.init(&backend, win, &opt, &err) != 0) {
    fprintf(stderr, "web init failed: %s\n", err.msg);
    g_object_unref(iface);
    xw_x11_destroy_window(win);
    XCloseDisplay(dpy);
    return 1;
  }
  WebKitWebView *view = (WebKitWebView *)xw_web_view_for_tests(NULL);
  int ok = 0;
  if (view) {
    webkit_web_view_load_html(
        view,
        "<html><body><script>"
        "function q(){return matchMedia('(prefers-color-scheme: dark)')"
        ".matches?'dark':'light'}"
        "document.title='init:'+q();"
        "matchMedia('(prefers-color-scheme: dark)').addEventListener("
        "'change',function(){document.title='changed:'+q()});"
        "</script></body></html>",
        NULL);
    if (pump_until_title(dpy, view, "init:light", 3)) {
      g_settings_set_string(iface, "color-scheme", "prefer-dark");
      if (pump_until_title(dpy, view, "changed:dark", 3)) {
        g_settings_set_string(iface, "color-scheme", "prefer-light");
        if (pump_until_title(dpy, view, "changed:light", 3))
          ok = 1;
      }
    }
    if (!ok) {
      const char *title = webkit_web_view_get_title(view);
      fprintf(stderr, "live gsettings: unexpected title '%s'\n",
              title ? title : "(null)");
    }
  }
  backend.destroy(&backend);
  g_object_unref(iface);
  xw_x11_destroy_window(win);
  XCloseDisplay(dpy);
  return ok ? 0 : 1;
}

static void test_web_live_gsettings_theme(void) {
  TEST_BEGIN("web updates prefers-color-scheme on live GSettings change");
  pid_t pid = fork();
  if (pid < 0) {
    TEST_FAIL("fork failed");
    return;
  }
  if (pid == 0) {
    int rc = run_live_gsettings_case();
    fflush(stdout);
    fflush(stderr);
    _exit(rc);
  }
  int status = 0;
  if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
      WEXITSTATUS(status) != 0)
    TEST_FAIL("live gsettings case failed");
}

static void test_web_origin_patch_port_collision(void) {
  TEST_BEGIN("web storage origin patch only rewrites the port bytes");
  guint8 origin[52];
  memset(origin, 0, sizeof(origin));
  for (int copy = 0; copy < 2; copy++) {
    guint8 *p = origin + copy * 26;
    static const guint8 head[24] = {
        0x04, 0x00, 0x00, 0x00, 0x01, 'h', 't', 't',
        'p',  0x09, 0x00, 0x00, 0x00, 0x01, '1', '2',
        '7',  '.',  '0',  '.',  '0',  '.',  '1', 0x01};
    memcpy(p, head, sizeof(head));
    /* 29800 = 0x7468: low/high bytes look like "ht" after a marker byte. */
    p[24] = 0x68;
    p[25] = 0x74;
  }
  char src[128], dst[128];
  snprintf(src, sizeof(src), "/tmp/opencode/xw-origin-%d.bin", (int)getpid());
  snprintf(dst, sizeof(dst), "/tmp/opencode/xw-origin-%d.out", (int)getpid());
  TEST_CHECK(g_file_set_contents(src, (const char *)origin, sizeof(origin),
                                 NULL));
  TEST_CHECK_EQ_INT(
      xw_web_patch_origin_for_tests(src, dst, 29800, 29801), 0);
  gchar *out = NULL;
  gsize len = 0;
  TEST_CHECK(g_file_get_contents(dst, &out, &len, NULL));
  TEST_CHECK_EQ_INT((int)len, (int)sizeof(origin));
  if (out && len == sizeof(origin)) {
    for (int copy = 0; copy < 2; copy++) {
      const guint8 *p = (const guint8 *)out + copy * 26;
      TEST_CHECK(memcmp(p + 5, "http", 4) == 0);
      TEST_CHECK_EQ_INT(p[24], 0x69);
      TEST_CHECK_EQ_INT(p[25], 0x74);
    }
  }
  g_free(out);
  unlink(src);
  unlink(dst);
}

static void test_web_language_and_theme(void) {
  TEST_BEGIN("web sees system locale, theme and display preferences");
  static const struct {
    const char *lc_all;
    const char *gtk_theme;
    const char *enable_anim;
    const char *theme_name;
    const char *expected;
  } cases[] = {
      {"ja_JP.UTF-8", "Adwaita:dark", "false", "HighContrast",
       "ja-JP|ja-JP|ja-JP|dark|1|1|1|1"},
      {"zh_CN.UTF-8", "Adwaita:light", "true", "WhiteSur-Dark",
       "zh-CN|zh-CN|zh-CN|light|1|1|0|0"},
  };
  for (size_t i = 0; i < G_N_ELEMENTS(cases); i++) {
    pid_t pid = fork();
    if (pid < 0) {
      TEST_FAIL("fork failed");
      return;
    }
    if (pid == 0) {
      int rc = run_language_theme_case(cases[i].lc_all, cases[i].gtk_theme,
                                       cases[i].enable_anim,
                                       cases[i].theme_name, cases[i].expected);
      fflush(stdout);
      fflush(stderr);
      _exit(rc);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0)
      TEST_FAIL("language/theme case %zu failed", i);
  }
}

/* WPE presents directly into the wallpaper window, so the X11 window must
 * select pointer buttons and the web backend must forward them to the WPEView. */
static void send_x_motion(XWBackend *backend, Display *dpy, Window win, int x,
                          int y) {
  XEvent ev;
  memset(&ev, 0, sizeof(ev));
  ev.xmotion.type = MotionNotify;
  ev.xmotion.display = dpy;
  ev.xmotion.window = win;
  ev.xmotion.root = DefaultRootWindow(dpy);
  ev.xmotion.x = x;
  ev.xmotion.y = y;
  ev.xmotion.x_root = x;
  ev.xmotion.y_root = y;
  ev.xmotion.time = 1000;
  ev.xmotion.same_screen = True;
  TEST_CHECK_EQ_INT(backend->on_event(backend, &ev), 1);
}

static void send_x_button(XWBackend *backend, Display *dpy, Window win, int type,
                          unsigned int button, int x, int y) {
  XEvent ev;
  memset(&ev, 0, sizeof(ev));
  ev.xbutton.type = type;
  ev.xbutton.display = dpy;
  ev.xbutton.window = win;
  ev.xbutton.root = DefaultRootWindow(dpy);
  ev.xbutton.x = x;
  ev.xbutton.y = y;
  ev.xbutton.x_root = x;
  ev.xbutton.y_root = y;
  ev.xbutton.button = button;
  /* XButtonEvent.state is the state before the event: a release still carries
   * the released button's mask. */
  if (type == ButtonRelease && button == 1)
    ev.xbutton.state = Button1Mask;
  ev.xbutton.time = 1100;
  ev.xbutton.same_screen = True;
  TEST_CHECK_EQ_INT(backend->on_event(backend, &ev), 1);
}

static void test_web_pointer_events(void) {
  TEST_BEGIN("cursor move, click and wheel reach the web page");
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
  snprintf(cfg.name, sizeof(cfg.name), "webpointer");
  cfg.geom_x = 0;
  cfg.geom_y = 0;
  cfg.geom_w = 400;
  cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWindowAttributes attrs;
  XGetWindowAttributes(dpy, win->win, &attrs);
  TEST_CHECK((attrs.your_event_mask & ButtonPressMask) != 0);
  TEST_CHECK((attrs.your_event_mask & ButtonReleaseMask) != 0);
  TEST_CHECK((attrs.your_event_mask & PointerMotionMask) != 0);

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webdir";

  XWBackend backend = *xw_web_backend_new();
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (!view) {
    backend.destroy(&backend);
    xw_x11_destroy_window(win);
    return;
  }
  webkit_web_view_load_html(WEBKIT_WEB_VIEW(view),
      "<html><body><script>"
      "window.__ev=[];"
      "function r(s){window.__ev.push(s);document.title=window.__ev.join('|');}"
      "document.addEventListener('pointermove',function(e){"
      "if(!window.__mv){window.__mv=1;r('MOVE:'+Math.round(e.clientX)+','+Math.round(e.clientY));}});"
      "document.addEventListener('pointerdown',function(e){"
      "r('PD:'+e.button+':'+Math.round(e.clientX)+','+Math.round(e.clientY));});"
      "document.addEventListener('pointerup',function(e){"
      "r('PU:'+e.button+':'+Math.round(e.clientX)+','+Math.round(e.clientY));});"
      "document.addEventListener('click',function(e){"
      "r('CL:'+e.button+':'+Math.round(e.clientX)+','+Math.round(e.clientY));});"
      "document.addEventListener('wheel',function(e){"
      "r('WHEEL:'+Math.round(e.deltaY));});"
      "</script></body></html>", NULL);
  pump_gtk(dpy, 2);

  send_x_motion(&backend, dpy, win->win, 120, 90);
  pump_gtk(dpy, 1);
  const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
  TEST_CHECK(title != NULL && strstr(title, "MOVE:120,90") != NULL);

  send_x_button(&backend, dpy, win->win, ButtonPress, 1, 120, 90);
  pump_gtk(dpy, 1);
  title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
  TEST_CHECK(title != NULL && strstr(title, "PD:0:120,90") != NULL);

  send_x_button(&backend, dpy, win->win, ButtonRelease, 1, 120, 90);
  pump_gtk(dpy, 1);
  title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
  TEST_CHECK(title != NULL && strstr(title, "PU:0:120,90") != NULL);
  TEST_CHECK(title != NULL && strstr(title, "CL:0:120,90") != NULL);

  send_x_button(&backend, dpy, win->win, ButtonPress, 5, 120, 90);
  pump_gtk(dpy, 1);
  title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
  TEST_CHECK(title != NULL && strstr(title, "WHEEL:") != NULL);
  const char *wh = title ? strstr(title, "WHEEL:") : NULL;
  if (wh) {
    int dy = atoi(wh + 6);
    TEST_CHECK(dy > 0);
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* Web user properties: list comes from project.json general.properties,
 * set forwards through applyUserProperties and survives reloads. */
static void test_we_props_list_set(void) {
  TEST_BEGIN("web list-props/set-prop bridge works and survives reload");
  XWError err;
  memset(&err, 0, sizeof(err));
  isolate_props_state();
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "wepropset");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wepropset";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);

  pump_gtk(dpy, 6);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);

  /* list shows all three fixture properties with their default values */
  char lines[4096];
  memset(lines, 0, sizeof(lines));
  TEST_CHECK(backend.list_props != NULL);
  TEST_CHECK_EQ_INT(backend.list_props(&backend, lines, sizeof(lines), 0), 3);
  TEST_CHECK(strstr(lines, "bg\tcolor\t0 0 0") != NULL);
  TEST_CHECK(strstr(lines, "zoom\tslider\t100") != NULL);
  TEST_CHECK(strstr(lines, "note\ttext\thi") != NULL);

  /* unknown names are rejected */
  XWError serr;
  memset(&serr, 0, sizeof(serr));
  TEST_CHECK(backend.set_prop != NULL);
  TEST_CHECK_EQ_INT(backend.set_prop(&backend, "nope", "1", &serr), -1);

  /* set reaches the page through applyUserProperties ... */
  memset(&serr, 0, sizeof(serr));
  TEST_CHECK_EQ_INT(backend.set_prop(&backend, "zoom", "200", &serr), 0);
  pump_gtk(dpy, 3);
  const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
  TEST_CHECK(title != NULL && strstr(title, "\"zoom\":{\"value\":200}") != NULL);

  /* ... and shadows the default in list */
  memset(lines, 0, sizeof(lines));
  TEST_CHECK_EQ_INT(backend.list_props(&backend, lines, sizeof(lines), 0), 3);
  TEST_CHECK(strstr(lines, "zoom\tslider\t200") != NULL);

  /* reload replays the override after the defaults */
  webkit_web_view_reload(WEBKIT_WEB_VIEW(view));
  pump_gtk(dpy, 8);
  title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
  TEST_CHECK(title != NULL && strstr(title, "\"zoom\":{\"value\":200}") != NULL);

  /* hex colors normalize to the WE triple the page parses ... */
  memset(&serr, 0, sizeof(serr));
  TEST_CHECK_EQ_INT(backend.set_prop(&backend, "bg", "#00ff00", &serr), 0);
  pump_gtk(dpy, 3);
  title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
  TEST_CHECK(title != NULL &&
             strstr(title, "\"bg\":{\"value\":\"0.000000 1.000000 0.000000\"}") != NULL);

  /* ... and garbage fails loudly instead of being silently ignored */
  memset(&serr, 0, sizeof(serr));
  TEST_CHECK_EQ_INT(backend.set_prop(&backend, "bg", "green", &serr), -1);

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* --labels adds the localized project.json text as a fourth TSV column;
 * the default output stays three columns. */
static void test_we_props_labels(void) {
  TEST_BEGIN("--labels appends localized property labels");
  XWError err;
  Display *dpy = NULL;
  XWWindow *win = NULL;
  XWBackend backend;
  int inited = 0;
  char saved[64];
  const char *old;

  memset(&err, 0, sizeof(err));
  memset(&backend, 0, sizeof(backend));
  old = getenv("LC_ALL");
  if (old)
    snprintf(saved, sizeof(saved), "%s", old);
  else
    saved[0] = '\0';
  setenv("LC_ALL", "zh_CN.UTF-8", 1);
  isolate_props_state();

  dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    goto out;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "wepropslabels");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    goto out;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wepropset";

  XWBackend *tmpl = xw_web_backend_new();
  backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  inited = 1;
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 4);

  char lines[4096];
  memset(lines, 0, sizeof(lines));
  TEST_CHECK_EQ_INT(backend.list_props(&backend, lines, sizeof(lines), 0), 3);
  TEST_CHECK(strstr(lines, "bg\tcolor\t0 0 0\n") != NULL);
  TEST_CHECK(strstr(lines, "bg\tcolor\t0 0 0\t") == NULL);

  memset(lines, 0, sizeof(lines));
  TEST_CHECK_EQ_INT(backend.list_props(&backend, lines, sizeof(lines), 1), 3);
  TEST_CHECK(strstr(lines, "bg\tcolor\t0 0 0\t背景") != NULL);
  TEST_CHECK(strstr(lines, "zoom\tslider\t100\t缩放") != NULL);
  TEST_CHECK(strstr(lines, "note\ttext\thi\t备注") != NULL);

out:
  if (inited)
    backend.destroy(&backend);
  if (win)
    xw_x11_destroy_window(win);
  if (saved[0])
    setenv("LC_ALL", saved, 1);
  else
    unsetenv("LC_ALL");
}

/* A real wallpaper can define more than the old 256-property cap (the
 * animeflash project has 316). The parser must list all of them instead of
 * failing the whole file and returning zero properties. */
static void test_we_props_large_project(void) {
  TEST_BEGIN("project.json with more than 256 properties lists them all");
  char dir[256], path[512], cmd[1024];
  FILE *f;
  int i;
  XWError err;

  memset(&err, 0, sizeof(err));
  isolate_props_state();
  snprintf(dir, sizeof(dir), "/tmp/opencode/xw-many-%d", (int)getpid());
  snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s", dir, dir);
  (void)system(cmd);

  snprintf(path, sizeof(path), "%s/index.html", dir);
  f = fopen(path, "w");
  TEST_CHECK(f != NULL);
  if (!f)
    return;
  fputs("<html><body>many props</body></html>\n", f);
  fclose(f);

  snprintf(path, sizeof(path), "%s/project.json", dir);
  f = fopen(path, "w");
  TEST_CHECK(f != NULL);
  if (!f)
    return;
  fputs("{\"general\":{\"properties\":{", f);
  for (i = 0; i < 300; i++)
    fprintf(f, "%s\"p%d\":{\"type\":\"slider\",\"value\":%d}",
            i ? "," : "", i, i);
  fputs("}}}", f);
  fclose(f);

  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "wemany");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win) {
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    (void)system(cmd);
    return;
  }

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = dir;

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 4);

  char *lines = malloc(65536);
  TEST_CHECK(lines != NULL);
  if (lines) {
    memset(lines, 0, 65536);
    TEST_CHECK_EQ_INT(backend.list_props(&backend, lines, 65536, 0), 300);
    TEST_CHECK(strstr(lines, "p0\tslider\t0") != NULL);
    TEST_CHECK(strstr(lines, "p299\tslider\t299") != NULL);
    free(lines);
  }

  /* the last property is addressable too (the old list was empty) */
  XWError serr;
  memset(&serr, 0, sizeof(serr));
  TEST_CHECK_EQ_INT(backend.set_prop(&backend, "p299", "999", &serr), 0);

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
  snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
  (void)system(cmd);
}

/* Switching wallpapers must not leak overrides, but each wallpaper keeps
 * its own customization: A -> B shows B's default, B -> A restores A's. */
/* Reload to path and expect list_props to show want (one "name\ttype\tvalue"
 * line). */
static void reload_expect(XWBackend *b, const char *path, const char *want) {
  XWBackendOpt opt;
  XWError err;
  char lines[4096];
  memset(&err, 0, sizeof(err));
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = path;
  TEST_CHECK(b->reload != NULL);
  TEST_CHECK_EQ_INT(b->reload(b, &opt, &err), 0);
  memset(lines, 0, sizeof(lines));
  TEST_CHECK_EQ_INT(b->list_props(b, lines, sizeof(lines), 0), 3);
  TEST_CHECK(strstr(lines, want) != NULL);
}

static void test_we_props_switch_isolation(void) {
  TEST_BEGIN("switching web wallpaper isolates but remembers per-wallpaper overrides");
  XWError err;
  memset(&err, 0, sizeof(err));
  isolate_props_state();
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "wepropswitch");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wepropset";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);

  XWError serr;
  char lines[4096];

  /* override zoom on the first wallpaper */
  memset(&serr, 0, sizeof(serr));
  TEST_CHECK_EQ_INT(backend.set_prop(&backend, "zoom", "200", &serr), 0);
  memset(lines, 0, sizeof(lines));
  TEST_CHECK_EQ_INT(backend.list_props(&backend, lines, sizeof(lines), 0), 3);
  TEST_CHECK(strstr(lines, "zoom\tslider\t200") != NULL);

  /* same-wallpaper reload keeps the override */
  reload_expect(&backend, "tests/data/wepropset", "zoom\tslider\t200");

  /* switch to a different wallpaper with a same-named prop (default 50):
   * the stale 200 must not leak through */
  reload_expect(&backend, "tests/data/wepropset2", "zoom\tslider\t50");

  /* overrides work on the new wallpaper too ... */
  memset(&serr, 0, sizeof(serr));
  TEST_CHECK_EQ_INT(backend.set_prop(&backend, "zoom", "300", &serr), 0);
  memset(lines, 0, sizeof(lines));
  TEST_CHECK_EQ_INT(backend.list_props(&backend, lines, sizeof(lines), 0), 3);
  TEST_CHECK(strstr(lines, "zoom\tslider\t300") != NULL);

  /* ... but switching back restores that wallpaper's own override */
  reload_expect(&backend, "tests/data/wepropset", "zoom\tslider\t200");

  /* ... and switching forward again restores the other wallpaper's value */
  reload_expect(&backend, "tests/data/wepropset2", "zoom\tslider\t300");

  /* switching to a wallpaper without properties clears everything */
  memset(&serr, 0, sizeof(serr));
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webdir";
  TEST_CHECK_EQ_INT(backend.reload(&backend, &opt, &serr), 0);
  memset(lines, 0, sizeof(lines));
  TEST_CHECK(backend.list_props(&backend, lines, sizeof(lines), 0) <= 0);
  memset(&serr, 0, sizeof(serr));
  TEST_CHECK_EQ_INT(backend.set_prop(&backend, "zoom", "1", &serr), -1);

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

static void test_web_reload_isolates_context(void) {
  TEST_BEGIN("web reload rebuilds WebContext on wallpaper switch, reuses on same");
  XWError err;
  memset(&err, 0, sizeof(err));
  isolate_props_state();
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "wectxswitch");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wepropset";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 2);

  WebKitWebView *v0 = find_web_view();
  TEST_CHECK(v0 != NULL);
  WebKitWebContext *c0 = v0 ? webkit_web_view_get_context(WEBKIT_WEB_VIEW(v0)) : NULL;
  char d0[1024] = {0};
  if (v0) {
    WebKitWebsiteDataManager *m =
        webkit_network_session_get_website_data_manager(
            webkit_web_view_get_network_session(v0));
    const char *dd = m ? webkit_website_data_manager_get_base_data_directory(m) : NULL;
    if (dd)
      snprintf(d0, sizeof(d0), "%s", dd);
  }

  /* same-wallpaper reload reuses the view/context (cheap, keeps state) */
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wepropset";
  memset(&err, 0, sizeof(err));
  TEST_CHECK_EQ_INT(backend.reload(&backend, &opt, &err), 0);
  pump_gtk(dpy, 2);
  WebKitWebView *v1 = find_web_view();
  TEST_CHECK(v1 != NULL);
  WebKitWebContext *c1 = v1 ? webkit_web_view_get_context(WEBKIT_WEB_VIEW(v1)) : NULL;
  TEST_CHECK(v1 == v0);
  TEST_CHECK(c1 == c0);

  /* different wallpaper gets a fresh view on a fresh context with its own
   * data dir, so the old page's media/JS-heap/GPU state dies with it */
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wepropset2";
  memset(&err, 0, sizeof(err));
  TEST_CHECK_EQ_INT(backend.reload(&backend, &opt, &err), 0);
  pump_gtk(dpy, 2);
  WebKitWebView *v2 = find_web_view();
  TEST_CHECK(v2 != NULL);
  if (v2) {
    WebKitWebsiteDataManager *m =
        webkit_network_session_get_website_data_manager(
            webkit_web_view_get_network_session(v2));
    const char *dd = m ? webkit_website_data_manager_get_base_data_directory(m) : NULL;
    TEST_CHECK(dd != NULL && d0[0] && strcmp(dd, d0) != 0);
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

static void test_we_props_disk_and_clear(void) {
  TEST_BEGIN("web props survive destroy+init via disk, clear resets to default");
  XWError err;
  memset(&err, 0, sizeof(err));
  isolate_props_state();
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "wepropdisk");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wepropset";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);

  XWError serr;
  char lines[4096];
  memset(&serr, 0, sizeof(serr));
  TEST_CHECK_EQ_INT(backend.set_prop(&backend, "zoom", "200", &serr), 0);

  /* destroy persists to disk; drop memory to prove the disk path */
  backend.destroy(&backend);
  xw_web_cache_clear_for_tests();

  memset(&backend, 0, sizeof(backend));
  backend = *tmpl;
  memset(&err, 0, sizeof(err));
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  memset(lines, 0, sizeof(lines));
  TEST_CHECK_EQ_INT(backend.list_props(&backend, lines, sizeof(lines), 0), 3);
  TEST_CHECK(strstr(lines, "zoom\tslider\t200") != NULL);

  /* clear drops memory+disk and re-applies defaults to the live page */
  memset(&serr, 0, sizeof(serr));
  TEST_CHECK(backend.clear_props != NULL);
  TEST_CHECK_EQ_INT(backend.clear_props(&backend, &serr), 0);
  memset(lines, 0, sizeof(lines));
  TEST_CHECK_EQ_INT(backend.list_props(&backend, lines, sizeof(lines), 0), 3);
  TEST_CHECK(strstr(lines, "zoom\tslider\t100") != NULL);

  /* a fresh init after clear stays at the default (disk file gone) */
  backend.destroy(&backend);
  xw_web_cache_clear_for_tests();
  memset(&backend, 0, sizeof(backend));
  backend = *tmpl;
  memset(&err, 0, sizeof(err));
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  memset(lines, 0, sizeof(lines));
  TEST_CHECK_EQ_INT(backend.list_props(&backend, lines, sizeof(lines), 0), 3);
  TEST_CHECK(strstr(lines, "zoom\tslider\t100") != NULL);

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* Unity WebGL wallpapers fetch their .wasm/.data over HTTP and need real
 * response headers (Content-Type: application/wasm for streaming compile,
 * Content-Length for progress). file:// answers with empty headers and
 * Unity aborts with "both async and sync fetching of the wasm failed", so
 * dir mode must be served over the embedded localhost HTTP server. */
static void test_web_unity_wasm_headers(void) {
  TEST_BEGIN("dir wallpaper serves .wasm over http with proper headers");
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
  snprintf(cfg.name, sizeof(cfg.name), "webunity");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webunity";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);

  pump_gtk(dpy, 6);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    const char *uri = webkit_web_view_get_uri(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(uri != NULL && strncmp(uri, "http://127.0.0.1/", 16) == 0);
    const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK_EQ_STR(title ? title : "(null)",
                      "WASM:ct=application/wasm;len=8;bytes=8");
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* WE file properties carry local paths. An http-origin page cannot fetch
 * file:// or absolute-path values at all, so the daemon rewrites those to
 * localhost alias URLs on delivery while storage keeps the user's value.
 * The fixture default is relative (resolves against the document URL);
 * the override points outside the root (tests/data/red.png, 174 bytes vs
 * the 100-byte default pic.png). */
static void test_web_file_prop_aliased(void) {
  TEST_BEGIN("file property picks outside root load via alias URL");
  XWError err;
  memset(&err, 0, sizeof(err));
  isolate_props_state();
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "wefile");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wefileprops";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);

  pump_gtk(dpy, 6);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL && strstr(title, "FILE:ok:100:pic.png") != NULL);
  }

  {
    char *abs = realpath("tests/data/red.png", NULL);
    XWError serr;
    char lines[4096];
    TEST_CHECK(abs != NULL);
    if (abs) {
      memset(&serr, 0, sizeof(serr));
      TEST_CHECK_EQ_INT(backend.set_prop(&backend, "pic", abs, &serr), 0);
      pump_gtk(dpy, 6);
      const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
      TEST_CHECK(title != NULL && strstr(title, "FILE:ok:174:") != NULL);
      TEST_CHECK(title != NULL && strstr(title, "/_xw/file/") != NULL);
      /* storage keeps the user's path, not the alias URL */
      memset(lines, 0, sizeof(lines));
      TEST_CHECK_EQ_INT(backend.list_props(&backend, lines, sizeof(lines), 0), 2);
      TEST_CHECK(strstr(lines, abs) != NULL);
      free(abs);
    }
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* Stable loopback origin: destroy + re-init of the same dir must rebind
 * the saved port, so WebKit storage (Cache/IndexedDB/localStorage)
 * survives daemon restarts instead of orphaning per ephemeral port. */
static int uri_port(const char *uri) {
  int port = -1;
  if (uri && sscanf(uri, "http://127.0.0.1:%d/", &port) == 1)
    return port;
  return -1;
}

static void test_web_http_port_stable(void) {
  TEST_BEGIN("dir wallpaper rebinds its saved port across restarts");
  XWError err;
  memset(&err, 0, sizeof(err));
  isolate_props_state();
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "webport");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webunity";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  int p1 = -1, p2 = -1;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 3);
  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view)
    p1 = uri_port(webkit_web_view_get_uri(WEBKIT_WEB_VIEW(view)));
  TEST_CHECK(p1 > 0);
  backend.destroy(&backend);

  /* same dir re-init must come back on the same port. */
  memset(&backend, 0, sizeof(backend));
  backend = *tmpl;
  memset(&err, 0, sizeof(err));
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 3);
  view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view)
    p2 = uri_port(webkit_web_view_get_uri(WEBKIT_WEB_VIEW(view)));
  TEST_CHECK_EQ_INT(p2, p1);

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

static int port_in_ephemeral_range(int port) {
  FILE *f;
  int lo = 32768, hi = 60999;
  f = fopen("/proc/sys/net/ipv4/ip_local_port_range", "r");
  if (f) {
    if (fscanf(f, "%d %d", &lo, &hi) != 2) {
      lo = 32768;
      hi = 60999;
    }
    fclose(f);
  }
  return port >= lo && port <= hi;
}

/* Hold a loopback port so a daemon restart cannot rebind its saved origin,
 * the way an unrelated process (or a kernel-picked outbound connection) can. */
static int hold_port(int port) {
  int fd;
  int one = 1;
  struct sockaddr_in a;
  if (port <= 0)
    return -1;
  fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return -1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_port = htons((uint16_t)port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 ||
      listen(fd, 1) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

/* WebKit storage is per origin, and the origin contains the loopback port.
 * If that port is taken on restart the daemon must move to a new stable
 * port *and* carry the old origin's localStorage across, or the wallpaper
 * silently resets. */
static void test_web_storage_survives_port_conflict(void) {
  TEST_BEGIN("web storage migrates when the saved port is taken");
  XWError err;
  memset(&err, 0, sizeof(err));
  isolate_props_state();
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  /* Each run starts from a clean per-wallpaper data dir. */
  char *root = realpath("tests/data/weorigin", NULL);
  TEST_CHECK(root != NULL);
  if (!root)
    return;
  char *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, root, -1);
  char *datadir = g_build_filename(g_get_user_data_dir(), "xwallpaper",
                                   "web", sum, NULL);
  g_free(sum);
  {
    char cmd[1300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", datadir);
    (void)system(cmd);
  }
  g_free(datadir);
  /* Skip the unrelated file:// -> http migration so the first load already
   * speaks the http origin and the counter starts at 1. */
  xw_props_migrated_set(root);
  free(root);

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "weorigin");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/weorigin";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  int p1 = -1, p2 = -1, held = -1;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 4);
  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view)
    p1 = uri_port(webkit_web_view_get_uri(WEBKIT_WEB_VIEW(view)));
  TEST_CHECK(p1 > 0);
  TEST_CHECK(!port_in_ephemeral_range(p1));
  if (view) {
    char *v = run_js_sync(view, "localStorage.getItem('xw-persist')");
    TEST_CHECK_EQ_STR(v ? v : "(null)", "1");
    g_free(v);
  }
  backend.destroy(&backend);

  held = hold_port(p1);
  TEST_CHECK(held >= 0);

  memset(&backend, 0, sizeof(backend));
  backend = *tmpl;
  memset(&err, 0, sizeof(err));
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 4);
  view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view)
    p2 = uri_port(webkit_web_view_get_uri(WEBKIT_WEB_VIEW(view)));
  TEST_CHECK(p2 > 0 && p2 != p1);
  TEST_CHECK(!port_in_ephemeral_range(p2));

  if (view) {
    char *v = NULL;
    for (int i = 0; i < 20; i++) {
      pump_gtk(dpy, 1);
      v = run_js_sync(view, "localStorage.getItem('xw-persist')");
      if (v && strcmp(v, "2") == 0)
        break;
      g_free(v);
      v = NULL;
    }
    TEST_CHECK_EQ_STR(v ? v : "(null)", "2");
    g_free(v);

    /* Stored WE alias URLs point at the old origin; migration must retarget
     * them or a saved background image stays broken. */
    char want[64];
    snprintf(want, sizeof(want), "127.0.0.1:%d/", p2);
    v = run_js_sync(view, "localStorage.getItem('xw-url')");
    TEST_CHECK(v != NULL && strstr(v, want) != NULL);
    g_free(v);
  }

  backend.destroy(&backend);
  if (held >= 0)
    close(held);
  xw_x11_destroy_window(win);
}

/* One-shot file:// -> http localStorage migration: file-era keys seeded
 * over file:// must show up in the http page after start, exactly once. */
static const char *web_title_of(WebKitWebView *view) {
  return webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
}

static int web_wait_title(Display *dpy, WebKitWebView *view, const char *want,
                          int secs) {
  for (int i = 0; i < secs; i++) {
    pump_gtk(dpy, 1);
    const char *t = web_title_of(view);
    if (t && strstr(t, want) != NULL)
      return 0;
  }
  return -1;
}

static void test_web_migrate_file_storage(void) {
  TEST_BEGIN("file-era localStorage migrates to http origin once");
  XWError err;
  memset(&err, 0, sizeof(err));
  isolate_props_state();
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "wemig");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wemigrate";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (!view) {
    backend.destroy(&backend);
    xw_x11_destroy_window(win);
    return;
  }
  /* plant file-origin data, then start: migration must carry it over. */
  {
    char *abs = realpath("tests/data/wemigrate/seed.html", NULL);
    char *furi = NULL;
    TEST_CHECK(abs != NULL);
    if (abs) {
      char full[4096];
      snprintf(full, sizeof(full), "%s", abs);
      furi = g_filename_to_uri(full, NULL, NULL);
      free(abs);
    }
    TEST_CHECK(furi != NULL);
    if (furi) {
      webkit_web_view_load_uri(WEBKIT_WEB_VIEW(view), furi);
      g_free(furi);
    }
  }
  TEST_CHECK_EQ_INT(web_wait_title(dpy, view, "SEED:done", 10), 0);

  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  TEST_CHECK_EQ_INT(web_wait_title(dpy, view, "MIG:v1", 25), 0);

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* Unmuted programmatic playback must resolve on a wallpaper host: there
 * is no gesture path by design, so the daemon allows autoplay. The page
 * records the audio play() outcome plus both clocks in the title. */
static void test_web_media_autoplay(void) {
  TEST_BEGIN("unmuted audio play() resolves and advances");
  XWError err;
  memset(&err, 0, sizeof(err));
  isolate_props_state();
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  snprintf(cfg.name, sizeof(cfg.name), "webmedia");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webmedia";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    /* wait until the audio play() resolved and the video clock pinned
     * past 1s (no loop: it stays at 2.0 once ended, so no wrap flake). */
    int ok = 0;
    float vt = -1, at = -1;
    for (int i = 0; i < 25 && !ok; i++) {
      pump_gtk(dpy, 1);
      const char *t = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
      if (t && strstr(t, " a=ok:") != NULL &&
          sscanf(t, "MPLAY v=%f a=ok:%f", &vt, &at) == 2 && vt > 1.0f)
        ok = 1;
    }
    TEST_CHECK(ok);
    TEST_CHECK(vt > 1.0f);
    TEST_CHECK(at > 0.0f);
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* The view-level mute is a second kill switch that page JS cannot undo.
 * It used to be set on DPMS pause and only re-evaluated on the next pause,
 * so mute off after a lock/DPMS cycle fixed the shim but left the view
 * muted — sound came back only after switching wallpapers (fresh view). */
static void test_web_view_mute_follows_ctl(void) {
  TEST_BEGIN("mute off clears the view mute after a DPMS cycle");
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
  snprintf(cfg.name, sizeof(cfg.name), "webviewmute");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/webmedia";
  opt.mute = 1; /* restored muted */

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 4);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    TEST_CHECK(webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));
    /* lock screen: DPMS off then back on while the restore was muted */
    backend.set_paused(&backend, 1);
    pump_gtk(dpy, 1);
    TEST_CHECK(webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));
    backend.set_paused(&backend, 0);
    pump_gtk(dpy, 1);
    TEST_CHECK(webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));

    /* the user un-mutes: view must follow, no wallpaper switch needed */
    TEST_CHECK_EQ_INT(backend.control(&backend, "mute", "off", &ctl), 0);
    pump_gtk(dpy, 2);
    TEST_CHECK(!webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));

    /* and muting again must re-mute the view */
    TEST_CHECK_EQ_INT(backend.control(&backend, "mute", "on", &ctl), 0);
    pump_gtk(dpy, 2);
    TEST_CHECK(webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));
    TEST_CHECK_EQ_INT(backend.control(&backend, "mute", "off", &ctl), 0);
    pump_gtk(dpy, 2);
    TEST_CHECK(!webkit_web_view_get_is_muted(WEBKIT_WEB_VIEW(view)));
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* WE general properties + pause callbacks: the fixture echoes both into the
 * title (GEN:<fps|none>:<paused|none>). --fps is the number advertised to
 * pages; without it applyGeneralProperties must not fire. Pause covers both
 * the user control path and the DPMS freeze hook. */
static void test_we_general_and_paused(void) {
  TEST_BEGIN("web delivers general fps and pause state");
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
  snprintf(cfg.name, sizeof(cfg.name), "weevents");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/weevents";
  opt.fps = 24.0;

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 6);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (!view) {
    backend.destroy(&backend);
    xw_x11_destroy_window(win);
    return;
  }
  const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
  TEST_CHECK(title != NULL && strcmp(title, "GEN:24:false") == 0);

  XWError cerr;
  memset(&cerr, 0, sizeof(cerr));
  TEST_CHECK_EQ_INT(backend.control(&backend, "pause", "on", &cerr), 0);
  pump_gtk(dpy, 2);
  title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
  TEST_CHECK(title != NULL && strcmp(title, "GEN:24:true") == 0);

  memset(&cerr, 0, sizeof(cerr));
  TEST_CHECK_EQ_INT(backend.control(&backend, "pause", "off", &cerr), 0);
  pump_gtk(dpy, 2);
  title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
  TEST_CHECK(title != NULL && strcmp(title, "GEN:24:false") == 0);

  backend.set_paused(&backend, 1);
  pump_gtk(dpy, 2);
  title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
  TEST_CHECK(title != NULL && strcmp(title, "GEN:24:true") == 0);

  backend.set_paused(&backend, 0);
  pump_gtk(dpy, 2);
  title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
  TEST_CHECK(title != NULL && strcmp(title, "GEN:24:false") == 0);

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

static void test_we_general_fps_absent(void) {
  TEST_BEGIN("web skips applyGeneralProperties without --fps");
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
  snprintf(cfg.name, sizeof(cfg.name), "weevents2");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/weevents";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 6);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL && strcmp(title, "GEN:none:false") == 0);
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* WE directory property, ondemand mode: the page asks for a random file and
 * must receive a loadable URL on this wallpaper's localhost server. */
static void test_we_dir_ondemand(void) {
  TEST_BEGIN("ondemand directory property serves random files");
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
  snprintf(cfg.name, sizeof(cfg.name), "wedirprops");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wedirprops";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 6);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL &&
               strncmp(title, "RAND:http://127.0.0.1:", 21) == 0);
    TEST_CHECK(title != NULL && strstr(title, "/_xw/dir/") != NULL);
    TEST_CHECK(title != NULL &&
               (strstr(title, "one.png") != NULL ||
                strstr(title, "two.png") != NULL));

    /* a second request keeps working */
    g_free(run_js_sync(view, "window.__rq()"));
    pump_gtk(dpy, 3);
    title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL && strstr(title, "/_xw/dir/") != NULL);

    /* a directory that no longer exists yields an empty callback */
    XWError serr;
    memset(&serr, 0, sizeof(serr));
    TEST_CHECK_EQ_INT(backend.set_prop(&backend, "pics", "/no/such/dir",
                                       &serr), 0);
    pump_gtk(dpy, 3);
    g_free(run_js_sync(view, "window.__rq()"));
    pump_gtk(dpy, 3);
    title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL && strcmp(title, "RAND:EMPTY") == 0);

    /* unknown property names are ignored, not crashed on */
    g_free(run_js_sync(view,
        "window.wallpaperRequestRandomFileForProperty('nope', show)"));
    pump_gtk(dpy, 2);
    title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL && strcmp(title, "RAND:EMPTY") == 0);
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* WE directory property, fetchall mode: the page receives the whole file
 * list on load and diffs on --set-property. */
static void test_we_dir_fetchall(void) {
  TEST_BEGIN("fetchall directory property delivers added/removed diffs");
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
  snprintf(cfg.name, sizeof(cfg.name), "wedirfetch");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wedirfetch";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 6);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL && strcmp(title, "EV:A:pics:2") == 0);

    char *url = run_js_sync(view, "window.__url");
    TEST_CHECK(url != NULL &&
               strncmp(url, "http://127.0.0.1:", 17) == 0 &&
               strstr(url, "/_xw/dir/") != NULL);
    g_free(url);

    /* a directory with one image: removed old two, added the new one */
    char tmpl[] = "/tmp/opencode/xwfetch-XXXXXX";
    TEST_CHECK(mkdtemp(tmpl) != NULL);
    {
      char one[600];
      FILE *f;
      snprintf(one, sizeof(one), "%s/x.png", tmpl);
      f = fopen(one, "w");
      TEST_CHECK(f != NULL);
      if (f) {
        fputs("x", f);
        fclose(f);
      }
    }
    XWError serr;
    memset(&serr, 0, sizeof(serr));
    TEST_CHECK_EQ_INT(backend.set_prop(&backend, "pics", tmpl, &serr), 0);
    pump_gtk(dpy, 4);
    title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL &&
               strcmp(title, "EV:A:pics:2|R:pics:2|A:pics:1") == 0);

    /* missing directory: only removals, no dead links */
    memset(&serr, 0, sizeof(serr));
    TEST_CHECK_EQ_INT(backend.set_prop(&backend, "pics", "/no/such/dir",
                                       &serr), 0);
    pump_gtk(dpy, 4);
    title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL &&
               strcmp(title, "EV:A:pics:2|R:pics:2|A:pics:1|R:pics:1") == 0);

    {
      char one[600];
      snprintf(one, sizeof(one), "%s/x.png", tmpl);
      unlink(one);
      rmdir(tmpl);
    }
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* project.json is untrusted workshop content: an absolute directory default
 * must not be mounted until the user sets it explicitly. */
static void test_we_dir_default_external(void) {
  TEST_BEGIN("absolute project.json directory waits for --set-property");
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
  snprintf(cfg.name, sizeof(cfg.name), "weabsfetch");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wediraws";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 6);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL && strcmp(title, "EV:none") == 0);

    char tmpl[] = "/tmp/opencode/xwabs-XXXXXX";
    TEST_CHECK(mkdtemp(tmpl) != NULL);
    {
      char one[600];
      FILE *f;
      snprintf(one, sizeof(one), "%s/x.png", tmpl);
      f = fopen(one, "w");
      TEST_CHECK(f != NULL);
      if (f) {
        fputs("x", f);
        fclose(f);
      }
    }
    XWError serr;
    memset(&serr, 0, sizeof(serr));
    TEST_CHECK_EQ_INT(backend.set_prop(&backend, "pics", tmpl, &serr), 0);
    pump_gtk(dpy, 4);
    title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL && strcmp(title, "EV:A:pics:1") == 0);

    {
      char one[600];
      snprintf(one, sizeof(one), "%s/x.png", tmpl);
      unlink(one);
      rmdir(tmpl);
    }
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* Combo overrides must carry the selected option's display label, because
 * overrides bypass the page's own project.json fetch. */
static void test_we_combo_text(void) {
  TEST_BEGIN("combo override delivers value and text");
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
  snprintf(cfg.name, sizeof(cfg.name), "wecombos");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wecombos";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 6);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    XWError serr;
    memset(&serr, 0, sizeof(serr));
    TEST_CHECK_EQ_INT(backend.set_prop(&backend, "bgm", "1", &serr), 0);
    pump_gtk(dpy, 3);
    const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL &&
               strstr(title, "\"bgm\":{\"value\":\"1\",\"text\":\"Rain\"}") !=
                   NULL);
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* Undefined WE globals must not break wallpapers that touch them. We expose
 * wallpaperReady and a no-op wpPlugins.led; window.cue stays undefined, like
 * WE without iCUE. */
static void test_we_stub_globals(void) {
  TEST_BEGIN("WE stub globals exist without faking plugins");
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
  snprintf(cfg.name, sizeof(cfg.name), "weapi");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/weapi";

  XWBackend *tmpl = xw_web_backend_new();
  XWBackend backend = *tmpl;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);
  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 6);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL &&
               strcmp(title, "API:function:object:function:undefined:true") ==
                   0);
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
}

/* --set-property can arrive before the page finishes loading. The state it
 * writes must not be mistaken for "already delivered": a new document always
 * gets the full list. */
static void test_we_dir_fetchall_before_load(void) {
  TEST_BEGIN("fetchall initial list survives early --set-property");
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
  snprintf(cfg.name, sizeof(cfg.name), "wedirfetch2");
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  char tmpl[] = "/tmp/opencode/xwearly-XXXXXX";
  TEST_CHECK(mkdtemp(tmpl) != NULL);
  {
    char one[600];
    FILE *f;
    snprintf(one, sizeof(one), "%s/x.png", tmpl);
    f = fopen(one, "w");
    TEST_CHECK(f != NULL);
    if (f) {
      fputs("x", f);
      fclose(f);
    }
  }

  XWBackendOpt opt;
  memset(&opt, 0, sizeof(opt));
  opt.type = XW_BACKEND_WEB;
  opt.path = "tests/data/wedirfetch";

  XWBackend *tmpl_b = xw_web_backend_new();
  XWBackend backend = *tmpl_b;
  TEST_CHECK_EQ_INT(backend.init(&backend, win, &opt, &err), 0);

  /* before start(): no document has loaded yet */
  XWError serr;
  memset(&serr, 0, sizeof(serr));
  TEST_CHECK_EQ_INT(backend.set_prop(&backend, "pics", tmpl, &serr), 0);

  TEST_CHECK_EQ_INT(backend.start(&backend), 0);
  pump_gtk(dpy, 6);

  WebKitWebView *view = find_web_view();
  TEST_CHECK(view != NULL);
  if (view) {
    const char *title = webkit_web_view_get_title(WEBKIT_WEB_VIEW(view));
    TEST_CHECK(title != NULL && strcmp(title, "EV:A:pics:1") == 0);
  }

  backend.destroy(&backend);
  xw_x11_destroy_window(win);
  {
    char one[600];
    snprintf(one, sizeof(one), "%s/x.png", tmpl);
    unlink(one);
    rmdir(tmpl);
  }
}

int main(void) {
  isolate_web_user_dirs();
  TEST_SUITE("web backend (Xvfb)");
  test_web_origin_patch_port_collision();
  test_web_language_and_theme();
  test_web_live_xsettings_theme();
  test_web_live_settings_ini_theme();
  test_web_live_gsettings_theme();
  test_web_no_accel_policy();
  test_web_gst_playbin3_pinned();
  test_web_paints();
  test_web_unity_wasm_headers();
  test_web_file_prop_aliased();
  test_web_http_port_stable();
  test_web_storage_survives_port_conflict();
  test_web_migrate_file_storage();
  test_web_media_autoplay();
  test_web_view_mute_follows_ctl();
  test_context_menu_blocked();
  test_wallpaper_noninteractive();
  test_storage_persistent();
  test_we_properties_delivered();
  test_we_props_list_set();
  test_we_props_labels();
  test_we_props_large_project();
  test_we_props_switch_isolation();
  test_web_reload_isolates_context();
  test_we_props_disk_and_clear();
  test_audio_control();
  test_keys_not_swallowed();
  test_we_general_and_paused();
  test_we_general_fps_absent();
  test_we_dir_ondemand();
  test_we_dir_fetchall();
  test_we_dir_default_external();
  test_we_combo_text();
  test_we_stub_globals();
  test_we_dir_fetchall_before_load();
  test_web_pointer_events();
  TEST_SUMMARY();
}
