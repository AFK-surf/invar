#include "iv_wire.h"
#include "../native/groups.h"

_Static_assert(IV_INSTANCE_FLOATS == MB_GROUP_INST, "expanded instances must match wire v1");

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t mask[] = {1, 2, 3};
static const uint8_t image[] = {5, 6, 7, 255};
static const float quad[IV_INSTANCE_FLOATS] = {
    [0] = -1.25f, [2] = 4, [3] = 7, [5] = 6, [14] = -1, [16] = -1e9f, [19] = 1e9f, [20] = -1, [63] = 42};
static const iv_base live = {
    .epoch = UINT64_C(0x123456789abcdef0), .generation = 45, .serial = 71,
    .surface = 2, .atlas_generation = 7, .capabilities = IV_CAP_BACKDROP};

static iv_frame frame(void) {
  return (iv_frame){
      .struct_size = sizeof(iv_frame), .abi_version = IV_WIRE_V1,
      .capabilities = IV_CAP_BACKDROP, .backdrop = 4,
      .epoch = live.epoch, .generation = live.generation, .surface = live.surface,
      .serial = live.serial + 1, .base_serial = live.serial, .ticket = UINT64_MAX,
      .slot = IV_SLOTS - 1, .atlas_generation = live.atlas_generation,
      .width = 680, .height = 420, .logical_width = 340, .logical_height = 210,
      .origin_x = -2, .origin_y = 0.5f, .scale = 2, .clear = {0, 0.25f, 0.5f, 1},
      .instance_count = 1, .damage_count = 1, .damage = {{679, 419, 1, 1}},
      .update_count = 3, .updates = {
          {12, IV_R8, {4, 8, 3, 1}, sizeof(mask), mask},
          {22, IV_BGRA8_PREMUL, {0, 0, 1, 1}, sizeof(image), image},
          {.id = 11, .format = IV_DROP}}};
}

static size_t encode(iv_frame *f, uint8_t *p) {
  size_t n = 0;
  assert(iv_wire_encode(f, quad, IV_INSTANCE_FLOATS, p, 1024, &n) == IV_OK);
  return n;
}

static void put(uint8_t *p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (i * 8));
}

static void reject(const uint8_t *p, size_t n, const iv_base *base, iv_result error) {
  iv_frame out = {.struct_size = sizeof(out), .ticket = 456};
  float data[IV_INSTANCE_FLOATS] = {99};
  assert(iv_wire_decode(p, n, base, &out, data, IV_INSTANCE_FLOATS) == error);
  assert(out.ticket == 456 && data[0] == 99);
}

static void round_trip(void) {
  uint8_t raw[1026], copy[1024];
  uint8_t *p = raw + 1;
  iv_frame f = frame(), out = {.struct_size = sizeof(out)};
  size_t n = encode(&f, p);
  assert(n == 527 && !memcmp(p, "IVFR", 4));
  const uint8_t epoch[] = {240, 222, 188, 154, 120, 86, 52, 18};
  assert(!memcmp(p + 24, epoch, 8));
  assert(p[86] == 0 && p[87] == 64 && p[266] == 160 && p[267] == 191);
  float data[IV_INSTANCE_FLOATS];
  assert(iv_wire_decode(p, n, &live, &out, data, IV_INSTANCE_FLOATS) == IV_OK);
  assert(!memcmp(quad, data, sizeof(quad)) && out.ticket == UINT64_MAX);
  assert(out.slot == f.slot && out.surface == f.surface && out.generation == f.generation);
  assert(out.damage[0].x == 679 && out.updates[0].pixels == p + 520);
  assert(!memcmp(out.updates[1].pixels, image, sizeof(image)) && !out.updates[2].pixels);
  size_t used;
  assert(iv_wire_encode(&out, data, IV_INSTANCE_FLOATS, copy, n, &used) == IV_OK);
  assert(used == n && !memcmp(copy, p, n));
  assert(iv_wire_decode(p, n, &live, &out, data, IV_INSTANCE_FLOATS - 1) == IV_NO_SPACE);
  assert(iv_wire_decode(p, n, &live, &out, NULL, IV_INSTANCE_FLOATS) == IV_NO_SPACE);
  out.struct_size--;
  assert(iv_wire_decode(p, n, &live, &out, data, IV_INSTANCE_FLOATS) == IV_INVALID);
  assert(iv_wire_encode(&f, quad, IV_INSTANCE_FLOATS, copy, n - 1, &used) == IV_NO_SPACE && !used);
  assert(iv_wire_encode(&f, quad, IV_INSTANCE_FLOATS - 1, copy, n, &used) == IV_INVALID);
}

