#include "web_wpe_platform_internal.h"

#include <gio/gio.h>
#include <string.h>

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
