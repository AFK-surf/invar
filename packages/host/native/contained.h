// A contained capture's coordinates and rounded boundaries, passed to the shared corner shader. The mapping takes
// capture-local pixel coordinates to the scene's points; GL's y step is negative, Metal and D3D's positive.
typedef struct {
  float map[4], box[4], rr[4], clip[4], rc[4], rs[4], outer[4], orc[4], ors[4];
} MBContained;

// A frosted glass is contained (its capture's pixels outside its rounded cut taken from inside it, the pre-pass mode 3)
// when its slot 7 says so (below 0), or when it is a progressive blur (slot 22 below -0.5) cut round: its blur would
// else take in what lies around the cut (a sheet's dim beyond its corners). A progressive blur's box is its capture's,
// `cap` (scene points: x0, y0, x1, y1, reaching past the edges it fades at), with its own, so the reach is kept and
// only the cut's outside is taken from inside (its own corners, rr, then round the capture's box: a soft scroll edge has
// none of its own, its rounding the clip's).
static int mb_contained_make_in(MBContained *c, const float *a, float x, float y, float dx, float dy, const float *cap) {
  int rounded = a[4] != 0.0f;
  for (int i = 0; i < 4; i++) rounded |= a[24 + i] > 0 || a[44 + i] > 0;
  int progressive = a[22] < -0.5f;
  if ((int)(a[5] + 0.5f) != 5 || (a[7] >= 0 && !progressive) || !rounded) return 0;
  c->map[0] = x; c->map[1] = y; c->map[2] = dx; c->map[3] = dy;
  c->box[0] = a[0]; c->box[1] = a[1]; c->box[2] = a[0] + a[2]; c->box[3] = a[1] + a[3];
  if (progressive && cap) {
    if (cap[0] < c->box[0]) c->box[0] = cap[0];
    if (cap[1] < c->box[1]) c->box[1] = cap[1];
    if (cap[2] > c->box[2]) c->box[2] = cap[2];
    if (cap[3] > c->box[3]) c->box[3] = cap[3];
  }
  for (int i = 0; i < 4; i++) {
    c->rr[i] = a[36 + i]; c->rc[i] = a[24 + i]; c->rs[i] = a[28 + i];
    c->outer[i] = a[40 + i]; c->orc[i] = a[44 + i]; c->ors[i] = a[48 + i];
  }
  // (the rounded shape it is cut to whole, 60-63; with none, its square cut, 16-19)
  int has_rc = a[24] > 0 || a[25] > 0 || a[26] > 0 || a[27] > 0;
  for (int i = 0; i < 4; i++) c->clip[i] = has_rc ? a[60 + i] : a[16 + i];
  return 1;
}
