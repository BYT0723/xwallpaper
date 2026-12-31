#include "web_wpe_platform_internal.h"

#include <glib.h>
#include <string.h>

#define XW_TYPE_WPE_SYNC_OBSERVER (xw_wpe_sync_observer_get_type())
G_DECLARE_FINAL_TYPE(XWWpeSyncObserver, xw_wpe_sync_observer, XW,
                     WPE_SYNC_OBSERVER, WPEScreenSyncObserver)
struct _XWWpeSyncObserver {
  WPEScreenSyncObserver parent;
  GMutex mutex;
  GThread *thread;
  gint stop;
};

G_DEFINE_FINAL_TYPE(XWWpeSyncObserver, xw_wpe_sync_observer,
                    WPE_TYPE_SCREEN_SYNC_OBSERVER)

static gpointer xw_wpe_sync_thread(gpointer data) {
  XWWpeSyncObserver *self = data;
  while (!g_atomic_int_get(&self->stop)) {
    gint64 start = g_get_monotonic_time();
    WPE_SCREEN_SYNC_OBSERVER_GET_CLASS(self)->sync(
        WPE_SCREEN_SYNC_OBSERVER(self));
    gint64 elapsed = g_get_monotonic_time() - start;
    gint64 wait = 16667 - elapsed;
    if (wait > 0)
      g_usleep((gulong)wait);
  }
  g_object_unref(self);
  return NULL;
}

static void xw_wpe_sync_observer_start(WPEScreenSyncObserver *observer) {
  XWWpeSyncObserver *self = (XWWpeSyncObserver *)observer;
  g_mutex_lock(&self->mutex);
  if (!self->thread) {
    g_atomic_int_set(&self->stop, 0);
    self->thread = g_thread_new("wpe-sync", xw_wpe_sync_thread,
                                g_object_ref(observer));
  }
  g_mutex_unlock(&self->mutex);
}

static void xw_wpe_sync_observer_stop(WPEScreenSyncObserver *observer) {
  XWWpeSyncObserver *self = (XWWpeSyncObserver *)observer;
  g_mutex_lock(&self->mutex);
  GThread *thread = self->thread;
  self->thread = NULL;
  if (thread)
    g_atomic_int_set(&self->stop, 1);
  g_mutex_unlock(&self->mutex);
  if (!thread)
    return;
  if (thread == g_thread_self())
    g_thread_unref(thread);
  else
    g_thread_join(thread);
}

static void xw_wpe_sync_observer_finalize(GObject *object);

static void xw_wpe_sync_observer_class_init(XWWpeSyncObserverClass *klass) {
  G_OBJECT_CLASS(klass)->finalize = xw_wpe_sync_observer_finalize;
  klass->parent_class.start = xw_wpe_sync_observer_start;
  klass->parent_class.stop = xw_wpe_sync_observer_stop;
}

static void xw_wpe_sync_observer_init(XWWpeSyncObserver *self) {
  g_mutex_init(&self->mutex);
  self->stop = 0;
}

static void xw_wpe_sync_observer_finalize(GObject *object) {
  XWWpeSyncObserver *self = (XWWpeSyncObserver *)object;
  xw_wpe_sync_observer_stop(WPE_SCREEN_SYNC_OBSERVER(self));
  g_mutex_clear(&self->mutex);
  G_OBJECT_CLASS(xw_wpe_sync_observer_parent_class)->finalize(object);
}

#define XW_TYPE_WPE_SCREEN (xw_wpe_screen_get_type())
G_DECLARE_FINAL_TYPE(XWWpeScreen, xw_wpe_screen, XW, WPE_SCREEN, WPEScreen)
struct _XWWpeScreen {
  WPEScreen parent;
  WPEScreenSyncObserver *observer;
};

#define XW_TYPE_WPE_TOPLEVEL (xw_wpe_toplevel_get_type())
G_DECLARE_FINAL_TYPE(XWWpeToplevel, xw_wpe_toplevel, XW, WPE_TOPLEVEL,
                     WPEToplevel)
