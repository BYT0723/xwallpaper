#include "web_wpe_platform_internal.h"

#include <X11/Xlib-xcb.h>
#include <X11/extensions/Xpresent.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xcb/dri3.h>
#include <xcb/present.h>
#include <xcb/sync.h>
#include <xcb/xfixes.h>

#define XW_FOURCC(a, b, c, d)                                               \
  ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) |                 \
   ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))
#define XW_DRM_FORMAT_XRGB8888 XW_FOURCC('X', 'R', '2', '4')
#define XW_DRM_FORMAT_ARGB8888 XW_FOURCC('A', 'R', '2', '4')

static int test_fail_complete_select;

typedef struct XWPendingFrame XWPendingFrame;
struct XWPendingFrame {
  struct XWPendingFrame *next;
  WPEView *view;
  WPEBuffer *buffer;
  xcb_pixmap_t pixmap;
  xcb_xfixes_region_t region;
  int force_full;
  xcb_sync_fence_t fence;
  uint32_t serial;
  int render_fd;
  guint render_source;
  guint render_timeout_source;
  int render_ready;
  int submitted;
  int complete;
  int width;
  int height;
};

int xw_wpe_dri3_map_format(uint32_t drm_format, int window_argb, int *depth,
                           int *bpp) {
  if (!depth || !bpp)
    return -1;
  if (!window_argb && drm_format == XW_DRM_FORMAT_XRGB8888) {
    *depth = 24;
    *bpp = 32;
    return 0;
  }
  if (window_argb && drm_format == XW_DRM_FORMAT_ARGB8888) {
    *depth = 32;
    *bpp = 32;
    return 0;
  }
  return -1;
}

int xw_wpe_dri3_validate_layout(int width, int height, int n_planes,
                                const int *fds, const uint32_t *strides,
                                const uint32_t *offsets) {
  if (width <= 0 || height <= 0 || width > UINT16_MAX ||
      height > UINT16_MAX || n_planes < 1 || n_planes > 4 || !fds ||
      !strides || !offsets)
    return -1;
  (void)offsets;
  if (fds[0] < 0 || strides[0] == 0 ||
      strides[0] < (uint32_t)width * 4u)
    return -1;
  for (int i = 1; i < n_planes; i++) {
    if (fds[i] < 0 || strides[i] == 0)
      return -1;
  }
  return 0;
}

guint xw_wpe_damage_normalize(const WPERectangle *damage_rects,
                              guint n_damage_rects, int window_width,
                              int window_height, xcb_rectangle_t *out,
                              guint out_cap) {
  if (!damage_rects || !out || n_damage_rects == 0 || window_width <= 0 ||
      window_height <= 0 || out_cap == 0)
    return 0;
  guint count = 0;
  for (guint i = 0; i < n_damage_rects && count < out_cap; i++) {
    const WPERectangle *r = &damage_rects[i];
    if (r->width <= 0 || r->height <= 0)
      continue;
    int64_t x0 = r->x;
    int64_t y0 = r->y;
    int64_t x1 = x0 + (int64_t)r->width;
    int64_t y1 = y0 + (int64_t)r->height;
    if (x0 < 0)
      x0 = 0;
    if (y0 < 0)
      y0 = 0;
    if (x1 > window_width)
      x1 = window_width;
    if (y1 > window_height)
      y1 = window_height;
    if (x1 <= x0 || y1 <= y0)
      continue;
    int64_t w = x1 - x0;
    int64_t h = y1 - y0;
    if (x0 > INT16_MAX || y0 > INT16_MAX || w > UINT16_MAX ||
        h > UINT16_MAX)
      return 0;
    out[count].x = (int16_t)x0;
    out[count].y = (int16_t)y0;
    out[count].width = (uint16_t)w;
    out[count].height = (uint16_t)h;
    count++;
  }
  return count;
}

static void xw_wpe_dri3_fail(XWWpeDisplay *display, const char *reason) {
  if (!display->fallback_reason)
    display->fallback_reason = reason;
}

static void xw_wpe_note_fallback(XWWpeDisplay *display, const char *reason) {
  if (!display || display->fallback_logged)
    return;
  display->fallback_logged = 1;
  if (!display->fallback_reason)
    display->fallback_reason = reason;
  g_message("WPE web: falling back to EGL/SHM presentation (%s)", reason);
}

static WPEDRMDevice *xw_wpe_drm_new(void) {
  GDir *dir = g_dir_open("/dev/dri", 0, NULL);
  if (!dir)
    return NULL;
  char *card = NULL;
  char *render = NULL;
  const char *name;
  while ((name = g_dir_read_name(dir))) {
    if (!render && g_str_has_prefix(name, "renderD"))
      render = g_build_filename("/dev/dri", name, NULL);
    else if (!card && g_str_has_prefix(name, "card"))
      card = g_build_filename("/dev/dri", name, NULL);
  }
  g_dir_close(dir);
  WPEDRMDevice *dev = NULL;
  if (render)
    dev = wpe_drm_device_new(card, render);
  g_free(card);
  g_free(render);
  return dev;
}

