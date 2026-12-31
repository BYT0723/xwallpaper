#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xpresent.h>
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wpe/webkit.h>
#include <wpe/wpe-platform.h>

#include "../../src/web_wpe_platform.h"

#define DRM_XRGB8888 0x34325258u
#define DRM_ARGB8888 0x34325241u

static int damage_validate_cases(void) {
  xcb_rectangle_t out[8];
  WPERectangle r[6];
  if (xw_wpe_damage_normalize(NULL, 1, 320, 240, out, 8) != 0)
    return 0;
  if (xw_wpe_damage_normalize((WPERectangle[]){{0, 0, 10, 10}}, 0, 320, 240,
                              out, 8) != 0)
    return 0;
  if (xw_wpe_damage_normalize((WPERectangle[]){{0, 0, 10, 10}}, 1, 0, 240,
                              out, 8) != 0)
    return 0;
  if (xw_wpe_damage_normalize((WPERectangle[]){{0, 0, 10, 10}}, 1, 320, -1,
                              out, 8) != 0)
    return 0;

  r[0] = (WPERectangle){0, 0, 0, 10};
  r[1] = (WPERectangle){0, 0, 10, 0};
  r[2] = (WPERectangle){0, 0, -5, 10};
  r[3] = (WPERectangle){0, 0, 10, -5};
  r[4] = (WPERectangle){320, 0, 10, 10};
  r[5] = (WPERectangle){-10, 0, 5, 10};
  if (xw_wpe_damage_normalize(r, 6, 320, 240, out, 8) != 0)
    return 0;

  r[0] = (WPERectangle){0, 240, 10, 10};
  r[1] = (WPERectangle){0, -10, 10, 5};
  r[2] = (WPERectangle){400, 400, 10, 10};
  if (xw_wpe_damage_normalize(r, 3, 320, 240, out, 8) != 0)
    return 0;

  r[0] = (WPERectangle){-10, -20, 50, 40};
  if (xw_wpe_damage_normalize(r, 1, 320, 240, out, 8) != 1 ||
      out[0].x != 0 || out[0].y != 0 || out[0].width != 40 ||
      out[0].height != 20)
    return 0;

  r[0] = (WPERectangle){300, 220, 100, 100};
  if (xw_wpe_damage_normalize(r, 1, 320, 240, out, 8) != 1 ||
      out[0].x != 300 || out[0].y != 220 || out[0].width != 20 ||
      out[0].height != 20)
    return 0;

  r[0] = (WPERectangle){-5, 10, 20, 30};
  r[1] = (WPERectangle){100, 100, 0, 5};
  r[2] = (WPERectangle){310, 230, 50, 50};
  if (xw_wpe_damage_normalize(r, 3, 320, 240, out, 8) != 2 ||
      out[0].x != 0 || out[0].y != 10 || out[0].width != 15 ||
      out[0].height != 30 || out[1].x != 310 || out[1].y != 230 ||
      out[1].width != 10 || out[1].height != 10)
    return 0;
  if (xw_wpe_damage_normalize(r, 3, 320, 240, out, 1) != 1)
    return 0;

  r[0] = (WPERectangle){200, 100, INT_MAX, INT_MAX};
  r[1] = (WPERectangle){INT_MAX, INT_MAX, INT_MAX, INT_MAX};
  r[2] = (WPERectangle){INT_MIN, INT_MIN, INT_MAX, INT_MAX};
  if (xw_wpe_damage_normalize(r, 3, 320, 240, out, 8) != 1 ||
      out[0].x != 200 || out[0].y != 100 || out[0].width != 120 ||
      out[0].height != 140)
    return 0;

  r[0] = (WPERectangle){0, 0, 320, 240};
  if (xw_wpe_damage_normalize(r, 1, 320, 240, out, 8) != 1 ||
      out[0].x != 0 || out[0].y != 0 || out[0].width != 320 ||
      out[0].height != 240)
    return 0;
  return 1;
}

