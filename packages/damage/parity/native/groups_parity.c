// groups.h for groups_parity_test.pion: a frame drawn out, every instance in its place (mb_groups_floats_all: none
// culled), each float's bits as a number.
#include "groups.h"

int32_t groups_parity_floats(double *bits, const float *frame, int32_t count) {
  size_t n = (size_t)count * MB_GROUP_INST;
  float *f = (float *)malloc(sizeof(float) * (n ? n : 1));
  if (!f) return 0;
  if (mb_groups_floats_all(f, frame, count) != count) {
    free(f);
    return 0;
  }
  for (size_t i = 0; i < n; i++) {
    int32_t b;
    memcpy(&b, &f[i], sizeof b);
    bits[i] = b;
  }
  free(f);
  return 1;
}

// head_way.h for head_way_parity_test.pion: a header's number at a moment, and dmath's exp, sin and cos, as bits.
int64_t head_way_parity_at(const double *n, double t) {
  float f = mb_way_at(n, t);
  int32_t b;
  memcpy(&b, &f, sizeof b);
  return b;
}

static int64_t head_way_parity_bits(double x) {
  int64_t b;
  memcpy(&b, &x, sizeof b);
  return b;
}

int64_t head_way_parity_path(const double *n, double t) { return head_way_parity_bits(mb_way_path_at(n, t)); }

int64_t head_way_parity_math(int32_t which, double x) {
  switch (which) {
  case 0: return head_way_parity_bits(mb_dm_exp(x));
  case 1: return head_way_parity_bits(mb_dm_sin(x));
  default: return head_way_parity_bits(mb_dm_cos(x));
  }
}

int64_t head_way_parity_ease(int32_t e, double t) { return head_way_parity_bits(mb_way_ease(e, t)); }

// A frame the host draws alone at `at` (mb_drive_frame) from `frame` (`count` instances) and the paths `ways`
// (`nways` of them, each an id then MB_WAY_NUMBERS numbers), into `out`: the instances written.
int32_t head_way_parity_drive(float *out, const float *frame, int32_t count, const double *ways, int32_t nways,
                              double until, double at) {
  mb_drive d;
  memset(&d, 0, sizeof d);
  mb_drive_presented(&d, frame, count);
  for (int32_t i = 0; i < nways; i++) {
    const double *w = ways + (size_t)i * (MB_WAY_NUMBERS + 1);
    mb_drive_way(&d, (int32_t)w[0], w + 1, MB_WAY_NUMBERS);
  }
  mb_drive_start(&d, until);
  int32_t r = mb_drive_due(&d, at) ? mb_drive_frame(&d, out, at) : -1;
  mb_drive_free(&d);
  return r;
}
