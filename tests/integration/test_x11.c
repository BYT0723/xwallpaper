/* Integration test for the x11 module, run under Xvfb.
 * Verifies: display opens, geometry resolves, desktop-type window is created
 * with the right size and props, and destruction is clean. */

#include <fcntl.h>
#include <unistd.h>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <string.h>

#include "../harness.h"
#include "../../src/cli.h"
#include "../../src/x11.h"

static void test_open_display(void) {
  TEST_BEGIN("opens display and lists outputs");
  XWError err;
  memset(&err, 0, sizeof(err));
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;
  xw_x11_list_outputs(dpy, stdout);
}

static void test_resolve_primary(void) {
  TEST_BEGIN("resolves primary output geometry");
  XWError err;
  memset(&err, 0, sizeof(err));
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_PRIMARY;

  int x = -1, y = -1;
  unsigned int w = 0, h = 0;
  char name[XW_OUTPUT_NAME_LEN] = {0};
  TEST_CHECK_EQ_INT(xw_x11_resolve_geometry(dpy, &cfg, &x, &y, &w, &h, name), 0);
  TEST_CHECK(w > 0 && h > 0);
  TEST_CHECK(name[0] != '\0');
}

static void test_resolve_geometry_override(void) {
  TEST_BEGIN("geometry override wins over output");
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
  cfg.geom_x = 50;
  cfg.geom_y = 60;
  cfg.geom_w = 800;
  cfg.geom_h = 600;

  int x = -1, y = -1;
  unsigned int w = 0, h = 0;
  TEST_CHECK_EQ_INT(xw_x11_resolve_geometry(dpy, &cfg, &x, &y, &w, &h, NULL), 0);
  TEST_CHECK_EQ_INT(x, 50);
  TEST_CHECK_EQ_INT(y, 60);
  TEST_CHECK_EQ_INT(w, 800);
  TEST_CHECK_EQ_INT(h, 600);
}

static void test_create_window(void) {
  TEST_BEGIN("creates desktop-type window at geometry");
  XWError err;
  memset(&err, 0, sizeof(err));
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_PRIMARY;
  cfg.below = 1;
  cfg.sticky = 1;
  cfg.opacity = 1.0;

  int x, y;
  unsigned int w, h;
  char name[XW_OUTPUT_NAME_LEN] = {0};
  if (xw_x11_resolve_geometry(dpy, &cfg, &x, &y, &w, &h, name) != 0) {
    TEST_FAIL("cannot resolve primary geometry");
    return;
  }

  XWWindow *win = xw_x11_create_window(dpy, &cfg, x, y, w, h, &err);
  TEST_CHECK(win != NULL);
  if (!win)
    return;

  /* verify window props */
  XWindowAttributes attr;
  TEST_CHECK(XGetWindowAttributes(dpy, win->win, &attr) != 0);
  TEST_CHECK_EQ_INT((int)attr.width, (int)w);
  TEST_CHECK_EQ_INT((int)attr.height, (int)h);
  TEST_CHECK(attr.override_redirect != 0);

  /* verify _NET_WM_WINDOW_TYPE == DESKTOP */
  Atom type;
  int fmt;
  unsigned long nitems, bytes;
  unsigned char *buf = NULL;
  Atom desktop = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
  Atom wtype = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
  int ok = XGetWindowProperty(dpy, win->win, wtype, 0, 1, False, XA_ATOM,
                              &type, &fmt, &nitems, &bytes, &buf) == Success &&
           type == XA_ATOM && nitems > 0 &&
           *(Atom *)buf == desktop;
  if (buf)
    XFree(buf);
  TEST_CHECK(ok);

  xw_x11_destroy_window(win);
  XSync(dpy, False);
}

/* Regression test: the second wallpaper window must be a sibling of the
 * first (under root), never a child of it. Otherwise the second window is
 * hidden inside the first. (Was caused by find_desktop_layer matching our
 * own DESKTOP-type window.) */