static int direct_validate_cases(void) {
  int depth = 0, bpp = 0;
  if (xw_wpe_dri3_map_format(DRM_XRGB8888, 0, &depth, &bpp) != 0 ||
      depth != 24 || bpp != 32)
    return 0;
  if (xw_wpe_dri3_map_format(DRM_ARGB8888, 1, &depth, &bpp) != 0 ||
      depth != 32 || bpp != 32)
    return 0;
  if (xw_wpe_dri3_map_format(DRM_ARGB8888, 0, &depth, &bpp) == 0)
    return 0;
  if (xw_wpe_dri3_map_format(DRM_XRGB8888, 1, &depth, &bpp) == 0)
    return 0;
  if (xw_wpe_dri3_map_format(0x34324258u, 0, &depth, &bpp) == 0)
    return 0;

  int fds[4] = {3, 4, 5, 6};
  uint32_t strides[4] = {1280, 1280, 1280, 1280};
  uint32_t offsets[4] = {0, 0, 0, 0};
  if (xw_wpe_dri3_validate_layout(320, 200, 1, fds, strides, offsets) != 0)
    return 0;
  if (xw_wpe_dri3_validate_layout(320, 200, 4, fds, strides, offsets) != 0)
    return 0;
  strides[1] = 512;
  offsets[1] = 393216;
  if (xw_wpe_dri3_validate_layout(320, 200, 2, fds, strides, offsets) != 0)
    return 0;
  strides[1] = 1280;
  offsets[1] = 0;
  if (xw_wpe_dri3_validate_layout(0, 200, 1, fds, strides, offsets) == 0)
    return 0;
  if (xw_wpe_dri3_validate_layout(320, 0, 1, fds, strides, offsets) == 0)
    return 0;
  if (xw_wpe_dri3_validate_layout(65536, 200, 1, fds, strides, offsets) == 0)
    return 0;
  if (xw_wpe_dri3_validate_layout(320, 200, 0, fds, strides, offsets) == 0)
    return 0;
  if (xw_wpe_dri3_validate_layout(320, 200, 5, fds, strides, offsets) == 0)
    return 0;
  fds[0] = -1;
  if (xw_wpe_dri3_validate_layout(320, 200, 1, fds, strides, offsets) == 0)
    return 0;
  fds[0] = 3;
  strides[0] = 1279;
  if (xw_wpe_dri3_validate_layout(320, 200, 1, fds, strides, offsets) == 0)
    return 0;
  strides[0] = 0;
  if (xw_wpe_dri3_validate_layout(320, 200, 1, fds, strides, offsets) == 0)
    return 0;
  return 1;
}

static int present_event_case(Display *dpy, int screen, Window win,
                             XWWpeDisplay *display) {
  int opcode = 0, event_base = 0, error_base = 0;
  if (!XPresentQueryExtension(dpy, &opcode, &event_base, &error_base))
    return 1;
  int complete_ok = xw_wpe_display_present_complete_ok(display);
  Pixmap pixmap =
      XCreatePixmap(dpy, win, 16, 16, (unsigned)DefaultDepth(dpy, screen));
  XPresentPixmap(dpy, win, pixmap, 777, None, None, 0, 0, None, None, None,
                 PresentOptionNone, 0, 0, 0, NULL, 0);
  XSync(dpy, False);
  int got_complete = 0, got_idle = 0;
  gint64 deadline = g_get_monotonic_time() + 1000000;
  while ((!got_idle || (complete_ok && !got_complete)) &&
         g_get_monotonic_time() < deadline) {
    while (XPending(dpy) > 0) {
      XEvent ev;
      XNextEvent(dpy, &ev);
      int handled = xw_wpe_display_handle_xevent(display, &ev);
      if (handled && ev.type == GenericEvent) {
        if (ev.xcookie.evtype == PresentCompleteNotify)
          got_complete = 1;
        else if (ev.xcookie.evtype == PresentIdleNotify)
          got_idle = 1;
      }
    }
    if (!got_idle || (complete_ok && !got_complete))
      g_usleep(1000);
  }
  XFreePixmap(dpy, pixmap);
  XSync(dpy, False);
  if (!got_idle ||
      (complete_ok &&
       (!got_complete || !xw_wpe_display_have_complete_msc(display)))) {
    fprintf(stderr,
            "Present Complete/Idle events were not handled (complete=%d "
            "idle=%d msc=%d)\n",
            got_complete, got_idle,
            xw_wpe_display_have_complete_msc(display));
    return 0;
  }
  return 1;
}

static void pump_events(Display *dpy, XWWpeDisplay *display) {
  while (XPending(dpy) > 0) {
    XEvent ev;
    XNextEvent(dpy, &ev);
    xw_wpe_display_handle_xevent(display, &ev);
  }
}

static int open_fd_count(void) {
  DIR *d = opendir("/proc/self/fd");
  if (!d)
    return -1;
  int count = 0;
  struct dirent *ent;
  while ((ent = readdir(d))) {
    if (ent->d_name[0] != '.')
      count++;
  }
  closedir(d);
  return count;
}