static void malformed(void) {
  uint8_t p[1024];
  iv_frame f = frame();
  size_t n = encode(&f, p);
  for (size_t i = 0; i < n; ++i) {
    uint8_t *short_packet = malloc(i ? i : 1);
    assert(short_packet);
    memcpy(short_packet, p, i);
    reject(short_packet, i, &live, IV_INVALID);
    if (i >= 152) {
      put(short_packet + 16, (uint32_t)i);
      reject(short_packet, i, &live, IV_INVALID);
    }
    free(short_packet);
  }
  reject(p, SIZE_MAX, &live, IV_LIMIT);
  reject(NULL, n, &live, IV_INVALID);
  reject(p, n, NULL, IV_INVALID);
  p[n] = 0;
  put(p + 16, (uint32_t)n + 1);
  reject(p, n + 1, &live, IV_INVALID);
  const struct { size_t offset; uint32_t value; iv_result error; } bad[] = {
      {0, 0, IV_INVALID}, {4, 151, IV_INVALID}, {8, 2, IV_UNSUPPORTED},
      {12, 2, IV_UNSUPPORTED}, {12, 0, IV_INVALID}, {16, UINT32_MAX, IV_INVALID},
      {20, 4, IV_UNSUPPORTED}, {20, IV_FULL_RESOURCES, IV_INVALID},
      {20, IV_FULL_FRAME, IV_INVALID}, {32, 0, IV_INVALID}, {36, IV_SLOTS, IV_INVALID},
      {40, 0, IV_INVALID}, {48, 0, IV_INVALID}, {56, 72, IV_INVALID},
      {76, IV_MAX_SIDE + 1, IV_LIMIT}, {80, 0, IV_INVALID}, {84, 0, IV_INVALID},
      {84, 0x7fc00000, IV_INVALID}, {88, 0xff800000, IV_INVALID}, {96, 0x3f800000, IV_INVALID},
      {104, 0x40000000, IV_INVALID}, {124, UINT32_MAX, IV_LIMIT},
      {128, UINT32_MAX, IV_LIMIT}, {132, UINT32_MAX, IV_LIMIT},
      {136, 151, IV_INVALID}, {140, 152, IV_INVALID}, {144, 265, IV_INVALID},
      {148, UINT32_MAX, IV_INVALID}, {152, UINT32_MAX, IV_INVALID}, {160, 2, IV_INVALID},
      {168, 0, IV_INVALID}, {172, 55, IV_UNSUPPORTED}, {176, UINT32_MAX, IV_INVALID},
      {184, 0, IV_INVALID}, {192, 519, IV_INVALID}, {196, UINT32_MAX, IV_INVALID},
      {224, 522, IV_INVALID}, {224, 524, IV_INVALID}, {228, 3, IV_INVALID},
      {240, 1, IV_INVALID}, {260, 1, IV_INVALID}, {264, 0x7f800000, IV_INVALID},
      {284, 0x41500000, IV_INVALID}, {284, 0x3fc00000, IV_INVALID},
      {284, 0x41600000, IV_INVALID}, {284, 0x41700000, IV_INVALID},
      {328, 0x7fc00000, IV_INVALID}, {284, 0x41a00000, IV_INVALID}, {516, 0x7fc00000, IV_INVALID},
      {516, 0x7f7fffff, IV_INVALID}};
  for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
    encode(&f, p);
    put(p + bad[i].offset, bad[i].value);
    reject(p, n, &live, bad[i].error);
  }
}

