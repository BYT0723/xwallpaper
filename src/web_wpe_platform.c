#include "web_wpe_platform.h"

#include <X11/Xutil.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <gio/gio.h>
#include <stdint.h>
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
struct _XWWpeDisplay {
  WPEDisplay parent;
  XWWindow *win;
  XWWpeScreen *screen;
  WPEToplevel *toplevel;
  WPEView *view;
  int no_accel;
  int visible;
  int have_last;
  double last_x, last_y;
  int frames;
  int shm_frames;
  int dma_frames;
  EGLDisplay egl_dpy;
  EGLContext egl_ctx;
  EGLSurface egl_surf;
  EGLConfig egl_cfg;
  GLuint egl_prog;
  GLuint egl_tex;
  GLint egl_u_tex;
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target;
  WPEDRMDevice *drm;
  int egl_ok;
};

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

static int xw_wpe_gtk_config_dark(void) {
  const char *files[] = {"gtk-3.0/settings.ini", "gtk-4.0/settings.ini"};
  for (size_t i = 0; i < G_N_ELEMENTS(files); i++) {
    char *path = g_build_filename(g_get_user_config_dir(), files[i], NULL);
    GKeyFile *kf = g_key_file_new();
    int dark = 0;
    if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
      GError *err = NULL;
      gboolean prefer = g_key_file_get_boolean(
          kf, "Settings", "gtk-application-prefer-dark-theme", &err);
      if (err) {
        g_error_free(err);
        err = NULL;
      } else if (prefer) {
        dark = 1;
      }
      if (!dark) {
        char *theme =
            g_key_file_get_string(kf, "Settings", "gtk-theme-name", NULL);
        if (theme && theme[0]) {
          char *low = g_ascii_strdown(theme, -1);
          if (low && strstr(low, "dark"))
            dark = 1;
          g_free(low);
        }
        g_free(theme);
      }
    }
    g_key_file_unref(kf);
    g_free(path);
    if (dark)
      return 1;
  }
  return 0;
}

static char *xw_wpe_gtk_setting_string(const char *key) {
  const char *files[] = {"gtk-3.0/settings.ini", "gtk-4.0/settings.ini"};
  for (size_t i = 0; i < G_N_ELEMENTS(files); i++) {
    char *path = g_build_filename(g_get_user_config_dir(), files[i], NULL);
    GKeyFile *kf = g_key_file_new();
    char *value = NULL;
    if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL))
      value = g_key_file_get_string(kf, "Settings", key, NULL);
    g_key_file_unref(kf);
    g_free(path);
    if (value && value[0])
      return value;
    g_free(value);
  }
  return NULL;
}

static char *xw_wpe_gsettings_string(const char *schema_name,
                                     const char *key) {
  const char *bus = g_getenv("DBUS_SESSION_BUS_ADDRESS");
  if (!bus || !bus[0])
    return NULL;
  GSettingsSchemaSource *source = g_settings_schema_source_get_default();
  if (!source)
    return NULL;
  GSettingsSchema *schema =
      g_settings_schema_source_lookup(source, schema_name, TRUE);
  if (!schema)
    return NULL;
  char *value = NULL;
  if (g_settings_schema_has_key(schema, key)) {
    GSettings *settings = g_settings_new_full(schema, NULL, NULL);
    if (settings) {
      value = g_settings_get_string(settings, key);
      g_object_unref(settings);
    }
  }
  g_settings_schema_unref(schema);
  return value;
}

static gboolean xw_wpe_gsettings_bool(const char *schema_name,
                                      const char *key, gboolean *out) {
  const char *bus = g_getenv("DBUS_SESSION_BUS_ADDRESS");
  if (!bus || !bus[0])
    return FALSE;
  GSettingsSchemaSource *source = g_settings_schema_source_get_default();
  if (!source)
    return FALSE;
  GSettingsSchema *schema =
      g_settings_schema_source_lookup(source, schema_name, TRUE);
  if (!schema)
    return FALSE;
  gboolean found = FALSE;
  if (g_settings_schema_has_key(schema, key)) {
    GSettings *settings = g_settings_new_full(schema, NULL, NULL);
    if (settings) {
      *out = g_settings_get_boolean(settings, key);
      found = TRUE;
      g_object_unref(settings);
    }
  }
  g_settings_schema_unref(schema);
  return found;
}