static int xw_wpe_dri3_init(XWWpeDisplay *self) {
  if (!self->win || !self->win->dpy || self->no_accel)
    return 0;
  const char *disable = getenv("XW_WEB_DISABLE_DRI3");
  if (disable && *disable && strcmp(disable, "0") != 0) {
    xw_wpe_dri3_fail(self, "disabled by XW_WEB_DISABLE_DRI3");
    return 0;
  }
  Display *dpy = self->win->dpy;
  int present_opcode = 0, present_event = 0, present_error = 0;
  if (!XPresentQueryExtension(dpy, &present_opcode, &present_event,
                              &present_error)) {
    xw_wpe_dri3_fail(self, "Present extension unavailable");
    return 0;
  }
  int present_major = 0, present_minor = 0;
  if (!XPresentQueryVersion(dpy, &present_major, &present_minor) ||
      present_major < 1) {
    xw_wpe_dri3_fail(self, "Present version unsupported");
    return 0;
  }
  self->present_opcode = present_opcode;
  XID eid = 0;
  if (!test_fail_complete_select) {
    eid = XPresentSelectInput(dpy, self->win->win,
                              PresentIdleNotifyMask |
                                  PresentCompleteNotifyMask);
    if (eid)
      self->present_complete_ok = 1;
  }
  test_fail_complete_select = 0;
  if (!eid) {
    eid = XPresentSelectInput(dpy, self->win->win, PresentIdleNotifyMask);
    self->present_complete_ok = 0;
  }
  self->present_eid = eid;
  if (!self->present_eid) {
    xw_wpe_dri3_fail(self, "Present input selection failed");
    return 0;
  }
  int opcode = 0, event = 0, error = 0;
  if (!XQueryExtension(dpy, "DRI3", &opcode, &event, &error)) {
    xw_wpe_dri3_fail(self, "DRI3 extension unavailable");
    return 0;
  }
  xcb_connection_t *c = XGetXCBConnection(dpy);
  if (!c) {
    xw_wpe_dri3_fail(self, "XCB connection unavailable");
    return 0;
  }
  xcb_generic_error_t *err = NULL;
  xcb_dri3_query_version_reply_t *dr = xcb_dri3_query_version_reply(
      c, xcb_dri3_query_version(c, 1, 4), &err);
  if (!dr) {
    free(err);
    xw_wpe_dri3_fail(self, "DRI3 version query failed");
    return 0;
  }
  int ok = dr->major_version > 1 ||
           (dr->major_version == 1 && dr->minor_version >= 2);
  free(dr);
  if (!ok) {
    xw_wpe_dri3_fail(self, "DRI3 version below 1.2");
    return 0;
  }
  self->xcb = c;
  self->direct_ok = 1;
  xcb_generic_error_t *xerr = NULL;
  xcb_xfixes_query_version_reply_t *xf =
      xcb_xfixes_query_version_reply(
          c, xcb_xfixes_query_version(c, 1, 0), &xerr);
  if (xf && xf->major_version >= 1)
    self->xfixes_ok = 1;
  free(xf);
  free(xerr);
  return 1;
}

static int xw_wpe_wait_fd(int fd, int timeout_ms) {
  struct pollfd pfd = {.fd = fd, .events = POLLIN};
  int r;
  do {
    r = poll(&pfd, 1, timeout_ms);
  } while (r < 0 && errno == EINTR);
  return r > 0 ? 0 : -1;
}

static int xw_wpe_wait_sync_fence(xcb_connection_t *c,
                                  xcb_sync_fence_t fence, int timeout_ms) {
  gint64 deadline = g_get_monotonic_time() + (gint64)timeout_ms * 1000;
  for (;;) {
    xcb_generic_error_t *err = NULL;
    xcb_sync_query_fence_cookie_t q = xcb_sync_query_fence(c, fence);
    xcb_sync_query_fence_reply_t *r =
        xcb_sync_query_fence_reply(c, q, &err);
    if (!r) {
      free(err);
      return 0;
    }
    int triggered = r->triggered;
    free(r);
    if (triggered)
      return 1;
    if (g_get_monotonic_time() >= deadline)
      return 0;
    g_usleep(1000);
  }
}

static int xw_wpe_create_release_fence(XWWpeDisplay *display) {
  if (!display || !display->explicit_ok || !display->egl_dup_native_fd)
    return -1;
  if (!eglMakeCurrent(display->egl_dpy, display->egl_surf, display->egl_surf,
                      display->egl_ctx))
    return -1;
  const EGLAttrib attrs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, -1, EGL_NONE};
  EGLSync sync = eglCreateSync(display->egl_dpy,
                               EGL_SYNC_NATIVE_FENCE_ANDROID, attrs);
  if (sync == EGL_NO_SYNC)
    return -1;
  int fd = display->egl_dup_native_fd(display->egl_dpy, sync);
  eglDestroySync(display->egl_dpy, sync);
  return fd;
}