static int lifecycle_case(void) {
  unsetenv("XW_WEB_DISABLE_DRI3");
  Display *dpy = XOpenDisplay(NULL);
  if (!dpy) {
    fprintf(stderr, "no X display\n");
    return 1;
  }
  int screen = DefaultScreen(dpy);
  Window root = RootWindow(dpy, screen);
  Window win = XCreateSimpleWindow(dpy, root, 0, 0, 320, 240, 0,
                                   BlackPixel(dpy, screen),
                                   BlackPixel(dpy, screen));
  XMapWindow(dpy, win);
  XSync(dpy, False);

  XWWindow xw = {0};
  xw.dpy = dpy;
  xw.root = root;
  xw.win = win;
  xw.screen = screen;
  xw.width = 320;
  xw.height = 240;
  xw.visual = DefaultVisual(dpy, screen);

  int baseline = -1;
  int last_fds = -1;
  int last_pending = -1;
  int last_direct = -1;
  int ok = 1;
  for (int cycle = 0; cycle < 3; cycle++) {
    XWWpeDisplay *display = xw_wpe_display_new(&xw, 320, 240, 0);
    if (!display) {
      fprintf(stderr, "lifecycle display failed\n");
      ok = 0;
      break;
    }
    WPEView *view = wpe_view_new(WPE_DISPLAY(display));
    if (view) {
      wpe_view_map(view);
      xw_wpe_display_test_queue_ready_frames(display, view, 2);
    }
    xw_wpe_display_drain(display);
    last_pending = xw_wpe_display_pending_frames(display);
    last_direct = xw_wpe_display_direct_frames(display);
    if (view)
      g_object_unref(view);
    g_object_unref(display);
    XSync(dpy, False);
    int fds = open_fd_count();
    if (cycle == 0)
      baseline = fds;
    else if (fds != baseline) {
      fprintf(stderr, "fd leak after lifecycle cycle %d: %d != %d\n", cycle,
              fds, baseline);
      ok = 0;
    }
    last_fds = fds;
    if (!view || last_pending != 0) {
      fprintf(stderr, "lifecycle teardown left pending=%d\n", last_pending);
      ok = 0;
    }
  }
  printf("case lifecycle: pending=%d direct=%d fds=%d baseline=%d\n",
         last_pending, last_direct, last_fds, baseline);
  XDestroyWindow(dpy, win);
  XSync(dpy, False);
  XCloseDisplay(dpy);
  return ok ? 0 : 1;
}

static int submit_guard_case(void) {
  unsetenv("XW_WEB_DISABLE_DRI3");
  Display *dpy = XOpenDisplay(NULL);
  if (!dpy) {
    fprintf(stderr, "no X display\n");
    return 1;
  }
  int screen = DefaultScreen(dpy);
  Window root = RootWindow(dpy, screen);
  Window win = XCreateSimpleWindow(dpy, root, 0, 0, 320, 240, 0,
                                   BlackPixel(dpy, screen),
                                   BlackPixel(dpy, screen));
  XMapWindow(dpy, win);
  XSync(dpy, False);

  XWWindow xw = {0};
  xw.dpy = dpy;
  xw.root = root;
  xw.win = win;
  xw.screen = screen;
  xw.width = 320;
  xw.height = 240;
  xw.visual = DefaultVisual(dpy, screen);

  XWWpeDisplay *display = xw_wpe_display_new(&xw, 320, 240, 0);
  if (!display) {
    fprintf(stderr, "platform display failed\n");
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 1;
  }
  WPEView *view = wpe_view_new(WPE_DISPLAY(display));
  if (view) {
    wpe_view_map(view);
    xw_wpe_display_test_fail_next_present(display);
    xw_wpe_display_test_queue_ready_frames(display, view, 2);
  }
  int pending = xw_wpe_display_pending_frames(display);
  xw_wpe_display_drain(display);
  int direct = xw_wpe_display_direct_frames(display);
  const char *fallback = xw_wpe_display_fallback_reason(display);
  printf("case guard: pending=%d direct=%d fallback=%s\n", pending, direct,
         fallback ? fallback : "-");
  int ok = view && pending == 0 && direct == 0 && fallback &&
           strstr(fallback, "Present submission failed");
  if (view)
    g_object_unref(view);
  g_object_unref(display);
  XDestroyWindow(dpy, win);
  XSync(dpy, False);
  XCloseDisplay(dpy);
  return ok ? 0 : 1;
}