struct _XWWpeToplevel {
  WPEToplevel parent;
};

#define XW_TYPE_WPE_VIEW (xw_wpe_view_get_type())
G_DECLARE_FINAL_TYPE(XWWpeView, xw_wpe_view, XW, WPE_VIEW, WPEView)
struct _XWWpeView {
  WPEView parent;
};

#define XW_TYPE_WPE_DISPLAY (xw_wpe_display_get_type())
G_DECLARE_FINAL_TYPE(XWWpeDisplay, xw_wpe_display, XW, WPE_DISPLAY, WPEDisplay)

G_DEFINE_FINAL_TYPE(XWWpeScreen, xw_wpe_screen, WPE_TYPE_SCREEN)

static WPEScreenSyncObserver *
xw_wpe_screen_get_sync_observer(WPEScreen *screen) {
  XWWpeScreen *self = (XWWpeScreen *)screen;
  if (!self->observer)
    self->observer = g_object_new(XW_TYPE_WPE_SYNC_OBSERVER, NULL);
  return self->observer;
}

static void xw_wpe_screen_finalize(GObject *object) {
  XWWpeScreen *self = (XWWpeScreen *)object;
  g_clear_object(&self->observer);
  G_OBJECT_CLASS(xw_wpe_screen_parent_class)->finalize(object);
}

static void xw_wpe_screen_class_init(XWWpeScreenClass *klass) {
  G_OBJECT_CLASS(klass)->finalize = xw_wpe_screen_finalize;
  klass->parent_class.get_sync_observer = xw_wpe_screen_get_sync_observer;
}

static void xw_wpe_screen_init(XWWpeScreen *self) {
  wpe_screen_set_position(WPE_SCREEN(self), 0, 0);
  wpe_screen_set_scale(WPE_SCREEN(self), 1.0);
  wpe_screen_set_refresh_rate(WPE_SCREEN(self), 60000);
}

G_DEFINE_FINAL_TYPE(XWWpeToplevel, xw_wpe_toplevel, WPE_TYPE_TOPLEVEL)

static WPEScreen *xw_wpe_toplevel_get_screen(WPEToplevel *toplevel) {
  XWWpeDisplay *display = (XWWpeDisplay *)wpe_toplevel_get_display(toplevel);
  return display ? WPE_SCREEN(display->screen) : NULL;
}

static void xw_wpe_toplevel_class_init(XWWpeToplevelClass *klass) {
  klass->parent_class.get_screen = xw_wpe_toplevel_get_screen;
}

static void xw_wpe_toplevel_init(XWWpeToplevel *self) { (void)self; }

G_DEFINE_FINAL_TYPE(XWWpeView, xw_wpe_view, WPE_TYPE_VIEW)

static void xw_wpe_view_class_init(XWWpeViewClass *klass) {
  klass->parent_class.render_buffer = xw_wpe_present_render_buffer;
}

static void xw_wpe_view_init(XWWpeView *self) { (void)self; }

static void xw_wpe_view_toplevel_changed(GObject *object, GParamSpec *pspec,
                                         gpointer user_data) {
  (void)pspec;
  (void)user_data;
  WPEView *view = WPE_VIEW(object);
  WPEToplevel *toplevel = wpe_view_get_toplevel(view);
  if (!toplevel)
    return;
  int width = 0, height = 0;
  wpe_toplevel_get_size(toplevel, &width, &height);
  if (width <= 0 || height <= 0)
    return;
  wpe_view_resized(view, width, height);
  XWWpeDisplay *display =
      (XWWpeDisplay *)wpe_view_get_display(view);
  if (display && display->visible) {
    wpe_view_set_visible(view, TRUE);
    if (!wpe_view_get_mapped(view))
      wpe_view_map(view);
  }
}

G_DEFINE_FINAL_TYPE(XWWpeDisplay, xw_wpe_display, WPE_TYPE_DISPLAY)

