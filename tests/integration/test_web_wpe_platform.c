#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wpe/webkit.h>
#include <wpe/wpe-platform.h>

#include "../../src/web_wpe_platform.h"

static int run_case(int no_accel, int expect_dma) {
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
  for (int i = 0; i < 400; i++) {
    while (g_main_context_iteration(NULL, FALSE))
      ;
    XSync(dpy, False);
    XImage *img = XGetImage(dpy, win, 5, 5, 1, 1, AllPlanes, ZPixmap);
    pixel = img ? XGetPixel(img, 0, 0) : 0;
    if (img)
      XDestroyImage(img);
    if (pixel == 0x006699 && xw_wpe_display_frames(display) > 0) {
      ok = 1;
      break;
    }
    g_usleep(10000);
  }
  int frames = xw_wpe_display_frames(display);
  int dma = xw_wpe_display_dma_frames(display);
  int shm = xw_wpe_display_shm_frames(display);
  printf("case %s: frames=%d dma=%d shm=%d pixel=%06lx\n",
         no_accel ? "shm" : "dma", frames, dma, shm, pixel);
  if (!ok || frames < 1) {
    fprintf(stderr, "render failed\n");
    g_object_unref(webview);
    g_object_unref(display);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 1;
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
    g_usleep(10000);
  }
  if (!wpe_view || wpe_view_get_width(wpe_view) != 240 ||
      wpe_view_get_height(wpe_view) != 200) {
    fprintf(stderr, "resize did not reach WPE view\n");
    ok = 0;
  }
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

  g_object_unref(webview);
  g_object_unref(display);
  XDestroyWindow(dpy, win);
  XSync(dpy, False);
  XCloseDisplay(dpy);
  return ok ? 0 : 1;
}

int main(void) {
  int cases[2][2] = {{1, 0}, {0, 1}};
  for (int i = 0; i < 2; i++) {
    pid_t pid = fork();
    if (pid < 0) {
      perror("fork");
      return 1;
    }
    if (pid == 0) {
      int rc = run_case(cases[i][0], cases[i][1]);
      fflush(stdout);
      fflush(stderr);
      _exit(rc);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0)
      return 1;
  }
  return 0;
}
