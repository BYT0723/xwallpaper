#include "web_wpe_platform_internal.h"
#include "web_wpe_settings.h"
#include "web_xsettings.h"

#include <X11/Xatom.h>
#include <X11/extensions/Xfixes.h>
#include <gio/gio.h>
#include <string.h>

typedef struct {
  int active;
  int refs;
  Display *dpy;
  XWSystemSettingsChangedFn changed;
  void *user_data;
  guint generation;
  guint debounce_id;
  int have_xfixes;
  int xfixes_event_base;
  Atom atom_selection;
  Atom atom_settings;
  Window xsettings_owner;
  char xsettings_theme[256];
  GSettings *iface_settings;
  GSettings *a11y_settings;
  GFileMonitor *gtk_mon[2];
  GFileMonitor *config_mon;
  GDBusConnection *bus;
  guint portal_sub;
  guint32 portal_scheme;
} XWSystemSettingsWatch;

static XWSystemSettingsWatch g_watch;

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

static int xw_wpe_gsettings_enabled(void) {
  const char *bus = g_getenv("DBUS_SESSION_BUS_ADDRESS");
  if (bus && bus[0])
    return 1;
  const char *backend = g_getenv("GSETTINGS_BACKEND");
  return backend && strcmp(backend, "memory") == 0;
}