static void xw_wpe_set_bool(WPESettings *settings, const char *key,
                            gboolean value) {
  GError *err = NULL;
  if (!wpe_settings_set_boolean(settings, key, value,
                                WPE_SETTINGS_SOURCE_PLATFORM, &err) &&
      err) {
    g_warning("WPE setting %s failed: %s", key, err->message);
    g_error_free(err);
  }
}

static void xw_wpe_set_byte(WPESettings *settings, const char *key,
                            guint8 value) {
  GError *err = NULL;
  if (!wpe_settings_set_byte(settings, key, value,
                             WPE_SETTINGS_SOURCE_PLATFORM, &err) &&
      err) {
    g_warning("WPE setting %s failed: %s", key, err->message);
    g_error_free(err);
  }
}

static void xw_wpe_set_string(WPESettings *settings, const char *key,
                              const char *value) {
  GError *err = NULL;
  if (!wpe_settings_set_string(settings, key, value,
                               WPE_SETTINGS_SOURCE_PLATFORM, &err) &&
      err) {
    g_warning("WPE setting %s failed: %s", key, err->message);
    g_error_free(err);
  }
}

/* 1 = dark, -1 = light, 0 = undecided. */
static int xw_wpe_gsettings_theme(void) {
  const char *bus = g_getenv("DBUS_SESSION_BUS_ADDRESS");
  if (!bus || !bus[0])
    return 0;
  GSettingsSchemaSource *source = g_settings_schema_source_get_default();
  if (!source)
    return 0;
  GSettingsSchema *schema = g_settings_schema_source_lookup(
      source, "org.gnome.desktop.interface", TRUE);
  if (!schema)
    return 0;
  int res = 0;
  if (g_settings_schema_has_key(schema, "color-scheme")) {
    GSettings *settings = g_settings_new_full(schema, NULL, NULL);
    if (settings) {
      char *value = g_settings_get_string(settings, "color-scheme");
      if (value) {
        if (strcmp(value, "prefer-dark") == 0)
          res = 1;
        else if (strcmp(value, "prefer-light") == 0)
          res = -1;
        g_free(value);
      }
      g_object_unref(settings);
    }
  }
  if (res == 0 && g_settings_schema_has_key(schema, "gtk-theme")) {
    GSettings *settings = g_settings_new_full(schema, NULL, NULL);
    if (settings) {
      char *value = g_settings_get_string(settings, "gtk-theme");
      if (value) {
        char *low = g_ascii_strdown(value, -1);
        if (low && strstr(low, "dark"))
          res = 1;
        else if (low && strstr(low, "light"))
          res = -1;
        g_free(low);
        g_free(value);
      }
      g_object_unref(settings);
    }
  }
  g_settings_schema_unref(schema);
  return res;
}

static gboolean xw_wpe_theme_is_dark(void) {
  const char *env = g_getenv("GTK_THEME");
  if (env && env[0]) {
    const char *colon = strchr(env, ':');
    if (colon) {
      if (strcmp(colon + 1, "dark") == 0)
        return TRUE;
      if (strcmp(colon + 1, "light") == 0)
        return FALSE;
    }
    char *low = g_ascii_strdown(env, -1);
    gboolean dark = low && strstr(low, "dark");
    g_free(low);
    return dark;
  }
  int gs = xw_wpe_gsettings_theme();
  if (gs > 0)
    return TRUE;
  if (gs < 0)
    return FALSE;
  return xw_wpe_gtk_config_dark() ? TRUE : FALSE;
}

