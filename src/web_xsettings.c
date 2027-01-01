#include "web_xsettings.h"

#include <stdint.h>
#include <string.h>

static uint16_t xw_xsettings_u16(const unsigned char *p, int be) {
  if (be)
    return (uint16_t)((p[0] << 8) | p[1]);
  return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t xw_xsettings_u32(const unsigned char *p, int be) {
  if (be)
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

int xw_xsettings_get_string(const unsigned char *data, size_t len,
                            const char *key, char *out, size_t out_size) {
  if (!data || !key || !out || out_size == 0 || len < 12)
    return 0;
  int be;
  if (data[0] == 0)
    be = 0;
  else if (data[0] == 1)
    be = 1;
  else
    return 0;
  size_t pos = 12;
  uint32_t count = xw_xsettings_u32(data + 8, be);
  size_t key_len = strlen(key);
  for (uint32_t i = 0; i < count; i++) {
    if (len - pos < 4)
      return 0;
    unsigned type = data[pos];
    size_t name_len = xw_xsettings_u16(data + pos + 2, be);
    pos += 4;
    uint64_t name_pad = ((uint64_t)name_len + 3) & ~(uint64_t)3;
    if (name_pad > len - pos)
      return 0;
    const unsigned char *name = data + pos;
    pos += name_pad;
    if (len - pos < 4)
      return 0;
    pos += 4;
    if (type == 0) {
      if (len - pos < 4)
        return 0;
      pos += 4;
    } else if (type == 1) {
      if (len - pos < 4)
        return 0;
      uint32_t value_len = xw_xsettings_u32(data + pos, be);
      pos += 4;
      uint64_t value_pad = ((uint64_t)value_len + 3) & ~(uint64_t)3;
      if ((uint64_t)value_len > len - pos || value_pad > len - pos)
        return 0;
      const unsigned char *value = data + pos;
      pos += value_pad;
      if (name_len == key_len && memcmp(name, key, key_len) == 0) {
        size_t copy = value_len < out_size - 1 ? value_len : out_size - 1;
        memcpy(out, value, copy);
        out[copy] = '\0';
        return 1;
      }
    } else if (type == 2) {
      if (len - pos < 8)
        return 0;
      pos += 8;
    } else {
      return 0;
    }
  }
  return 0;
}