static gboolean xw_wpe_display_connect(WPEDisplay *display, GError **error) {
  (void)error;
  XWWpeDisplay *self = (XWWpeDisplay *)display;
  if (!self->win || !self->win->dpy) {
    g_set_error(error, WPE_DISPLAY_ERROR, WPE_DISPLAY_ERROR_CONNECTION_FAILED,
                "no X11 window");
    return FALSE;
  }
  if (!self->screen) {
    self->screen = g_object_new(XW_TYPE_WPE_SCREEN, "id", 1u, NULL);
    wpe_screen_set_size(WPE_SCREEN(self->screen), (int)self->win->width,
                        (int)self->win->height);
  }
  xw_wpe_apply_system_settings(display);
  xw_wpe_present_init(self);
  return TRUE;
}

static WPEView *xw_wpe_display_create_view(WPEDisplay *display) {
  XWWpeDisplay *self = (XWWpeDisplay *)display;
  XWWpeView *view = g_object_new(XW_TYPE_WPE_VIEW, "display", display, NULL);
  self->view = WPE_VIEW(view);
  g_object_add_weak_pointer(G_OBJECT(view), (gpointer *)&self->view);
  g_signal_connect(view, "notify::toplevel",
                   G_CALLBACK(xw_wpe_view_toplevel_changed), NULL);
  return WPE_VIEW(view);
}

static guint xw_wpe_display_get_n_screens(WPEDisplay *display) {
  XWWpeDisplay *self = (XWWpeDisplay *)display;
  return self->screen ? 1 : 0;
}

static WPEScreen *xw_wpe_display_get_screen(WPEDisplay *display, guint index) {
  XWWpeDisplay *self = (XWWpeDisplay *)display;
  if (index != 0 || !self->screen)
    return NULL;
  return WPE_SCREEN(self->screen);
}

static gpointer xw_wpe_display_get_egl_display(WPEDisplay *display,
                                               GError **error) {
  XWWpeDisplay *self = (XWWpeDisplay *)display;
  if (!self->egl_ok) {
    g_set_error(error, WPE_DISPLAY_ERROR, WPE_DISPLAY_ERROR_NOT_SUPPORTED,
                "EGL not available");
    return NULL;
  }
  return (gpointer)self->egl_dpy;
}

static WPEDRMDevice *xw_wpe_display_get_drm_device(WPEDisplay *display) {
  XWWpeDisplay *self = (XWWpeDisplay *)display;
  return self->drm;
}

static WPEToplevel *xw_wpe_display_create_toplevel(WPEDisplay *display,
                                                   guint max_views) {
  XWWpeDisplay *self = (XWWpeDisplay *)display;
  WPEToplevel *toplevel =
      g_object_new(XW_TYPE_WPE_TOPLEVEL, "display", display, "max-views",
                   max_views, NULL);
  self->toplevel = toplevel;
  g_object_add_weak_pointer(G_OBJECT(toplevel), (gpointer *)&self->toplevel);
  wpe_toplevel_resized(toplevel, (int)self->win->width,
                       (int)self->win->height);
  return toplevel;
}

static void xw_wpe_display_finalize(GObject *object) {
  XWWpeDisplay *self = (XWWpeDisplay *)object;
  xw_wpe_present_fini(self);
  g_clear_object(&self->screen);
  G_OBJECT_CLASS(xw_wpe_display_parent_class)->finalize(object);
}

static gboolean xw_wpe_display_use_explicit_sync(WPEDisplay *display) {
  XWWpeDisplay *self = (XWWpeDisplay *)display;
  return self && !self->no_accel && self->direct_ok && self->explicit_ok;
}

static void xw_wpe_display_class_init(XWWpeDisplayClass *klass) {
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->finalize = xw_wpe_display_finalize;
  WPEDisplayClass *display_class = &klass->parent_class;
  display_class->connect = xw_wpe_display_connect;
  display_class->use_explicit_sync = xw_wpe_display_use_explicit_sync;
  display_class->create_view = xw_wpe_display_create_view;
  display_class->get_n_screens = xw_wpe_display_get_n_screens;
  display_class->get_screen = xw_wpe_display_get_screen;
  display_class->create_toplevel = xw_wpe_display_create_toplevel;
  display_class->get_egl_display = xw_wpe_display_get_egl_display;
  display_class->get_drm_device = xw_wpe_display_get_drm_device;
}