static int pacing_case(void) {
  unsetenv("XW_WEB_DISABLE_DRI3");
  Display *dpy = XOpenDisplay(NULL);
  if (!dpy) {
    fprintf(stderr, "no X display\n");
    return 1;
  }
  int screen = DefaultScreen(dpy);
  Window root = RootWindow(dpy, screen);
  Window win = XCreateSimpleWindow(dpy, root, 0, 0, 320, 240, 0,
                                   BlackPixel(dpy, screen),
                                   BlackPixel(dpy, screen));
  XMapWindow(dpy, win);
  XSync(dpy, False);

  XWWindow xw = {0};
  xw.dpy = dpy;
  xw.root = root;
  xw.win = win;
  xw.screen = screen;
  xw.width = 320;
  xw.height = 240;
  xw.visual = DefaultVisual(dpy, screen);

  XWWpeDisplay *display = xw_wpe_display_new(&xw, 320, 240, 0);
  if (!display) {
    fprintf(stderr, "platform display failed\n");
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 1;
  }
  WPEView *view = wpe_view_new(WPE_DISPLAY(display));
  if (!view) {
    g_object_unref(display);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 1;
  }
  wpe_view_map(view);
  int ok = 1;
  if (!xw_wpe_display_present_complete_ok(display)) {
    fprintf(stderr, "pacing complete selection unavailable\n");
    ok = 0;
  }
  if (xw_wpe_display_test_queue_damage_frame(display, view, 10, 20, 30, 40) !=
      0) {
    fprintf(stderr, "failed to queue partial frame A\n");
    ok = 0;
  }
  int expect_partial = xw_wpe_display_xfixes_ok(display) ? 0 : 1;
  if (xw_wpe_display_pending_frames(display) != 1 ||
      xw_wpe_display_submitted_frames(display) != 1 ||
      xw_wpe_display_superseded_frames(display) != 0 ||
      xw_wpe_display_last_target_msc(display) != 0 ||
      xw_wpe_display_last_present_full(display) != expect_partial) {
    fprintf(stderr,
            "pacing A state wrong: pending=%d submitted=%d superseded=%d "
            "target=%llu full=%d\n",
            xw_wpe_display_pending_frames(display),
            xw_wpe_display_submitted_frames(display),
            xw_wpe_display_superseded_frames(display),
            (unsigned long long)xw_wpe_display_last_target_msc(display),
            xw_wpe_display_last_present_full(display));
    ok = 0;
  }
  uint32_t serial_a = xw_wpe_display_last_submitted_serial(display);
  if (!serial_a) {
    fprintf(stderr, "pacing A was not submitted\n");
    ok = 0;
  }
  if (!xw_wpe_display_handle_present_complete(
          display, win, serial_a, 500, PresentCompleteKindPixmap)) {
    fprintf(stderr, "complete handler rejected matching window\n");
    ok = 0;
  }
  if (!xw_wpe_display_have_complete_msc(display) ||
      xw_wpe_display_last_complete_msc(display) != 500 ||
      xw_wpe_display_pending_frames(display) != 1 ||
      xw_wpe_display_submitted_frames(display) != 1) {
    fprintf(stderr, "complete A state wrong\n");
    ok = 0;
  }
  if (xw_wpe_display_test_queue_damage_frame(display, view, 50, 60, 20, 20) !=
      0) {
    fprintf(stderr, "failed to queue partial frame B\n");
    ok = 0;
  }
  uint32_t serial_b = xw_wpe_display_last_submitted_serial(display);
  if (xw_wpe_display_pending_frames(display) != 2 ||
      xw_wpe_display_submitted_frames(display) != 2 ||
      xw_wpe_display_superseded_frames(display) != 0 ||
      xw_wpe_display_last_target_msc(display) != 501 ||
      xw_wpe_display_last_present_full(display) != expect_partial ||
      serial_b == serial_a) {
    fprintf(stderr,
            "pacing B state wrong: pending=%d submitted=%d superseded=%d "
            "target=%llu full=%d serial=%u/%u\n",
            xw_wpe_display_pending_frames(display),
            xw_wpe_display_submitted_frames(display),
            xw_wpe_display_superseded_frames(display),
            (unsigned long long)xw_wpe_display_last_target_msc(display),
            xw_wpe_display_last_present_full(display), serial_a, serial_b);
    ok = 0;
  }
  if (xw_wpe_display_test_queue_damage_frame(display, view, 70, 80, 10, 10) !=
      0) {
    fprintf(stderr, "failed to queue partial frame C\n");
    ok = 0;
  }
  if (xw_wpe_display_pending_frames(display) != 3 ||
      xw_wpe_display_submitted_frames(display) != 2 ||
      xw_wpe_display_superseded_frames(display) != 0 ||
      xw_wpe_display_last_submitted_serial(display) != serial_b) {
    fprintf(stderr, "pacing C state wrong: pending=%d submitted=%d "
                    "superseded=%d\n",
            xw_wpe_display_pending_frames(display),
            xw_wpe_display_submitted_frames(display),
            xw_wpe_display_superseded_frames(display));
    ok = 0;
  }
  if (xw_wpe_display_test_queue_damage_frame(display, view, 5, 5, 10, 10) !=
      0) {
    fprintf(stderr, "failed to queue partial frame D\n");
    ok = 0;
  }
  if (xw_wpe_display_pending_frames(display) != 3 ||
      xw_wpe_display_submitted_frames(display) != 2 ||
      xw_wpe_display_superseded_frames(display) != 1 ||
      xw_wpe_display_last_submitted_serial(display) != serial_b) {
    fprintf(stderr, "pacing D state wrong: pending=%d submitted=%d "
                    "superseded=%d\n",
            xw_wpe_display_pending_frames(display),
            xw_wpe_display_submitted_frames(display),
            xw_wpe_display_superseded_frames(display));
    ok = 0;
  }
  if (!xw_wpe_display_handle_present_idle(display, win, serial_a)) {
    fprintf(stderr, "idle handler rejected matching window\n");
    ok = 0;
  }
  if (xw_wpe_display_direct_frames(display) != 1 ||
      xw_wpe_display_pending_frames(display) != 2 ||
      xw_wpe_display_submitted_frames(display) != 1 ||
      xw_wpe_display_last_submitted_serial(display) != serial_b ||
      xw_wpe_display_last_target_msc(display) != 501) {
    fprintf(stderr,
            "pacing after idle A wrong: direct=%d pending=%d submitted=%d "
            "target=%llu serial=%u/%u\n",
            xw_wpe_display_direct_frames(display),
            xw_wpe_display_pending_frames(display),
            xw_wpe_display_submitted_frames(display),
            (unsigned long long)xw_wpe_display_last_target_msc(display),
            serial_b, xw_wpe_display_last_submitted_serial(display));
    ok = 0;
  }
  if (!xw_wpe_display_handle_present_complete(
          display, win, serial_b, 501, PresentCompleteKindPixmap)) {
    fprintf(stderr, "complete handler rejected frame B\n");
    ok = 0;
  }
  uint32_t serial_d = xw_wpe_display_last_submitted_serial(display);
  if (xw_wpe_display_direct_frames(display) != 1 ||
      xw_wpe_display_pending_frames(display) != 2 ||
      xw_wpe_display_submitted_frames(display) != 2 ||
      xw_wpe_display_last_target_msc(display) != 502 ||
      xw_wpe_display_last_present_full(display) != 1 ||
      serial_d == serial_b) {
    fprintf(stderr,
            "pacing after complete B wrong: direct=%d pending=%d submitted=%d "
            "target=%llu full=%d serial=%u/%u\n",
            xw_wpe_display_direct_frames(display),
            xw_wpe_display_pending_frames(display),
            xw_wpe_display_submitted_frames(display),
            (unsigned long long)xw_wpe_display_last_target_msc(display),
            xw_wpe_display_last_present_full(display), serial_b, serial_d);
    ok = 0;
  }
  if (!xw_wpe_display_handle_present_idle(display, win, serial_b)) {
    fprintf(stderr, "idle handler rejected frame B\n");
    ok = 0;
  }
  if (xw_wpe_display_direct_frames(display) != 2 ||
      xw_wpe_display_pending_frames(display) != 1 ||
      xw_wpe_display_submitted_frames(display) != 1) {
    fprintf(stderr, "pacing after idle B wrong\n");
    ok = 0;
  }
  if (!xw_wpe_display_handle_present_idle(display, win, serial_d)) {
    fprintf(stderr, "idle handler rejected frame D\n");
    ok = 0;
  }
  if (xw_wpe_display_direct_frames(display) != 3 ||
      xw_wpe_display_pending_frames(display) != 0 ||
      xw_wpe_display_submitted_frames(display) != 0) {
    fprintf(stderr, "pacing final state wrong: direct=%d pending=%d "
                    "submitted=%d\n",
            xw_wpe_display_direct_frames(display),
            xw_wpe_display_pending_frames(display),
            xw_wpe_display_submitted_frames(display));
    ok = 0;
  }
  printf("case pacing: pending=%d direct=%d submitted=%d superseded=%d "
         "target_msc=%llu full=%d\n",
         xw_wpe_display_pending_frames(display),
         xw_wpe_display_direct_frames(display),
         xw_wpe_display_submitted_frames(display),
         xw_wpe_display_superseded_frames(display),
         (unsigned long long)xw_wpe_display_last_target_msc(display),
         xw_wpe_display_last_present_full(display));
  xw_wpe_display_drain(display);
  if (xw_wpe_display_pending_frames(display) != 0)
    ok = 0;
  g_object_unref(view);
  g_object_unref(display);
  XDestroyWindow(dpy, win);
  XSync(dpy, False);
  XCloseDisplay(dpy);
  return ok ? 0 : 1;
}

