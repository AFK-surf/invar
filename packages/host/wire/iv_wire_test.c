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

static float f32_from_bits(uint32_t bits) {
  float v;
  memcpy(&v, &bits, 4);
  return v;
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
  data[S + 5] = 4;
  data[S + 20] = -1;
  check_sequence(data, 2, IV_INVALID);
  data[S + 5] = 11;
  data[S + 20] = -1.25f;  // gradient in a lens
  check_sequence(data, 2, IV_OK);
  data[S + 5] = 2;
  data[S + 20] = -3;  // shadow arrow
  check_sequence(data, 2, IV_OK);
  data[S + 5] = 0;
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

static void v2_ops(void) {
  static const char msl[] = "float4 invar_frag(float2 uv){return float4(uv,invar_u(0).x,1.0);}";
  static const iv_base live2 = {
      .epoch = UINT64_C(0x123456789abcdef0), .generation = 45, .serial = 71,
      .surface = 2, .atlas_generation = 7,
      .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER, .abi_version = IV_WIRE_V2};
  iv_op ops[4] = {
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 7, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(msl) - 1), .source = msl}},
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 7, .layer = 4000001, .width = 64, .height = 32,
                        .flags = IV_SHADER_FLAG_FLOAT16 | IV_SHADER_FLAG_MIPMAPS,
                        .inputs = {0, IV_LAYER_TEX_BASE + 4000002, 0, 0},
                        .uniform_count = 3, .uniforms = {0.25f, -1.5f, 42.0f}}},
      {.kind = IV_OP_PROGRAM_DROP, .u.program_drop = {.id = 7}},
      {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000001}},
  };
  uint8_t raw[2048], copy[2048];
  uint8_t *p = raw + 1;  // unaligned buffer check
  iv_frame f = frame(), out = {.struct_size = sizeof(out)};
  f.abi_version = IV_WIRE_V2;
  f.capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER;
  f.op_count = 4;
  f.ops_first_seq = 10;
  f.ops = ops;
  size_t n = 0;
  assert(iv_wire_encode(&f, quad, IV_INSTANCE_FLOATS, p, 2047, &n) == IV_OK);
  // v2 header is 168 bytes; ops sit between instances and pixels.
  assert(n > 527 && !memcmp(p, "IVFR", 4));
  // v1 device rejects v2 packet.
  reject(p, n, &live, IV_UNSUPPORTED);
  // v2 device without IV_CAP_SHADER rejects packet with IV_CAP_SHADER.
  iv_base no_shader = live2;
  no_shader.capabilities = IV_CAP_BACKDROP;
  reject(p, n, &no_shader, IV_UNSUPPORTED);
  // v2 decoder accepts v1 packet unchanged.
  {
    uint8_t v1p[1024];
    iv_frame f1 = frame(), out1 = {.struct_size = sizeof(out1)};
    size_t n1 = encode(&f1, v1p);
    float d1[IV_INSTANCE_FLOATS];
    assert(n1 == 527 && iv_wire_decode(v1p, n1, &live2, &out1, d1, IV_INSTANCE_FLOATS) == IV_OK);
    assert(out1.abi_version == IV_WIRE_V1 && out1.op_count == 0 && out1.ops_bytes == 0 && !out1.ops_wire);
  }
  // v2 round trip.
  float data[IV_INSTANCE_FLOATS];
  assert(iv_wire_decode(p, n, &live2, &out, data, IV_INSTANCE_FLOATS) == IV_OK);
  assert(out.abi_version == IV_WIRE_V2 && out.op_count == 4 && out.ops_first_seq == 10 &&
         out.ops_bytes > 0 && out.ops_wire != NULL);
  assert(!memcmp(quad, data, sizeof(quad)));
  assert(!memcmp(out.updates[0].pixels, mask, sizeof(mask)));
  assert(!memcmp(out.updates[1].pixels, image, sizeof(image)));
  size_t off = 0;
  iv_op got;
  assert(iv_wire_op_read(out.ops_wire, out.ops_bytes, &off, &got) == 1);
  assert(got.kind == IV_OP_PROGRAM && got.u.program.id == 7 && got.u.program.lang == IV_SHADER_LANG_MSL &&
         got.u.program.length == sizeof(msl) - 1 && !memcmp(got.u.program.source, msl, sizeof(msl) - 1));
  assert(iv_wire_op_read(out.ops_wire, out.ops_bytes, &off, &got) == 1);
  assert(got.kind == IV_OP_SHADER_RUN && got.u.shader_run.program == 7 && got.u.shader_run.layer == 4000001 &&
         got.u.shader_run.width == 64 && got.u.shader_run.height == 32 &&
         got.u.shader_run.flags == (IV_SHADER_FLAG_FLOAT16 | IV_SHADER_FLAG_MIPMAPS) &&
         got.u.shader_run.inputs[0] == 0 && got.u.shader_run.inputs[1] == IV_LAYER_TEX_BASE + 4000002 &&
         got.u.shader_run.uniform_count == 3 && got.u.shader_run.uniforms[0] == 0.25f &&
         got.u.shader_run.uniforms[1] == -1.5f && got.u.shader_run.uniforms[2] == 42.0f);
  assert(iv_wire_op_read(out.ops_wire, out.ops_bytes, &off, &got) == 1);
  assert(got.kind == IV_OP_PROGRAM_DROP && got.u.program_drop.id == 7);
  assert(iv_wire_op_read(out.ops_wire, out.ops_bytes, &off, &got) == 1);
  assert(got.kind == IV_OP_LAYER_DROP && got.u.layer_drop.layer == 4000001);
  assert(iv_wire_op_read(out.ops_wire, out.ops_bytes, &off, &got) == 0 && off == out.ops_bytes);
  // Re-encode decoded frame via ops_wire produces identical bytes.
  size_t used = 0;
  assert(iv_wire_encode(&out, data, IV_INSTANCE_FLOATS, copy, n, &used) == IV_OK);
  assert(used == n && !memcmp(copy, p, n));

  // Truncation of v2 packet at every byte boundary (ASan/UBSan safe).
  for (size_t i = 0; i < n; ++i) {
    uint8_t *short_pkt = malloc(i ? i : 1);
    assert(short_pkt);
    memcpy(short_pkt, p, i);
    reject(short_pkt, i, &live2, IV_INVALID);
    if (i >= 168) {
      put(short_pkt + 16, (uint32_t)i);
      reject(short_pkt, i, &live2, IV_INVALID);
    }
    free(short_pkt);
  }

  // Malformed ops at encode time.
  iv_op bad_op;
  iv_frame bf = f;
  bf.op_count = 1;
  bf.ops = &bad_op;
  // Unknown op kind.
  bad_op = (iv_op){.kind = 99};
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_UNSUPPORTED);
  // Missing capability bit.
  bf.capabilities = IV_CAP_BACKDROP;
  bad_op = ops[2];
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_UNSUPPORTED);
  bf.capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER;
  // Source with embedded NUL.
  char nul_src[8] = "abc\0def";
  bad_op = (iv_op){.kind = IV_OP_PROGRAM, .u.program = {.id = 1, .lang = IV_SHADER_LANG_MSL, .length = 7, .source = nul_src}};
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_INVALID);
  // Source too long (> IV_MAX_SHADER_SOURCE).
  bad_op = (iv_op){.kind = IV_OP_PROGRAM, .u.program = {.id = 1, .lang = IV_SHADER_LANG_MSL, .length = IV_MAX_SHADER_SOURCE + 1, .source = msl}};
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_LIMIT);
  // HLSL program encodes, decodes, inspects, and exposes imports cleanly; reserved/unknown langs (0, 3) are rejected.
  {
    static const char hlsl[] = "float4 main(float2 uv : TEXCOORD0) : SV_Target { return float4(uv, 0, 1); }";
    iv_op hlsl_ops[2] = {
        {.kind = IV_OP_PROGRAM,
         .u.program = {.id = 8, .lang = IV_SHADER_LANG_HLSL, .length = (uint32_t)(sizeof(hlsl) - 1), .source = hlsl}},
        {.kind = IV_OP_LAYER_IMPORT,
         .u.layer_import = {.layer = 1, .frame = 4242, .width = 16, .height = 16, .flags = 0}},
    };
    iv_base live_imp = live2;
    live_imp.capabilities |= IV_CAP_IMPORT;
    iv_frame hf = f;
    hf.capabilities |= IV_CAP_IMPORT;
    hf.op_count = 2;
    hf.ops = hlsl_ops;
    size_t hn = 0;
    assert(iv_wire_encode(&hf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &hn) == IV_OK);
    iv_frame hdec = {.struct_size = sizeof(hdec)};
    assert(iv_wire_decode(copy, hn, &live_imp, &hdec, data, IV_INSTANCE_FLOATS) == IV_OK);
    size_t hoff = 0;
    iv_op hgot;
    assert(iv_wire_op_read(hdec.ops_wire, hdec.ops_bytes, &hoff, &hgot) == 1);
    assert(hgot.kind == IV_OP_PROGRAM && hgot.u.program.id == 8 && hgot.u.program.lang == IV_SHADER_LANG_HLSL &&
           hgot.u.program.length == sizeof(hlsl) - 1 && !memcmp(hgot.u.program.source, hlsl, sizeof(hlsl) - 1));
    assert(iv_wire_op_read(hdec.ops_wire, hdec.ops_bytes, &hoff, &hgot) == 1);
    assert(hgot.kind == IV_OP_LAYER_IMPORT && hgot.u.layer_import.frame == 4242);
    assert(iv_wire_op_read(hdec.ops_wire, hdec.ops_bytes, &hoff, &hgot) == 0 && hoff == hdec.ops_bytes);
    iv_frame hinsp = {.struct_size = sizeof(hinsp)};
    assert(iv_wire_inspect(copy, hn, &hinsp) == IV_OK);
    assert(hinsp.op_count == 2 && hinsp.ops_bytes == hdec.ops_bytes);
    uint32_t imp_frames[4] = {0xDEADBEEFU, 0, 0, 0};
    assert(iv_wire_import_frames(copy, hn, imp_frames, 4) == 1 && imp_frames[0] == 4242U);
    // Corrupting lang from 2 (HLSL) to 0 or 3 on the wire is rejected by decode, inspect, and import_frames.
    uint32_t hops_off = (uint32_t)(hdec.ops_wire - copy);
    static const uint32_t bad_langs[2] = {0, 3};
    for (int bi = 0; bi < 2; ++bi) {
      put(copy + hops_off + 8 + 4, bad_langs[bi]);
      reject(copy, hn, &live_imp, IV_UNSUPPORTED);
      iv_frame hbad = {.struct_size = sizeof(hbad)};
      assert(iv_wire_inspect(copy, hn, &hbad) == IV_UNSUPPORTED);
      imp_frames[0] = 0xCAFEBABEU;
      assert(iv_wire_import_frames(copy, hn, imp_frames, 4) == 0 && imp_frames[0] == 0xCAFEBABEU);
    }
  }
  // Reserved (0) and unknown (3) shader langs rejected at encode.
  bad_op = (iv_op){.kind = IV_OP_PROGRAM, .u.program = {.id = 1, .lang = 0, .length = 4, .source = "abcd"}};
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_UNSUPPORTED);
  bad_op = (iv_op){.kind = IV_OP_PROGRAM, .u.program = {.id = 1, .lang = 3, .length = 4, .source = "abcd"}};
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_UNSUPPORTED);
  // Self-aliasing: input equals target layer texture id.
  bad_op = ops[1];
  bad_op.u.shader_run.inputs[2] = IV_LAYER_TEX_BASE + bad_op.u.shader_run.layer;
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_INVALID);
  // Non-finite uniform (NaN and +Inf).
  bad_op = ops[1];
  bad_op.u.shader_run.uniforms[1] = NAN;
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_INVALID);
  bad_op.u.shader_run.uniforms[1] = INFINITY;
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_INVALID);
  // Unknown shader flags.
  bad_op = ops[1];
  bad_op.u.shader_run.flags = 4;
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_UNSUPPORTED);
  // Too many uniforms.
  bad_op = ops[1];
  bad_op.u.shader_run.uniform_count = IV_MAX_SHADER_UNIFORMS + 1;
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_LIMIT);
  // v1 frame with ops rejected.
  bf = frame();
  bf.op_count = 1;
  bf.ops = &ops[2];
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_UNSUPPORTED);

  // Wire-level corruption: length wrap-around, count*size overflow, offset past end, unknown kind.
  uint32_t ops_off = (uint32_t)(out.ops_wire - p);
  // 1) payload_bytes = UINT32_MAX (addition wrap-around: pos + payload_bytes would wrap in 32-bit).
  memcpy(copy, p, n);
  put(copy + ops_off + 4, UINT32_MAX);
  reject(copy, n, &live2, IV_INVALID);
  // 2) payload_bytes = ops_bytes + 1 (just past end of ops section).
  memcpy(copy, p, n);
  put(copy + ops_off + 4, out.ops_bytes + 1);
  reject(copy, n, &live2, IV_INVALID);
  // 3) op_count = UINT32_MAX (count * record size overflow).
  memcpy(copy, p, n);
  put(copy + 152, UINT32_MAX);
  reject(copy, n, &live2, IV_LIMIT);
  // 4) ops_offset past end of packet.
  memcpy(copy, p, n);
  put(copy + 156, (uint32_t)n + 4);
  reject(copy, n, &live2, IV_INVALID);
  // 5) pixels_offset < ops_offset (underflow in ops_bytes = pixels_offset - ops_offset).
  memcpy(copy, p, n);
  put(copy + 148, ops_off - 4);
  reject(copy, n, &live2, IV_INVALID);
  // 6) pixels_offset past end of packet.
  memcpy(copy, p, n);
  put(copy + 148, (uint32_t)n + 1);
  reject(copy, n, &live2, IV_INVALID);
  // 7) Unknown op kind on the wire -> IV_UNSUPPORTED.
  memcpy(copy, p, n);
  put(copy + ops_off, 77);
  reject(copy, n, &live2, IV_UNSUPPORTED);
  // 8) Embedded NUL inside PROGRAM source on the wire -> IV_INVALID.
  memcpy(copy, p, n);
  copy[ops_off + 8 + 12 + 3] = 0;
  reject(copy, n, &live2, IV_INVALID);
  // 9) SHADER_RUN uniform_count = 0x40000000 (ucount * 4 overflow on wire) -> IV_LIMIT.
  uint32_t run_off = ops_off + 8 + 12 + (uint32_t)(sizeof(msl) - 1);
  memcpy(copy, p, n);
  put(copy + run_off + 8 + 36, 0x40000000U);
  reject(copy, n, &live2, IV_LIMIT);
  // 10) SHADER_RUN self-alias on the wire -> IV_INVALID.
  memcpy(copy, p, n);
  put(copy + run_off + 8 + 20, IV_LAYER_TEX_BASE + 4000001);
  reject(copy, n, &live2, IV_INVALID);
  // 11) SHADER_RUN NaN uniform on the wire -> IV_INVALID.
  memcpy(copy, p, n);
  put(copy + run_off + 8 + 40, 0x7fc00000U);
  reject(copy, n, &live2, IV_INVALID);
  // 12) SHADER_RUN payload - 40 != uniform_count * 4 (with uniform_count <= 64) -> IV_INVALID.
  memcpy(copy, p, n);
  put(copy + run_off + 8 + 36, 2);
  reject(copy, n, &live2, IV_INVALID);
  // 13) SHADER_RUN input texture id > 0xffffff on the wire -> IV_INVALID.
  memcpy(copy, p, n);
  put(copy + run_off + 8 + 20, 0x01000000U);
  reject(copy, n, &live2, IV_INVALID);
  // 14) SHADER_RUN layer id out of range (0 and > 0xffffff - IV_LAYER_TEX_BASE) -> IV_INVALID.
  memcpy(copy, p, n);
  put(copy + run_off + 8 + 4, 0);
  reject(copy, n, &live2, IV_INVALID);
  memcpy(copy, p, n);
  put(copy + run_off + 8 + 4, 0xffffffU - IV_LAYER_TEX_BASE + 1);
  reject(copy, n, &live2, IV_INVALID);
  // 15) SHADER_RUN width / height > IV_MAX_SIDE -> IV_LIMIT.
  memcpy(copy, p, n);
  put(copy + run_off + 8 + 8, IV_MAX_SIDE + 1);
  reject(copy, n, &live2, IV_LIMIT);
  memcpy(copy, p, n);
  put(copy + run_off + 8 + 12, IV_MAX_SIDE + 1);
  reject(copy, n, &live2, IV_LIMIT);
  // 16) PROGRAM id == 0 and PROGRAM_DROP id == 0 on the wire -> IV_INVALID.
  memcpy(copy, p, n);
  put(copy + ops_off + 8, 0);
  reject(copy, n, &live2, IV_INVALID);
  uint32_t drop_off = run_off + 8 + 40 + 12;
  memcpy(copy, p, n);
  put(copy + drop_off + 8, 0);
  reject(copy, n, &live2, IV_INVALID);
  // 17) LAYER_DROP id == 0 and > max on encode and wire -> IV_INVALID.
  bf = f;
  bf.op_count = 1;
  bf.ops = &bad_op;
  bad_op = (iv_op){.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 0}};
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_INVALID);
  bad_op = (iv_op){.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 0xffffffU - IV_LAYER_TEX_BASE + 1}};
  assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_INVALID);
  uint32_t ldrop_off = drop_off + 8 + 4;
  memcpy(copy, p, n);
  put(copy + ldrop_off + 8, 0);
  reject(copy, n, &live2, IV_INVALID);
  memcpy(copy, p, n);
  put(copy + ldrop_off + 8, 0xffffffU - IV_LAYER_TEX_BASE + 1);
  reject(copy, n, &live2, IV_INVALID);
  // 18) Wire packet with ops but missing IV_CAP_SHADER in frame capabilities -> IV_UNSUPPORTED.
  memcpy(copy, p, n);
  put(copy + 12, IV_CAP_BACKDROP);
  reject(copy, n, &live2, IV_UNSUPPORTED);
  // 19) Trailing bytes in ops section (op_count reduced by 1, leaving extra op bytes before pixels) -> IV_INVALID.
  memcpy(copy, p, n);
  put(copy + 152, 3);
  reject(copy, n, &live2, IV_INVALID);
  // 20) pixels_offset < ops_offset with 0 updates + huge PROGRAM payload (exact w7_oob construction) -> IV_INVALID, no OOB read.
  {
    iv_op prog_op = {.kind = IV_OP_PROGRAM,
                     .u.program = {.id = 7, .lang = IV_SHADER_LANG_MSL,
                                   .length = (uint32_t)(sizeof(msl) - 1), .source = msl}};
    iv_frame f0 = f;
    f0.update_count = 0;
    f0.instance_count = 0;
    f0.op_count = 1;
    f0.ops_first_seq = 1;
    f0.ops = &prog_op;
    size_t n0 = 0;
    assert(iv_wire_encode(&f0, quad, 0, copy, sizeof(copy), &n0) == IV_OK);
    uint32_t ops0 = (uint32_t)copy[156] | ((uint32_t)copy[157] << 8) |
                    ((uint32_t)copy[158] << 16) | ((uint32_t)copy[159] << 24);
    uint8_t *exact = malloc(n0);
    assert(exact);
    memcpy(exact, copy, n0);
    put(exact + 148, ops0 - 4);
    put(exact + ops0 + 4, 12 + 200000);
    put(exact + ops0 + 8 + 8, 200000);
    reject(exact, n0, &live2, IV_INVALID);
    free(exact);
  }
  // 21) v1 packet with non-zero ops_bytes or ops_first_seq rejected.
  {
    iv_frame f1 = frame();
    f1.ops_bytes = 4;
    assert(iv_wire_encode(&f1, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_UNSUPPORTED);
    f1 = frame();
    f1.ops_first_seq = 1;
    assert(iv_wire_encode(&f1, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_UNSUPPORTED);
  }
  // 22) ops_first_seq invariants: op_count > 0 requires seq >= 1 and no u64 wraparound; op_count == 0 requires seq == 0.
  {
    iv_frame sf = f;
    sf.ops_first_seq = 0;
    assert(iv_wire_encode(&sf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_INVALID);
    sf.ops_first_seq = UINT64_MAX;  // + 4 - 1 wraps
    assert(iv_wire_encode(&sf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_INVALID);
    sf.op_count = 0;
    sf.ops = NULL;
    sf.ops_first_seq = 1;
    assert(iv_wire_encode(&sf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_INVALID);
    // Wire-level ops_first_seq = 0 with op_count = 4 -> IV_INVALID.
    memcpy(copy, p, n);
    put(copy + 160, 0);
    put(copy + 164, 0);
    reject(copy, n, &live2, IV_INVALID);
    // Wire-level ops_first_seq = UINT64_MAX with op_count = 4 -> IV_INVALID.
    memcpy(copy, p, n);
    put(copy + 160, UINT32_MAX);
    put(copy + 164, UINT32_MAX);
    reject(copy, n, &live2, IV_INVALID);
  }
  // 23) Non-layer (image) input id in SHADER_RUN rejected on both encode and wire.
  {
    bf = f;
    bf.op_count = 1;
    bf.ops_first_seq = 1;
    bf.ops = &bad_op;
    bad_op = ops[1];
    bad_op.u.shader_run.inputs[0] = 42;
    assert(iv_wire_op_check(&bad_op) == IV_INVALID);
    assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_INVALID);
    bad_op.u.shader_run.inputs[0] = IV_LAYER_TEX_BASE;
    assert(iv_wire_op_check(&bad_op) == IV_INVALID);
    assert(iv_wire_encode(&bf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_INVALID);
    memcpy(copy, p, n);
    put(copy + run_off + 8 + 20, 42);
    reject(copy, n, &live2, IV_INVALID);
  }
  // 24) Backdrop > IV_LAYER_TEX_BASE rejected when IV_CAP_SHADER is set, allowed without it.
  {
    iv_frame bdf = f;
    bdf.op_count = 0;
    bdf.ops_first_seq = 0;
    bdf.ops = NULL;
    bdf.backdrop = IV_LAYER_TEX_BASE + 1;
    assert(iv_wire_encode(&bdf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_INVALID);
    bdf.capabilities = IV_CAP_BACKDROP;
    assert(iv_wire_encode(&bdf, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_OK);
    // Flip IV_CAP_SHADER on the wire -> decode rejects with IV_INVALID.
    put(copy + 12, IV_CAP_BACKDROP | IV_CAP_SHADER);
    reject(copy, used, &live2, IV_INVALID);
  }
  // 25) Wire-level checks for W15 (LAYER_DROP payload > 4), W17 (SHADER_RUN flags), W19 (PROGRAM lang),
  //     W20 (PROGRAM payload > 12 + slen), W23 (unknown kind with zero flags / valid payload).
  {
    // W15: LAYER_DROP payload = 8 (4 extra trailing bytes inside payload).
    iv_op ld = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 5}};
    iv_frame f1 = f;
    f1.update_count = 0;
    f1.instance_count = 0;
    f1.op_count = 1;
    f1.ops_first_seq = 1;
    f1.ops = &ld;
    size_t n1 = 0;
    assert(iv_wire_encode(&f1, quad, 0, copy, sizeof(copy), &n1) == IV_OK);
    uint32_t ops1 = (uint32_t)copy[156] | ((uint32_t)copy[157] << 8) |
                    ((uint32_t)copy[158] << 16) | ((uint32_t)copy[159] << 24);
    uint8_t ext[512];
    memcpy(ext, copy, n1);
    memset(ext + n1, 0, 4);
    put(ext + 16, (uint32_t)(n1 + 4));   // total length
    put(ext + 148, (uint32_t)(n1 + 4));  // pixels_off
    put(ext + ops1 + 4, 8);              // payload = 8 > 4
    reject(ext, n1 + 4, &live2, IV_INVALID);

    // W23: unknown kind (99) on minimal op with valid payload=4 and zero payload bytes -> IV_UNSUPPORTED.
    memcpy(ext, copy, n1);
    put(ext + ops1, 99);
    reject(ext, n1, &live2, IV_UNSUPPORTED);

    // W17: invalid SHADER_RUN flags bit on the wire -> IV_UNSUPPORTED.
    memcpy(copy, p, n);
    put(copy + run_off + 8 + 16, 4);
    reject(copy, n, &live2, IV_UNSUPPORTED);

    // W19: invalid PROGRAM lang on the wire -> IV_UNSUPPORTED.
    memcpy(copy, p, n);
    put(copy + ops_off + 8 + 4, 3);
    reject(copy, n, &live2, IV_UNSUPPORTED);

    // W20: PROGRAM payload > 12 + slen on the wire -> IV_INVALID.
    iv_op pr = {.kind = IV_OP_PROGRAM, .u.program = {.id = 1, .lang = IV_SHADER_LANG_MSL, .length = 4, .source = "abcd"}};
    f1.ops = &pr;
    assert(iv_wire_encode(&f1, quad, 0, copy, sizeof(copy), &n1) == IV_OK);
    ops1 = (uint32_t)copy[156] | ((uint32_t)copy[157] << 8) |
           ((uint32_t)copy[158] << 16) | ((uint32_t)copy[159] << 24);
    memcpy(ext, copy, n1);
    memset(ext + n1, 'x', 4);
    put(ext + 16, (uint32_t)(n1 + 4));
    put(ext + 148, (uint32_t)(n1 + 4));
    put(ext + ops1 + 4, 12 + 4 + 4);  // payload = 20 while slen = 4
    reject(ext, n1 + 4, &live2, IV_INVALID);
  }
  // 26) Randomized equivalence: iv_wire_op_check(op) == IV_OK iff iv_wire_encode with that op succeeds.
  {
    static char rsrc[64];
    static float rinst[2 * IV_INSTANCE_FLOATS];
    static float rverts[4 * IV_MESH_VERT_FLOATS];
    static uint32_t ridx[6];
    static float rcmds[IV_MESH_CMD_FLOATS];
    static uint8_t rg3d[64];
    uint32_t rng = 0x12345678U;
    iv_frame rf = f;
    rf.capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT;
    rf.update_count = 0;
    rf.instance_count = 0;
    rf.op_count = 1;
    rf.ops_first_seq = 1;
    for (int iter = 0; iter < 1000; ++iter) {
      rng = rng * 1664525U + 1013904223U;
      iv_op rop = {0};
      uint32_t kind = rng % 18;
      rop.kind = kind;
      if (kind == IV_OP_PROGRAM) {
        rop.u.program.id = (rng >> 4) % 5;
        rop.u.program.lang = (rng >> 8) % 4;
        uint32_t slen = (rng >> 12) % 32;
        for (uint32_t k = 0; k < slen; ++k) rsrc[k] = (char)('a' + ((rng + k) % 26));
        if (((rng >> 20) & 7) == 0 && slen > 0) rsrc[slen / 2] = 0;
        rop.u.program.length = ((rng >> 23) & 15) == 0 ? IV_MAX_SHADER_SOURCE + 1 : slen;
        rop.u.program.source = ((rng >> 27) & 7) == 0 ? NULL : rsrc;
      } else if (kind == IV_OP_PROGRAM_DROP) {
        rop.u.program_drop.id = (rng >> 4) % 4;
      } else if (kind == IV_OP_LAYER_DROP) {
        uint32_t sel = (rng >> 4) % 4;
        rop.u.layer_drop.layer = sel == 0 ? 0 : (sel == 3 ? 0xffffffU - IV_LAYER_TEX_BASE + 1 : sel);
      } else if (kind == IV_OP_SHADER_RUN) {
        rop.u.shader_run.program = (rng >> 4) % 4;
        uint32_t lsel = (rng >> 6) % 4;
        rop.u.shader_run.layer = lsel == 0 ? 0 : (lsel == 3 ? 0xffffffU - IV_LAYER_TEX_BASE + 1 : lsel);
        rop.u.shader_run.width = ((rng >> 8) % 5) == 0 ? 0 : (((rng >> 10) % 7) == 0 ? IV_MAX_SIDE + 1 : 32);
        rop.u.shader_run.height = ((rng >> 12) % 5) == 0 ? 0 : 16;
        rop.u.shader_run.flags = (rng >> 14) % 6;
        uint32_t isel = (rng >> 17) % 5;
        rop.u.shader_run.inputs[0] = isel == 0 ? 0 :
                                     (isel == 1 ? IV_LAYER_TEX_BASE + 99 :
                                     (isel == 2 ? 42 :
                                     (isel == 3 ? IV_LAYER_TEX_BASE + rop.u.shader_run.layer : 0x01000000U)));
        rop.u.shader_run.uniform_count = ((rng >> 20) % 8) == 0 ? IV_MAX_SHADER_UNIFORMS + 1 : ((rng >> 22) % 4);
        for (uint32_t k = 0; k < rop.u.shader_run.uniform_count && k < IV_MAX_SHADER_UNIFORMS; ++k)
          rop.u.shader_run.uniforms[k] = ((rng >> 25) & 7) == 0 ? NAN : (float)k * 0.5f;
      } else if (kind == IV_OP_LAYER_RENDER) {
        uint32_t lsel = (rng >> 4) % 4;
        rop.u.layer_render.layer = lsel == 0 ? 0 : (lsel == 3 ? 0xffffffU - IV_LAYER_TEX_BASE + 1 : lsel);
        rop.u.layer_render.width = ((rng >> 6) % 5) == 0 ? 0 : (((rng >> 8) % 7) == 0 ? IV_MAX_SIDE + 1 : 32);
        rop.u.layer_render.height = ((rng >> 10) % 5) == 0 ? 0 : 16;
        uint32_t scsel = (rng >> 12) % 5;
        rop.u.layer_render.scale = scsel == 0 ? 0.0f : (scsel == 1 ? 17.0f : (scsel == 2 ? NAN : 2.0f));
        rop.u.layer_render.atlas_generation = (rng >> 15) % 4;
        uint32_t cs = (rng >> 17) % 4;
        rop.u.layer_render.instance_count = cs == 3 ? IV_MAX_LAYER_RENDER_INSTANCES + 1 : cs;
        memset(rinst, 0, sizeof(rinst));
        if (((rng >> 20) & 7) == 0) rinst[0] = NAN;
        rop.u.layer_render.instances = ((rng >> 23) & 7) == 0 ? NULL : rinst;
      } else if (kind == IV_OP_MESH_DRAW) {
        uint32_t lsel = (rng >> 4) % 4;
        rop.u.mesh_draw.layer = lsel == 0 ? 0 : (lsel == 3 ? 0xffffffU - IV_LAYER_TEX_BASE + 1 : lsel);
        rop.u.mesh_draw.width = ((rng >> 6) % 5) == 0 ? 0 : (((rng >> 8) % 7) == 0 ? IV_MAX_SIDE + 1 : 16);
        rop.u.mesh_draw.height = ((rng >> 10) % 5) == 0 ? 0 : 16;
        rop.u.mesh_draw.flags = (rng >> 12) % 3;
        rop.u.mesh_draw.vertex_count = ((rng >> 14) % 5) == 0 ? 0 : 4;
        rop.u.mesh_draw.index_count = ((rng >> 16) % 5) == 0 ? 2 : 6;
        rop.u.mesh_draw.command_count = ((rng >> 18) % 5) == 0 ? 0 : 1;
        memset(rverts, 0, sizeof(rverts));
        if (((rng >> 20) & 7) == 0) rverts[0] = NAN;
        for (uint32_t k = 0; k < 6; ++k) ridx[k] = k % 4;
        if (((rng >> 23) & 7) == 0) ridx[5] = 9;
        memset(rcmds, 0, sizeof(rcmds));
        rcmds[1] = 6.0f;
        if (((rng >> 26) & 7) == 0) rcmds[23] = 1.0f;
        rop.u.mesh_draw.verts = rverts;
        rop.u.mesh_draw.indices = ridx;
        rop.u.mesh_draw.cmds = rcmds;
      } else if (kind == IV_OP_G3D_BUFFER) {
        rop.u.g3d_buffer.id = (rng >> 4) % 4;
        rop.u.g3d_buffer.usage = (rng >> 6) % 5;
        rop.u.g3d_buffer.total_length = ((rng >> 9) % 7) == 0 ? IV_G3D_BUFFER_MAX + 1 : (((rng >> 11) % 5) * 16);
        rop.u.g3d_buffer.offset = ((rng >> 14) % 5) * 8;
        rop.u.g3d_buffer.length = ((rng >> 17) % 7) == 0 ? IV_G3D_CHUNK_MAX + 1 : ((rng >> 19) % 32);
        rop.u.g3d_buffer.data = ((rng >> 24) & 7) == 0 ? NULL : rg3d;
      } else if (kind == IV_OP_G3D_BUFFER_DROP) {
        rop.u.g3d_buffer_drop.id = (rng >> 4) % 4;
      } else if (kind == IV_OP_G3D_SAMPLER) {
        rop.u.g3d_sampler.id = (rng >> 4) % 4;
        rop.u.g3d_sampler.wrap_s = (rng >> 6) % 4;
        rop.u.g3d_sampler.wrap_t = (rng >> 8) % 4;
        rop.u.g3d_sampler.mag_f = (rng >> 10) % 7;
        rop.u.g3d_sampler.min_f = (rng >> 13) % 7;
        rop.u.g3d_sampler.cmp_f = (rng >> 16) % 10;
      } else if (kind == IV_OP_G3D_SAMPLER_DROP) {
        rop.u.g3d_sampler_drop.id = (rng >> 4) % 4;
      } else if (kind == IV_OP_G3D_PIPELINE || kind == IV_OP_G3D_PIPELINE_LATE) {
        rop.u.g3d_pipeline.id = (rng >> 4) % 4;
        rop.u.g3d_pipeline.length = ((rng >> 7) % 7) == 0 ? IV_G3D_PIPELINE_MAX + 1 : ((rng >> 10) % 32);
        rop.u.g3d_pipeline.data = ((rng >> 16) & 7) == 0 ? NULL : rg3d;
      } else if (kind == IV_OP_G3D_PIPELINE_DROP) {
        rop.u.g3d_pipeline_drop.id = (rng >> 4) % 4;
      } else if (kind == IV_OP_G3D_PASS) {
        uint32_t lsel = (rng >> 4) % 4;
        rop.u.g3d_pass.layer = lsel == 0 ? 0 : (lsel == 3 ? 0xffffffU - IV_LAYER_TEX_BASE + 1 : lsel);
        rop.u.g3d_pass.width = ((rng >> 6) % 5) == 0 ? 0 : (((rng >> 8) % 7) == 0 ? IV_MAX_SIDE + 1 : 16);
        rop.u.g3d_pass.height = ((rng >> 10) % 5) == 0 ? 0 : 16;
        rop.u.g3d_pass.flags = (rng >> 12) % 3;
        rop.u.g3d_pass.length = ((rng >> 14) % 7) == 0 ? IV_G3D_PASS_MAX + 1 : ((rng >> 17) % 32);
        rop.u.g3d_pass.data = ((rng >> 23) & 7) == 0 ? NULL : rg3d;
      } else if (kind == IV_OP_LAYER_IMPORT) {
        uint32_t lsel = (rng >> 4) % 4;
        rop.u.layer_import.layer = lsel == 0 ? 0 : (lsel == 3 ? 0xffffffU - IV_LAYER_TEX_BASE + 1 : lsel);
        rop.u.layer_import.frame = (rng >> 6) % 5;
        rop.u.layer_import.width = ((rng >> 9) % 5) == 0 ? 0 : (((rng >> 11) % 7) == 0 ? IV_MAX_SIDE + 1 : 32);
        rop.u.layer_import.height = ((rng >> 14) % 5) == 0 ? 0 : (((rng >> 16) % 7) == 0 ? IV_MAX_SIDE + 1 : 16);
        rop.u.layer_import.flags = (rng >> 19) % 3;
      }
      iv_result chk = iv_wire_op_check(&rop);
      rf.ops = &rop;
      iv_result enc = iv_wire_encode(&rf, quad, 0, copy, sizeof(copy), &used);
      assert(chk == enc);
    }
  }
  // 26) IV_OP_LAYER_RENDER & IV_CAP_LAYER: round-trip, unaligned read, byte truncation,
  //     count*256 overflow, non-finite float, bad scale, cap gating, and 2 MiB op cap.
  {
    float lr_inst[2 * IV_INSTANCE_FLOATS] = {0};
    lr_inst[2] = 32;
    lr_inst[3] = 24;
    lr_inst[5] = 0;  // rect
    lr_inst[8] = 1;
    lr_inst[11] = 1;
    lr_inst[IV_INSTANCE_FLOATS + 2] = 16;
    lr_inst[IV_INSTANCE_FLOATS + 3] = 16;
    lr_inst[IV_INSTANCE_FLOATS + 5] = 4;  // image
    lr_inst[IV_INSTANCE_FLOATS + 20] = 7;

    iv_op lr_op = {
        .kind = IV_OP_LAYER_RENDER,
        .u.layer_render = {
            .layer = 500, .width = 64, .height = 48, .atlas_generation = 3,
            .instance_count = 2, .scale = 2.0f, .instances = lr_inst,
        },
    };
    assert(iv_wire_op_check(&lr_op) == IV_OK);

    // IV_CAP_LAYER without IV_CAP_SHADER must be rejected (v1 and v2).
    iv_frame bad_cap = f;
    bad_cap.capabilities = IV_CAP_LAYER;
    bad_cap.op_count = 0;
    bad_cap.ops_first_seq = 0;
    bad_cap.ops = NULL;
    assert(iv_wire_encode(&bad_cap, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_UNSUPPORTED);

    // IV_OP_LAYER_RENDER without IV_CAP_LAYER must be rejected.
    iv_frame no_lcap = f;
    no_lcap.capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER;
    no_lcap.op_count = 1;
    no_lcap.ops_first_seq = 1;
    no_lcap.ops = &lr_op;
    assert(iv_wire_encode(&no_lcap, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_UNSUPPORTED);

    // Round-trip with IV_CAP_SHADER | IV_CAP_LAYER, preceded by a 1-byte-unaligned PROGRAM op
    // so the LAYER_RENDER floats sit at an unaligned offset (testing ASan/UBSan safety).
    const char *odd_src = "x";  // 12 + 1 = 13 bytes -> next op at +21 (not 4-byte aligned!)
    iv_op pair[2] = {
        {.kind = IV_OP_PROGRAM, .u.program = {.id = 9, .lang = IV_SHADER_LANG_MSL, .length = 1, .source = odd_src}},
        lr_op,
    };
    iv_frame lf = f;
    lf.capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
    lf.op_count = 2;
    lf.ops_first_seq = 10;
    lf.ops = pair;
    uint8_t lp[4096];
    size_t ln = 0;
    assert(iv_wire_encode(&lf, quad, IV_INSTANCE_FLOATS, lp, sizeof(lp), &ln) == IV_OK);

    iv_base live_no_layer = live2;
    reject(lp, ln, &live_no_layer, IV_UNSUPPORTED);

    iv_base live_layer = live2;
    live_layer.capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
    iv_frame lout = {.struct_size = sizeof(lout)};
    float linst[IV_INSTANCE_FLOATS];
    assert(iv_wire_decode(lp, ln, &live_layer, &lout, linst, IV_INSTANCE_FLOATS) == IV_OK);
    assert(lout.op_count == 2 && lout.ops_first_seq == 10);
    size_t loff = 0;
    iv_op dec = {0};
    assert(iv_wire_op_read(lout.ops_wire, lout.ops_bytes, &loff, &dec) == 1 && dec.kind == IV_OP_PROGRAM);
    assert(iv_wire_op_read(lout.ops_wire, lout.ops_bytes, &loff, &dec) == 1 && dec.kind == IV_OP_LAYER_RENDER);
    assert(dec.u.layer_render.layer == 500 && dec.u.layer_render.width == 64 &&
           dec.u.layer_render.height == 48 && dec.u.layer_render.atlas_generation == 3 &&
           dec.u.layer_render.instance_count == 2 && dec.u.layer_render.scale == 2.0f);
    assert(dec.u.layer_render.instances_wire != NULL);
    assert(((uintptr_t)dec.u.layer_render.instances_wire & 3U) != 0);  // genuinely unaligned!
    float dec_f[2 * IV_INSTANCE_FLOATS];
    memcpy(dec_f, dec.u.layer_render.instances_wire, sizeof(dec_f));
    assert(memcmp(dec_f, lr_inst, sizeof(dec_f)) == 0);
    assert(iv_wire_op_read(lout.ops_wire, lout.ops_bytes, &loff, &dec) == 0);

    // Every truncation fails cleanly under ASan/UBSan.
    for (size_t cut = 0; cut < ln; ++cut) reject(lp, cut, &live_layer, IV_INVALID);

    // Bad scale / zero dims / bad layer / non-finite instance float / > 2 MiB cap.
    iv_op bad_lr = lr_op;
    bad_lr.u.layer_render.scale = 0.0f;
    assert(iv_wire_op_check(&bad_lr) == IV_INVALID);
    bad_lr = lr_op;
    bad_lr.u.layer_render.scale = 17.0f;
    assert(iv_wire_op_check(&bad_lr) == IV_INVALID);
    bad_lr = lr_op;
    bad_lr.u.layer_render.scale = NAN;
    assert(iv_wire_op_check(&bad_lr) == IV_INVALID);
    bad_lr = lr_op;
    bad_lr.u.layer_render.layer = 0;
    assert(iv_wire_op_check(&bad_lr) == IV_INVALID);
    bad_lr = lr_op;
    bad_lr.u.layer_render.instance_count = IV_MAX_LAYER_RENDER_INSTANCES + 1;
    assert(iv_wire_op_check(&bad_lr) == IV_LIMIT);

    float nan_inst[IV_INSTANCE_FLOATS] = {0};
    nan_inst[0] = NAN;
    bad_lr = lr_op;
    bad_lr.u.layer_render.instance_count = 1;
    bad_lr.u.layer_render.instances = nan_inst;
    assert(iv_wire_op_check(&bad_lr) == IV_INVALID);

    // Wire-level count * 256 u32 overflow (0x01000001 * 256 wraps to 256!) must be rejected.
    uint32_t lops_off = (uint32_t)lp[156] | ((uint32_t)lp[157] << 8) |
                        ((uint32_t)lp[158] << 16) | ((uint32_t)lp[159] << 24);
    uint32_t lr_wire_off = lops_off + 8 + 13;  // after odd PROGRAM op
    memcpy(copy, lp, ln);
    put(copy + lr_wire_off + 8 + 20, 0x01000002U);  // wraps *256 to 512 == payload - 24!
    reject(copy, ln, &live_layer, IV_LIMIT);

    // Wire-level non-finite float inside LAYER_RENDER rejected.
    memcpy(copy, lp, ln);
    put(copy + lr_wire_off + 8 + 24, 0x7fc00000U);  // NaN in first float
    reject(copy, ln, &live_layer, IV_INVALID);

    // Logical size (width / scale, height / scale) must be <= 2^24 on both axes.
    const float sc_s10 = f32_from_bits(0x3A800000U);   // 2^-10
    const float sc_s10p = f32_from_bits(0x3A7FFFFFU);  // prev float
    const float sc_s24 = f32_from_bits(0x33800000U);   // 2^-24
    const float sc_s24p = f32_from_bits(0x337FFFFFU);  // prev float
    const float sc_s3 = f32_from_bits(0x34400000U);    // 3 * 2^-24
    const float sc_s3p = f32_from_bits(0x343FFFFFU);   // prev float
    const float sc_fmin = f32_from_bits(0x00800000U);  // FLT_MIN
    const float sc_den = f32_from_bits(0x00000001U);   // smallest subnormal

    // Struct path (iv_wire_op_check): accept cases.
    const struct { uint32_t w, h; float sc; } logical_ok[] = {
        {16384U, 1U, sc_s10},
        {1U, 16384U, sc_s10},
        {1U, 1U, sc_s24},
        {3U, 1U, sc_s3},
        {16384U, 16384U, 16.0f},
    };
    for (size_t i = 0; i < sizeof(logical_ok) / sizeof(logical_ok[0]); ++i) {
      iv_op op = {
          .kind = IV_OP_LAYER_RENDER,
          .u.layer_render = {
              .layer = 500U, .width = logical_ok[i].w, .height = logical_ok[i].h,
              .scale = logical_ok[i].sc,
          },
      };
      assert(iv_wire_op_check(&op) == IV_OK);
    }

    // Struct path (iv_wire_op_check): reject cases.
    const struct { uint32_t w, h; float sc; } logical_bad[] = {
        {16384U, 1U, sc_s10p},
        {1U, 16384U, sc_s10p},
        {1U, 1U, sc_s24p},
        {3U, 1U, sc_s3p},
        {1U, 1U, sc_fmin},
        {1U, 1U, sc_den},
    };
    for (size_t i = 0; i < sizeof(logical_bad) / sizeof(logical_bad[0]); ++i) {
      iv_op op = {
          .kind = IV_OP_LAYER_RENDER,
          .u.layer_render = {
              .layer = 500U, .width = logical_bad[i].w, .height = logical_bad[i].h,
              .scale = logical_bad[i].sc,
          },
      };
      assert(iv_wire_op_check(&op) == IV_INVALID);
    }

    // Wire byte path (validate_ops_wire) via both iv_wire_decode and iv_wire_encode(ops_wire):
    // encode (16384, 1, S10) and (1, 16384, S10), verify decode + ops_wire encode succeed,
    // then mutate only the 4-byte scale field (op header 8 + offset 12) to S10p.
    const uint32_t wire_pairs[2][2] = {{16384U, 1U}, {1U, 16384U}};
    for (size_t i = 0; i < 2; ++i) {
      iv_op wop = {
          .kind = IV_OP_LAYER_RENDER,
          .u.layer_render = {
              .layer = 500U, .width = wire_pairs[i][0], .height = wire_pairs[i][1],
              .scale = sc_s10,
          },
      };
      iv_frame wf = f;
      wf.capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
      wf.op_count = 1;
      wf.ops_first_seq = 10;
      wf.ops = &wop;
      uint8_t wp[4096];
      size_t wn = 0;
      assert(iv_wire_encode(&wf, quad, IV_INSTANCE_FLOATS, wp, sizeof(wp), &wn) == IV_OK);

      iv_frame wout = {.struct_size = sizeof(wout)};
      float winst[IV_INSTANCE_FLOATS];
      assert(iv_wire_decode(wp, wn, &live_layer, &wout, winst, IV_INSTANCE_FLOATS) == IV_OK);

      iv_frame wf_wire = wf;
      wf_wire.ops = NULL;
      wf_wire.ops_wire = wout.ops_wire;
      wf_wire.ops_bytes = wout.ops_bytes;
      size_t wn2 = 0;
      assert(iv_wire_encode(&wf_wire, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &wn2) == IV_OK);

      uint32_t wops_off = (uint32_t)wp[156] | ((uint32_t)wp[157] << 8) |
                          ((uint32_t)wp[158] << 16) | ((uint32_t)wp[159] << 24);
      uint8_t mut_pkt[4096];
      memcpy(mut_pkt, wp, wn);
      uint32_t orig_sc = (uint32_t)mut_pkt[wops_off + 20] | ((uint32_t)mut_pkt[wops_off + 21] << 8) |
                         ((uint32_t)mut_pkt[wops_off + 22] << 16) | ((uint32_t)mut_pkt[wops_off + 23] << 24);
      assert(orig_sc == 0x3A800000U);
      put(mut_pkt + wops_off + 20, 0x3A7FFFFFU);  // S10 -> S10p
      reject(mut_pkt, wn, &live_layer, IV_INVALID);

      wf_wire.ops_wire = mut_pkt + wops_off;
      wf_wire.ops_bytes = wout.ops_bytes;
      size_t mut_used = 0;
      assert(iv_wire_encode(&wf_wire, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &mut_used) == IV_INVALID);
    }
  }
  // 27) IV_OP_MESH_DRAW & IV_CAP_MESH: round-trip, unaligned read, byte truncation,
  //     multiplication overflows, non-finite floats, non-integer fields, ic/io/bv/idx bounds,
  //     sum_ic scan budget, c[23] reserved, self-ref, non-layer tex, flags reserved, cap gating.
  {
    const float verts[4 * IV_MESH_VERT_FLOATS] = {
        0.0f, 0.0f, 0.0f, 0.0f,
        16.0f, 0.0f, 1.0f, 0.0f,
        16.0f, 16.0f, 1.0f, 1.0f,
        0.0f, 16.0f, 0.0f, 1.0f,
    };
    const uint32_t indices[6] = {0, 1, 2, 0, 2, 3};
    float cmd[IV_MESH_CMD_FLOATS] = {0};
    cmd[0] = 0.0f;  // index_offset
    cmd[1] = 6.0f;  // index_count
    cmd[2] = 0.0f;  // base_vertex
    cmd[3] = (float)(IV_LAYER_TEX_BASE + 501);  // tex0
    cmd[4] = (float)(IV_LAYER_TEX_BASE + 502);  // tex1
    cmd[5] = 0.0f;  // blend_mode
    cmd[6] = 0.0f;  // shader_mode
    cmd[7] = 1.0f;  // alpha
    cmd[8] = 8.0f; cmd[9] = 8.0f; cmd[10] = 0.125f; cmd[11] = 0.125f;
    cmd[20] = 1.0f; cmd[21] = 1.0f; cmd[22] = 1.0f;
    cmd[23] = 0.0f;

    iv_op mesh_op = {
        .kind = IV_OP_MESH_DRAW,
        .u.mesh_draw = {
            .layer = 500, .width = 64, .height = 48, .flags = IV_MESH_FLAG_CLEAR,
            .vertex_count = 4, .index_count = 6, .command_count = 1,
            .verts = verts, .indices = indices, .cmds = cmd,
        },
    };
    assert(iv_wire_op_check(&mesh_op) == IV_OK);

    // IV_CAP_MESH without IV_CAP_SHADER must be rejected.
    iv_frame bad_cap = f;
    bad_cap.capabilities = IV_CAP_MESH;
    bad_cap.op_count = 0;
    bad_cap.ops_first_seq = 0;
    bad_cap.ops = NULL;
    assert(iv_wire_encode(&bad_cap, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_UNSUPPORTED);

    // IV_OP_MESH_DRAW without IV_CAP_MESH must be rejected.
    iv_frame no_mcap = f;
    no_mcap.capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
    no_mcap.op_count = 1;
    no_mcap.ops_first_seq = 1;
    no_mcap.ops = &mesh_op;
    assert(iv_wire_encode(&no_mcap, quad, IV_INSTANCE_FLOATS, copy, sizeof(copy), &used) == IV_UNSUPPORTED);

    // Round-trip with IV_CAP_SHADER | IV_CAP_MESH preceded by 1-byte-unaligned PROGRAM op.
    const char *odd_src = "x";
    iv_op pair[2] = {
        {.kind = IV_OP_PROGRAM, .u.program = {.id = 9, .lang = IV_SHADER_LANG_MSL, .length = 1, .source = odd_src}},
        mesh_op,
    };
    iv_frame mf = f;
    mf.capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_MESH;
    mf.op_count = 2;
    mf.ops_first_seq = 20;
    mf.ops = pair;
    uint8_t mp[4096];
    size_t mn = 0;
    assert(iv_wire_encode(&mf, quad, IV_INSTANCE_FLOATS, mp, sizeof(mp), &mn) == IV_OK);

    // Receiver without IV_CAP_MESH rejects packet with IV_UNSUPPORTED (both header cap mismatch
    // AND forged packet with header IV_CAP_MESH cleared carrying IV_OP_MESH_DRAW).
    iv_base live_no_mesh = live2;
    live_no_mesh.capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
    reject(mp, mn, &live_no_mesh, IV_UNSUPPORTED);
    memcpy(copy, mp, mn);
    put(copy + 12, IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER);
    reject(copy, mn, &live_no_mesh, IV_UNSUPPORTED);

    iv_base live_mesh = live2;
    live_mesh.capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_MESH;
    iv_frame mout = {.struct_size = sizeof(mout)};
    float minst[IV_INSTANCE_FLOATS];
    assert(iv_wire_decode(mp, mn, &live_mesh, &mout, minst, IV_INSTANCE_FLOATS) == IV_OK);
    assert(mout.op_count == 2 && mout.ops_first_seq == 20);
    size_t moff = 0;
    iv_op dec = {0};
    assert(iv_wire_op_read(mout.ops_wire, mout.ops_bytes, &moff, &dec) == 1 && dec.kind == IV_OP_PROGRAM);
    assert(iv_wire_op_read(mout.ops_wire, mout.ops_bytes, &moff, &dec) == 1 && dec.kind == IV_OP_MESH_DRAW);
    assert(dec.u.mesh_draw.layer == 500 && dec.u.mesh_draw.width == 64 && dec.u.mesh_draw.height == 48 &&
           dec.u.mesh_draw.flags == IV_MESH_FLAG_CLEAR && dec.u.mesh_draw.vertex_count == 4 &&
           dec.u.mesh_draw.index_count == 6 && dec.u.mesh_draw.command_count == 1);
    assert(((uintptr_t)dec.u.mesh_draw.verts_wire & 3U) != 0);
    float dec_v[4 * IV_MESH_VERT_FLOATS];
    uint32_t dec_i[6];
    float dec_c[IV_MESH_CMD_FLOATS];
    memcpy(dec_v, dec.u.mesh_draw.verts_wire, sizeof(dec_v));
    memcpy(dec_i, dec.u.mesh_draw.indices_wire, sizeof(dec_i));
    memcpy(dec_c, dec.u.mesh_draw.cmds_wire, sizeof(dec_c));
    assert(memcmp(dec_v, verts, sizeof(dec_v)) == 0);
    assert(memcmp(dec_i, indices, sizeof(dec_i)) == 0);
    assert(memcmp(dec_c, cmd, sizeof(dec_c)) == 0);
    assert(iv_wire_op_read(mout.ops_wire, mout.ops_bytes, &moff, &dec) == 0);

    // Every byte truncation fails cleanly under ASan/UBSan.
    for (size_t cut = 0; cut < mn; ++cut) reject(mp, cut, &live_mesh, IV_INVALID);

    // Struct-level invalid/limit checks.
    iv_op bad = mesh_op;
    bad.u.mesh_draw.flags = 2;
    assert(iv_wire_op_check(&bad) == IV_UNSUPPORTED);
    bad = mesh_op; bad.u.mesh_draw.layer = 0;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    bad = mesh_op; bad.u.mesh_draw.layer = 0xffffffU - IV_LAYER_TEX_BASE + 1;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    bad = mesh_op; bad.u.mesh_draw.width = 0;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    bad = mesh_op; bad.u.mesh_draw.width = IV_MAX_SIDE + 1;
    assert(iv_wire_op_check(&bad) == IV_LIMIT);
    bad = mesh_op; bad.u.mesh_draw.vertex_count = 0;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    bad = mesh_op; bad.u.mesh_draw.command_count = 0;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    bad = mesh_op; bad.u.mesh_draw.command_count = IV_MAX_MESH_CMDS + 1;
    assert(iv_wire_op_check(&bad) == IV_LIMIT);
    bad = mesh_op; bad.u.mesh_draw.vertex_count = 1U << 28;  // vc * 16 wraps u32 to 0
    assert(iv_wire_op_check(&bad) == IV_LIMIT);
    bad = mesh_op; bad.u.mesh_draw.index_count = 1U << 30;   // ic * 4 wraps u32 to 0
    assert(iv_wire_op_check(&bad) == IV_LIMIT);
    bad = mesh_op; bad.u.mesh_draw.vertex_count = IV_MAX_MESH_DRAW_BYTES / 16U;
    bad.u.mesh_draw.index_count = 6;
    assert(iv_wire_op_check(&bad) == IV_LIMIT);

    // Non-finite vertex float.
    float nan_v[4 * IV_MESH_VERT_FLOATS];
    memcpy(nan_v, verts, sizeof(nan_v));
    nan_v[3] = NAN;
    bad = mesh_op; bad.u.mesh_draw.verts = nan_v;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    nan_v[3] = INFINITY;
    assert(iv_wire_op_check(&bad) == IV_INVALID);

    // Command field checks: non-finite, c[23] != 0, non-integer, negative, out-of-range bm/sm,
    // self-ref, non-layer tex, ic=0/1/2/4, io+ic>index_count, bv>=vc, idx+bv>=vc.
    float bc[IV_MESH_CMD_FLOATS];
    memcpy(bc, cmd, sizeof(bc)); bc[7] = NAN;
    bad = mesh_op; bad.u.mesh_draw.cmds = bc;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    memcpy(bc, cmd, sizeof(bc)); bc[23] = 1.0f;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    memcpy(bc, cmd, sizeof(bc)); bc[0] = 0.5f;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    memcpy(bc, cmd, sizeof(bc)); bc[2] = -1.0f;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    memcpy(bc, cmd, sizeof(bc)); bc[5] = 7.0f;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    memcpy(bc, cmd, sizeof(bc)); bc[6] = 3.0f;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    memcpy(bc, cmd, sizeof(bc)); bc[3] = (float)(IV_LAYER_TEX_BASE + 500);  // self-ref t0
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    memcpy(bc, cmd, sizeof(bc)); bc[4] = (float)(IV_LAYER_TEX_BASE + 500);  // self-ref t1
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    memcpy(bc, cmd, sizeof(bc)); bc[3] = 7.0f;  // image tex id rejected
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    memcpy(bc, cmd, sizeof(bc)); bc[4] = (float)IV_LAYER_TEX_BASE;  // boundary <= BASE rejected
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    memcpy(bc, cmd, sizeof(bc)); bc[3] = (float)(0xffffffU + 1U);  // > 0xffffff rejected
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    for (int bad_ic = 0; bad_ic <= 4; ++bad_ic) {
      if (bad_ic == 3) continue;
      memcpy(bc, cmd, sizeof(bc)); bc[1] = (float)bad_ic;
      assert(iv_wire_op_check(&bad) == IV_INVALID);
    }
    memcpy(bc, cmd, sizeof(bc)); bc[0] = 4.0f; bc[1] = 3.0f;  // io+ic = 7 > 6
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    memcpy(bc, cmd, sizeof(bc)); bc[2] = 4.0f;  // bv == vc
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    memcpy(bc, cmd, sizeof(bc)); bc[2] = 1.0f;  // bv=1, max idx=3 -> 1+3 >= 4
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    uint32_t bad_idx[6] = {0, 1, 2, 0, 2, 4};
    bad = mesh_op; bad.u.mesh_draw.indices = bad_idx;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    bad_idx[5] = UINT32_MAX;  // idx + bv u32 wraparound check
    assert(iv_wire_op_check(&bad) == IV_INVALID);

    // Sum of command index_count > total index_count (e.g. 64 cmds x full range) rejected.
    float cmds64[IV_MAX_MESH_CMDS * IV_MESH_CMD_FLOATS];
    for (int i = 0; i < IV_MAX_MESH_CMDS; ++i) memcpy(cmds64 + i * IV_MESH_CMD_FLOATS, cmd, sizeof(cmd));
    bad = mesh_op; bad.u.mesh_draw.command_count = IV_MAX_MESH_CMDS; bad.u.mesh_draw.cmds = cmds64;
    assert(iv_wire_op_check(&bad) == IV_LIMIT);

    // Wire-level multiplication overflow & corrupted c[23] & out-of-range index.
    uint32_t mops_off = (uint32_t)mp[156] | ((uint32_t)mp[157] << 8) |
                        ((uint32_t)mp[158] << 16) | ((uint32_t)mp[159] << 24);
    uint32_t mesh_wire_off = mops_off + 8 + 13;  // after odd PROGRAM op
    memcpy(copy, mp, mn);
    put(copy + mesh_wire_off + 8 + 16, 0x10000004U);  // vc * 16 wraps u32 to 64!
    reject(copy, mn, &live_mesh, IV_LIMIT);
    memcpy(copy, mp, mn);
    put(copy + mesh_wire_off + 8 + 20, 0x40000006U);  // ic * 4 wraps u32 to 24!
    reject(copy, mn, &live_mesh, IV_LIMIT);
    // Corrupt c[23] on wire to 1.0f (0x3f800000).
    uint32_t cmd_off = mesh_wire_off + 8 + 28 + 4 * 16 + 6 * 4;
    memcpy(copy, mp, mn);
    put(copy + cmd_off + 23 * 4, 0x3f800000U);
    reject(copy, mn, &live_mesh, IV_INVALID);
    // Corrupt last index on wire to 99.
    memcpy(copy, mp, mn);
    put(copy + mesh_wire_off + 8 + 28 + 4 * 16 + 5 * 4, 99U);
    reject(copy, mn, &live_mesh, IV_INVALID);

    // Wire-path multi-command (cc=2, cmd 1 has io=3 > 0) and overlong payload checks.
    float cmds2[2 * IV_MESH_CMD_FLOATS];
    memcpy(cmds2, cmd, sizeof(cmd));
    memcpy(cmds2 + IV_MESH_CMD_FLOATS, cmd, sizeof(cmd));
    cmds2[0] = 0.0f; cmds2[1] = 3.0f;
    cmds2[IV_MESH_CMD_FLOATS + 0] = 3.0f; cmds2[IV_MESH_CMD_FLOATS + 1] = 3.0f;
    iv_op mesh_op2 = mesh_op;
    mesh_op2.u.mesh_draw.command_count = 2;
    mesh_op2.u.mesh_draw.cmds = cmds2;
    iv_frame mf2 = mf;
    mf2.update_count = 0;
    mf2.op_count = 1;
    mf2.ops_first_seq = 22;
    mf2.ops = &mesh_op2;
    uint8_t mp2[2048];
    size_t mn2 = 0;
    assert(iv_wire_encode(&mf2, quad, IV_INSTANCE_FLOATS, mp2, sizeof(mp2), &mn2) == IV_OK);
    assert(iv_wire_decode(mp2, mn2, &live_mesh, &mout, minst, IV_INSTANCE_FLOATS) == IV_OK);
    uint32_t ops_off2 = (uint32_t)mp2[156] | ((uint32_t)mp2[157] << 8) |
                        ((uint32_t)mp2[158] << 16) | ((uint32_t)mp2[159] << 24);
    uint32_t idx_off2 = ops_off2 + 8 + 28 + 4 * 16;
    uint32_t cmd1_off2 = idx_off2 + 6 * 4 + IV_MESH_CMD_FLOATS * 4;
    // Out-of-range index inside command 1's [io..io+cnt) range (indices[3]).
    memcpy(copy, mp2, mn2);
    put(copy + idx_off2 + 3 * 4, 99U);
    assert(iv_wire_decode(copy, mn2, &live_mesh, &mout, minst, IV_INSTANCE_FLOATS) == IV_INVALID);
    // Invalid blend_mode (7.0f = 0x40e00000) in command 1.
    memcpy(copy, mp2, mn2);
    put(copy + cmd1_off2 + 5 * 4, 0x40e00000U);
    assert(iv_wire_decode(copy, mn2, &live_mesh, &mout, minst, IV_INSTANCE_FLOATS) == IV_INVALID);
    // Non-zero reserved slot c[23] (1.0f = 0x3f800000) in command 1.
    memcpy(copy, mp2, mn2);
    put(copy + cmd1_off2 + 23 * 4, 0x3f800000U);
    assert(iv_wire_decode(copy, mn2, &live_mesh, &mout, minst, IV_INSTANCE_FLOATS) == IV_INVALID);
    // Overlong op payload (+4 trailing zero bytes; packet size and l.pixels at offset 148 extended).
    assert(mn2 + 4 <= sizeof(copy));
    memcpy(copy, mp2, mn2);
    memset(copy + mn2, 0, 4);
    uint32_t op_pay2 = (uint32_t)mp2[ops_off2 + 4] | ((uint32_t)mp2[ops_off2 + 5] << 8) |
                       ((uint32_t)mp2[ops_off2 + 6] << 16) | ((uint32_t)mp2[ops_off2 + 7] << 24);
    uint32_t pix_off2 = (uint32_t)mp2[148] | ((uint32_t)mp2[149] << 8) |
                        ((uint32_t)mp2[150] << 16) | ((uint32_t)mp2[151] << 24);
    assert(pix_off2 == mn2);
    put(copy + 16, (uint32_t)(mn2 + 4));
    put(copy + ops_off2 + 4, op_pay2 + 4);
    put(copy + 148, pix_off2 + 4);
    assert(iv_wire_decode(copy, mn2 + 4, &live_mesh, &mout, minst, IV_INSTANCE_FLOATS) == IV_INVALID);
  }
}

// `pipe_kind`: which of the two ops that define a pipeline is op 4.
static void v2_gpu3d_ops(uint32_t pipe_kind) {
  static uint8_t pkt[4096], copy[4096];
  float inst[IV_INSTANCE_FLOATS] = {0};
  float out_inst[IV_INSTANCE_FLOATS] = {0};
  inst[2] = 10; inst[3] = 10; inst[5] = 0; inst[11] = 1;

  uint8_t buf_bytes[17];
  for (size_t i = 0; i < sizeof(buf_bytes); ++i) buf_bytes[i] = (uint8_t)(0x30 + i);
  uint8_t pipe_bytes[23];
  for (size_t i = 0; i < sizeof(pipe_bytes); ++i) pipe_bytes[i] = (uint8_t)(0x70 + i);
  uint8_t pass_bytes[19];
  for (size_t i = 0; i < sizeof(pass_bytes); ++i) pass_bytes[i] = (uint8_t)(0xa0 + i);

  iv_op ops[8];
  memset(ops, 0, sizeof(ops));
  ops[0].kind = IV_OP_G3D_BUFFER;
  ops[0].u.g3d_buffer.id = 11;
  ops[0].u.g3d_buffer.usage = 3;
  ops[0].u.g3d_buffer.total_length = 64;
  ops[0].u.g3d_buffer.offset = 16;
  ops[0].u.g3d_buffer.length = sizeof(buf_bytes);
  ops[0].u.g3d_buffer.data = buf_bytes;

  ops[1].kind = IV_OP_G3D_BUFFER_DROP;
  ops[1].u.g3d_buffer_drop.id = 11;

  ops[2].kind = IV_OP_G3D_SAMPLER;
  ops[2].u.g3d_sampler.id = 22;
  ops[2].u.g3d_sampler.wrap_s = 2;
  ops[2].u.g3d_sampler.wrap_t = 1;
  ops[2].u.g3d_sampler.mag_f = 5;
  ops[2].u.g3d_sampler.min_f = 4;
  ops[2].u.g3d_sampler.cmp_f = 8;

  ops[3].kind = IV_OP_G3D_SAMPLER_DROP;
  ops[3].u.g3d_sampler_drop.id = 22;

  ops[4].kind = pipe_kind;
  ops[4].u.g3d_pipeline.id = 33;
  ops[4].u.g3d_pipeline.length = sizeof(pipe_bytes);
  ops[4].u.g3d_pipeline.data = pipe_bytes;

  ops[5].kind = IV_OP_G3D_PIPELINE_DROP;
  ops[5].u.g3d_pipeline_drop.id = 33;

  ops[6].kind = IV_OP_G3D_PASS;
  ops[6].u.g3d_pass.layer = 77;
  ops[6].u.g3d_pass.width = 64;
  ops[6].u.g3d_pass.height = 48;
  ops[6].u.g3d_pass.flags = IV_G3D_PASS_FLAGS_MASK;
  ops[6].u.g3d_pass.length = sizeof(pass_bytes);
  ops[6].u.g3d_pass.data = pass_bytes;

  ops[7].kind = IV_OP_G3D_RESET;

  for (int i = 0; i < 8; ++i) assert(iv_wire_op_check(&ops[i]) == IV_OK);

  uint32_t all_caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_GPU3D;
  iv_frame f = frame();
  f.abi_version = IV_WIRE_V2;
  f.capabilities = all_caps;
  f.update_count = 0;
  f.instance_count = 1;
  f.op_count = 8;
  f.ops_first_seq = 100;
  f.ops = ops;

  size_t n = 0;
  assert(iv_wire_encode(&f, inst, IV_INSTANCE_FLOATS, pkt, sizeof(pkt), &n) == IV_OK);
  assert(n > IV_WIRE_V2_HEADER_BYTES);

  // Capability dependency: IV_CAP_GPU3D requires both SHADER and LAYER.
  {
    iv_frame cf = f;
    cf.backdrop = 0;
    cf.op_count = 0;
    cf.ops_first_seq = 0;
    cf.ops = NULL;
    size_t u = 0;
    cf.capabilities = IV_CAP_GPU3D;
    assert(iv_wire_encode(&cf, inst, IV_INSTANCE_FLOATS, copy, sizeof(copy), &u) == IV_UNSUPPORTED);
    cf.capabilities = IV_CAP_SHADER | IV_CAP_GPU3D;
    assert(iv_wire_encode(&cf, inst, IV_INSTANCE_FLOATS, copy, sizeof(copy), &u) == IV_UNSUPPORTED);
    cf.capabilities = IV_CAP_LAYER | IV_CAP_GPU3D;
    assert(iv_wire_encode(&cf, inst, IV_INSTANCE_FLOATS, copy, sizeof(copy), &u) == IV_UNSUPPORTED);
    // Missing IV_CAP_GPU3D with any G3D op -> IV_UNSUPPORTED.
    cf.capabilities = IV_CAP_SHADER | IV_CAP_LAYER;
    cf.op_count = 1;
    cf.ops_first_seq = 1;
    for (int i = 0; i < 8; ++i) {
      cf.ops = &ops[i];
      assert(iv_wire_encode(&cf, inst, IV_INSTANCE_FLOATS, copy, sizeof(copy), &u) == IV_UNSUPPORTED);
    }
  }

  iv_base b = live;
  b.capabilities = all_caps;
  b.abi_version = IV_WIRE_V2;
  iv_frame out = {.struct_size = sizeof(out)};
  assert(iv_wire_decode(pkt, n, &b, &out, out_inst, IV_INSTANCE_FLOATS) == IV_OK);
  assert(out.op_count == 8 && out.ops_first_seq == 100 && out.ops_wire != NULL);

  // Read back all 8 ops (including unaligned offsets from 17/23/19-byte payloads) and verify exact bytes.
  size_t off = 0;
  uint32_t op_offsets[8];
  for (int i = 0; i < 8; ++i) {
    op_offsets[i] = (uint32_t)off;
    iv_op dec;
    assert(iv_wire_op_read(out.ops_wire, out.ops_bytes, &off, &dec) == 1);
    assert(dec.kind == ops[i].kind);
    if (dec.kind == IV_OP_G3D_BUFFER) {
      assert(dec.u.g3d_buffer.id == 11 && dec.u.g3d_buffer.usage == 3 &&
             dec.u.g3d_buffer.total_length == 64 && dec.u.g3d_buffer.offset == 16 &&
             dec.u.g3d_buffer.length == sizeof(buf_bytes));
      assert(memcmp(dec.u.g3d_buffer.data_wire, buf_bytes, sizeof(buf_bytes)) == 0);
    } else if (dec.kind == IV_OP_G3D_BUFFER_DROP) {
      assert(dec.u.g3d_buffer_drop.id == 11);
    } else if (dec.kind == IV_OP_G3D_SAMPLER) {
      assert(dec.u.g3d_sampler.id == 22 && dec.u.g3d_sampler.wrap_s == 2 &&
             dec.u.g3d_sampler.wrap_t == 1 && dec.u.g3d_sampler.mag_f == 5 &&
             dec.u.g3d_sampler.min_f == 4 && dec.u.g3d_sampler.cmp_f == 8);
    } else if (dec.kind == IV_OP_G3D_SAMPLER_DROP) {
      assert(dec.u.g3d_sampler_drop.id == 22);
    } else if (dec.kind == pipe_kind) {
      assert(dec.u.g3d_pipeline.id == 33 && dec.u.g3d_pipeline.length == sizeof(pipe_bytes));
      assert(memcmp(dec.u.g3d_pipeline.data_wire, pipe_bytes, sizeof(pipe_bytes)) == 0);
    } else if (dec.kind == IV_OP_G3D_PIPELINE_DROP) {
      assert(dec.u.g3d_pipeline_drop.id == 33);
    } else if (dec.kind == IV_OP_G3D_PASS) {
      assert(dec.u.g3d_pass.layer == 77 && dec.u.g3d_pass.width == 64 &&
             dec.u.g3d_pass.height == 48 && dec.u.g3d_pass.flags == IV_G3D_PASS_FLAGS_MASK &&
             dec.u.g3d_pass.length == sizeof(pass_bytes));
      assert(memcmp(dec.u.g3d_pass.data_wire, pass_bytes, sizeof(pass_bytes)) == 0);
    }
  }
  assert(off == out.ops_bytes);
  iv_op extra;
  assert(iv_wire_op_read(out.ops_wire, out.ops_bytes, &off, &extra) == 0);

  // Byte-by-byte truncation of the full 8-op packet -> every prefix rejected.
  for (size_t cut = 0; cut < n; ++cut) {
    assert(iv_wire_decode(pkt, cut, &b, &out, out_inst, IV_INSTANCE_FLOATS) != IV_OK);
  }

  // Wire-level corruptions on 1st AND 2nd+ ops (sampler, pipeline, pass, reset, drops).
  uint32_t ops_off = (uint32_t)pkt[156] | ((uint32_t)pkt[157] << 8) |
                     ((uint32_t)pkt[158] << 16) | ((uint32_t)pkt[159] << 24);
  // 1) Op 0 (BUFFER): usage = 4 -> IV_INVALID; offset+length overflow -> IV_INVALID; total > 8 MiB -> IV_LIMIT.
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[0] + 8 + 4, 4U);
  reject(copy, n, &b, IV_INVALID);
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[0] + 8 + 12, 60U);  // offset=60, len=17 > total=64
  reject(copy, n, &b, IV_INVALID);
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[0] + 8 + 8, IV_G3D_BUFFER_MAX + 1U);
  reject(copy, n, &b, IV_LIMIT);
  // 2) Op 1 (BUFFER_DROP, 2nd op): id = 0 -> IV_INVALID.
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[1] + 8, 0U);
  reject(copy, n, &b, IV_INVALID);
  // 3) Op 2 (SAMPLER, 3rd op): wrap_s=3, wrap_t=3, mag=6, min=6, cmp=9 -> IV_INVALID.
  const uint32_t bad_sampler[5][2] = {{4, 3}, {8, 3}, {12, 6}, {16, 6}, {20, 9}};
  for (int k = 0; k < 5; ++k) {
    memcpy(copy, pkt, n);
    put(copy + ops_off + op_offsets[2] + 8 + bad_sampler[k][0], bad_sampler[k][1]);
    reject(copy, n, &b, IV_INVALID);
  }
  // 4) Op 3 (SAMPLER_DROP, 4th op): id = 0 -> IV_INVALID.
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[3] + 8, 0U);
  reject(copy, n, &b, IV_INVALID);
  // 5) Op 4 (PIPELINE, 5th op): id = 0 -> IV_INVALID; length > 512 KiB -> IV_LIMIT; length mismatch -> IV_INVALID.
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[4] + 8, 0U);
  reject(copy, n, &b, IV_INVALID);
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[4] + 8 + 4, IV_G3D_PIPELINE_MAX + 1U);
  reject(copy, n, &b, IV_LIMIT);
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[4] + 8 + 4, sizeof(pipe_bytes) - 1U);
  reject(copy, n, &b, IV_INVALID);
  // 6) Op 5 (PIPELINE_DROP, 6th op): id = 0 -> IV_INVALID.
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[5] + 8, 0U);
  reject(copy, n, &b, IV_INVALID);
  // 7) Op 6 (PASS, 7th op): unknown flag bit (16) -> IV_UNSUPPORTED (and op_read rejects); layer=0 / >max -> IV_INVALID; w > MAX_SIDE -> IV_LIMIT; len mismatch -> IV_INVALID.
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[6] + 8 + 12, 32U);
  reject(copy, n, &b, IV_UNSUPPORTED);
  {
    size_t roff = op_offsets[6];
    iv_op bad_dec;
    assert(iv_wire_op_read(copy + ops_off, out.ops_bytes, &roff, &bad_dec) == 0);
  }
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[6] + 8 + 0, 0U);
  reject(copy, n, &b, IV_INVALID);
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[6] + 8 + 0, 0xffffffU - IV_LAYER_TEX_BASE + 1U);
  reject(copy, n, &b, IV_INVALID);
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[6] + 8 + 4, IV_MAX_SIDE + 1U);
  reject(copy, n, &b, IV_LIMIT);
  // Wire-only bounds: G3D_BUFFER offset > total_length (w1) and G3D_PASS width/height == 0 (w2).
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[0] + 8 + 12, 68U);  // offset=68 > total_length=64
  reject(copy, n, &b, IV_INVALID);
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[6] + 8 + 4, 0U);  // pass width=0
  reject(copy, n, &b, IV_INVALID);
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[6] + 8 + 8, 0U);  // pass height=0
  reject(copy, n, &b, IV_INVALID);
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[6] + 8 + 16, sizeof(pass_bytes) - 1U);
  reject(copy, n, &b, IV_INVALID);
  // 8) Op 7 (RESET, 8th op): unknown kind (15) -> IV_UNSUPPORTED; non-zero payload -> IV_INVALID.
  memcpy(copy, pkt, n);
  put(copy + ops_off + op_offsets[7], 15U);
  reject(copy, n, &b, IV_UNSUPPORTED);
  assert(n + 4 <= sizeof(copy));
  memcpy(copy, pkt, n);
  memset(copy + n, 0, 4);
  put(copy + 16, (uint32_t)(n + 4));
  put(copy + 148, (uint32_t)(n + 4));
  put(copy + ops_off + op_offsets[7] + 4, 4U);
  reject(copy, n + 4, &b, IV_INVALID);
  // 9) Missing IV_CAP_GPU3D on wire with 8 ops -> IV_UNSUPPORTED.
  memcpy(copy, pkt, n);
  put(copy + 12, IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER);
  reject(copy, n, &b, IV_UNSUPPORTED);

  // Struct-side validation for limits, enums, reserved flags, and NULL pointers.
  {
    iv_op bad = ops[0];
    bad.u.g3d_buffer.usage = 4;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    bad = ops[0];
    bad.u.g3d_buffer.total_length = IV_G3D_BUFFER_MAX + 1;
    assert(iv_wire_op_check(&bad) == IV_LIMIT);
    bad = ops[0];
    bad.u.g3d_buffer.length = IV_G3D_CHUNK_MAX + 1;
    assert(iv_wire_op_check(&bad) == IV_LIMIT);
    bad = ops[0];
    bad.u.g3d_buffer.data = NULL;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
    bad = ops[0];
    bad.u.g3d_buffer.offset = 60;
    assert(iv_wire_op_check(&bad) == IV_INVALID);

    bad = ops[2];
    bad.u.g3d_sampler.cmp_f = 9;
    assert(iv_wire_op_check(&bad) == IV_INVALID);

    bad = ops[4];
    bad.u.g3d_pipeline.length = IV_G3D_PIPELINE_MAX + 1;
    assert(iv_wire_op_check(&bad) == IV_LIMIT);
    bad = ops[4];
    bad.u.g3d_pipeline.data = NULL;
    assert(iv_wire_op_check(&bad) == IV_INVALID);

    bad = ops[6];
    bad.u.g3d_pass.flags = IV_G3D_PASS_FLAGS_MASK;
    assert(iv_wire_op_check(&bad) == IV_OK);
    bad.u.g3d_pass.flags = 32U;
    assert(iv_wire_op_check(&bad) == IV_UNSUPPORTED);
    // Shared iv_gpu3d_target_flags_allowed matrix.
    uint32_t all_rt = IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_MSAA_4X |
                      IV_G3D_CAP_FLOAT_TARGETS | IV_G3D_CAP_FLOAT_MSAA | IV_G3D_CAP_BGRA8_TARGETS;
    assert(!iv_gpu3d_target_flags_allowed(0, 0));
    assert(!iv_gpu3d_target_flags_allowed(32U, all_rt));
    assert(!iv_gpu3d_target_flags_allowed(IV_G3D_TARGET_DEPTH_ONLY | IV_G3D_TARGET_DEPTH, all_rt));
    assert(!iv_gpu3d_target_flags_allowed(IV_G3D_TARGET_DEPTH_ONLY, all_rt | IV_G3D_CAP_DEPTH_SAMPLE));
    assert(!iv_gpu3d_target_flags_allowed(IV_G3D_TARGET_DEPTH_ONLY | IV_G3D_TARGET_DEPTH | IV_G3D_TARGET_FLOAT16,
                                          all_rt | IV_G3D_CAP_DEPTH_SAMPLE));
    assert(!iv_gpu3d_target_flags_allowed(IV_G3D_TARGET_DEPTH_ONLY | IV_G3D_TARGET_DEPTH | IV_G3D_TARGET_MSAA_4X,
                                          all_rt | IV_G3D_CAP_DEPTH_SAMPLE));
    assert(!iv_gpu3d_target_flags_allowed(IV_G3D_TARGET_DEPTH_ONLY | IV_G3D_TARGET_DEPTH | IV_G3D_TARGET_MIPMAPS,
                                          all_rt | IV_G3D_CAP_DEPTH_SAMPLE));
    assert(iv_gpu3d_target_flags_allowed(IV_G3D_TARGET_DEPTH_ONLY | IV_G3D_TARGET_DEPTH,
                                         all_rt | IV_G3D_CAP_DEPTH_SAMPLE));
    assert(iv_gpu3d_target_flags_allowed(0, IV_G3D_CAP_SUPPORTED));
    assert(iv_gpu3d_target_flags_allowed(IV_G3D_TARGET_DEPTH | IV_G3D_TARGET_MIPMAPS, IV_G3D_CAP_SUPPORTED));
    assert(!iv_gpu3d_target_flags_allowed(IV_G3D_TARGET_MSAA_4X, IV_G3D_CAP_SUPPORTED));
    assert(iv_gpu3d_target_flags_allowed(IV_G3D_TARGET_MSAA_4X, IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_MSAA_4X));
    assert(!iv_gpu3d_target_flags_allowed(IV_G3D_TARGET_FLOAT16, IV_G3D_CAP_SUPPORTED));
    assert(iv_gpu3d_target_flags_allowed(IV_G3D_TARGET_FLOAT16, IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_FLOAT_TARGETS));
    assert(!iv_gpu3d_target_flags_allowed(IV_G3D_TARGET_FLOAT16 | IV_G3D_TARGET_MSAA_4X,
                                          IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_MSAA_4X | IV_G3D_CAP_FLOAT_TARGETS));
    assert(iv_gpu3d_target_flags_allowed(IV_G3D_TARGET_FLOAT16 | IV_G3D_TARGET_DEPTH |
                                             IV_G3D_TARGET_MSAA_4X | IV_G3D_TARGET_MIPMAPS,
                                         all_rt));
    bad = ops[6];
    bad.u.g3d_pass.length = IV_G3D_PASS_MAX + 1;
    assert(iv_wire_op_check(&bad) == IV_LIMIT);
    bad = ops[6];
    bad.u.g3d_pass.data = NULL;
    assert(iv_wire_op_check(&bad) == IV_INVALID);
  }
}