static void xw_wpe_frame_release(XWWpeDisplay *display, XWPendingFrame *frame,
                                 int presented) {
  if (frame->render_source) {
    g_source_remove(frame->render_source);
    frame->render_source = 0;
  }
  if (frame->render_timeout_source) {
    g_source_remove(frame->render_timeout_source);
    frame->render_timeout_source = 0;
  }
  int release_fd = -1;
  if (presented && frame->buffer && display->explicit_ok)
    release_fd = xw_wpe_create_release_fence(display);
  if (!presented && frame->render_fd >= 0 && frame->buffer &&
      display->explicit_ok) {
    release_fd = frame->render_fd;
    frame->render_fd = -1;
  }
  if (frame->render_fd >= 0) {
    close(frame->render_fd);
    frame->render_fd = -1;
  }
  xcb_connection_t *c = display->xcb;
  if (c) {
    if (frame->fence)
      xcb_sync_destroy_fence(c, frame->fence);
    if (frame->region)
      xcb_xfixes_destroy_region(c, frame->region);
    if (frame->pixmap)
      xcb_free_pixmap(c, frame->pixmap);
    xcb_flush(c);
  }
  if (frame->view && frame->buffer) {
    if (display->explicit_ok)
      wpe_buffer_set_release_fence(frame->buffer, release_fd);
    wpe_view_buffer_rendered(frame->view, frame->buffer);
    wpe_view_buffer_released(frame->view, frame->buffer);
    if (presented) {
      if (g_atomic_int_add(&display->direct_frames, 1) == 0)
        g_message("WPE web: using DRI3/Present direct presentation%s",
                  display->explicit_ok ? " (explicit sync)" : "");
      g_atomic_int_inc(&display->dma_frames);
      g_atomic_int_inc(&display->frames);
      if (release_fd >= 0)
        g_atomic_int_inc(&display->explicit_release_frames);
    }
  } else if (release_fd >= 0) {
    close(release_fd);
  }
  if (frame->view)
    g_object_unref(frame->view);
  if (frame->buffer)
    g_object_unref(frame->buffer);
  free(frame);
}

static void xw_wpe_pending_append(XWWpeDisplay *display,
                                  XWPendingFrame *frame) {
  XWPendingFrame **pp = &display->pending;
  while (*pp)
    pp = &(*pp)->next;
  *pp = frame;
}

static int xw_wpe_drop_unsubmitted(XWWpeDisplay *display) {
  if (!display)
    return 0;
  int dropped = 0;
  XWPendingFrame **pp = &display->pending;
  while (*pp) {
    XWPendingFrame *frame = *pp;
    if (frame->submitted) {
      pp = &frame->next;
      continue;
    }
    *pp = frame->next;
    xw_wpe_frame_release(display, frame, 0);
    dropped++;
  }
  return dropped;
}

static void xw_wpe_submit_ready(XWWpeDisplay *display);

static gboolean xw_wpe_render_fence_ready(gint fd, GIOCondition condition,
                                          gpointer user_data) {
  (void)condition;
  XWPendingFrame *frame = user_data;
  XWWpeDisplay *display = (XWWpeDisplay *)wpe_view_get_display(frame->view);
  frame->render_source = 0;
  if (frame->render_timeout_source) {
    g_source_remove(frame->render_timeout_source);
    frame->render_timeout_source = 0;
  }
  frame->render_fd = -1;
  close(fd);
  frame->render_ready = 1;
  if (display)
    xw_wpe_submit_ready(display);
  return G_SOURCE_REMOVE;
}

static gboolean xw_wpe_render_timeout(gpointer data) {
  XWPendingFrame *frame = data;
  frame->render_timeout_source = 0;
  XWWpeDisplay *display =
      frame->view ? (XWWpeDisplay *)wpe_view_get_display(frame->view) : NULL;
  if (!display)
    return G_SOURCE_REMOVE;
  XWPendingFrame **pp = &display->pending;
  while (*pp && *pp != frame)
    pp = &(*pp)->next;
  if (!*pp)
    return G_SOURCE_REMOVE;
  *pp = frame->next;
  if (frame->render_source) {
    g_source_remove(frame->render_source);
    frame->render_source = 0;
  }
  if (frame->render_fd >= 0) {
    close(frame->render_fd);
    frame->render_fd = -1;
  }
  if (display->test_stall_fd >= 0) {
    close(display->test_stall_fd);
    display->test_stall_fd = -1;
  }
  g_atomic_int_inc(&display->present_timeouts);
  xw_wpe_note_fallback(display, "render fence timeout");
  display->direct_ok = 0;
  xw_wpe_frame_release(display, frame, 0);
  return G_SOURCE_REMOVE;
}

