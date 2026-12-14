// Primary window placement (size, maximized state, and X11 logical origin) plus secondary
// role window X11 logical origins and (version 2) outer frame sizes, persisted as a sealed cache
// beside window-sizes. A version 1 file (origins alone) is still read.
#ifndef MB_LINUX_PLACE_H
#define MB_LINUX_PLACE_H

#include <math.h>
#include <stdint.h>
#include <string.h>
#include "role_size.h"
#include "sha256.h"

#define MB_LINUX_PLACE_MAGIC 0x4C504C43u  // "LPLC"
#define MB_LINUX_PLACE_VERSION 2u
#define MB_LINUX_PLACE_MIN_VISIBLE_W 120
#define MB_LINUX_PLACE_MIN_VISIBLE_H 80

typedef struct {
  uint32_t valid;
  int32_t w, h;
  int32_t has_pos;
  int32_t x, y;
  uint32_t maximized;
} MbLinuxPrimaryPlace;

typedef struct {
  unsigned char key[32];
  int32_t x, y;
  int32_t frame_w, frame_h;  // the outer frame's size (logical points, the window manager's frame included); 0: unknown
} MbLinuxRolePlace;

typedef struct {
  uint32_t magic;
  uint32_t version;
  MbLinuxPrimaryPlace primary;
  MbLinuxRolePlace roles[16];
  unsigned char digest[32];
} MbLinuxPlaces;

// Version 1, read only: role origins without their frame sizes.
typedef struct {
  unsigned char key[32];
  int32_t x, y;
} MbLinuxRolePlaceV1;

typedef struct {
  uint32_t magic;
  uint32_t version;
  MbLinuxPrimaryPlace primary;
  MbLinuxRolePlaceV1 roles[16];
  unsigned char digest[32];
} MbLinuxPlacesV1;

static inline int mb_linux_place_pos_valid(int x, int y) {
  return x >= -32768 && x <= 32767 && y >= -32768 && y <= 32767;
}

static inline int mb_linux_role_place_set(const MbLinuxRolePlace *p) {
  static const unsigned char empty[32] = {0};
  return memcmp(p->key, empty, sizeof empty) != 0;
}

static inline int mb_linux_role_place_index(const MbLinuxPlaces *all, const unsigned char key[32]) {
  static const unsigned char empty[32] = {0};
  if (!all || !key || !memcmp(key, empty, sizeof empty)) return -1;
  for (int i = 0; i < 16; i++) {
    if (!memcmp(all->roles[i].key, key, 32)) return i;
  }
  return -1;
}

// A role's place: its outer frame's origin and (frame_w x frame_h > 0) size, so which monitor it was on is told by its
// own frame when it opens again; 0 x 0 where the size is not known.
static inline int mb_linux_places_keep_role_frame(MbLinuxPlaces *all, const unsigned char key[32], int x, int y,
                                                  int frame_w, int frame_h) {
  static const unsigned char empty[32] = {0};
  if (!all || !key || !memcmp(key, empty, sizeof empty) || !mb_linux_place_pos_valid(x, y)) return -1;
  if (frame_w <= 0 || frame_h <= 0 || frame_w > 32767 || frame_h > 32767) frame_w = frame_h = 0;
  int at = mb_linux_role_place_index(all, key);
  if (at == 0 && all->roles[0].x == x && all->roles[0].y == y && all->roles[0].frame_w == frame_w &&
      all->roles[0].frame_h == frame_h)
    return 0;
  if (at < 0) at = 15;
  memmove(all->roles + 1, all->roles, (size_t)at * sizeof all->roles[0]);
  memcpy(all->roles[0].key, key, 32);
  all->roles[0].x = x;
  all->roles[0].y = y;
  all->roles[0].frame_w = frame_w;
  all->roles[0].frame_h = frame_h;
  return 1;
}

static inline int mb_linux_places_keep_role(MbLinuxPlaces *all, const unsigned char key[32], int x, int y) {
  return mb_linux_places_keep_role_frame(all, key, x, y, 0, 0);
}