static int complete_fallback_case(void) {
  unsetenv("XW_WEB_DISABLE_DRI3");
  Display *dpy = XOpenDisplay(NULL);
  if (!dpy) {
    fprintf(stderr, "no X display\n");
    return 1;
  }
  int screen = DefaultScreen(dpy);
  Window root = RootWindow(dpy, screen);
  Window win = XCreateSimpleWindow(dpy, root, 0, 0, 320, 240, 0,
                                   BlackPixel(dpy, screen),
                                   BlackPixel(dpy, screen));
  XMapWindow(dpy, win);
  XSync(dpy, False);

  XWWindow xw = {0};
  xw.dpy = dpy;
  xw.root = root;
  xw.win = win;
  xw.screen = screen;
  xw.width = 320;
  xw.height = 240;
  xw.visual = DefaultVisual(dpy, screen);

  xw_wpe_display_test_fail_complete_select();
  XWWpeDisplay *display = xw_wpe_display_new(&xw, 320, 240, 0);
  if (!display) {
    fprintf(stderr, "platform display failed\n");
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 1;
  }
  int ok = !xw_wpe_display_present_complete_ok(display);
  if (xw_wpe_display_handle_present_complete(
          display, win, 123, 4242, PresentCompleteKindPixmap) != 1)
    ok = 0;
  if (xw_wpe_display_have_complete_msc(display))
    ok = 0;
  printf("case complete-fallback: complete_ok=%d\n",
         xw_wpe_display_present_complete_ok(display));
  xw_wpe_display_drain(display);
  g_object_unref(display);
  XDestroyWindow(dpy, win);
  XSync(dpy, False);
  XCloseDisplay(dpy);
  return ok ? 0 : 1;
}

