#ifndef XW_WEB_DIR_H
#define XW_WEB_DIR_H

#include <stddef.h>

/* 1 = http(s) URL, 0 = not. NULL-safe. */
int xw_web_is_http_url(const char *path);

/* Resolve a `set --web` input.
 * Returns 1 for http(s) URLs (root/entry untouched),
 * 0 for a local dir (root = abs dir, entry = project.json "file" when it
 * names an existing file, else "index.html"),
 * -1 for anything else (local files, missing dirs, dirs without an entry). */
int xw_web_resolve(const char *in, char *root, size_t rn, char *entry, size_t en);

/* Resolve a WE directory property value to a canonical path. Absolute
 * values are accepted only when allow_external is set: a project.json
 * default is untrusted workshop content, while --set-property is an
 * explicit user choice. Relative values always stay under root (realpath +
 * prefix check), so "../x" cannot escape a wallpaper default. Returns 0 on
 * success, -1 for missing/non-directory/escaping values. */
int xw_web_dir_value_resolve(const char *root, const char *value,
                             int allow_external, char *out, size_t n);

#endif /* XW_WEB_DIR_H */
