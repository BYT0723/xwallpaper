#ifndef XW_WEB_XSETTINGS_H
#define XW_WEB_XSETTINGS_H

#include <stddef.h>

int xw_xsettings_get_string(const unsigned char *data, size_t len,
                            const char *key, char *out, size_t out_size);

#endif