static char *xw_wpe_gsettings_string(const char *schema_name,
                                     const char *key) {
  if (!xw_wpe_gsettings_enabled())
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
  if (!xw_wpe_gsettings_enabled())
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

static gboolean xw_wpe_settings_flush(gpointer user_data) {
  (void)user_data;
  g_watch.debounce_id = 0;
  if (g_watch.active && g_watch.changed)
    g_watch.changed(g_watch.user_data);
  return G_SOURCE_REMOVE;
}

static void xw_wpe_settings_schedule(void) {
  if (!g_watch.active || g_watch.debounce_id)
    return;
  g_watch.debounce_id = g_timeout_add(50, xw_wpe_settings_flush, NULL);
}

static int xw_wpe_ignore_x_error(Display *dpy, XErrorEvent *ev) {
  (void)dpy;
  (void)ev;
  return 0;
}

static void xw_wpe_xsettings_reload_property(void) {
  char theme[sizeof(g_watch.xsettings_theme)] = "";
  if (!g_watch.dpy || !g_watch.xsettings_owner)
    goto done;
  Atom type = None;
  int format = 0;
  unsigned long nitems = 0, after = 0;
  unsigned char *data = NULL;
  XErrorHandler old = XSetErrorHandler(xw_wpe_ignore_x_error);
  int rc = XGetWindowProperty(
      g_watch.dpy, g_watch.xsettings_owner, g_watch.atom_settings, 0, 65536,
      False, AnyPropertyType, &type, &format, &nitems, &after, &data);
  XSync(g_watch.dpy, False);
  XSetErrorHandler(old);
  if (rc == Success && data) {
    if (format == 8 && nitems > 0)
      (void)xw_xsettings_get_string(data, (size_t)nitems, "Net/ThemeName", theme,
                                    sizeof(theme));
    XFree(data);
  }
done:
  if (strcmp(g_watch.xsettings_theme, theme) != 0)
    strcpy(g_watch.xsettings_theme, theme);
}

static void xw_wpe_xsettings_refresh_owner(void) {
  if (!g_watch.dpy)
    return;
  g_watch.xsettings_owner =
      XGetSelectionOwner(g_watch.dpy, g_watch.atom_selection);
  if (g_watch.xsettings_owner) {
    XErrorHandler old = XSetErrorHandler(xw_wpe_ignore_x_error);
    XSelectInput(g_watch.dpy, g_watch.xsettings_owner, PropertyChangeMask);
    XSync(g_watch.dpy, False);
    XSetErrorHandler(old);
  }
  xw_wpe_xsettings_reload_property();
}

static int xw_wpe_session_bus(void) {
  const char *bus = g_getenv("DBUS_SESSION_BUS_ADDRESS");
  return bus && bus[0];
}

static void xw_wpe_gsettings_changed(GSettings *settings, gchar *key,
                                     gpointer user_data) {
  (void)settings;
  (void)key;
  (void)user_data;
  xw_wpe_settings_schedule();
}

static GSettings *xw_wpe_watch_gsettings(const char *schema_name) {
  GSettingsSchemaSource *source = g_settings_schema_source_get_default();
  if (!source)
    return NULL;
  GSettingsSchema *schema =
      g_settings_schema_source_lookup(source, schema_name, TRUE);
  if (!schema)
    return NULL;
  GSettings *settings = g_settings_new_full(schema, NULL, NULL);
  g_settings_schema_unref(schema);
  if (settings)
    g_signal_connect(settings, "changed",
                     G_CALLBACK(xw_wpe_gsettings_changed), NULL);
  return settings;
}

static void xw_wpe_setup_gtk_monitors(void);

static void xw_wpe_file_changed(GFileMonitor *monitor, GFile *file,
                                GFile *other, GFileMonitorEvent event,
                                gpointer user_data) {
  (void)monitor;
  (void)other;
  (void)event;
  if (!g_watch.active)
    return;
  int kind = GPOINTER_TO_INT(user_data);
  char *name = file ? g_file_get_basename(file) : NULL;
  if (kind == 2) {
    if (name && (strcmp(name, "gtk-3.0") == 0 ||
                 strcmp(name, "gtk-4.0") == 0)) {
      xw_wpe_setup_gtk_monitors();
      xw_wpe_settings_schedule();
    }
  } else if (!name || strcmp(name, "settings.ini") == 0) {
    xw_wpe_settings_schedule();
  }
  g_free(name);
}

static void xw_wpe_setup_gtk_monitors(void) {
  static const char *dirs[] = {"gtk-3.0", "gtk-4.0"};
  for (int i = 0; i < 2; i++) {
    if (g_watch.gtk_mon[i])
      continue;
    char *path = g_build_filename(g_get_user_config_dir(), dirs[i], NULL);
    GFile *dir = g_file_new_for_path(path);
    if (g_file_query_exists(dir, NULL)) {
      GFileMonitor *m = g_file_monitor_directory(dir, G_FILE_MONITOR_NONE,
                                                 NULL, NULL);
      if (m) {
        g_signal_connect(m, "changed", G_CALLBACK(xw_wpe_file_changed),
                         GINT_TO_POINTER(i));
        g_watch.gtk_mon[i] = m;
      }
    }
    g_object_unref(dir);
    g_free(path);
  }
}

static void xw_wpe_watch_files_init(void) {
  xw_wpe_setup_gtk_monitors();
  GFile *dir = g_file_new_for_path(g_get_user_config_dir());
  g_watch.config_mon =
      g_file_monitor_directory(dir, G_FILE_MONITOR_NONE, NULL, NULL);
  g_object_unref(dir);
  if (g_watch.config_mon)
    g_signal_connect(g_watch.config_mon, "changed",
                     G_CALLBACK(xw_wpe_file_changed), GINT_TO_POINTER(2));
}

static void xw_wpe_watch_gsettings_init(void) {
  if (!xw_wpe_gsettings_enabled())
    return;
  g_watch.iface_settings =
      xw_wpe_watch_gsettings("org.gnome.desktop.interface");
  g_watch.a11y_settings =
      xw_wpe_watch_gsettings("org.gnome.desktop.a11y.interface");
}

static int xw_wpe_gen_ok(gpointer user_data) {
  return g_watch.active &&
         GPOINTER_TO_UINT(user_data) == g_watch.generation;
}

static int xw_wpe_portal_unwrap_u32(GVariant *value, guint32 *out) {
  if (!value)
    return 0;
  GVariant *cur = g_variant_ref(value);
  while (g_variant_is_of_type(cur, G_VARIANT_TYPE_VARIANT)) {
    GVariant *next = g_variant_get_variant(cur);
    g_variant_unref(cur);
    cur = next;
  }
  int ok = 0;
  if (g_variant_is_of_type(cur, G_VARIANT_TYPE_UINT32)) {
    *out = g_variant_get_uint32(cur);
    ok = 1;
  }
  g_variant_unref(cur);
  return ok;
}

static void xw_wpe_portal_setting_changed(
    GDBusConnection *connection, const gchar *sender_name,
    const gchar *object_path, const gchar *interface_name,
    const gchar *signal_name, GVariant *parameters, gpointer user_data) {
  (void)connection;
  (void)sender_name;
  (void)object_path;
  (void)interface_name;
  (void)signal_name;
  (void)user_data;
  if (!g_watch.active || !parameters ||
      !g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ssv)")))
    return;
  GVariant *vn = g_variant_get_child_value(parameters, 0);
  GVariant *vk = g_variant_get_child_value(parameters, 1);
  const char *ns = g_variant_get_string(vn, NULL);
  const char *key = g_variant_get_string(vk, NULL);
  if (ns && key && strcmp(ns, "org.freedesktop.appearance") == 0 &&
      strcmp(key, "color-scheme") == 0) {
    GVariant *value = g_variant_get_child_value(parameters, 2);
    guint32 scheme = 0;
    if (xw_wpe_portal_unwrap_u32(value, &scheme) &&
        scheme != g_watch.portal_scheme) {
      g_watch.portal_scheme = scheme;
      xw_wpe_settings_schedule();
    }
    g_variant_unref(value);
  }
  g_variant_unref(vk);
  g_variant_unref(vn);
}

static void xw_wpe_portal_read_cb(GObject *source, GAsyncResult *res,
                                  gpointer user_data) {
  GError *err = NULL;
  GVariant *reply =
      g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, &err);
  if (!xw_wpe_gen_ok(user_data)) {
    if (reply)
      g_variant_unref(reply);
    if (err)
      g_error_free(err);
    return;
  }
  if (!reply) {
    if (err)
      g_error_free(err);
    return;
  }
  GVariant *value = g_variant_get_child_value(reply, 0);
  guint32 scheme = 0;
  if (xw_wpe_portal_unwrap_u32(value, &scheme) &&
      scheme != g_watch.portal_scheme) {
    g_watch.portal_scheme = scheme;
    xw_wpe_settings_schedule();
  }
  g_variant_unref(value);
  g_variant_unref(reply);
}

