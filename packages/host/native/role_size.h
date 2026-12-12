// The last sixteen ordinary secondary windows, newest first. Only logical sizes cross runs.
// Keys cover the entire UTF-8 role (including long, path-like names). No role text goes on disk.
#ifndef MB_ROLE_SIZE_H
#define MB_ROLE_SIZE_H
#include <stdint.h>
#include <string.h>
#include "sha256.h"

typedef struct {
  unsigned char key[32];
  int32_t w, h;
} MbRoleSize;

typedef struct {
  MbRoleSize sizes[16];
  unsigned char digest[32];
} MbRoleSizes;

static inline int mb_role_valid(int w, int h) {
  return w > 0 && h > 0 && w <= 32767 && h <= 32767;
}

static inline void mb_role_init(MbRoleSize *s, const char *name, int panel, int borderless, int positioned) {
  memset(s, 0, sizeof *s);
  if (*name && !panel && !borderless && !positioned)
    mb_sha256_2(NULL, 0, (const unsigned char *)name, strlen(name), s->key);
}

static inline int mb_role_set(const MbRoleSize *s) {
  static const unsigned char empty[32] = {0};
  return memcmp(s->key, empty, sizeof empty) != 0;
}

static inline int mb_role_same(const MbRoleSize *a, const MbRoleSize *b) {
  return mb_role_set(a) && !memcmp(a->key, b->key, sizeof a->key);
}

static inline int mb_role_index(const MbRoleSizes *all, const MbRoleSize *s) {
  for (int i = 0; i < 16; i++)
    if (mb_role_same(s, &all->sizes[i])) return i;
  return -1;
}

// Return the old index so Windows can move the corresponding in-process position with it.
static inline int mb_role_keep(MbRoleSizes *all, const MbRoleSize *s) {
  if (!mb_role_set(s) || !mb_role_valid(s->w, s->h)) return -1;
  int at = mb_role_index(all, s);
  if (at < 0) at = 15;
  memmove(all->sizes + 1, all->sizes, (size_t)at * sizeof *s);
  all->sizes[0] = *s;
  return at;
}

static inline void mb_role_seal(MbRoleSizes *all) {
  mb_sha256_2((const unsigned char *)"sizes-v1", 8, (const unsigned char *)all->sizes, sizeof all->sizes, all->digest);
}

static inline int mb_role_load(MbRoleSizes *out, MbRoleSizes *file) {
  unsigned char saved[32];
  memcpy(saved, file->digest, sizeof saved);
  mb_role_seal(file);
  if (memcmp(saved, file->digest, sizeof saved)) return 0;
  for (int i = 0; i < 16; i++) {
    MbRoleSize *s = &file->sizes[i];
    if (mb_role_set(s) && (!mb_role_valid(s->w, s->h) || mb_role_index(file, s) != i)) return 0;
  }
  *out = *file;
  return 1;
}
#endif