static void xw_wpe_submit_ready(XWWpeDisplay *display) {
  if (!display || !display->win || !display->win->dpy)
    return;
  xcb_connection_t *c = display->xcb;
  int submitted_count = 0;
  int have_incomplete = 0;
  XWPendingFrame *candidate = NULL;
  XWPendingFrame **candidate_slot = NULL;
  XWPendingFrame **pp = &display->pending;
  while (*pp) {
    XWPendingFrame *frame = *pp;
    if (frame->submitted) {
      submitted_count++;
      if (!frame->complete)
        have_incomplete = 1;
      pp = &frame->next;
      continue;
    }
    if (!display->direct_ok || !c || !frame->view ||
        !wpe_view_get_mapped(frame->view) ||
        frame->width != (int)display->win->width ||
        frame->height != (int)display->win->height) {
      *pp = frame->next;
      xw_wpe_frame_release(display, frame, 0);
      continue;
    }
    if (!candidate && frame->render_ready) {
      candidate = frame;
      candidate_slot = pp;
    }
    pp = &frame->next;
  }
  if (!candidate || submitted_count >= 2 || have_incomplete)
    return;
  xcb_sync_fence_t fence = xcb_generate_id(c);
  xcb_generic_error_t *err = xcb_request_check(
      c, xcb_sync_create_fence_checked(c, display->win->win, fence, 0));
  if (err) {
    free(err);
    xw_wpe_note_fallback(display, "Present fence creation failed");
    display->direct_ok = 0;
    *candidate_slot = candidate->next;
    xw_wpe_frame_release(display, candidate, 0);
    xw_wpe_drop_unsubmitted(display);
    return;
  }
  uint32_t serial = ++display->direct_serial;
  if (!serial)
    serial = ++display->direct_serial;
  xcb_xfixes_region_t region = candidate->region;
  if (candidate->force_full) {
    if (region)
      xcb_xfixes_destroy_region(c, region);
    candidate->region = 0;
    region = XCB_NONE;
  }
  uint64_t target_msc = 0;
  if (display->present_complete_ok && display->have_complete_msc &&
      display->last_complete_msc != UINT64_MAX)
    target_msc = display->last_complete_msc + 1;
  int submit_failed = 0;
  if (display->test_fail_present) {
    display->test_fail_present = 0;
    submit_failed = 1;
  } else {
    err = xcb_request_check(
        c, xcb_present_pixmap_checked(
               c, display->win->win, candidate->pixmap, serial, region, region,
               0, 0, XCB_NONE, XCB_NONE, fence, XCB_PRESENT_OPTION_NONE,
               target_msc, 0, 0, 0, NULL));
    submit_failed = err != NULL;
    free(err);
  }
  if (submit_failed) {
    xcb_sync_destroy_fence(c, fence);
    xw_wpe_note_fallback(display, "Present submission failed");
    display->direct_ok = 0;
    *candidate_slot = candidate->next;
    xw_wpe_frame_release(display, candidate, 0);
    xw_wpe_drop_unsubmitted(display);
    return;
  }
  candidate->fence = fence;
  candidate->serial = serial;
  candidate->submitted = 1;
  display->last_target_msc = target_msc;
  display->last_present_full = region == XCB_NONE;
  display->last_submitted_serial = serial;
  xcb_flush(c);
}

void xw_wpe_display_drain(XWWpeDisplay *display) {
  if (!display)
    return;
  gint64 deadline = g_get_monotonic_time() + 1000 * 1000;
  while (display->pending) {
    XWPendingFrame *frame = display->pending;
    display->pending = frame->next;
    if (frame->submitted && display->xcb && frame->fence) {
      int remaining = (int)((deadline - g_get_monotonic_time()) / 1000);
      if (remaining <= 0 ||
          !xw_wpe_wait_sync_fence(display->xcb, frame->fence, remaining))
        g_atomic_int_inc(&display->present_timeouts);
    }
    xw_wpe_frame_release(display, frame, frame->submitted ? 1 : 0);
  }
}

int xw_wpe_display_present_event_match(XWWpeDisplay *display,
                                       const XEvent *ev) {
  if (!display || !ev || ev->type != GenericEvent || !display->present_opcode ||
      ev->xcookie.extension != display->present_opcode)
    return 0;
  if (ev->xcookie.evtype == PresentIdleNotify)
    return 1;
  return display->present_complete_ok &&
         ev->xcookie.evtype == PresentCompleteNotify;
}

int xw_wpe_display_handle_present_idle(XWWpeDisplay *display, Window window,
                                       uint32_t serial) {
  if (!display || !display->win || display->win->win != window)
    return 0;
  XWPendingFrame **pp = &display->pending;
  while (*pp && (!(*pp)->submitted || (*pp)->serial != serial))
    pp = &(*pp)->next;
  if (*pp) {
    XWPendingFrame *found = *pp;
    *pp = found->next;
    xw_wpe_frame_release(display, found, 1);
  }
  xw_wpe_submit_ready(display);
  return 1;
}

int xw_wpe_display_handle_present_complete(XWWpeDisplay *display,
                                           Window window, uint32_t serial,
                                           uint64_t msc, uint8_t kind) {
  if (!display || !display->win || display->win->win != window)
    return 0;
  if (display->present_complete_ok && kind == PresentCompleteKindPixmap) {
    if (!display->have_complete_msc || msc >= display->last_complete_msc) {
      display->last_complete_msc = msc;
      display->have_complete_msc = 1;
    }
    for (XWPendingFrame *frame = display->pending; frame;
         frame = frame->next) {
      if (frame->submitted && frame->serial == serial) {
        frame->complete = 1;
        break;
      }
    }
  }
  xw_wpe_submit_ready(display);
  return 1;
}

int xw_wpe_present_handle_xevent(XWWpeDisplay *display, XEvent *ev) {
  if (!xw_wpe_display_present_event_match(display, ev))
    return 0;
  Display *dpy = display->win->dpy;
  int handled = 0;
  if (XGetEventData(dpy, &ev->xcookie)) {
    if (ev->xcookie.evtype == PresentCompleteNotify) {
      XPresentCompleteNotifyEvent *ce =
          (XPresentCompleteNotifyEvent *)ev->xcookie.data;
      if (ce)
        handled = xw_wpe_display_handle_present_complete(
            display, ce->window, ce->serial_number, ce->msc, ce->kind);
    } else if (ev->xcookie.evtype == PresentIdleNotify) {
      XPresentIdleNotifyEvent *ie =
          (XPresentIdleNotifyEvent *)ev->xcookie.data;
      if (ie)
        handled = xw_wpe_display_handle_present_idle(
            display, ie->window, ie->serial_number);
    }
    XFreeEventData(dpy, &ev->xcookie);
  }
  return handled;
}