static void test_two_windows_siblings(void) {
  TEST_BEGIN("two wallpaper windows are siblings, not nested");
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
  cfg.geom_x = 0; cfg.geom_y = 0; cfg.geom_w = 400; cfg.geom_h = 300;

  XWWindow *w1 = xw_x11_create_window(dpy, &cfg, 0, 0, 400, 300, &err);
  TEST_CHECK(w1 != NULL);
  cfg.geom_x = 500;
  XWWindow *w2 = xw_x11_create_window(dpy, &cfg, 500, 0, 400, 300, &err);
  TEST_CHECK(w2 != NULL);
  if (!w1 || !w2) {
    if (w1) xw_x11_destroy_window(w1);
    if (w2) xw_x11_destroy_window(w2);
    return;
  }
  XSync(dpy, False);

  Window troot, parent1, parent2, *children = NULL;
  unsigned int n = 0;
  TEST_CHECK(XQueryTree(dpy, w1->win, &troot, &parent1, &children, &n) != 0);
  TEST_CHECK(XQueryTree(dpy, w2->win, &troot, &parent2, &children, &n) != 0);
  TEST_CHECK_EQ_INT((int)parent1, (int)parent2);
  if (children)
    XFree(children);

  xw_x11_destroy_window(w1);
  xw_x11_destroy_window(w2);
  XSync(dpy, False);
}

/* libmpv closes fd 0 whenever stdin is not a tty, so a display opened after
 * mpv ran used to land on fd 0 and die on mpv's next close(): "X connection
 * broken" and exit(1), or a SIGSEGV in the daemon. The display must never sit
 * on fd 0-2. */
static void test_display_avoids_low_fds(void) {
  TEST_BEGIN("display connection never lands on fd 0-2");
  XWError err;
  memset(&err, 0, sizeof(err));

  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;
  xw_x11_close_display(dpy);

  close(0);
  for (int i = 0; i < 2; i++) {
    dpy = xw_x11_open_display(&err);
    TEST_CHECK(dpy != NULL);
    if (!dpy)
      break;
    TEST_CHECK(ConnectionNumber(dpy) >= 3);
    xw_x11_close_display(dpy);
  }

  /* leave stdin usable for whatever runs next */
  int devnull = open("/dev/null", O_RDWR);
  if (devnull >= 0) {
    dup2(devnull, 0);
    if (devnull != 0)
      close(devnull);
  }
}

/* A window listed by XQueryTree can disappear before its properties are
 * queried. The stale child must not hit the default Xlib error handler. */
static Display *stale_dpy;
static Window stale_client;
static int stale_destroyed;

static int destroy_stale_after_call(Display *dpy) {
  if (!stale_destroyed && dpy == stale_dpy) {
    stale_destroyed = 1;
    if (stale_client)
      XDestroyWindow(stale_dpy, stale_client);
    XSync(stale_dpy, False);
  }
  return 0;
}

static void test_create_window_ignores_vanished_child(void) {
  TEST_BEGIN("window creation ignores root children destroyed mid-scan");
  XWError err;
  memset(&err, 0, sizeof(err));
  Display *dpy = xw_x11_open_display(&err);
  TEST_CHECK(dpy != NULL);
  if (!dpy)
    return;

  stale_dpy = dpy;
  stale_destroyed = 0;
  stale_client = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 16,
                                     16, 0, 0, 0);
  XClassHint ch = {"stale", "stale"};
  XSetClassHint(dpy, stale_client, &ch);
  XSync(dpy, False);

  XWConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = XW_TARGET_GEOM;
  cfg.have_geom = 1;
  cfg.geom_x = 0;
  cfg.geom_y = 0;
  cfg.geom_w = 200;
  cfg.geom_h = 150;
  int (*old_after)(Display *) =
      XSetAfterFunction(dpy, destroy_stale_after_call);
  XWWindow *win = xw_x11_create_window(dpy, &cfg, 0, 0, 200, 150, &err);
  XSetAfterFunction(dpy, old_after);
  TEST_CHECK_EQ_INT(stale_destroyed, 1);
  TEST_CHECK(win != NULL);
  if (win)
    xw_x11_destroy_window(win);
  if (!stale_destroyed)
    XDestroyWindow(dpy, stale_client);
  stale_client = 0;
  stale_dpy = NULL;
  XSync(dpy, False);
}

int main(void) {
  TEST_SUITE("x11 integration (Xvfb)");
  test_open_display();
  test_resolve_primary();
  test_resolve_geometry_override();
  test_create_window();
  test_two_windows_siblings();
  test_display_avoids_low_fds();
  test_create_window_ignores_vanished_child();
  TEST_SUMMARY();
}