static void xw_wpe_display_init(XWWpeDisplay *self) {
  self->egl_dpy = EGL_NO_DISPLAY;
  self->egl_ctx = EGL_NO_CONTEXT;
  self->egl_surf = EGL_NO_SURFACE;
  self->visible = 1;
  self->test_stall_fd = -1;
}

XWWpeDisplay *xw_wpe_display_new(XWWindow *win, int width, int height,
                                 int no_accel) {
  XWWpeDisplay *self = g_object_new(XW_TYPE_WPE_DISPLAY, NULL);
  self->win = win;
  self->no_accel = no_accel;
  GError *error = NULL;
  if (!wpe_display_connect(WPE_DISPLAY(self), &error)) {
    g_warning("WPE display connect failed: %s",
              error ? error->message : "unknown error");
    g_clear_error(&error);
    g_object_unref(self);
    return NULL;
  }
  if (self->screen)
    wpe_screen_set_size(WPE_SCREEN(self->screen), width, height);
  wpe_display_set_primary(WPE_DISPLAY(self));
  return self;
}

void xw_wpe_display_resize(XWWpeDisplay *display, int width, int height) {
  if (!display || width <= 0 || height <= 0)
    return;
  xw_wpe_present_discard_waiting(display, width, height);
  if (display->screen)
    wpe_screen_set_size(WPE_SCREEN(display->screen), width, height);
  if (display->toplevel)
    wpe_toplevel_resized(display->toplevel, width, height);
  if (display->view)
    wpe_view_resized(display->view, width, height);
}

void xw_wpe_display_set_visible(XWWpeDisplay *display, int visible) {
  if (!display)
    return;
  display->visible = visible ? 1 : 0;
  if (!visible)
    xw_wpe_present_discard_waiting(display, 0, 0);
  if (!display->view)
    return;
  if (visible) {
    wpe_view_set_visible(display->view, TRUE);
    if (!wpe_view_get_mapped(display->view))
      wpe_view_map(display->view);
  } else {
    if (wpe_view_get_mapped(display->view))
      wpe_view_unmap(display->view);
    wpe_view_set_visible(display->view, FALSE);
  }
}

int xw_wpe_display_visible(XWWpeDisplay *display) {
  if (!display)
    return 0;
  return display->visible;
}

static WPEModifiers xw_wpe_modifiers_from_x(unsigned int state) {
  WPEModifiers mods = 0;
  if (state & ShiftMask)
    mods |= WPE_MODIFIER_KEYBOARD_SHIFT;
  if (state & LockMask)
    mods |= WPE_MODIFIER_KEYBOARD_CAPS_LOCK;
  if (state & ControlMask)
    mods |= WPE_MODIFIER_KEYBOARD_CONTROL;
  if (state & Mod1Mask)
    mods |= WPE_MODIFIER_KEYBOARD_ALT;
  if (state & Mod4Mask)
    mods |= WPE_MODIFIER_KEYBOARD_META;
  if (state & Button1Mask)
    mods |= WPE_MODIFIER_POINTER_BUTTON1;
  if (state & Button2Mask)
    mods |= WPE_MODIFIER_POINTER_BUTTON2;
  if (state & Button3Mask)
    mods |= WPE_MODIFIER_POINTER_BUTTON3;
  if (state & Button4Mask)
    mods |= WPE_MODIFIER_POINTER_BUTTON4;
  if (state & Button5Mask)
    mods |= WPE_MODIFIER_POINTER_BUTTON5;
  return mods;
}

static void xw_wpe_send_event(WPEView *view, WPEEvent *event) {
  if (view && event)
    wpe_view_event(view, event);
  if (event)
    wpe_event_unref(event);
}

