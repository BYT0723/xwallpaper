#ifndef XW_WEB_WPE_PLATFORM_H
#define XW_WEB_WPE_PLATFORM_H

#include <wpe/wpe-platform.h>

#include <stdint.h>
#include <xcb/xcb.h>

#include "x11.h"

typedef struct _XWWpeDisplay XWWpeDisplay;

XWWpeDisplay *xw_wpe_display_new(XWWindow *win, int width, int height,
                                 int no_accel);
void xw_wpe_display_resize(XWWpeDisplay *display, int width, int height);
void xw_wpe_display_set_visible(XWWpeDisplay *display, int visible);
void xw_wpe_display_drain(XWWpeDisplay *display);
int xw_wpe_display_visible(XWWpeDisplay *display);
int xw_wpe_display_handle_xevent(XWWpeDisplay *display, XEvent *ev);
int xw_wpe_display_present_event_match(XWWpeDisplay *display,
                                       const XEvent *ev);
int xw_wpe_display_handle_present_idle(XWWpeDisplay *display, Window window,
                                       uint32_t serial);
int xw_wpe_display_handle_present_complete(XWWpeDisplay *display,
                                           Window window, uint32_t serial,
                                           uint64_t msc, uint8_t kind);
int xw_wpe_display_frames(XWWpeDisplay *display);
int xw_wpe_display_dma_frames(XWWpeDisplay *display);
int xw_wpe_display_shm_frames(XWWpeDisplay *display);
int xw_wpe_display_direct_frames(XWWpeDisplay *display);
int xw_wpe_display_egl_frames(XWWpeDisplay *display);
int xw_wpe_display_present_timeouts(XWWpeDisplay *display);
int xw_wpe_display_pending_frames(XWWpeDisplay *display);
int xw_wpe_display_submitted_frames(XWWpeDisplay *display);
const char *xw_wpe_display_fallback_reason(XWWpeDisplay *display);
int xw_wpe_display_explicit_wait_frames(XWWpeDisplay *display);
int xw_wpe_display_explicit_release_frames(XWWpeDisplay *display);
int xw_wpe_display_present_complete_ok(XWWpeDisplay *display);
int xw_wpe_display_xfixes_ok(XWWpeDisplay *display);
int xw_wpe_display_have_complete_msc(XWWpeDisplay *display);
uint64_t xw_wpe_display_last_complete_msc(XWWpeDisplay *display);
uint64_t xw_wpe_display_last_target_msc(XWWpeDisplay *display);
int xw_wpe_display_last_present_full(XWWpeDisplay *display);
int xw_wpe_display_superseded_frames(XWWpeDisplay *display);
uint32_t xw_wpe_display_last_submitted_serial(XWWpeDisplay *display);
void xw_wpe_display_test_fail_next_present(XWWpeDisplay *display);
void xw_wpe_display_test_fail_next_pixmap(XWWpeDisplay *display);
void xw_wpe_display_test_stall_next_render_fence(XWWpeDisplay *display);
int xw_wpe_display_test_queue_ready_frames(XWWpeDisplay *display, WPEView *view,
                                           int count);
int xw_wpe_display_test_queue_damage_frame(XWWpeDisplay *display,
                                           WPEView *view, int x, int y,
                                           int width, int height);
void xw_wpe_display_test_fail_complete_select(void);
int xw_wpe_dri3_map_format(uint32_t drm_format, int window_argb, int *depth,
                           int *bpp);
int xw_wpe_dri3_validate_layout(int width, int height, int n_planes,
                                const int *fds, const uint32_t *strides,
                                const uint32_t *offsets);
guint xw_wpe_damage_normalize(const WPERectangle *damage_rects,
                              guint n_damage_rects, int window_width,
                              int window_height, xcb_rectangle_t *out,
                              guint out_cap);

#endif