static void xw_wpe_wait_close_fd(XWWpeDisplay *display, int fd) {
  if (fd >= 0) {
    if (xw_wpe_wait_fd(fd, 1000) != 0)
      g_atomic_int_inc(&display->present_timeouts);
    close(fd);
  }
}

static xcb_xfixes_region_t xw_wpe_create_damage_region(
    XWWpeDisplay *display, const WPERectangle *damage_rects,
    guint n_damage_rects, int width, int height) {
  if (!display || !display->xcb || !display->xfixes_ok || !damage_rects ||
      n_damage_rects == 0)
    return XCB_NONE;
  xcb_rectangle_t *rects =
      g_try_malloc_n((gsize)n_damage_rects, sizeof(*rects));
  if (!rects)
    return XCB_NONE;
  guint n = xw_wpe_damage_normalize(damage_rects, n_damage_rects, width,
                                    height, rects, n_damage_rects);
  if (n == 0 ||
      (n == 1 && rects[0].x == 0 && rects[0].y == 0 &&
       rects[0].width == (uint16_t)width &&
       rects[0].height == (uint16_t)height)) {
    g_free(rects);
    return XCB_NONE;
  }
  xcb_connection_t *c = display->xcb;
  xcb_xfixes_region_t region = xcb_generate_id(c);
  xcb_generic_error_t *err =
      xcb_request_check(c, xcb_xfixes_create_region(c, region, n, rects));
  g_free(rects);
  if (err) {
    free(err);
    return XCB_NONE;
  }
  return region;
}

static void xw_wpe_queue_frame(XWWpeDisplay *display, XWPendingFrame *frame,
                               const WPERectangle *damage_rects,
                               guint n_damage_rects) {
  int dropped = xw_wpe_drop_unsubmitted(display);
  if (dropped) {
    g_atomic_int_add(&display->superseded_frames, dropped);
    frame->force_full = 1;
  }
  if (!frame->force_full)
    frame->region = xw_wpe_create_damage_region(
        display, damage_rects, n_damage_rects, frame->width, frame->height);
  xw_wpe_pending_append(display, frame);
  xw_wpe_submit_ready(display);
}

static int xw_wpe_render_direct(XWWpeDisplay *display, WPEView *view,
                                WPEBuffer *buffer, int render_fd,
                                const WPERectangle *damage_rects,
                                guint n_damage_rects, GError **error) {
  (void)error;
  int had_render_fence = render_fd >= 0;
  if (!display->direct_ok || !display->xcb ||
      !WPE_IS_BUFFER_DMA_BUF(buffer)) {
    xw_wpe_wait_close_fd(display, render_fd);
    return 0;
  }
  XWWindow *win = display->win;
  WPEBufferDMABuf *dmabuf = WPE_BUFFER_DMA_BUF(buffer);
  int depth = 0, bpp = 0;
  if (xw_wpe_dri3_map_format(wpe_buffer_dma_buf_get_format(dmabuf),
                             win->has_argb, &depth, &bpp) != 0) {
    xw_wpe_note_fallback(display, "unsupported format");
    xw_wpe_wait_close_fd(display, render_fd);
    return 0;
  }
  int width = wpe_buffer_get_width(buffer);
  int height = wpe_buffer_get_height(buffer);
  if (width != (int)win->width || height != (int)win->height) {
    xw_wpe_note_fallback(display, "size mismatch");
    xw_wpe_wait_close_fd(display, render_fd);
    return 0;
  }
  guint32 n_planes = wpe_buffer_dma_buf_get_n_planes(dmabuf);
  if (n_planes > 4) {
    xw_wpe_note_fallback(display, "unsupported plane count");
    xw_wpe_wait_close_fd(display, render_fd);
    return 0;
  }
  int32_t buffers[4] = {0, 0, 0, 0};
  uint32_t strides[4] = {0, 0, 0, 0};
  uint32_t offsets[4] = {0, 0, 0, 0};
  int fds[4] = {-1, -1, -1, -1};
  for (guint32 i = 0; i < n_planes; i++) {
    fds[i] = wpe_buffer_dma_buf_get_fd(dmabuf, i);
    strides[i] = wpe_buffer_dma_buf_get_stride(dmabuf, i);
    offsets[i] = wpe_buffer_dma_buf_get_offset(dmabuf, i);
  }
  if (xw_wpe_dri3_validate_layout(width, height, (int)n_planes, fds, strides,
                                  offsets) != 0) {
    xw_wpe_note_fallback(display, "unsupported plane layout");
    xw_wpe_wait_close_fd(display, render_fd);
    return 0;
  }
  if (display->test_stall_render_fence) {
    display->test_stall_render_fence = 0;
    int p[2];
    if (pipe(p) == 0) {
      if (render_fd >= 0)
        close(render_fd);
      render_fd = p[0];
      display->test_stall_fd = p[1];
      had_render_fence = 1;
    }
  }
  for (guint32 i = 0; i < n_planes; i++) {
    int fd = dup(fds[i]);
    if (fd < 0) {
      for (guint32 j = 0; j < i; j++)
        close(buffers[j]);
      xw_wpe_note_fallback(display, "framebuffer fd duplicate failed");
      xw_wpe_wait_close_fd(display, render_fd);
      return 0;
    }
    buffers[i] = fd;
  }

  if (display->test_fail_pixmap) {
    display->test_fail_pixmap = 0;
    for (guint32 i = 0; i < n_planes; i++)
      close(buffers[i]);
    xw_wpe_note_fallback(display, "DRI3 pixmap rejected");
    xw_wpe_wait_close_fd(display, render_fd);
    return 0;
  }

  xcb_connection_t *c = display->xcb;
  xcb_pixmap_t pixmap = xcb_generate_id(c);
  XFlush(win->dpy);
  xcb_generic_error_t *err = xcb_request_check(
      c, xcb_dri3_pixmap_from_buffers_checked(
             c, pixmap, win->win, (uint8_t)n_planes, (uint16_t)width,
             (uint16_t)height, strides[0], offsets[0], strides[1], offsets[1],
             strides[2], offsets[2], strides[3], offsets[3], (uint8_t)depth,
             (uint8_t)bpp, wpe_buffer_dma_buf_get_modifier(dmabuf), buffers));
  if (err) {
    free(err);
    xw_wpe_note_fallback(display, "DRI3 pixmap rejected");
    xw_wpe_wait_close_fd(display, render_fd);
    return 0;
  }
  XWPendingFrame *frame = calloc(1, sizeof(*frame));
  if (!frame) {
    xcb_free_pixmap(c, pixmap);
    xcb_flush(c);
    xw_wpe_note_fallback(display, "out of memory");
    xw_wpe_wait_close_fd(display, render_fd);
    return 0;
  }
  frame->view = g_object_ref(view);
  frame->buffer = g_object_ref(buffer);
  frame->pixmap = pixmap;
  frame->render_fd = render_fd;
  frame->render_ready = render_fd < 0;
  frame->width = width;
  frame->height = height;
  if (render_fd >= 0) {
    frame->render_source = g_unix_fd_add_full(
        G_PRIORITY_DEFAULT, render_fd, G_IO_IN, xw_wpe_render_fence_ready,
        frame, NULL);
    if (!frame->render_source) {
      xw_wpe_wait_close_fd(display, render_fd);
      frame->render_fd = -1;
      frame->render_ready = 1;
    } else {
      frame->render_timeout_source =
          g_timeout_add(1000, xw_wpe_render_timeout, frame);
    }
  }
  if (had_render_fence)
    g_atomic_int_inc(&display->explicit_wait_frames);
  xw_wpe_queue_frame(display, frame, damage_rects, n_damage_rects);
  return 1;
}