static inline int mb_linux_places_find_role_frame(const MbLinuxPlaces *all, const unsigned char key[32], int *out_x,
                                                  int *out_y, int *out_fw, int *out_fh) {
  int at = mb_linux_role_place_index(all, key);
  if (at < 0 || !mb_linux_place_pos_valid(all->roles[at].x, all->roles[at].y)) return 0;
  if (out_x) *out_x = all->roles[at].x;
  if (out_y) *out_y = all->roles[at].y;
  if (out_fw) *out_fw = all->roles[at].frame_w;
  if (out_fh) *out_fh = all->roles[at].frame_h;
  return 1;
}

static inline int mb_linux_places_find_role(const MbLinuxPlaces *all, const unsigned char key[32], int *out_x,
                                            int *out_y) {
  return mb_linux_places_find_role_frame(all, key, out_x, out_y, NULL, NULL);
}

static inline int mb_linux_places_keep_primary(MbLinuxPlaces *all, int w, int h, int has_pos, int x, int y,
                                               int maximized) {
  if (!all || !mb_role_valid(w, h)) return -1;
  if (has_pos && !mb_linux_place_pos_valid(x, y)) has_pos = 0;
  MbLinuxPrimaryPlace next;
  memset(&next, 0, sizeof next);
  next.valid = 1;
  next.w = w;
  next.h = h;
  next.has_pos = has_pos ? 1 : 0;
  next.x = has_pos ? x : 0;
  next.y = has_pos ? y : 0;
  next.maximized = maximized ? 1u : 0u;
  if (!memcmp(&all->primary, &next, sizeof next)) return 0;
  all->primary = next;
  return 1;
}

static inline void mb_linux_places_seal(MbLinuxPlaces *all) {
  all->magic = MB_LINUX_PLACE_MAGIC;
  all->version = MB_LINUX_PLACE_VERSION;
  size_t payload_len = (size_t)((const unsigned char *)all->digest - (const unsigned char *)all);
  mb_sha256_2((const unsigned char *)"linux-places-v2", 15, (const unsigned char *)all, payload_len, all->digest);
}

static inline int mb_linux_places_load(MbLinuxPlaces *out, MbLinuxPlaces *file) {
  if (!out || !file) return 0;
  if (file->magic != MB_LINUX_PLACE_MAGIC || file->version != MB_LINUX_PLACE_VERSION) return 0;
  unsigned char saved[32];
  memcpy(saved, file->digest, sizeof saved);
  mb_linux_places_seal(file);
  if (memcmp(saved, file->digest, sizeof saved) != 0) return 0;
  if (file->primary.valid) {
    if (file->primary.valid != 1 || !mb_role_valid(file->primary.w, file->primary.h)) return 0;
    if (file->primary.has_pos != 0 && file->primary.has_pos != 1) return 0;
    if (file->primary.has_pos && !mb_linux_place_pos_valid(file->primary.x, file->primary.y)) return 0;
    if (file->primary.maximized > 1u) return 0;
  }
  for (int i = 0; i < 16; i++) {
    const MbLinuxRolePlace *p = &file->roles[i];
    if (mb_linux_role_place_set(p) &&
        (!mb_linux_place_pos_valid(p->x, p->y) || mb_linux_role_place_index(file, p->key) != i ||
         p->frame_w < 0 || p->frame_h < 0 || (p->frame_w == 0) != (p->frame_h == 0)))
      return 0;
  }
  *out = *file;
  return 1;
}

