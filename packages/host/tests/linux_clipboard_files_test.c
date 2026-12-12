// Run on a private X server only. Link the host objects without starting an app.
#define _POSIX_C_SOURCE 200809L
#include <gtk/gtk.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "moonbit.h"

moonbit_string_t moonbit_make_string_raw(int32_t len) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + ((size_t)len + 1) * sizeof(uint16_t));
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  return (moonbit_string_t)(raw + 2);
}

moonbit_string_t moonbit_make_string(int32_t len, uint16_t fill) {
  moonbit_string_t s = moonbit_make_string_raw(len);
  for (int32_t i = 0; i < len; i++) s[i] = fill;
  return s;
}

moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + (size_t)len + 1);
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  uint8_t *p = (uint8_t *)(raw + 2);
  if (len > 0) memset(p, fill, (size_t)len);
  return p;
}

void moonbit_decref(void *p) { (void)p; }

static int g_failed;
#define CHECK(c) do { \
  if (!(c)) { \
    fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
    g_failed = 1; \
  } \
} while (0)

#include "linux_clipboard_files.h"

int main(int argc, char **argv) {
  if (argc < 2 || strcmp(argv[1], "--clipboard-files-only")) return 2;
  return test_clipboard_files(argc > 2 ? argv[2] : NULL);
}
