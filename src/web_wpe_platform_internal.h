#ifndef XW_WEB_WPE_PLATFORM_INTERNAL_H
#define XW_WEB_WPE_PLATFORM_INTERNAL_H

#include "web_wpe_platform.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <X11/Xutil.h>
#include <xcb/xcb.h>

typedef struct XWPendingFrame XWPendingFrame;

struct _XWWpeDisplay {
  WPEDisplay parent;
  XWWindow *win;
  struct _XWWpeScreen *screen;
  WPEToplevel *toplevel;
  WPEView *view;
  int no_accel;
  int visible;
  int have_last;
  double last_x, last_y;
  int frames;
  int shm_frames;
  int dma_frames;
  int direct_frames;
  int egl_frames;
  int present_timeouts;
  int direct_logged;
  int fallback_logged;
  const char *fallback_reason;
  int explicit_wait_frames;
  int explicit_release_frames;
  int test_fail_present;
  int test_fail_pixmap;
  int test_stall_render_fence;
  int test_stall_fd;
  EGLDisplay egl_dpy;
  EGLContext egl_ctx;
  EGLSurface egl_surf;
  EGLConfig egl_cfg;
  GLuint egl_prog;
  GLuint egl_tex;
  GLint egl_u_tex;
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target;
  PFNEGLDUPNATIVEFENCEFDANDROIDPROC egl_dup_native_fd;
  WPEDRMDevice *drm;
  int egl_ok;
  int explicit_ok;
  xcb_connection_t *xcb;
  int xfixes_ok;
  int direct_ok;
  uint32_t direct_serial;
  int present_opcode;
  XID present_eid;
  XWPendingFrame *pending;
  int present_complete_ok;
  int have_complete_msc;
  uint64_t last_complete_msc;
  uint64_t last_target_msc;
  int last_present_full;
  int superseded_frames;
  uint32_t last_submitted_serial;
};

void xw_wpe_apply_system_settings(WPEDisplay *display);
gboolean xw_wpe_egl_init(XWWpeDisplay *display);
void xw_wpe_egl_fini(XWWpeDisplay *display);
void xw_wpe_present_init(XWWpeDisplay *display);
void xw_wpe_present_fini(XWWpeDisplay *display);
void xw_wpe_present_discard_waiting(XWWpeDisplay *display, int width,
                                    int height);
gboolean xw_wpe_present_render_buffer(WPEView *view, WPEBuffer *buffer,
                                      const WPERectangle *damage_rects,
                                      guint n_damage_rects, GError **error);
int xw_wpe_present_handle_xevent(XWWpeDisplay *display, XEvent *ev);

#endif