static void xw_wpe_apply_system_settings(WPEDisplay *display) {
  WPESettings *settings = wpe_display_get_settings(display);
  wpe_display_set_available_input_devices(display, WPE_AVAILABLE_INPUT_DEVICE_MOUSE);
  if (!settings)
    return;

  xw_wpe_set_bool(settings, WPE_SETTING_DARK_MODE, xw_wpe_theme_is_dark());

  gboolean reduced = FALSE;
  char *rm = xw_wpe_gsettings_string("org.gnome.desktop.a11y.interface",
                                     "reduced-motion");
  if (rm && strcmp(rm, "no-preference") != 0)
    reduced = TRUE;
  g_free(rm);
  gboolean animations = TRUE;
  if (xw_wpe_gsettings_bool("org.gnome.desktop.interface",
                            "enable-animations", &animations) &&
      !animations)
    reduced = TRUE;
  char *anim = xw_wpe_gtk_setting_string("gtk-enable-animations");
  if (anim && (strcmp(anim, "0") == 0 ||
               g_ascii_strcasecmp(anim, "false") == 0))
    reduced = TRUE;
  g_free(anim);
  xw_wpe_set_bool(settings, WPE_SETTING_REDUCED_MOTION, reduced);

  gboolean high_contrast = FALSE;
  gboolean hc = FALSE;
  if (xw_wpe_gsettings_bool("org.gnome.desktop.a11y.interface",
                            "high-contrast", &hc) &&
      hc)
    high_contrast = TRUE;
  char *theme = xw_wpe_gsettings_string("org.gnome.desktop.interface",
                                        "gtk-theme");
  if (!theme)
    theme = xw_wpe_gtk_setting_string("gtk-theme-name");
  if (theme) {
    char *low = g_ascii_strdown(theme, -1);
    if (low && (strstr(low, "highcontrast") || strstr(low, "high-contrast")))
      high_contrast = TRUE;
    g_free(low);
  }
  g_free(theme);
  xw_wpe_set_byte(settings, WPE_SETTING_INTERFACE_CONTRAST,
                  high_contrast ? WPE_SETTINGS_INTERFACE_CONTRAST_MORE
                                : WPE_SETTINGS_INTERFACE_CONTRAST_NO_PREFERENCE);

  char *font = xw_wpe_gsettings_string("org.gnome.desktop.interface",
                                       "font-name");
  if (!font)
    font = xw_wpe_gtk_setting_string("gtk-font-name");
  if (font && font[0])
    xw_wpe_set_string(settings, WPE_SETTING_FONT_NAME, font);
  g_free(font);

  char *aa = xw_wpe_gsettings_string("org.gnome.desktop.interface",
                                     "font-antialiasing");
  if (aa) {
    xw_wpe_set_bool(settings, WPE_SETTING_FONT_ANTIALIAS,
                    g_ascii_strcasecmp(aa, "none") != 0);
    g_free(aa);
  } else {
    char *aa_ini = xw_wpe_gtk_setting_string("gtk-xft-antialias");
    if (aa_ini)
      xw_wpe_set_bool(settings, WPE_SETTING_FONT_ANTIALIAS,
                      strcmp(aa_ini, "0") != 0);
    g_free(aa_ini);
  }

  char *hint = xw_wpe_gsettings_string("org.gnome.desktop.interface",
                                       "font-hinting");
  if (!hint)
    hint = xw_wpe_gtk_setting_string("gtk-xft-hintstyle");
  if (hint) {
    const char *h = hint;
    if (g_str_has_prefix(h, "hint"))
      h += 4;
    guint8 style = WPE_SETTINGS_HINTING_STYLE_SLIGHT;
    if (strcmp(h, "none") == 0)
      style = WPE_SETTINGS_HINTING_STYLE_NONE;
    else if (strcmp(h, "medium") == 0)
      style = WPE_SETTINGS_HINTING_STYLE_MEDIUM;
    else if (strcmp(h, "full") == 0)
      style = WPE_SETTINGS_HINTING_STYLE_FULL;
    xw_wpe_set_byte(settings, WPE_SETTING_FONT_HINTING_STYLE, style);
    g_free(hint);
  }

  char *rgba = xw_wpe_gsettings_string("org.gnome.desktop.interface",
                                       "font-rgba-order");
  if (!rgba)
    rgba = xw_wpe_gtk_setting_string("gtk-xft-rgba");
  if (rgba) {
    guint8 layout = WPE_SETTINGS_SUBPIXEL_LAYOUT_NONE;
    if (strcmp(rgba, "rgb") == 0)
      layout = WPE_SETTINGS_SUBPIXEL_LAYOUT_RGB;
    else if (strcmp(rgba, "bgr") == 0)
      layout = WPE_SETTINGS_SUBPIXEL_LAYOUT_BGR;
    else if (strcmp(rgba, "vrgb") == 0)
      layout = WPE_SETTINGS_SUBPIXEL_LAYOUT_VRGB;
    else if (strcmp(rgba, "vbgr") == 0)
      layout = WPE_SETTINGS_SUBPIXEL_LAYOUT_VBGR;
    xw_wpe_set_byte(settings, WPE_SETTING_FONT_SUBPIXEL_LAYOUT, layout);
    g_free(rgba);
  }
}

