#ifndef MB_INST_TID_H
#define MB_INST_TID_H

// Slot 20 is an image or layer (4, 17), a glass capture (5, 6) or a native view (9).
// Other kinds carry data here, including a shadow's arrow (2) and a gradient's t0 (11).
// Only decode IDs on the CPU. Keep the payload intact for shaders and cache comparisons.
static inline float mb_inst_tid_f(int kind, float slot20) {
  return (kind == 4 || kind == 5 || kind == 6 || kind == 9 || kind == 17) ? slot20 : 0.0f;
}

static inline float mb_inst_tid(const float *b) {
  return b[20] == 0.0f ? 0.0f : mb_inst_tid_f((int)(b[5] + 0.5f), b[20]);
}

#endif