static int run_case(int no_accel, int expect_dma, int disable_dri3, int fault) {
  if (disable_dri3)
    setenv("XW_WEB_DISABLE_DRI3", "1", 1);
  else
    unsetenv("XW_WEB_DISABLE_DRI3");
  Display *dpy = XOpenDisplay(NULL);
  if (!dpy) {
    fprintf(stderr, "no X display\n");
    return 1;
  }
  int screen = DefaultScreen(dpy);
  Window root = RootWindow(dpy, screen);
  Window win = XCreateSimpleWindow(dpy, root, 0, 0, 320, 240, 0,
                                   BlackPixel(dpy, screen),
                                   BlackPixel(dpy, screen));
  XMapWindow(dpy, win);
  XSync(dpy, False);

  XWWindow xw = {0};
  xw.dpy = dpy;
  xw.root = root;
  xw.win = win;
  xw.screen = screen;
  xw.width = 320;
  xw.height = 240;
  xw.visual = DefaultVisual(dpy, screen);

  XWWpeDisplay *display = xw_wpe_display_new(&xw, 320, 240, no_accel);
  if (!display) {
    fprintf(stderr, "platform display failed\n");
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 1;
  }
  int explicit_sync = wpe_display_use_explicit_sync(WPE_DISPLAY(display));
  int opcode = 0, event = 0, xerr = 0;
  int have_dri3 = XQueryExtension(dpy, "DRI3", &opcode, &event, &xerr);
  int have_present =
      XQueryExtension(dpy, "Present", &opcode, &event, &xerr);
  int pixel_required =
      !(disable_dri3 && have_dri3 && have_present) && fault == 0;
  int present_ok = (no_accel || disable_dri3)
                       ? 1
                       : present_event_case(dpy, screen, win, display);
  if (fault == 1)
    xw_wpe_display_test_fail_next_present(display);
  else if (fault == 2)
    xw_wpe_display_test_stall_next_render_fence(display);
  else if (fault == 3)
    xw_wpe_display_test_fail_next_pixmap(display);

  GError *error = NULL;
  char *uri =
      g_filename_to_uri(g_canonicalize_filename("tests/data/page.html", NULL),
                        NULL, &error);
  if (!uri) {
    fprintf(stderr, "uri error: %s\n", error->message);
    g_clear_error(&error);
    g_object_unref(display);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 1;
  }

  GObject *webview = g_object_new(WEBKIT_TYPE_WEB_VIEW, "display",
                                  WPE_DISPLAY(display), NULL);
  WebKitWebView *wv = WEBKIT_WEB_VIEW(webview);
  wpe_view_map(WPE_VIEW(webkit_web_view_get_wpe_view(wv)));
  webkit_web_view_load_uri(wv, uri);
  g_free(uri);

  unsigned long pixel = 0;
  int ok = 0;
  int reloaded = 0;
  for (int i = 0; i < 400; i++) {
    while (g_main_context_iteration(NULL, FALSE))
      ;
    pump_events(dpy, display);
    XSync(dpy, False);
    XImage *img = XGetImage(dpy, win, 5, 5, 1, 1, AllPlanes, ZPixmap);
    pixel = img ? XGetPixel(img, 0, 0) : 0;
    if (img)
      XDestroyImage(img);
    if (fault && !reloaded && xw_wpe_display_fallback_reason(display) &&
        xw_wpe_display_direct_frames(display) == 0 &&
        xw_wpe_display_egl_frames(display) == 0) {
      webkit_web_view_reload(wv);
      reloaded = 1;
    }
    if (xw_wpe_display_frames(display) > 0 &&
        (!pixel_required || pixel == 0x006699) &&
        (!fault || xw_wpe_display_egl_frames(display) >= 1)) {
      ok = 1;
      break;
    }
    g_usleep(10000);
  }
  if (!present_ok)
    ok = 0;
  int frames = xw_wpe_display_frames(display);
  int dma = xw_wpe_display_dma_frames(display);
  int shm = xw_wpe_display_shm_frames(display);
  int direct = xw_wpe_display_direct_frames(display);
  int egl = xw_wpe_display_egl_frames(display);
  int timeouts = xw_wpe_display_present_timeouts(display);
  const char *fallback = xw_wpe_display_fallback_reason(display);
  int explicit_wait = xw_wpe_display_explicit_wait_frames(display);
  int explicit_release = xw_wpe_display_explicit_release_frames(display);
  const char *case_name = no_accel ? "shm" : "dma";
  const char *suffix = disable_dri3   ? "-no-dri3"
                       : fault == 1   ? "-present-fail"
                       : fault == 2   ? "-fence-timeout"
                       : fault == 3   ? "-pixmap-fail"
                                      : "";
  printf("case %s%s: frames=%d dma=%d shm=%d direct=%d egl=%d timeouts=%d "
         "dri3=%d present=%d explicit=%d wait_fences=%d release_fences=%d "
         "fallback=%s pixel=%06lx\n",
         case_name, suffix, frames, dma, shm, direct, egl, timeouts,
         have_dri3, have_present, explicit_sync, explicit_wait, explicit_release,
         fallback ? fallback : "-", pixel);
  if (!ok || frames < 1) {
    fprintf(stderr, "render failed\n");
    g_object_unref(webview);
    g_object_unref(display);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 1;
  }
  if ((!have_dri3 || !have_present || no_accel) && direct != 0) {
    fprintf(stderr, "direct path active when unavailable or --no-accel\n");
    ok = 0;
  }
  if (explicit_sync &&
      (!have_dri3 || !have_present || no_accel || disable_dri3)) {
    fprintf(stderr, "explicit sync advertised without direct path\n");
    ok = 0;
  }
  if (!explicit_sync && !no_accel && !disable_dri3 && have_dri3 &&
      have_present) {
    fprintf(stderr, "explicit sync not advertised for direct path\n");
    ok = 0;
  }
  if (explicit_sync && direct > 0 &&
      (explicit_wait < 1 || explicit_release < 1)) {
    fprintf(stderr, "explicit sync fences were not used\n");
    ok = 0;
  }
  if (direct + egl != dma) {
    fprintf(stderr, "DMA frame counters do not add up: direct=%d egl=%d "
                    "dma=%d\n",
            direct, egl, dma);
    ok = 0;
  }
  if (disable_dri3 && direct != 0) {
    fprintf(stderr, "direct path active despite XW_WEB_DISABLE_DRI3\n");
    ok = 0;
  }
  if (disable_dri3 && (!fallback || !strstr(fallback, "XW_WEB_DISABLE_DRI3"))) {
    fprintf(stderr, "missing disable fallback reason: %s\n",
            fallback ? fallback : "(null)");
    ok = 0;
  }
  if (disable_dri3 && egl < 1) {
    fprintf(stderr, "disabled direct path did not use EGL fallback\n");
    ok = 0;
  }
  if (pixel_required && pixel != 0x006699) {
    fprintf(stderr, "unexpected rendered pixel: %06lx\n", pixel);
    ok = 0;
  }
  if (no_accel && egl != 0) {
    fprintf(stderr, "no-accel unexpectedly used EGL frames\n");
    ok = 0;
  }
  int expected_timeouts = fault == 2 ? 1 : 0;
  if (timeouts != expected_timeouts) {
    fprintf(stderr, "unexpected Present timeouts: %d (expected %d)\n",
            timeouts, expected_timeouts);
    ok = 0;
  }
  if (fault) {
    if (direct != 0) {
      fprintf(stderr, "fault case kept direct frames active: %d\n", direct);
      ok = 0;
    }
    if (egl < 1) {
      fprintf(stderr, "fault case did not fall back to EGL\n");
      ok = 0;
    }
    const char *want = fault == 1   ? "Present submission failed"
                       : fault == 2 ? "render fence timeout"
                                    : "DRI3 pixmap rejected";
    if (!fallback || !strstr(fallback, want)) {
      fprintf(stderr, "missing fault fallback reason (%s): %s\n", want,
              fallback ? fallback : "(null)");
      ok = 0;
    }
  }
  if (expect_dma) {
    if (dma < 1 || shm != 0) {
      fprintf(stderr, "expected DMA-BUF frames only\n");
      ok = 0;
    }
  } else if (shm < 1 || dma != 0) {
    fprintf(stderr, "expected SHM frames only\n");
    ok = 0;
  }

  WPEView *wpe_view = webkit_web_view_get_wpe_view(wv);
  XResizeWindow(dpy, win, 240, 200);
  xw_wpe_display_resize(display, 240, 200);
  for (int i = 0; i < 20; i++) {
    while (g_main_context_iteration(NULL, FALSE))
      ;
    pump_events(dpy, display);
    g_usleep(10000);
  }
  if (!wpe_view || wpe_view_get_width(wpe_view) != 240 ||
      wpe_view_get_height(wpe_view) != 200) {
    fprintf(stderr, "resize did not reach WPE view\n");
    ok = 0;
  }
  for (int cycle = 0; cycle < 2; cycle++) {
    xw_wpe_display_set_visible(display, 0);
    if (xw_wpe_display_visible(display) != 0) {
      fprintf(stderr, "hide failed\n");
      ok = 0;
    }
    xw_wpe_display_set_visible(display, 1);
    if (!xw_wpe_display_visible(display)) {
      fprintf(stderr, "show failed\n");
      ok = 0;
    }
    for (int i = 0; i < 20; i++) {
      while (g_main_context_iteration(NULL, FALSE))
        ;
      pump_events(dpy, display);
      g_usleep(10000);
    }
  }

  xw_wpe_display_drain(display);
  if (xw_wpe_display_pending_frames(display) != 0) {
    fprintf(stderr, "pending frames remain after drain\n");
    ok = 0;
  }
  g_object_unref(webview);
  g_object_unref(display);
  XDestroyWindow(dpy, win);
  XSync(dpy, False);
  XCloseDisplay(dpy);
  return ok ? 0 : 1;
}

