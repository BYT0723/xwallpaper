#include <stdint.h>
#include <string.h>

#include "../src/web_xsettings.h"
#include "harness.h"

static void put32(unsigned char *p, uint32_t v, int be) {
  if (be) {
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
  } else {
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
  }
}

static void put16(unsigned char *p, uint16_t v, int be) {
  if (be) {
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
  } else {
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
  }
}

static size_t string_setting(unsigned char *p, size_t off, int be,
                             const unsigned char **key, size_t key_len,
                             const char *val) {
  size_t vlen = strlen(val), kpad = (key_len + 3) & ~(size_t)3;
  size_t vpad = (vlen + 3) & ~(size_t)3;
  memset(p + off, 0, 4 + kpad + 4 + 4 + vpad);
  p[off] = 1;
  put16(p + off + 2, (uint16_t)key_len, be);
  memcpy(p + off + 4, *key, key_len);
  put32(p + off + 4 + kpad, 1, be);
  put32(p + off + 8 + kpad, (uint32_t)vlen, be);
  memcpy(p + off + 12 + kpad, val, vlen);
  return off + 12 + kpad + vpad;
}

static void test_parse_string_and_skip_other_types(void) {
  TEST_BEGIN("XSettings parser skips int/color and finds Net/ThemeName");
  unsigned char buf[512];
  memset(buf, 0, sizeof(buf));
  size_t off = 12;
  const unsigned char *k = (const unsigned char *)"Gtk/CursorThemeSize";
  size_t klen = strlen((const char *)k);
  /* integer setting */
  {
    size_t kpad = (klen + 3) & ~(size_t)3;
    memset(buf + off, 0, 4 + kpad + 4 + 4);
    buf[off] = 0;
    put16(buf + off + 2, (uint16_t)klen, 0);
    memcpy(buf + off + 4, k, klen);
    put32(buf + off + 4 + kpad, 2, 0);
    put32(buf + off + 8 + kpad, 28, 0);
    off += 12 + kpad;
  }
  const unsigned char *ck = (const unsigned char *)"Gtk/Foreground";
  size_t cklen = strlen((const char *)ck);
  {
    size_t kpad = (cklen + 3) & ~(size_t)3;
    memset(buf + off, 0, 4 + kpad + 4 + 8);
    buf[off] = 2;
    put16(buf + off + 2, (uint16_t)cklen, 0);
    memcpy(buf + off + 4, ck, cklen);
    off += 4 + kpad + 4 + 8;
  }
  const unsigned char *tk = (const unsigned char *)"Net/ThemeName";
  size_t tklen = strlen((const char *)tk);
  off = string_setting(buf, off, 0, &tk, tklen, "Adwaita-Dark");
  buf[0] = 0;
  put32(buf + 4, 42, 0);
  put32(buf + 8, 3, 0);
  char out[64] = "sentinel";
  TEST_CHECK_EQ_INT(xw_xsettings_get_string(buf, off, "Net/ThemeName", out,
                                            sizeof(out)), 1);
  TEST_CHECK_EQ_STR(out, "Adwaita-Dark");
  TEST_CHECK_EQ_INT(xw_xsettings_get_string(buf, off, "Gtk/Foreground", out,
                                            sizeof(out)), 0);
  TEST_CHECK_EQ_INT(xw_xsettings_get_string(buf, off, "Gtk/ThemeName", out,
                                            sizeof(out)), 0);
}

static void test_big_endian(void) {
  TEST_BEGIN("XSettings parser honors big-endian byte order");
  unsigned char buf[128];
  memset(buf, 0, sizeof(buf));
  buf[0] = 1;
  put32(buf + 4, 7, 1);
  put32(buf + 8, 1, 1);
  const unsigned char *tk = (const unsigned char *)"Net/ThemeName";
  size_t tklen = strlen((const char *)tk);
  size_t off = string_setting(buf, 12, 1, &tk, tklen, "WhiteSur-Light");
  char out[64];
  TEST_CHECK_EQ_INT(xw_xsettings_get_string(buf, off, "Net/ThemeName", out,
                                            sizeof(out)), 1);
  TEST_CHECK_EQ_STR(out, "WhiteSur-Light");
}

static void test_malformed(void) {
  TEST_BEGIN("XSettings parser rejects truncated properties");
  unsigned char buf[128];
  char out[64];
  TEST_CHECK_EQ_INT(xw_xsettings_get_string(buf, 11, "Net/ThemeName", out,
                                            sizeof(out)), 0);
  memset(buf, 0, sizeof(buf));
  buf[0] = 2;
  put32(buf + 8, 1, 0);
  TEST_CHECK_EQ_INT(xw_xsettings_get_string(buf, 12, "Net/ThemeName", out,
                                            sizeof(out)), 0);
  memset(buf, 0, sizeof(buf));
  buf[0] = 0;
  put32(buf + 8, 1, 0);
  const unsigned char *tk = (const unsigned char *)"Net/ThemeName";
  size_t tklen = strlen((const char *)tk);
  size_t off = string_setting(buf, 12, 0, &tk, tklen, "Adwaita-Dark");
  TEST_CHECK_EQ_INT(xw_xsettings_get_string(buf, off - 1, "Net/ThemeName",
                                            out, sizeof(out)), 0);
  TEST_CHECK_EQ_INT(xw_xsettings_get_string(buf, off, "Net/ThemeName", out,
                                            sizeof(out)), 1);
}

int main(void) {
  TEST_SUITE("web_xsettings");
  test_parse_string_and_skip_other_types();
  test_big_endian();
  test_malformed();
  TEST_SUMMARY();
}