int xw_wpe_display_handle_xevent(XWWpeDisplay *display, XEvent *ev) {
  if (!display || !ev)
    return 0;
  if (xw_wpe_present_handle_xevent(display, ev))
    return 1;
  if (!display->view || !wpe_view_get_mapped(display->view))
    return 0;
  WPEView *view = display->view;
  WPEEvent *event = NULL;
  switch (ev->type) {
  case EnterNotify: {
    XCrossingEvent *cross = &ev->xcrossing;
    display->last_x = cross->x;
    display->last_y = cross->y;
    display->have_last = 1;
    event = wpe_event_pointer_move_new(
        WPE_EVENT_POINTER_ENTER, view, WPE_INPUT_SOURCE_MOUSE,
        (guint32)cross->time, xw_wpe_modifiers_from_x(cross->state), cross->x,
        cross->y, 0, 0);
    break;
  }
  case LeaveNotify: {
    XCrossingEvent *cross = &ev->xcrossing;
    display->have_last = 0;
    event = wpe_event_pointer_move_new(
        WPE_EVENT_POINTER_LEAVE, view, WPE_INPUT_SOURCE_MOUSE,
        (guint32)cross->time, xw_wpe_modifiers_from_x(cross->state), cross->x,
        cross->y, 0, 0);
    break;
  }
  case MotionNotify: {
    XMotionEvent *motion = &ev->xmotion;
    double dx = 0, dy = 0;
    if (display->have_last) {
      dx = motion->x - display->last_x;
      dy = motion->y - display->last_y;
    }
    display->last_x = motion->x;
    display->last_y = motion->y;
    display->have_last = 1;
    event = wpe_event_pointer_move_new(
        WPE_EVENT_POINTER_MOVE, view, WPE_INPUT_SOURCE_MOUSE,
        (guint32)motion->time, xw_wpe_modifiers_from_x(motion->state),
        motion->x, motion->y, dx, dy);
    break;
  }
  case ButtonPress:
  case ButtonRelease: {
    XButtonEvent *button = &ev->xbutton;
    display->last_x = button->x;
    display->last_y = button->y;
    display->have_last = 1;
    if (button->button >= 4 && button->button <= 7) {
      if (ev->type == ButtonPress) {
        double dx = 0, dy = 0;
        if (button->button == 4)
          dy = 1;
        else if (button->button == 5)
          dy = -1;
        else if (button->button == 6)
          dx = 1;
        else
          dx = -1;
        WPEModifiers mods = xw_wpe_modifiers_from_x(button->state);
        event = wpe_event_scroll_new(
            view, WPE_INPUT_SOURCE_MOUSE, (guint32)button->time, mods, dx, dy,
            FALSE, FALSE, button->x, button->y);
      }
      break;
    }
    unsigned int state = button->state;
    if (ev->type == ButtonRelease) {
      /* XButtonEvent.state is the state just before the release, so it still
       * contains the button being released; WPE modifiers describe the state
       * after the UP event. */
      if (button->button == 1)
        state &= ~Button1Mask;
      else if (button->button == 2)
        state &= ~Button2Mask;
      else if (button->button == 3)
        state &= ~Button3Mask;
      else if (button->button == 4)
        state &= ~Button4Mask;
      else if (button->button == 5)
        state &= ~Button5Mask;
    }
    WPEModifiers mods = xw_wpe_modifiers_from_x(state);
    guint press_count = 0;
    if (ev->type == ButtonPress)
      press_count = wpe_view_compute_press_count(
          view, button->x, button->y, button->button, (guint32)button->time);
    event = wpe_event_pointer_button_new(
        ev->type == ButtonPress ? WPE_EVENT_POINTER_DOWN
                                : WPE_EVENT_POINTER_UP,
        view, WPE_INPUT_SOURCE_MOUSE, (guint32)button->time, mods,
        button->button, button->x, button->y, press_count);
    break;
  }
  default:
    return 0;
  }
  xw_wpe_send_event(view, event);
  return 1;
}