static void xw_wpe_portal_bus_cb(GObject *source, GAsyncResult *res,
                                 gpointer user_data) {
  (void)source;
  GError *err = NULL;
  GDBusConnection *bus = g_bus_get_finish(res, &err);
  if (!xw_wpe_gen_ok(user_data)) {
    if (bus)
      g_object_unref(bus);
    if (err)
      g_error_free(err);
    return;
  }
  if (!bus) {
    if (err)
      g_error_free(err);
    return;
  }
  g_watch.bus = bus;
  g_watch.portal_sub = g_dbus_connection_signal_subscribe(
      bus, "org.freedesktop.portal.Desktop",
      "org.freedesktop.portal.Settings", "SettingChanged",
      "/org/freedesktop/portal/desktop", "org.freedesktop.appearance",
      G_DBUS_SIGNAL_FLAGS_NONE, xw_wpe_portal_setting_changed, NULL, NULL);
  g_dbus_connection_call(
      bus, "org.freedesktop.portal.Desktop",
      "/org/freedesktop/portal/desktop", "org.freedesktop.portal.Settings",
      "Read",
      g_variant_new("(ss)", "org.freedesktop.appearance", "color-scheme"),
      G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL,
      xw_wpe_portal_read_cb, user_data);
}

static void xw_wpe_watch_portal_init(void) {
  if (!xw_wpe_session_bus())
    return;
  g_bus_get(G_BUS_TYPE_SESSION, NULL, xw_wpe_portal_bus_cb,
            GUINT_TO_POINTER(g_watch.generation));
}

int xw_wpe_settings_handle_xevent(XEvent *ev) {
  if (!g_watch.active || !ev || !g_watch.dpy)
    return 0;
  if (g_watch.have_xfixes &&
      ev->type == g_watch.xfixes_event_base + XFixesSelectionNotify) {
    XFixesSelectionNotifyEvent *se = (XFixesSelectionNotifyEvent *)ev;
    if (se->selection != g_watch.atom_selection)
      return 0;
    xw_wpe_xsettings_refresh_owner();
    xw_wpe_settings_schedule();
    return 1;
  }
  if (ev->type == PropertyNotify &&
      ev->xproperty.window == g_watch.xsettings_owner &&
      ev->xproperty.atom == g_watch.atom_settings) {
    xw_wpe_xsettings_reload_property();
    xw_wpe_settings_schedule();
    return 1;
  }
  return 0;
}

