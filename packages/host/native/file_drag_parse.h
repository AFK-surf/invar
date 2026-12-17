#ifndef MB_FILE_DRAG_PARSE_H
#define MB_FILE_DRAG_PARSE_H
#include <stdint.h>
#include <string.h>

// Check the entire bounded buffer before walking it as count C strings.
static inline int mb_drag_paths_valid(const uint8_t *paths, int32_t len, int32_t count) {
  if (!paths || count <= 0 || len / 2 < count) return 0;
  const uint8_t *end = paths + len;
  for (int32_t i = 0; i < count; ++i) {
    if (paths == end || !*paths) return 0;
    const uint8_t *nul = (const uint8_t *)memchr(paths, 0, (size_t)(end - paths));
    if (!nul) return 0;
    paths = nul + 1;
  }
  return paths == end;
}

// Append one UTF-16 name, keeping the extra terminator required by CF_HDROP.
static inline int mb_drag_append_wide(uint16_t *out, size_t capacity, size_t *used,
                                      const uint16_t *name, size_t units) {
  if (!units || *used > capacity || capacity - *used < 2 || units > capacity - *used - 2) return 0;
  memcpy(out + *used, name, units * sizeof(*name));
  *used += units;
  out[(*used)++] = 0;
  out[*used] = 0;
  return 1;
}
#endif
