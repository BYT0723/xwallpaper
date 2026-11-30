#ifndef XW_WEB_PROPS_H
#define XW_WEB_PROPS_H

#include <stddef.h>

/* One Wallpaper Engine user property from project.json general.properties. */
#define XW_WEB_PROP_VALUE_MAX 1024
#define XW_WEB_PROP_LABEL_MAX 128
/* Sanity bound for a hostile 1 MiB project.json; real wallpapers stay in
 * the hundreds. The array itself grows to the property count. */
#define XW_WEB_PROPS_MAX 4096
typedef struct {
  char name[128];
  char type[32];
  char value[XW_WEB_PROP_VALUE_MAX];
  char label[XW_WEB_PROP_LABEL_MAX]; /* localized "text", sanitized for TSV */
  char mode[16];      /* directory: "ondemand" / "fetchall" (else empty) */
  char file_type[16]; /* directory: "image" / "video" (else empty) */
  char text[XW_WEB_PROP_LABEL_MAX]; /* combo: selected option label (localized) */
} XWWebProp;

/* Map a POSIX locale tag ("zh_CN.UTF-8", "ja_JP", "C") to a WE localization
 * key ("zh-chs", "ja-jp", "en-us"). Unknown tags fall back to en-us. */
void xw_web_props_locale_for(const char *tag, char *out, size_t n);

/* Same, using LC_ALL > LC_MESSAGES > LANG from the daemon environment. */
void xw_web_props_locale(char *out, size_t n);

/* Worst-case JS for one property: 127B name + 1024B value fully
 * \uXXXX-escaped (~7kB). Single-property callers size their buffer with
 * this; multi-property callers use xw_web_props_object_js_len(). */
#define XW_WEB_PROP_JS_MAX 8192

/* Parse project.json text, extract general.properties entries. Group
 * headings (entries without a "type") are skipped. locale is a WE key such
 * as "zh-chs" (NULL/empty = en-us); each property's "text" is resolved
 * against general.localization with same-language and en-us fallbacks.
 * On success *out is a malloc'd array (caller frees) and the count is
 * returned; *out is NULL when there are no properties. Returns -1 on bad
 * input, allocation failure, or more than XW_WEB_PROPS_MAX entries. */
int xw_web_props_parse(const char *json, size_t len, const char *locale,
                       XWWebProp **out);

/* Resolve the display label of a combo property's selected value from the
 * project.json text: general.properties.<name>.options[].label, translated
 * through general.localization when the label is a key. Unknown name, value
 * or non-combo properties return 0 with an empty string; bad input is -1. */
int xw_web_props_combo_text(const char *json, size_t len, const char *locale,
                            const char *name, const char *value,
                            char *out, size_t n);

/* Build a JS statement calling
 * window.wallpaperPropertyListener.applyUserProperties({name:{value:...}})
 * for n props. bool ("true"/"false") and slider (valid JSON number) values
 * are emitted as native JS values, matching WE; every other type is a
 * JSON-escaped string. Returns 0, or -1 when n <= 0, props/out is NULL, or
 * the buffer is too small. */
int xw_web_props_apply_js(const XWWebProp *props, int n,
                           char *out, size_t m);

/* Normalize a user-supplied value to WE form. color props accept the native
 * "r g b" triple (passed through) and #rrggbb/#rgb (converted); anything
 * else is rejected so bad input fails loudly instead of being silently
 * ignored by the page. Other types pass through untouched.
 * Returns 0 with the result in out, or -1 on bad input. */
int xw_web_props_normalize(const char *type, const char *value,
                            char *out, size_t m);

/* True (1) when a property value names a local path -- "file://..." or an
 * absolute POSIX path -- instead of a relative or http(s) resource. A
 * project.json default is untrusted wallpaper content, so callers must only
 * honor such a value when the user supplied it explicitly (--set-property).
 * NULL/empty returns 0. */
int xw_web_props_value_external(const char *value);

/* Build just the properties object literal: {"name":{"value":...},...}.
 * Used to sequence overrides after the page's own project.json fetch.
 * bool/slider values keep their native JS type (see xw_web_props_apply_js).
 * Returns 0, or -1 on bad input or a too-small buffer. */
int xw_web_props_object_js(const XWWebProp *props, int n,
                            char *out, size_t m);

/* Required buffer size for xw_web_props_object_js(), including the trailing
 * NUL. Returns 0 for invalid input (NULL/n<=0 or size overflow). */
size_t xw_web_props_object_js_len(const XWWebProp *props, int n);

#endif