// A places file of `len` bytes as version 2, a version 1 file read too (its roles' frame sizes 0): 0 where it is
// neither, or does not hold.
static inline int mb_linux_places_parse(const void *data, size_t len, MbLinuxPlaces *out) {
  if (!data || !out) return 0;
  if (len == sizeof(MbLinuxPlaces)) {
    MbLinuxPlaces file;
    memcpy(&file, data, sizeof file);
    return mb_linux_places_load(out, &file);
  }
  if (len != sizeof(MbLinuxPlacesV1)) return 0;
  MbLinuxPlacesV1 old;
  memcpy(&old, data, sizeof old);
  if (old.magic != MB_LINUX_PLACE_MAGIC || old.version != 1u) return 0;
  unsigned char digest[32];
  size_t payload_len = (size_t)((const unsigned char *)old.digest - (const unsigned char *)&old);
  mb_sha256_2((const unsigned char *)"linux-places-v1", 15, (const unsigned char *)&old, payload_len, digest);
  if (memcmp(digest, old.digest, sizeof digest) != 0) return 0;
  MbLinuxPlaces next;
  memset(&next, 0, sizeof next);
  next.magic = MB_LINUX_PLACE_MAGIC;
  next.version = MB_LINUX_PLACE_VERSION;
  next.primary = old.primary;
  for (int i = 0; i < 16; i++) {
    memcpy(next.roles[i].key, old.roles[i].key, 32);
    next.roles[i].x = old.roles[i].x;
    next.roles[i].y = old.roles[i].y;
  }
  mb_linux_places_seal(&next);
  return mb_linux_places_load(out, &next);
}

// Convert X11 root physical client origin (rx, ry), WM frame extents (frame_left, frame_top),
// and integer GTK/X11 scale factor (>= 1) into outer-frame logical points.
static inline void mb_linux_x11_client_to_logical_frame_pos(int rx, int ry, int frame_left, int frame_top, int scale,
                                                            int *out_x, int *out_y) {
  int s = scale >= 1 ? scale : 1;
  int fx = rx - (frame_left > 0 ? frame_left : 0);
  int fy = ry - (frame_top > 0 ? frame_top : 0);
  long lx = lround((double)fx / (double)s);
  long ly = lround((double)fy / (double)s);
  if (lx < -32768) lx = -32768;
  if (lx > 32767) lx = 32767;
  if (ly < -32768) ly = -32768;
  if (ly > 32767) ly = 32767;
  if (out_x) *out_x = (int)lx;
  if (out_y) *out_y = (int)ly;
}

// Return the monitor index whose work area overlaps (x, y, w, h) most (requiring a reachable
// intersection and titlebar top within the monitor's vertical range), or -1 if off-screen.
static inline int mb_linux_place_match_monitor(int x, int y, int w, int h, const double *work4, int n) {
  if (!work4 || n <= 0 || w <= 0 || h <= 0) return -1;
  int min_w = w < MB_LINUX_PLACE_MIN_VISIBLE_W ? w : MB_LINUX_PLACE_MIN_VISIBLE_W;
  int min_h = h < MB_LINUX_PLACE_MIN_VISIBLE_H ? h : MB_LINUX_PLACE_MIN_VISIBLE_H;
  int best = -1;
  double best_area = 0.0;
  for (int i = 0; i < n; i++) {
    double mx = work4[i * 4 + 0];
    double my = work4[i * 4 + 1];
    double mw = work4[i * 4 + 2];
    double mh = work4[i * 4 + 3];
    if (mw <= 0.0 || mh <= 0.0) continue;
    // Titlebar / top edge must be reachable inside this monitor's work area.
    if ((double)y < my - 24.0 || (double)y > my + mh - (double)min_h) continue;
    double ix0 = (double)x > mx ? (double)x : mx;
    double iy0 = (double)y > my ? (double)y : my;
    double ix1 = (double)(x + w) < (mx + mw) ? (double)(x + w) : (mx + mw);
    double iy1 = (double)(y + h) < (my + mh) ? (double)(y + h) : (my + mh);
    double iw = ix1 - ix0;
    double ih = iy1 - iy0;
    if (iw >= (double)min_w && ih >= (double)min_h) {
      double area = iw * ih;
      if (best < 0 || area > best_area) {
        best = i;
        best_area = area;
      }
    }
  }
  return best;
}

#endif
