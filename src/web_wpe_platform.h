#ifndef XW_WEB_WPE_PLATFORM_H
#define XW_WEB_WPE_PLATFORM_H

#include <wpe/wpe-platform.h>

#include "x11.h"

typedef struct _XWWpeDisplay XWWpeDisplay;

XWWpeDisplay *xw_wpe_display_new(XWWindow *win, int width, int height,
                                 int no_accel);
void xw_wpe_display_resize(XWWpeDisplay *display, int width, int height);
void xw_wpe_display_set_visible(XWWpeDisplay *display, int visible);
int xw_wpe_display_visible(XWWpeDisplay *display);
int xw_wpe_display_handle_xevent(XWWpeDisplay *display, XEvent *ev);
int xw_wpe_display_frames(XWWpeDisplay *display);
int xw_wpe_display_dma_frames(XWWpeDisplay *display);
int xw_wpe_display_shm_frames(XWWpeDisplay *display);

#endif