static void v2_import_ops(void) {
  static uint8_t pkt[4096], copy[4096];
  float inst[IV_INSTANCE_FLOATS] = {0};
  float out_inst[IV_INSTANCE_FLOATS] = {0};
  inst[2] = 10; inst[3] = 10; inst[5] = 0; inst[11] = 1;

  iv_op imp = {
      .kind = IV_OP_LAYER_IMPORT,
      .u.layer_import = {.layer = 7, .frame = 42, .width = 64, .height = 48, .flags = IV_IMPORT_FLAG_MIPMAPS},
  };
  assert(iv_wire_op_check(&imp) == IV_OK);

  // Struct validation failures.
  iv_op bad = imp; bad.u.layer_import.layer = 0;
  assert(iv_wire_op_check(&bad) == IV_INVALID);
  bad = imp; bad.u.layer_import.layer = 0xffffffU - IV_LAYER_TEX_BASE + 1;
  assert(iv_wire_op_check(&bad) == IV_INVALID);
  bad = imp; bad.u.layer_import.frame = 0;
  assert(iv_wire_op_check(&bad) == IV_INVALID);
  bad = imp; bad.u.layer_import.width = 0;
  assert(iv_wire_op_check(&bad) == IV_INVALID);
  bad = imp; bad.u.layer_import.height = 0;
  assert(iv_wire_op_check(&bad) == IV_INVALID);
  bad = imp; bad.u.layer_import.width = IV_MAX_SIDE + 1;
  assert(iv_wire_op_check(&bad) == IV_LIMIT);
  bad = imp; bad.u.layer_import.height = IV_MAX_SIDE + 1;
  assert(iv_wire_op_check(&bad) == IV_LIMIT);
  bad = imp; bad.u.layer_import.flags = 2;
  assert(iv_wire_op_check(&bad) == IV_UNSUPPORTED);

  iv_frame f = {
      .struct_size = sizeof(f),
      .abi_version = IV_WIRE_V2,
      .capabilities = IV_CAP_SHADER | IV_CAP_IMPORT,
      .flags = IV_FULL_FRAME | IV_FULL_RESOURCES,
      .epoch = 1, .generation = 1, .serial = 1,
      .surface = 1, .slot = 0, .atlas_generation = 1,
      .width = 64, .height = 64, .scale = 1.0f,
      .logical_width = 64.0f, .logical_height = 64.0f,
      .clear = {0, 0, 0, 1},
      .instance_count = 1,
      .op_count = 1,
      .ops_first_seq = 1,
      .ops = &imp,
  };
  size_t n = 0;

  // IV_CAP_IMPORT without IV_CAP_SHADER must be rejected.
  iv_frame no_shader = f;
  no_shader.capabilities = IV_CAP_IMPORT;
  no_shader.op_count = 0; no_shader.ops_first_seq = 0; no_shader.ops = NULL;
  assert(iv_wire_encode(&no_shader, inst, IV_INSTANCE_FLOATS, pkt, sizeof(pkt), &n) == IV_UNSUPPORTED);

  // IV_OP_LAYER_IMPORT without IV_CAP_IMPORT must be rejected on encode.
  iv_frame no_imp_cap = f;
  no_imp_cap.capabilities = IV_CAP_SHADER;
  assert(iv_wire_encode(&no_imp_cap, inst, IV_INSTANCE_FLOATS, pkt, sizeof(pkt), &n) == IV_UNSUPPORTED);

  // Round-trip encode + decode + op_read.
  assert(iv_wire_encode(&f, inst, IV_INSTANCE_FLOATS, pkt, sizeof(pkt), &n) == IV_OK);

  iv_base base_no_imp = {.epoch = 1, .generation = 1, .serial = 0, .surface = 1, .atlas_generation = 1,
                         .capabilities = IV_CAP_SHADER, .abi_version = IV_WIRE_V2};
  iv_frame out = {.struct_size = sizeof(out)};
  assert(iv_wire_decode(pkt, n, &base_no_imp, &out, out_inst, IV_INSTANCE_FLOATS) == IV_UNSUPPORTED);
  // Forged packet with header IV_CAP_IMPORT cleared carrying IV_OP_LAYER_IMPORT.
  memcpy(copy, pkt, n);
  put(copy + 12, IV_CAP_SHADER);
  assert(iv_wire_decode(copy, n, &base_no_imp, &out, out_inst, IV_INSTANCE_FLOATS) == IV_UNSUPPORTED);
  assert(iv_wire_import_frames(copy, n, NULL, 0) == 0);

  iv_base base_ok = base_no_imp;
  base_ok.capabilities = IV_CAP_SHADER | IV_CAP_IMPORT;
  out.struct_size = sizeof(out);
  assert(iv_wire_decode(pkt, n, &base_ok, &out, out_inst, IV_INSTANCE_FLOATS) == IV_OK);
  assert(out.op_count == 1 && out.ops_first_seq == 1 && out.ops_bytes == 28);
  size_t off = 0;
  iv_op dec = {0};
  assert(iv_wire_op_read(out.ops_wire, out.ops_bytes, &off, &dec) == 1);
  assert(dec.kind == IV_OP_LAYER_IMPORT && dec.u.layer_import.layer == 7 &&
         dec.u.layer_import.frame == 42 && dec.u.layer_import.width == 64 &&
         dec.u.layer_import.height == 48 && dec.u.layer_import.flags == IV_IMPORT_FLAG_MIPMAPS);
  assert(iv_wire_op_read(out.ops_wire, out.ops_bytes, &off, &dec) == 0);

  // Wire-level invalid field checks.
  uint32_t ops_off = (uint32_t)pkt[156] | ((uint32_t)pkt[157] << 8) |
                     ((uint32_t)pkt[158] << 16) | ((uint32_t)pkt[159] << 24);
  memcpy(copy, pkt, n); put(copy + ops_off + 8 + 0, 0U);  // layer == 0
  assert(iv_wire_decode(copy, n, &base_ok, &out, out_inst, IV_INSTANCE_FLOATS) == IV_INVALID);
  assert(iv_wire_import_frames(copy, n, NULL, 0) == 0);
  memcpy(copy, pkt, n); put(copy + ops_off + 8 + 4, 0U);  // frame == 0
  assert(iv_wire_decode(copy, n, &base_ok, &out, out_inst, IV_INSTANCE_FLOATS) == IV_INVALID);
  assert(iv_wire_import_frames(copy, n, NULL, 0) == 0);
  memcpy(copy, pkt, n); put(copy + ops_off + 8 + 8, IV_MAX_SIDE + 1);  // width > max
  assert(iv_wire_decode(copy, n, &base_ok, &out, out_inst, IV_INSTANCE_FLOATS) == IV_LIMIT);
  memcpy(copy, pkt, n); put(copy + ops_off + 8 + 16, 2U);  // unknown flag
  assert(iv_wire_decode(copy, n, &base_ok, &out, out_inst, IV_INSTANCE_FLOATS) == IV_UNSUPPORTED);

  // iv_wire_import_frames: 0 imports, 1 import, multiple imports with duplicate, capacity < count,
  // truncated packet, V1 packet, NULL packet.
  assert(iv_wire_import_frames(NULL, 0, NULL, 0) == 0);
  uint32_t fbuf[8] = {0};
  assert(iv_wire_import_frames(pkt, n, fbuf, 8) == 1 && fbuf[0] == 42);
  for (size_t cut = 0; cut < n; ++cut) assert(iv_wire_import_frames(pkt, cut, fbuf, 8) == 0);

  // 0 imports (V2 with only LAYER_DROP).
  iv_op drop = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 7}};
  iv_frame f0 = f; f0.ops = &drop;
  assert(iv_wire_encode(&f0, inst, IV_INSTANCE_FLOATS, pkt, sizeof(pkt), &n) == IV_OK);
  assert(iv_wire_import_frames(pkt, n, fbuf, 8) == 0);

  // V1 packet -> 0.
  iv_frame fv1 = f;
  fv1.abi_version = IV_WIRE_V1; fv1.capabilities = 0; fv1.op_count = 0; fv1.ops_first_seq = 0; fv1.ops = NULL;
  assert(iv_wire_encode(&fv1, inst, IV_INSTANCE_FLOATS, pkt, sizeof(pkt), &n) == IV_OK);
  assert(iv_wire_import_frames(pkt, n, fbuf, 8) == 0);

  // Multiple imports with duplicate frame 100 appearing twice: distinct order [100, 200, 300].
  iv_op multi[5] = {
      {.kind = IV_OP_LAYER_IMPORT, .u.layer_import = {.layer = 1, .frame = 100, .width = 16, .height = 16, .flags = 0}},
      {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 9}},
      {.kind = IV_OP_LAYER_IMPORT, .u.layer_import = {.layer = 2, .frame = 200, .width = 32, .height = 32, .flags = 0}},
      {.kind = IV_OP_LAYER_IMPORT, .u.layer_import = {.layer = 3, .frame = 100, .width = 16, .height = 16, .flags = 0}},
      {.kind = IV_OP_LAYER_IMPORT, .u.layer_import = {.layer = 4, .frame = 300, .width = 8, .height = 8, .flags = 1}},
  };
  iv_frame fm = f; fm.op_count = 5; fm.ops = multi;
  assert(iv_wire_encode(&fm, inst, IV_INSTANCE_FLOATS, pkt, sizeof(pkt), &n) == IV_OK);
  memset(fbuf, 0, sizeof(fbuf));
  assert(iv_wire_import_frames(pkt, n, fbuf, 8) == 3);
  assert(fbuf[0] == 100 && fbuf[1] == 200 && fbuf[2] == 300 && fbuf[3] == 0);
  // Capacity smaller than distinct count: writes only `capacity`, returns total distinct count (3).
  uint32_t small[2] = {0, 0};
  assert(iv_wire_import_frames(pkt, n, small, 2) == 3);
  assert(small[0] == 100 && small[1] == 200);
  assert(iv_wire_import_frames(pkt, n, NULL, 0) == 3);

  // Invalid instance data (NaN float) in an otherwise valid import packet with an update
  // (so header offset 140 != 144) -> iv_wire_import_frames returns 0.
  uint8_t px4[4] = {10, 20, 30, 255};
  iv_frame fu = fm;
  fu.update_count = 1;
  fu.updates[0] = (iv_update){1, IV_BGRA8_PREMUL, {0, 0, 1, 1}, sizeof(px4), px4};
  assert(iv_wire_encode(&fu, inst, IV_INSTANCE_FLOATS, copy, sizeof(copy), &n) == IV_OK);
  uint32_t upd_off = (uint32_t)copy[140] | ((uint32_t)copy[141] << 8) |
                     ((uint32_t)copy[142] << 16) | ((uint32_t)copy[143] << 24);
  uint32_t inst_off = (uint32_t)copy[144] | ((uint32_t)copy[145] << 8) |
                      ((uint32_t)copy[146] << 16) | ((uint32_t)copy[147] << 24);
  assert(inst_off > upd_off);
  put(copy + inst_off, 0x7fc00000U);  // quiet NaN
  assert(iv_wire_import_frames(copy, n, fbuf, 8) == 0);
}

