#ifndef XW_WEB_WPE_SETTINGS_H
#define XW_WEB_WPE_SETTINGS_H

#include <X11/Xlib.h>
#include <wpe/wpe-platform.h>

void xw_wpe_apply_system_settings(WPEDisplay *display);

typedef void (*XWSystemSettingsChangedFn)(void *user_data);

int xw_wpe_settings_watch_start(Display *dpy, XWSystemSettingsChangedFn changed,
                                void *user_data);
void xw_wpe_settings_watch_stop(void);
int xw_wpe_settings_handle_xevent(XEvent *ev);

#endif