static GLuint xw_wpe_compile_shader(GLenum type, const char *src) {
  GLuint shader = glCreateShader(type);
  glShaderSource(shader, 1, &src, NULL);
  glCompileShader(shader);
  GLint ok = 0;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

static gboolean xw_wpe_egl_init(XWWpeDisplay *self) {
  XWWindow *win = self->win;
  const char *step = "display";
#ifdef EGL_VERSION_1_5
  EGLDisplay dpy =
      eglGetPlatformDisplay(EGL_PLATFORM_X11_KHR, win->dpy, NULL);
#else
  EGLDisplay dpy = EGL_NO_DISPLAY;
#endif
  if (dpy == EGL_NO_DISPLAY)
    dpy = eglGetDisplay((EGLNativeDisplayType)win->dpy);
  if (dpy == EGL_NO_DISPLAY)
    goto fail;
  if (!eglInitialize(dpy, NULL, NULL))
    goto fail;
  self->egl_dpy = dpy;
  step = "config";

  Visual *visual =
      win->visual ? win->visual : DefaultVisual(win->dpy, win->screen);
  EGLint cfg_attrs[] = {
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
      EGL_NATIVE_VISUAL_ID, (EGLint)XVisualIDFromVisual(visual),
      EGL_NONE,
  };
  EGLint ncfg = 0;
  if (!eglChooseConfig(dpy, cfg_attrs, &self->egl_cfg, 1, &ncfg) ||
      ncfg < 1)
    goto fail;
  step = "bind-api";
  if (!eglBindAPI(EGL_OPENGL_ES_API))
    goto fail;
  step = "context";
  EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  self->egl_ctx = eglCreateContext(dpy, self->egl_cfg, EGL_NO_CONTEXT,
                                   ctx_attrs);
  if (self->egl_ctx == EGL_NO_CONTEXT)
    goto fail;
  step = "surface";
  XSync(win->dpy, False);
  self->egl_surf = eglCreateWindowSurface(
      dpy, self->egl_cfg, (EGLNativeWindowType)win->win, NULL);
  if (self->egl_surf == EGL_NO_SURFACE)
    goto fail;
  step = "make-current";
  if (!eglMakeCurrent(dpy, self->egl_surf, self->egl_surf, self->egl_ctx))
    goto fail;
  eglSwapInterval(dpy, 1);
  step = "ext";
  self->image_target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
      eglGetProcAddress("glEGLImageTargetTexture2DOES");
  if (!self->image_target)
    goto fail;
  step = "shader";

  static const char *vs =
      "attribute vec2 a_pos;\n"
      "varying vec2 v_uv;\n"
      "void main() {\n"
      "  v_uv = vec2(a_pos.x * 0.5 + 0.5, 0.5 - a_pos.y * 0.5);\n"
      "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
      "}\n";
  static const char *fs =
      "precision mediump float;\n"
      "uniform sampler2D u_tex;\n"
      "varying vec2 v_uv;\n"
      "void main() {\n"
      "  gl_FragColor = texture2D(u_tex, v_uv);\n"
      "}\n";
  GLuint vsh = xw_wpe_compile_shader(GL_VERTEX_SHADER, vs);
  GLuint fsh = xw_wpe_compile_shader(GL_FRAGMENT_SHADER, fs);
  if (!vsh || !fsh) {
    if (vsh)
      glDeleteShader(vsh);
    if (fsh)
      glDeleteShader(fsh);
    goto fail;
  }
  self->egl_prog = glCreateProgram();
  glAttachShader(self->egl_prog, vsh);
  glAttachShader(self->egl_prog, fsh);
  glBindAttribLocation(self->egl_prog, 0, "a_pos");
  glLinkProgram(self->egl_prog);
  glDeleteShader(vsh);
  glDeleteShader(fsh);
  GLint linked = 0;
  glGetProgramiv(self->egl_prog, GL_LINK_STATUS, &linked);
  if (!linked)
    goto fail;
  step = "texture";
  self->egl_u_tex = glGetUniformLocation(self->egl_prog, "u_tex");
  glGenTextures(1, &self->egl_tex);
  glBindTexture(GL_TEXTURE_2D, self->egl_tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  self->egl_ok = 1;
  return TRUE;

fail:
  g_warning("WPE X11 EGL init failed at %s", step);
  return FALSE;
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

G_DEFINE_FINAL_TYPE(XWWpeView, xw_wpe_view, WPE_TYPE_VIEW)

static gboolean xw_wpe_view_render_buffer(WPEView *view, WPEBuffer *buffer,
                                          const WPERectangle *damage_rects,
                                          guint n_damage_rects,
                                          GError **error) {
  (void)damage_rects;
  (void)n_damage_rects;
  XWWpeDisplay *display = (XWWpeDisplay *)wpe_view_get_display(view);
  if (!display || !display->win || !display->win->dpy) {
    g_set_error(error, WPE_VIEW_ERROR, WPE_VIEW_ERROR_RENDER_FAILED,
                "no X11 window");
    return FALSE;
  }
  if (!wpe_view_get_mapped(view)) {
    wpe_view_buffer_rendered(view, buffer);
    wpe_view_buffer_released(view, buffer);
    return TRUE;
  }

  if (WPE_IS_BUFFER_DMA_BUF(buffer)) {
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
    g_atomic_int_inc(&display->dma_frames);
    g_atomic_int_inc(&display->frames);
    return TRUE;
  }

  if (!WPE_IS_BUFFER_SHM(buffer)) {
    g_set_error(error, WPE_VIEW_ERROR, WPE_VIEW_ERROR_RENDER_FAILED,
                "unsupported buffer type");
    return FALSE;
  }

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

static void xw_wpe_view_class_init(XWWpeViewClass *klass) {
  klass->parent_class.render_buffer = xw_wpe_view_render_buffer;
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
  if (!self->no_accel) {
    self->drm = xw_wpe_drm_new();
    if (!xw_wpe_egl_init(self))
      g_warning("WPE X11 EGL unavailable, falling back to SHM");
  }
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
  if (self->egl_dpy != EGL_NO_DISPLAY) {
    if (self->egl_ok) {
      eglMakeCurrent(self->egl_dpy, self->egl_surf, self->egl_surf,
                     self->egl_ctx);
      if (self->egl_tex)
        glDeleteTextures(1, &self->egl_tex);
      if (self->egl_prog)
        glDeleteProgram(self->egl_prog);
    }
    eglMakeCurrent(self->egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);
    if (self->egl_surf != EGL_NO_SURFACE)
      eglDestroySurface(self->egl_dpy, self->egl_surf);
    if (self->egl_ctx != EGL_NO_CONTEXT)
      eglDestroyContext(self->egl_dpy, self->egl_ctx);
  }
  if (self->drm)
    wpe_drm_device_unref(self->drm);
  g_clear_object(&self->screen);
  G_OBJECT_CLASS(xw_wpe_display_parent_class)->finalize(object);
}

static void xw_wpe_display_class_init(XWWpeDisplayClass *klass) {
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->finalize = xw_wpe_display_finalize;
  WPEDisplayClass *display_class = &klass->parent_class;
  display_class->connect = xw_wpe_display_connect;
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
  if (!display || !display->view || !ev || !wpe_view_get_mapped(display->view))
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

int xw_wpe_display_frames(XWWpeDisplay *display) {
  return display ? g_atomic_int_get(&display->frames) : 0;
}

int xw_wpe_display_dma_frames(XWWpeDisplay *display) {
  return display ? g_atomic_int_get(&display->dma_frames) : 0;
}

int xw_wpe_display_shm_frames(XWWpeDisplay *display) {
  return display ? g_atomic_int_get(&display->shm_frames) : 0;
}