static void expanded_group(void) {
  iv_frame f = frame(), out = {.struct_size = sizeof(out)};
  float header[MB_GROUP_INST] = {[0] = 3, [5] = MB_GROUP_HEAD, [12] = 9, [14] = 1};
  float expanded[MB_GROUP_INST], decoded[MB_GROUP_INST];
  uint8_t p[1024];
  size_t n;
  assert(iv_wire_encode(&f, header, MB_GROUP_INST, p, sizeof(p), &n) == IV_INVALID);
  double moves[] = {0};
  mb_host_group_set(9, quad, moves, 1);
  assert(mb_groups_floats(expanded, header, 1) == 1);
  mb_host_group_drop(9);
  assert(expanded[0] == quad[0] + 3);
  assert(iv_wire_encode(&f, expanded, MB_GROUP_INST, p, sizeof(p), &n) == IV_OK);
  assert(iv_wire_decode(p, n, &live, &out, decoded, MB_GROUP_INST) == IV_OK);
  assert(!memcmp(expanded, decoded, sizeof(decoded)));
}

static void single_bit_changes(void) {
  iv_frame f = frame(), out = {.struct_size = sizeof(out)};
  float data[IV_INSTANCE_FLOATS];
  uint8_t p[1024], copy[1024];
  size_t n = encode(&f, p), used;
  for (size_t i = 0; i < n; ++i) {
    for (unsigned bit = 1; bit <= 128; bit <<= 1) {
      p[i] ^= (uint8_t)bit;
      if (iv_wire_decode(p, n, &live, &out, data, IV_INSTANCE_FLOATS) == IV_OK) {
        assert(iv_wire_encode(&out, data, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_OK);
        assert(used == n && !memcmp(p, copy, n));
      }
      p[i] ^= (uint8_t)bit;
    }
  }
}

static void check_sequence(const float *data, uint32_t n, iv_result expected) {
  uint8_t packet[4096];
  float copy[12 * IV_INSTANCE_FLOATS] = {0};
  iv_frame f = frame(), out = {.struct_size = sizeof(out), .ticket = 123};
  f.instance_count = n;
  f.update_count = 0;
  size_t count = n * IV_INSTANCE_FLOATS, used = 0;
  assert(count <= sizeof(copy) / sizeof(*copy));
  assert(iv_wire_encode(&f, data, count, packet, sizeof(packet), &used) == expected);
  if (expected != IV_OK) {
    // Build a valid envelope independently, then replace its final section.
    assert(!used);
    assert(iv_wire_encode(&f, copy, count, packet, sizeof(packet), &used) == IV_OK);
    for (size_t j = 0; j < count; ++j) {
      uint32_t bits;
      memcpy(&bits, data + j, sizeof(bits));
      put(packet + used - 4 * (count - j), bits);
    }
  }
  copy[0] = 77;
  assert(iv_wire_decode(packet, used, &live, &out, copy, count) == expected);
  if (expected == IV_OK) assert(!memcmp(copy, data, count * sizeof(float)));
  else assert(copy[0] == 77 && out.ticket == 123);
}

static void sequence(void) {
  enum { S = IV_INSTANCE_FLOATS };
  float data[12 * S] = {[5] = 14, [S + 5] = 8, [S + 12] = 1, [2 * S + 5] = 15};
  check_sequence(data, 3, IV_INVALID);  // outer push, child pop
  data[5] = 8;
  data[12] = 1;
  data[S + 5] = 14;
  data[S + 12] = 0;
  check_sequence(data, 3, IV_INVALID);  // child push, outer pop
  data[12] = 2;
  check_sequence(data, 3, IV_INVALID);  // both skipped
  data[12] = 1;
  const int skipped[] = {5, 6, 8, 9, 12};
  for (size_t i = 0; i < sizeof(skipped) / sizeof(*skipped); ++i) {
    data[S + 5] = (float)skipped[i];
    check_sequence(data, 2, IV_INVALID);
  }
  data[S + 5] = 0;
  data[S + 20] = -1;
  check_sequence(data, 2, IV_INVALID);
  data[S + 20] = 0;
  check_sequence(data, 2, IV_OK);
  data[12] = 2;
  check_sequence(data, 2, IV_INVALID);
  data[12] = 0;
  check_sequence(data, 1, IV_OK);

  memset(data, 0, sizeof(data));
  for (int i = 0; i < 4; ++i) {
    data[i * S + 5] = 14;
    data[(11 - i) * S + 5] = 15;
  }
  data[4 * S + 5] = data[6 * S + 5] = 8;
  data[4 * S + 12] = data[6 * S + 12] = 1;
  check_sequence(data, 12, IV_OK);
  data[4 * S + 5] = 14;
  data[7 * S + 5] = 15;
  data[6 * S + 5] = 0;
  check_sequence(data, 12, IV_INVALID);
}

static void replay(void) {
  uint8_t p[1024];
  iv_frame f = frame(), out = {.struct_size = sizeof(out)};
  iv_base b = live;
  size_t n = encode(&f, p);
  b.epoch++;
  reject(p, n, &b, IV_STALE);
  b = live;
  b.generation++;
  reject(p, n, &b, IV_STALE);
  b = live;
  b.surface++;
  reject(p, n, &b, IV_STALE);
  b = live;
  b.serial++;
  reject(p, n, &b, IV_STALE);
  b = live;
  b.atlas_generation++;
  reject(p, n, &b, IV_NEED_FULL);
  b = live;
  b.capabilities = 0;
  reject(p, n, &b, IV_UNSUPPORTED);
  b = live;
  b.serial--;
  reject(p, n, &b, IV_NEED_FULL);
  b.serial = 0;
  reject(p, n, &b, IV_NEED_FULL);
  f.flags = IV_FULL_FRAME;
  f.base_serial = f.instance_count = f.damage_count = f.update_count = 0;
  n = encode(&f, p);
  reject(p, n, &b, IV_NEED_FULL);
  f.flags |= IV_FULL_RESOURCES;
  f.epoch = ++b.epoch;
  f.atlas_generation++;
  n = encode(&f, p);
  assert(n == 152 && iv_wire_decode(p, n, &b, &out, NULL, 0) == IV_OK);
  assert(out.atlas_generation == f.atlas_generation && out.ticket == f.ticket);
}

static void limits(void) {
  uint8_t *p = malloc(IV_MAX_BYTES), *pixels = calloc(IV_MAX_BYTES, 1);
  size_t count = IV_MAX_INSTANCES * IV_INSTANCE_FLOATS, n = 1;
  float *data = calloc(count, sizeof(float));
  assert(p && pixels && data);
  iv_frame f = frame(), out = {.struct_size = sizeof(out)};
  f.instance_count = IV_MAX_INSTANCES;
  f.damage_count = IV_MAX_DAMAGE;
  for (uint32_t i = 1; i < f.damage_count; ++i) f.damage[i] = f.damage[0];
  f.update_count = IV_MAX_UPDATES;
  for (uint32_t i = 0; i < f.update_count; ++i) f.updates[i] = (iv_update){.id = i + 1};
  assert(iv_wire_encode(&f, data, count, p, IV_MAX_BYTES, &n) == IV_OK);
  uint32_t room = IV_MAX_BYTES - (uint32_t)n;
  f.updates[0] = (iv_update){1, IV_R8, {0, 0, 1024, room / 1024}, room / 1024 * 1024, pixels};
  f.updates[1] = (iv_update){2, IV_R8, {0, 0, room % 1024, 1}, room % 1024, pixels};
  assert(iv_wire_encode(&f, data, count, p, IV_MAX_BYTES, &n) == IV_OK && n == IV_MAX_BYTES);
  assert(iv_wire_decode(p, n, &live, &out, data, count) == IV_OK);
  f.updates[1].length++;
  f.updates[1].rect.width++;
  assert(iv_wire_encode(&f, data, count, p, IV_MAX_BYTES, &n) == IV_LIMIT && !n);
  f.updates[0].rect = (iv_rect){0, 0, IV_MAX_SIDE, IV_MAX_SIDE};
  f.updates[0].format = IV_BGRA8_PREMUL;
  assert(iv_wire_encode(&f, data, count, p, IV_MAX_BYTES, &n) == IV_LIMIT);
  f = frame();
  f.updates[0].pixels = NULL;
  assert(iv_wire_encode(&f, data, count, p, IV_MAX_BYTES, &n) == IV_INVALID);
  f = frame();
  data[0] = NAN;
  assert(iv_wire_encode(&f, data, count, p, IV_MAX_BYTES, &n) == IV_INVALID);
  f.struct_size--;
  assert(iv_wire_encode(&f, data, count, p, IV_MAX_BYTES, &n) == IV_INVALID);
  free(data);
  free(pixels);
  free(p);
}

int main(void) {
  round_trip();
  malformed();
  single_bit_changes();
  expanded_group();
  sequence();
  replay();
  limits();
  puts("iv_wire_test: ok");
  return 0;
}