static void xw_wpe_settings_watch_cleanup(void) {
  g_watch.active = 0;
  if (g_watch.debounce_id) {
    g_source_remove(g_watch.debounce_id);
    g_watch.debounce_id = 0;
  }
  if (g_watch.dpy && g_watch.have_xfixes && g_watch.atom_selection) {
    XErrorHandler old = XSetErrorHandler(xw_wpe_ignore_x_error);
    XFixesSelectSelectionInput(g_watch.dpy, DefaultRootWindow(g_watch.dpy),
                               g_watch.atom_selection, 0);
    XSync(g_watch.dpy, False);
    XSetErrorHandler(old);
  }
  if (g_watch.bus && g_watch.portal_sub)
    g_dbus_connection_signal_unsubscribe(g_watch.bus, g_watch.portal_sub);
  g_clear_object(&g_watch.bus);
  for (int i = 0; i < 2; i++) {
    if (g_watch.gtk_mon[i])
      g_file_monitor_cancel(g_watch.gtk_mon[i]);
    g_clear_object(&g_watch.gtk_mon[i]);
  }
  if (g_watch.config_mon)
    g_file_monitor_cancel(g_watch.config_mon);
  g_clear_object(&g_watch.config_mon);
  g_clear_object(&g_watch.iface_settings);
  g_clear_object(&g_watch.a11y_settings);
  guint generation = g_watch.generation;
  memset(&g_watch, 0, sizeof(g_watch));
  g_watch.generation = generation;
}

int xw_wpe_settings_watch_start(Display *dpy, XWSystemSettingsChangedFn changed,
                                void *user_data) {
  if (!dpy || !changed)
    return -1;
  if (g_watch.active) {
    if (g_watch.dpy != dpy || g_watch.changed != changed ||
        g_watch.user_data != user_data)
      return -1;
    g_watch.refs++;
    return 0;
  }
  g_watch.generation++;
  g_watch.active = 1;
  g_watch.refs = 1;
  g_watch.dpy = dpy;
  g_watch.changed = changed;
  g_watch.user_data = user_data;
  g_watch.atom_selection = XInternAtom(dpy, "_XSETTINGS_S0", False);
  g_watch.atom_settings = XInternAtom(dpy, "_XSETTINGS_SETTINGS", False);
  int error_base = 0;
  g_watch.have_xfixes = XFixesQueryExtension(dpy, &g_watch.xfixes_event_base,
                                             &error_base);
  if (g_watch.have_xfixes) {
    XFixesSelectSelectionInput(
        dpy, DefaultRootWindow(dpy), g_watch.atom_selection,
        XFixesSetSelectionOwnerNotifyMask |
            XFixesSelectionWindowDestroyNotifyMask |
            XFixesSelectionClientCloseNotifyMask);
  }
  xw_wpe_xsettings_refresh_owner();
  xw_wpe_watch_gsettings_init();
  xw_wpe_watch_files_init();
  xw_wpe_watch_portal_init();
  return 0;
}

void xw_wpe_settings_watch_stop(void) {
  if (!g_watch.active)
    return;
  if (g_watch.refs > 1) {
    g_watch.refs--;
    return;
  }
  xw_wpe_settings_watch_cleanup();
}

static int xw_wpe_theme_name(const char *name) {
  if (!name || !name[0])
    return 0;
  char *low = g_ascii_strdown(name, -1);
  int res = 0;
  if (low && strstr(low, "dark"))
    res = 1;
  else if (low && strstr(low, "light"))
    res = -1;
  g_free(low);
  return res;
}

/* 1 = dark, -1 = light, 0 = undecided. */
static int xw_wpe_gsettings_theme(void) {
  if (!xw_wpe_gsettings_enabled())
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
  int xs = xw_wpe_theme_name(g_watch.xsettings_theme);
  if (xs > 0)
    return TRUE;
  if (xs < 0)
    return FALSE;
  if (g_watch.portal_scheme == 1)
    return TRUE;
  if (g_watch.portal_scheme == 2)
    return FALSE;
  return xw_wpe_gtk_config_dark() ? TRUE : FALSE;
}

void xw_wpe_apply_system_settings(WPEDisplay *display) {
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