static void put64(uint8_t *p, uint64_t v) {
  put(p, (uint32_t)v);
  put(p + 4, (uint32_t)(v >> 32));
}

static int same_rect(iv_rect a, iv_rect b) {
  return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

static int same_frame(const iv_frame *a, const iv_frame *b) {
  if (a->struct_size != b->struct_size || a->abi_version != b->abi_version ||
      a->capabilities != b->capabilities || a->flags != b->flags || a->epoch != b->epoch ||
      a->generation != b->generation || a->serial != b->serial || a->base_serial != b->base_serial ||
      a->ticket != b->ticket || a->surface != b->surface || a->slot != b->slot ||
      a->atlas_generation != b->atlas_generation || a->width != b->width || a->height != b->height ||
      a->scale != b->scale || a->origin_x != b->origin_x || a->origin_y != b->origin_y ||
      a->logical_width != b->logical_width || a->logical_height != b->logical_height ||
      a->backdrop != b->backdrop || a->instance_count != b->instance_count ||
      a->damage_count != b->damage_count || a->update_count != b->update_count ||
      a->op_count != b->op_count || a->ops_bytes != b->ops_bytes || a->ops_first_seq != b->ops_first_seq ||
      a->ops != b->ops || a->ops_wire != b->ops_wire)
    return 0;
  for (int i = 0; i < 4; ++i)
    if (a->clear[i] != b->clear[i]) return 0;
  for (uint32_t i = 0; i < a->damage_count; ++i)
    if (!same_rect(a->damage[i], b->damage[i])) return 0;
  for (uint32_t i = 0; i < a->update_count; ++i) {
    const iv_update *x = &a->updates[i], *y = &b->updates[i];
    if (x->id != y->id || x->format != y->format || !same_rect(x->rect, y->rect) ||
        x->length != y->length || x->pixels != y->pixels)
      return 0;
  }
  return 1;
}

// A rejected inspection must leave every byte of `out` as it was.
static void inspect_reject(const uint8_t *p, size_t n, iv_result error) {
  iv_frame out, keep;
  memset(&out, 0xa5, sizeof(out));
  out.struct_size = sizeof(out);
  out.ticket = 456;
  out.serial = 789;
  memcpy(&keep, &out, sizeof(out));
  assert(iv_wire_inspect(p, n, &out) == error);
  assert(!memcmp(&out, &keep, sizeof(out)));
}

// Every strict prefix, with and without its length field patched, and one trailing byte are rejected.
static void inspect_cuts(const uint8_t *p, size_t n) {
  for (size_t cut = 0; cut < n; ++cut) {
    uint8_t *q = malloc(cut ? cut : 1);
    assert(q);
    memcpy(q, p, cut);
    inspect_reject(q, cut, IV_INVALID);
    if (cut >= 20) {
      put(q + 16, (uint32_t)cut);
      inspect_reject(q, cut, IV_INVALID);
    }
    free(q);
  }
  uint8_t *q = malloc(n + 1);
  assert(q);
  memcpy(q, p, n);
  q[n] = 0;
  inspect_reject(q, n + 1, IV_INVALID);
  put(q + 16, (uint32_t)n + 1);
  inspect_reject(q, n + 1, IV_INVALID);
  free(q);
}

static void test_inspect(void) {
  uint8_t raw[1026], copy[1024];
  uint8_t *p = raw + 1;  // unaligned buffer check
  iv_frame f = frame();
  size_t n = encode(&f, p);
  assert(n == 527);

  // Argument guards never touch `out`.
  iv_frame out, keep;
  memset(&out, 0x5a, sizeof(out));
  out.struct_size = sizeof(out);
  memcpy(&keep, &out, sizeof(out));
  assert(iv_wire_inspect(NULL, n, &out) == IV_INVALID && !memcmp(&out, &keep, sizeof(out)));
  assert(iv_wire_inspect(p, n, NULL) == IV_INVALID);
  out.struct_size = 0;
  memcpy(&keep, &out, sizeof(out));
  assert(iv_wire_inspect(p, n, &out) == IV_INVALID && !memcmp(&out, &keep, sizeof(out)));
  out.struct_size = sizeof(out) - 1;
  memcpy(&keep, &out, sizeof(out));
  assert(iv_wire_inspect(p, n, &out) == IV_INVALID && !memcmp(&out, &keep, sizeof(out)));
  inspect_reject(p, (size_t)IV_MAX_BYTES + 1, IV_LIMIT);
  inspect_reject(p, SIZE_MAX, IV_LIMIT);

  // v1 incremental packet with damage, updates and an instance.
  out = (iv_frame){.struct_size = sizeof(out)};
  assert(iv_wire_inspect(p, n, &out) == IV_OK);
  assert(out.struct_size == sizeof(iv_frame) && out.abi_version == IV_WIRE_V1 &&
         out.capabilities == IV_CAP_BACKDROP && out.flags == 0 && out.epoch == f.epoch &&
         out.surface == 2 && out.slot == IV_SLOTS - 1 && out.generation == 45 && out.serial == 72 &&
         out.base_serial == 71 && out.ticket == UINT64_MAX && out.atlas_generation == 7 &&
         out.width == 680 && out.height == 420 && out.scale == 2 && out.origin_x == -2 &&
         out.origin_y == 0.5f && out.logical_width == 340 && out.logical_height == 210);
  assert(out.clear[0] == 0 && out.clear[1] == 0.25f && out.clear[2] == 0.5f && out.clear[3] == 1);
  assert(out.backdrop == 4 && out.instance_count == 1 && out.damage_count == 1 &&
         same_rect(out.damage[0], (iv_rect){679, 419, 1, 1}));
  assert(out.update_count == 3 && out.updates[0].id == 12 && out.updates[0].format == IV_R8 &&
         same_rect(out.updates[0].rect, (iv_rect){4, 8, 3, 1}) && out.updates[0].length == sizeof(mask) &&
         out.updates[0].pixels == p + 520 && !memcmp(out.updates[0].pixels, mask, sizeof(mask)));
  assert(out.updates[1].pixels == p + 523 && !memcmp(out.updates[1].pixels, image, sizeof(image)));
  assert(out.updates[2].id == 11 && out.updates[2].format == IV_DROP && !out.updates[2].pixels);
  assert(out.op_count == 0 && out.ops_bytes == 0 && out.ops_first_seq == 0 && !out.ops && !out.ops_wire);
  {
    iv_frame dec = {.struct_size = sizeof(dec)};
    float data[IV_INSTANCE_FLOATS];
    assert(iv_wire_decode(p, n, &live, &dec, data, IV_INSTANCE_FLOATS) == IV_OK);
    assert(same_frame(&out, &dec));
  }
  inspect_cuts(p, n);

  // v1 full packet: no damage, no base, both FULL flags.
  {
    iv_frame full = frame(), got = {.struct_size = sizeof(got)}, dec = {.struct_size = sizeof(dec)};
    full.flags = IV_FULL_FRAME | IV_FULL_RESOURCES;
    full.base_serial = 0;
    full.damage_count = 0;
    uint8_t q[1024];
    size_t m = encode(&full, q);
    assert(iv_wire_inspect(q, m, &got) == IV_OK);
    assert(got.flags == (IV_FULL_FRAME | IV_FULL_RESOURCES) && got.base_serial == 0 &&
           got.damage_count == 0 && got.serial == 72 && got.update_count == 3 && !got.ops_wire);
    float data[IV_INSTANCE_FLOATS];
    iv_base cold = live;
    cold.serial = 0;
    assert(iv_wire_decode(q, m, &cold, &dec, data, IV_INSTANCE_FLOATS) == IV_OK);
    assert(same_frame(&got, &dec));
    inspect_cuts(q, m);
  }

  // Unknown abi versions and capability bits.
  const struct { size_t offset; uint32_t value; iv_result error; } bad[] = {
      {8, 0, IV_UNSUPPORTED}, {8, 3, IV_UNSUPPORTED}, {12, 2, IV_UNSUPPORTED}, {12, 64, IV_UNSUPPORTED},
      {12, 0x80000000U, IV_UNSUPPORTED},
      // Damage rect out of bounds.
      {152, 680, IV_INVALID}, {160, 2, IV_INVALID},
      // Instance: NaN, unknown kind 13, unclosed blur push (kind 14).
      {264, 0x7fc00000, IV_INVALID}, {284, 0x41500000, IV_INVALID}, {284, 0x41600000, IV_INVALID},
      // Updates: discontinuous pixel offset, length that disagrees with the rect.
      {192, 519, IV_INVALID}, {192, 521, IV_INVALID}, {196, 4, IV_INVALID}, {196, 2, IV_INVALID}};
  for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
    memcpy(copy, p, n);
    put(copy + bad[i].offset, bad[i].value);
    inspect_reject(copy, n, bad[i].error);
  }

  // A newer serial, generation or epoch reads back exactly; its truncation is refused and keeps the
  // previous inspection in `out`.
  const struct { size_t offset; uint64_t value; } newer[] = {
      {48, 1000}, {40, 46}, {24, UINT64_C(0x0fedcba987654321)}};
  for (size_t i = 0; i < sizeof(newer) / sizeof(*newer); ++i) {
    memcpy(copy, p, n);
    put64(copy + newer[i].offset, newer[i].value);
    iv_frame got = {.struct_size = sizeof(got)};
    assert(iv_wire_inspect(copy, n, &got) == IV_OK);
    assert(got.serial == (i == 0 ? 1000 : 72) && got.generation == (i == 1 ? 46 : 45) &&
           got.epoch == (i == 2 ? UINT64_C(0x0fedcba987654321) : f.epoch));
    iv_frame old = {.struct_size = sizeof(old)};
    assert(iv_wire_inspect(p, n, &old) == IV_OK);
    iv_frame before;
    memcpy(&before, &old, sizeof(old));
    assert(iv_wire_inspect(copy, n - 1, &old) == IV_INVALID);
    assert(!memcmp(&old, &before, sizeof(old)) && old.serial == 72 && old.generation == 45);
  }

  // v2 packet carrying a program and a layer import between instances and pixels.
  static const char msl[] = "float4 invar_frag(float2 uv){return float4(uv,0.0,1.0);}";
  iv_op ops[2] = {
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 7, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(msl) - 1), .source = msl}},
      {.kind = IV_OP_LAYER_IMPORT,
       .u.layer_import = {.layer = 9, .frame = 42, .width = 64, .height = 48, .flags = IV_IMPORT_FLAG_MIPMAPS}},
  };
  static uint8_t raw2[2049], copy2[2048];
  uint8_t *p2 = raw2 + 1;
  iv_frame f2 = frame();
  f2.abi_version = IV_WIRE_V2;
  f2.capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_IMPORT;
  f2.op_count = 2;
  f2.ops_first_seq = 10;
  f2.ops = ops;
  size_t n2 = 0;
  assert(iv_wire_encode(&f2, quad, IV_INSTANCE_FLOATS, p2, 2048, &n2) == IV_OK);
  iv_frame got2 = {.struct_size = sizeof(got2)};
  assert(iv_wire_inspect(p2, n2, &got2) == IV_OK);
  uint32_t ops_off = 168 + 16 + 3 * 32 + 256;
  assert(got2.abi_version == IV_WIRE_V2 && got2.capabilities == f2.capabilities && got2.op_count == 2 &&
         got2.ops_first_seq == 10 && got2.ops_bytes == 8 + 12 + (sizeof(msl) - 1) + 8 + 20 &&
         !got2.ops && got2.ops_wire == p2 + ops_off && got2.serial == 72 && got2.damage_count == 1 &&
         got2.update_count == 3 && got2.updates[0].pixels == p2 + ops_off + got2.ops_bytes);
  size_t off = 0, import_off = 0;
  iv_op op;
  assert(iv_wire_op_read(got2.ops_wire, got2.ops_bytes, &off, &op) == 1);
  assert(op.kind == IV_OP_PROGRAM && op.u.program.id == 7 && op.u.program.length == sizeof(msl) - 1 &&
         !memcmp(op.u.program.source, msl, sizeof(msl) - 1));
  import_off = off;
  assert(iv_wire_op_read(got2.ops_wire, got2.ops_bytes, &off, &op) == 1);
  assert(op.kind == IV_OP_LAYER_IMPORT && op.u.layer_import.layer == 9 && op.u.layer_import.frame == 42 &&
         op.u.layer_import.width == 64 && op.u.layer_import.height == 48 &&
         op.u.layer_import.flags == IV_IMPORT_FLAG_MIPMAPS);
  assert(iv_wire_op_read(got2.ops_wire, got2.ops_bytes, &off, &op) == 0 && off == got2.ops_bytes);
  {
    iv_base live2 = live;
    live2.capabilities = f2.capabilities;
    live2.abi_version = IV_WIRE_V2;
    iv_frame dec = {.struct_size = sizeof(dec)};
    float data[IV_INSTANCE_FLOATS];
    assert(iv_wire_decode(p2, n2, &live2, &dec, data, IV_INSTANCE_FLOATS) == IV_OK);
    assert(same_frame(&got2, &dec));
  }
  inspect_cuts(p2, n2);

  // Broken v2 ops: zero frame, oversized import, unknown op kind, missing capability bits.
  const struct { size_t offset; uint32_t value; iv_result error; } bad2[] = {
      {ops_off + import_off + 8 + 4, 0, IV_INVALID},
      {ops_off + import_off + 8 + 0, 0, IV_INVALID},
      {ops_off + import_off + 8 + 8, IV_MAX_SIDE + 1, IV_LIMIT},
      {ops_off + import_off + 8 + 16, 2, IV_UNSUPPORTED},
      {ops_off + import_off, 99, IV_UNSUPPORTED},
      {ops_off + import_off + 4, 16, IV_INVALID},
      {12, IV_CAP_BACKDROP | IV_CAP_SHADER, IV_UNSUPPORTED},
      {12, IV_CAP_BACKDROP | IV_CAP_IMPORT, IV_UNSUPPORTED},
      {152, 3, IV_INVALID},
      {8, 3, IV_UNSUPPORTED}};
  for (size_t i = 0; i < sizeof(bad2) / sizeof(*bad2); ++i) {
    memcpy(copy2, p2, n2);
    put(copy2 + bad2[i].offset, bad2[i].value);
    inspect_reject(copy2, n2, bad2[i].error);
  }
}

int main(void) {
  round_trip();
  malformed();
  single_bit_changes();
  expanded_group();
  sequence();
  replay();
  limits();
  v2_ops();
  v2_gpu3d_ops(IV_OP_G3D_PIPELINE);
  v2_gpu3d_ops(IV_OP_G3D_PIPELINE_LATE);
  v2_import_ops();
  test_inspect();
  puts("iv_wire_test: ok");
  return 0;
}