int main(void) {
  if (!damage_validate_cases()) {
    fprintf(stderr, "damage rectangle normalization failed\n");
    return 1;
  }
  if (!direct_validate_cases()) {
    fprintf(stderr, "direct format/layout validation failed\n");
    return 1;
  }
  int have_direct = 0;
  Display *probe = XOpenDisplay(NULL);
  if (probe) {
    int opcode = 0, event = 0, error = 0;
    have_direct = XQueryExtension(probe, "DRI3", &opcode, &event, &error) &&
                  XQueryExtension(probe, "Present", &opcode, &event, &error);
    XCloseDisplay(probe);
  }
  int cases[6][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 1, 1, 0},
                     {0, 1, 0, 1}, {0, 1, 0, 2}, {0, 1, 0, 3}};
  int ncases = have_direct ? 6 : 3;
  for (int i = 0; i < ncases; i++) {
    pid_t pid = fork();
    if (pid < 0) {
      perror("fork");
      return 1;
    }
    if (pid == 0) {
      int rc = run_case(cases[i][0], cases[i][1], cases[i][2], cases[i][3]);
      fflush(stdout);
      fflush(stderr);
      _exit(rc);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0)
      return 1;
  }
  pid_t lpid = fork();
  if (lpid < 0)
    return 1;
  if (lpid == 0) {
    int rc = lifecycle_case();
    fflush(stdout);
    fflush(stderr);
    _exit(rc);
  }
  int lstatus = 0;
  if (waitpid(lpid, &lstatus, 0) < 0 || !WIFEXITED(lstatus) ||
      WEXITSTATUS(lstatus) != 0)
    return 1;
  if (have_direct) {
    pid_t ppid = fork();
    if (ppid < 0)
      return 1;
    if (ppid == 0) {
      int rc = pacing_case();
      fflush(stdout);
      fflush(stderr);
      _exit(rc);
    }
    int pstatus = 0;
    if (waitpid(ppid, &pstatus, 0) < 0 || !WIFEXITED(pstatus) ||
        WEXITSTATUS(pstatus) != 0)
      return 1;
    pid_t gpid = fork();
    if (gpid < 0)
      return 1;
    if (gpid == 0) {
      int rc = submit_guard_case();
      fflush(stdout);
      fflush(stderr);
      _exit(rc);
    }
    int gstatus = 0;
    if (waitpid(gpid, &gstatus, 0) < 0 || !WIFEXITED(gstatus) ||
        WEXITSTATUS(gstatus) != 0)
      return 1;
  }
  pid_t cfpid = fork();
  if (cfpid < 0)
    return 1;
  if (cfpid == 0) {
    int rc = complete_fallback_case();
    fflush(stdout);
    fflush(stderr);
    _exit(rc);
  }
  int cfstatus = 0;
  if (waitpid(cfpid, &cfstatus, 0) < 0 || !WIFEXITED(cfstatus) ||
      WEXITSTATUS(cfstatus) != 0)
    return 1;
  return 0;
}