void xw_wpe_present_discard_waiting(XWWpeDisplay *display, int width,
                                    int height) {
  if (!display)
    return;
  XWPendingFrame **pp = &display->pending;
  while (*pp) {
    XWPendingFrame *frame = *pp;
    if (!frame->submitted &&
        (width <= 0 || height <= 0 || frame->width != width ||
         frame->height != height)) {
      *pp = frame->next;
      xw_wpe_frame_release(display, frame, 0);
    } else {
      pp = &frame->next;
    }
  }
}

gboolean xw_wpe_present_render_buffer(WPEView *view, WPEBuffer *buffer,
                                          const WPERectangle *damage_rects,
                                          guint n_damage_rects,
                                          GError **error) {
  XWWpeDisplay *display = (XWWpeDisplay *)wpe_view_get_display(view);
  if (!display || !display->win || !display->win->dpy) {
    g_set_error(error, WPE_VIEW_ERROR, WPE_VIEW_ERROR_RENDER_FAILED,
                "no X11 window");
    return FALSE;
  }
  int render_fd = wpe_buffer_take_rendering_fence(buffer);
  if (!wpe_view_get_mapped(view)) {
    if (display->explicit_ok)
      wpe_buffer_set_release_fence(buffer, render_fd);
    else if (render_fd >= 0)
      close(render_fd);
    wpe_view_buffer_rendered(view, buffer);
    wpe_view_buffer_released(view, buffer);
    return TRUE;
  }

  if (WPE_IS_BUFFER_DMA_BUF(buffer)) {
    int direct = xw_wpe_render_direct(display, view, buffer, render_fd,
                                      damage_rects, n_damage_rects, error);
    if (direct > 0)
      return TRUE;
    if (direct < 0)
      return FALSE;
    if (!display->egl_ok) {
      g_set_error(error, WPE_VIEW_ERROR, WPE_VIEW_ERROR_RENDER_FAILED,
                  "DMA-BUF without EGL");
      return FALSE;
    }
    int width = wpe_buffer_get_width(buffer);
    int height = wpe_buffer_get_height(buffer);
    gpointer image = wpe_buffer_import_to_egl_image(buffer, error);
    if (!image)
      return FALSE;
    if (!eglMakeCurrent(display->egl_dpy, display->egl_surf,
                        display->egl_surf, display->egl_ctx)) {
      g_set_error(error, WPE_VIEW_ERROR, WPE_VIEW_ERROR_RENDER_FAILED,
                  "eglMakeCurrent failed");
      return FALSE;
    }
    glViewport(0, 0, width, height);
    glUseProgram(display->egl_prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, display->egl_tex);
    display->image_target(GL_TEXTURE_2D, image);
    glUniform1i(display->egl_u_tex, 0);
    static const GLfloat verts[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, verts);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    if (!eglSwapBuffers(display->egl_dpy, display->egl_surf)) {
      g_set_error(error, WPE_VIEW_ERROR, WPE_VIEW_ERROR_RENDER_FAILED,
                  "eglSwapBuffers failed");
      return FALSE;
    }
    wpe_view_buffer_rendered(view, buffer);
    wpe_view_buffer_released(view, buffer);
    g_atomic_int_inc(&display->egl_frames);
    g_atomic_int_inc(&display->dma_frames);
    g_atomic_int_inc(&display->frames);
    return TRUE;
  }

  if (!WPE_IS_BUFFER_SHM(buffer)) {
    if (render_fd >= 0)
      close(render_fd);
    g_set_error(error, WPE_VIEW_ERROR, WPE_VIEW_ERROR_RENDER_FAILED,
                "unsupported buffer type");
    return FALSE;
  }
  if (render_fd >= 0)
    close(render_fd);

  WPEBufferSHM *shm = WPE_BUFFER_SHM(buffer);
  int width = wpe_buffer_get_width(buffer);
  int height = wpe_buffer_get_height(buffer);
  guint stride = wpe_buffer_shm_get_stride(shm);
  GBytes *bytes = wpe_buffer_shm_get_data(shm);
  gsize len = 0;
  const guint8 *pixels = g_bytes_get_data(bytes, &len);
  if (!pixels || len < (gsize)stride * (gsize)height) {
    g_set_error(error, WPE_VIEW_ERROR, WPE_VIEW_ERROR_RENDER_FAILED,
                "short SHM buffer");
    return FALSE;
  }

  XWWindow *win = display->win;
  int depth = win->has_argb ? 32 : 24;
  Visual *visual = win->visual ? win->visual : DefaultVisual(win->dpy, win->screen);
  XImage *img = XCreateImage(win->dpy, visual, depth, ZPixmap, 0,
                             (char *)(uintptr_t)pixels, width, height, 32,
                             stride);
  if (!img) {
    g_set_error(error, WPE_VIEW_ERROR, WPE_VIEW_ERROR_RENDER_FAILED,
                "XCreateImage failed");
    return FALSE;
  }
  img->byte_order = LSBFirst;
  img->bitmap_bit_order = LSBFirst;
  GC gc = XCreateGC(win->dpy, win->win, 0, NULL);
  XPutImage(win->dpy, win->win, gc, img, 0, 0, 0, 0, (unsigned)width,
            (unsigned)height);
  XFreeGC(win->dpy, gc);
  img->data = NULL;
  XDestroyImage(img);
  XFlush(win->dpy);

  wpe_view_buffer_rendered(view, buffer);
  wpe_view_buffer_released(view, buffer);
  g_atomic_int_inc(&display->shm_frames);
  g_atomic_int_inc(&display->frames);
  return TRUE;
}

int xw_wpe_display_frames(XWWpeDisplay *display) {
  return display ? g_atomic_int_get(&display->frames) : 0;
}

int xw_wpe_display_dma_frames(XWWpeDisplay *display) {
  return display ? g_atomic_int_get(&display->dma_frames) : 0;
}

int xw_wpe_display_shm_frames(XWWpeDisplay *display) {
  return display ? g_atomic_int_get(&display->shm_frames) : 0;
}

int xw_wpe_display_direct_frames(XWWpeDisplay *display) {
  return display ? g_atomic_int_get(&display->direct_frames) : 0;
}

int xw_wpe_display_egl_frames(XWWpeDisplay *display) {
  return display ? g_atomic_int_get(&display->egl_frames) : 0;
}

int xw_wpe_display_present_timeouts(XWWpeDisplay *display) {
  return display ? g_atomic_int_get(&display->present_timeouts) : 0;
}

const char *xw_wpe_display_fallback_reason(XWWpeDisplay *display) {
  return display ? display->fallback_reason : NULL;
}

int xw_wpe_display_pending_frames(XWWpeDisplay *display) {
  int n = 0;
  for (XWPendingFrame *f = display ? display->pending : NULL; f; f = f->next)
    n++;
  return n;
}

int xw_wpe_display_submitted_frames(XWWpeDisplay *display) {
  int n = 0;
  for (XWPendingFrame *f = display ? display->pending : NULL; f; f = f->next)
    if (f->submitted)
      n++;
  return n;
}

int xw_wpe_display_explicit_wait_frames(XWWpeDisplay *display) {
  return display ? g_atomic_int_get(&display->explicit_wait_frames) : 0;
}

int xw_wpe_display_explicit_release_frames(XWWpeDisplay *display) {
  return display ? g_atomic_int_get(&display->explicit_release_frames) : 0;
}

int xw_wpe_display_present_complete_ok(XWWpeDisplay *display) {
  return display ? display->present_complete_ok : 0;
}

int xw_wpe_display_xfixes_ok(XWWpeDisplay *display) {
  return display ? display->xfixes_ok : 0;
}

int xw_wpe_display_have_complete_msc(XWWpeDisplay *display) {
  return display ? display->have_complete_msc : 0;
}

uint64_t xw_wpe_display_last_complete_msc(XWWpeDisplay *display) {
  return display ? display->last_complete_msc : 0;
}

uint64_t xw_wpe_display_last_target_msc(XWWpeDisplay *display) {
  return display ? display->last_target_msc : 0;
}

int xw_wpe_display_last_present_full(XWWpeDisplay *display) {
  return display ? display->last_present_full : 0;
}

int xw_wpe_display_superseded_frames(XWWpeDisplay *display) {
  return display ? g_atomic_int_get(&display->superseded_frames) : 0;
}

uint32_t xw_wpe_display_last_submitted_serial(XWWpeDisplay *display) {
  return display ? display->last_submitted_serial : 0;
}

void xw_wpe_display_test_fail_complete_select(void) {
  test_fail_complete_select = 1;
}

void xw_wpe_display_test_fail_next_present(XWWpeDisplay *display) {
  if (display)
    display->test_fail_present = 1;
}

void xw_wpe_display_test_fail_next_pixmap(XWWpeDisplay *display) {
  if (display)
    display->test_fail_pixmap = 1;
}

void xw_wpe_display_test_stall_next_render_fence(XWWpeDisplay *display) {
  if (display)
    display->test_stall_render_fence = 1;
}

static XWPendingFrame *xw_wpe_test_new_frame(XWWpeDisplay *display,
                                             WPEView *view) {
  xcb_connection_t *c = display->xcb;
  int width = (int)display->win->width;
  int height = (int)display->win->height;
  uint8_t depth = (uint8_t)(display->win->has_argb ? 32 : 24);
  gsize stride = (gsize)width * 4;
  GBytes *bytes = g_bytes_new_take(g_malloc0(stride * (gsize)height),
                                   stride * (gsize)height);
  WPEBuffer *buffer =
      WPE_BUFFER(wpe_buffer_shm_new(WPE_DISPLAY(display), width, height,
                                    WPE_PIXEL_FORMAT_ARGB8888, bytes,
                                    (guint)stride));
  g_bytes_unref(bytes);
  if (!buffer)
    return NULL;
  XWPendingFrame *frame = calloc(1, sizeof(*frame));
  if (!frame) {
    g_object_unref(buffer);
    return NULL;
  }
  frame->view = g_object_ref(view);
  frame->buffer = buffer;
  frame->pixmap = xcb_generate_id(c);
  xcb_create_pixmap(c, depth, frame->pixmap, display->win->win,
                    (uint16_t)width, (uint16_t)height);
  frame->width = width;
  frame->height = height;
  frame->render_fd = -1;
  frame->render_ready = 1;
  return frame;
}

int xw_wpe_display_test_queue_ready_frames(XWWpeDisplay *display, WPEView *view,
                                           int count) {
  if (!display || !display->xcb || !display->win || !view || count <= 0)
    return -1;
  for (int i = 0; i < count; i++) {
    XWPendingFrame *frame = xw_wpe_test_new_frame(display, view);
    if (!frame)
      return -1;
    xw_wpe_queue_frame(display, frame, NULL, 0);
  }
  return 0;
}

int xw_wpe_display_test_queue_damage_frame(XWWpeDisplay *display,
                                           WPEView *view, int x, int y,
                                           int width, int height) {
  if (!display || !display->xcb || !display->win || !view || width <= 0 ||
      height <= 0)
    return -1;
  XWPendingFrame *frame = xw_wpe_test_new_frame(display, view);
  if (!frame)
    return -1;
  WPERectangle rect = {.x = x, .y = y, .width = width, .height = height};
  xw_wpe_queue_frame(display, frame, &rect, 1);
  return 0;
}

void xw_wpe_present_init(XWWpeDisplay *self) {
  if (!self->no_accel) {
    self->drm = xw_wpe_drm_new();
    if (!xw_wpe_egl_init(self))
      g_warning("WPE X11 EGL unavailable, falling back to SHM");
    xw_wpe_dri3_init(self);
    if (self->direct_ok)
      g_message("WPE web: DRI3/Present direct path available%s",
                self->explicit_ok ? " (explicit sync)" : "");
    else {
      if (!self->fallback_reason)
        xw_wpe_dri3_fail(self, "DRI3/Present unavailable");
      g_message("WPE web: direct presentation disabled (%s), using EGL/SHM "
                "fallback",
                self->fallback_reason);
      self->fallback_logged = 1;
    }
  } else {
    xw_wpe_dri3_fail(self, "disabled by --no-accel");
  }
}

void xw_wpe_present_fini(XWWpeDisplay *self) {
  xw_wpe_display_drain(self);
  if (self->test_stall_fd >= 0) {
    close(self->test_stall_fd);
    self->test_stall_fd = -1;
  }
  if (xw_wpe_display_frames(self))
    g_message("WPE web: frame totals frames=%d direct=%d egl=%d shm=%d "
              "timeouts=%d",
              xw_wpe_display_frames(self), xw_wpe_display_direct_frames(self),
              xw_wpe_display_egl_frames(self), xw_wpe_display_shm_frames(self),
              xw_wpe_display_present_timeouts(self));
  if (self->present_eid && self->win && self->win->dpy &&
      self->win->win) {
    XPresentFreeInput(self->win->dpy, self->win->win, self->present_eid);
    XFlush(self->win->dpy);
    self->present_eid = 0;
  }
  xw_wpe_egl_fini(self);
  if (self->drm)
    wpe_drm_device_unref(self->drm);
}
