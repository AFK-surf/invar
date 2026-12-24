// Manual 125k-strand instanced hair benchmark: remote guest process (C stub, no Pion UI).
// Measures lock-step round-trip latency over anonymous pipes (guest tick -> pipe -> device encode
// -> Metal commit + waitUntilCompleted [3D pass + MSAA resolve + 2D composite] -> report back).
// Run via: bash packages/host_remote/tests/bench_hair/run.sh [width height]
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "remote.m"

void ivr_pointer(int a, int b, double x, double y, int c) {}
void ivr_wheel(int a, double x, double y, double u, double v, int c) {}
void ivr_key(int a, int b, int c) {}
void ivr_text(int a, int b, const char *p, int c, int d, int e) {}
void ivr_state(int a) {}
void ivr_shader_sync(int enabled) {}
void ivr_mesh_sync(int enabled) {}
void ivr_gpu3d_sync(int enabled) {}
void ivr_import_sync(int enabled) {}
int ivr_ax_now(int wid) { return 0; }
void ivr_outside(int kind, int b, int c) {}

static const char *kHairMSL =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct Uniforms { float4 params; };\n"
    "struct VIn {\n"
    "  float2 seg_side [[attribute(0)]];\n"
    "  float4 root_len [[attribute(1)]];\n"
    "  float4 dir_phase [[attribute(2)]];\n"
    "};\n"
    "struct VOut {\n"
    "  float4 pos [[position]];\n"
    "  float t;\n"
    "  float shade;\n"
    "  float hue;\n"
    "};\n"
    "vertex VOut hair_vs(VIn in [[stage_in]], constant Uniforms &u [[buffer(0)]]) {\n"
    "  float t = in.seg_side.x;\n"
    "  float side = in.seg_side.y;\n"
    "  float3 root = in.root_len.xyz;\n"
    "  float len = in.root_len.w;\n"
    "  float3 dir = normalize(in.dir_phase.xyz);\n"
    "  float phase = in.dir_phase.w;\n"
    "  float time = u.params.x;\n"
    "  float aspect = u.params.y;\n"
    "  float bend = t * t;\n"
    "  float sway_x = sin(time * 2.4 + phase + root.x * 3.1) * 0.14 * bend;\n"
    "  float sway_y = cos(time * 1.9 + phase * 1.3 + root.z * 2.7) * 0.06 * bend;\n"
    "  float3 p = root + dir * (len * t) + float3(sway_x, sway_y - 0.18 * bend, 0.0);\n"
    "  float3 view_pos = p - float3(0.0, 0.0, 2.35);\n"
    "  float inv_z = 1.0 / max(0.35, -view_pos.z);\n"
    "  float2 ndc = float2(view_pos.x * 1.65 * inv_z / aspect, view_pos.y * 1.65 * inv_z);\n"
    "  float width = (0.0042 * (1.0 - 0.72 * t)) * inv_z;\n"
    "  float2 perp = normalize(float2(-dir.y, dir.x + 0.001));\n"
    "  ndc += perp * (side * width / float2(aspect, 1.0));\n"
    "  float depth = clamp((-view_pos.z - 0.5) / 4.0, 0.0, 1.0);\n"
    "  VOut o;\n"
    "  o.pos = float4(ndc, depth, 1.0);\n"
    "  o.t = t;\n"
    "  o.shade = clamp(0.45 + 0.55 * dot(normalize(dir + float3(0.2, 0.6, 0.8)), float3(0.3, 0.7, 0.65)), 0.15, 1.0);\n"
    "  o.hue = fract(phase * 0.15915494);\n"
    "  return o;\n"
    "}\n"
    "fragment float4 hair_fs(VOut in [[stage_in]]) {\n"
    "  float3 root_col = float3(0.16, 0.10, 0.07);\n"
    "  float3 tip_col = mix(float3(0.76, 0.50, 0.28), float3(0.92, 0.74, 0.48), in.hue);\n"
    "  float spec = pow(max(0.0, 1.0 - abs(in.t - 0.55) * 2.4), 3.0) * 0.28;\n"
    "  float3 c = mix(root_col, tip_col, in.t) * in.shade + float3(spec);\n"
    "  return float4(c, 1.0);\n"
    "}\n";

static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

typedef struct {
  uint8_t buf[8192];
  size_t len;
} BinBuf;

static void b_i32(BinBuf *b, int32_t v) {
  assert(b->len + 4 <= sizeof(b->buf));
  memcpy(b->buf + b->len, &v, 4);
  b->len += 4;
}
static void b_f32(BinBuf *b, float v) {
  assert(b->len + 4 <= sizeof(b->buf));
  memcpy(b->buf + b->len, &v, 4);
  b->len += 4;
}
static void b_str(BinBuf *b, const char *s) {
  size_t n = strlen(s);
  b_i32(b, (int32_t)n);
  assert(b->len + n <= sizeof(b->buf));
  memcpy(b->buf + b->len, s, n);
  b->len += n;
}

typedef struct {
  double gpu_ms;
  double dev_encode_ms;
  uint64_t rt_mem_bytes;
  uint32_t center_bgra;
  uint32_t report_len;
} bench_reply_hdr;

static uint8_t *g_last_pkt = NULL;
static size_t g_last_pkt_len = 0;
static iv_gpu_lease g_last_lease;
static int g_has_pkt = 0;

static void bench_wake(void *ctx) {}
static int bench_enqueue(void *ctx, const iv_gpu_lease *lease, const uint8_t *data, size_t len) {
  if (g_last_pkt) free(g_last_pkt);
  g_last_pkt = (uint8_t *)malloc(len);
  assert(g_last_pkt != NULL);
  memcpy(g_last_pkt, data, len);
  g_last_pkt_len = len;
  g_last_lease = *lease;
  g_has_pkt = 1;
  return 1;
}
static int bench_hit(void *ctx, int surface, double x, double y) { return 0; }

enum { kStrands = 125000, kSegs = 4 };
static int g_width = 1280, g_height = 720;
static float g_quad[IV_INSTANCE_FLOATS];
static int g_frame_idx = 0;
static int g_passes = 0;
static BinBuf g_pass_buf;
static float g_ub_floats[4] = {0.0f, 1280.0f / 720.0f, 0.0f, 0.0f};

void ivr_frame(int wid, double w, double h, double scale, double ms) {
  g_ub_floats[0] = (float)g_frame_idx / 60.0f;
  g_ub_floats[1] = (float)g_width / (float)g_height;
  assert(ivr_gpu3d_buffer_update(1, 4, 0, (const uint8_t *)g_ub_floats, 16) == 1);
  // No pass while its pipeline is compiling.
  if (ivr_gpu3d_pipeline_status(1) == 1) {
    assert(ivr_gpu3d_pass_run(1, 1, g_width, g_height, IV_G3D_TARGET_DEPTH | IV_G3D_TARGET_MSAA_4X,
                              g_pass_buf.buf, (int)g_pass_buf.len) == 1);
    ++g_passes;
  }
  ivr_present(g_quad, 1, 0, 0, 0);
}

static BinBuf build_hair_pipeline(void) {
  BinBuf b = {0};
  b_str(&b, "");
  b_str(&b, "");
  b_str(&b, kHairMSL);
  b_str(&b, "hair_vs");
  b_str(&b, "hair_fs");
  b_i32(&b, 1); b_i32(&b, 0); b_str(&b, "Uniforms");
  b_i32(&b, 0);
  b_i32(&b, 8);
  b_i32(&b, 3);
  b_i32(&b, 0); b_i32(&b, 1); b_i32(&b, 0);
  b_i32(&b, 1); b_i32(&b, 3); b_i32(&b, 0);
  b_i32(&b, 2); b_i32(&b, 3); b_i32(&b, 16);
  b_i32(&b, 0); b_i32(&b, 1); b_i32(&b, 4);
  b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 0);
  b_i32(&b, 1); b_i32(&b, 1); b_i32(&b, 2);
  b_i32(&b, 0); b_i32(&b, 1); b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 1); b_i32(&b, 0); b_i32(&b, 0);
  b_i32(&b, 0); b_f32(&b, 0.0f); b_f32(&b, 0.0f);
  b_i32(&b, 2);
  b_i32(&b, 8); b_i32(&b, 0);
  b_i32(&b, 32); b_i32(&b, 1);
  b_i32(&b, 0); b_i32(&b, 1); b_i32(&b, 1);
  return b;
}

static BinBuf build_hair_pass(int width, int height) {
  BinBuf b = {0};
  b_i32(&b, 1); b_f32(&b, 0.06f); b_f32(&b, 0.07f); b_f32(&b, 0.10f); b_f32(&b, 1.0f);
  b_i32(&b, 1); b_f32(&b, 1.0f);
  b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, width); b_i32(&b, height);
  b_i32(&b, 1);
  b_i32(&b, 1);
  b_i32(&b, 2); b_i32(&b, 1); b_i32(&b, 2);
  b_i32(&b, 3); b_i32(&b, 0); b_i32(&b, kSegs * 2 * 3); b_i32(&b, 0); b_i32(&b, kStrands);
  b_i32(&b, 1); b_i32(&b, 0); b_i32(&b, 4);
  b_i32(&b, 0);
  b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 0);
  return b;
}

static int cmp_double(const void *a, const void *b) {
  double da = *(const double *)a, db = *(const double *)b;
  return (da > db) - (da < db);
}
static double pct(const double *sorted, int n, double p) {
  if (n <= 0) return 0.0;
  if (n == 1) return sorted[0];
  double pos = (p / 100.0) * (double)(n - 1);
  int lo = (int)floor(pos);
  int hi = (lo + 1 < n) ? lo + 1 : n - 1;
  double frac = pos - (double)lo;
  return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

static void write_all(int fd, const void *buf, size_t n) {
  const uint8_t *p = (const uint8_t *)buf;
  while (n > 0) {
    ssize_t w = write(fd, p, n);
    assert(w > 0);
    p += (size_t)w;
    n -= (size_t)w;
  }
}
static void read_all(int fd, void *buf, size_t n) {
  uint8_t *p = (uint8_t *)buf;
  while (n > 0) {
    ssize_t r = read(fd, p, n);
    assert(r > 0);
    p += (size_t)r;
    n -= (size_t)r;
  }
}

static bench_reply_hdr send_packet_and_recv(int to_dev, int from_dev) {
  assert(g_has_pkt && g_last_pkt_len > 0);
  uint32_t n = (uint32_t)g_last_pkt_len;
  write_all(to_dev, &n, sizeof(n));
  write_all(to_dev, g_last_pkt, g_last_pkt_len);

  bench_reply_hdr hdr;
  read_all(from_dev, &hdr, sizeof(hdr));
  if (hdr.report_len > 0) {
    static uint8_t rbuf[IV_REPORT_MAX];
    assert(hdr.report_len <= sizeof(rbuf));
    read_all(from_dev, rbuf, hdr.report_len);
    iv_remote_ops_report(rbuf, hdr.report_len);
  }
  iv_remote_retire(&g_last_lease, IV_RELEASED);
  g_has_pkt = 0;
  return hdr;
}

int main(int argc, char **argv) {
  @autoreleasepool {
    assert(argc == 2 || argc == 4);
    const char *device_bin = argv[1];
    if (argc == 4) {
      g_width = atoi(argv[2]);
      g_height = atoi(argv[3]);
    }
    assert(g_width > 0 && g_height > 0 && g_width <= IV_MAX_SIDE && g_height <= IV_MAX_SIDE);

    uint32_t gcaps = IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_GPU3D;
    uint32_t rt_caps = IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_MSAA_4X | IV_G3D_CAP_FLOAT_TARGETS |
                       IV_G3D_CAP_FLOAT_MSAA | IV_G3D_CAP_BGRA8_TARGETS;
    iv_remote_sink cfg = {sizeof(cfg), IV_WIRE_V2, NULL, bench_wake, bench_enqueue, bench_hit, gcaps, rt_caps};
    assert(iv_remote_configure(&cfg, 1) == IV_OK);

    NSView *parent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, g_width, g_height)];
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    assert(iv_remote_resize(1, g_width, g_height, 1.0) == IV_OK);

    memset(g_quad, 0, sizeof(g_quad));
    g_quad[0] = 0; g_quad[1] = 0; g_quad[2] = (float)g_width; g_quad[3] = (float)g_height;
    g_quad[5] = 4;
    g_quad[8] = 1; g_quad[9] = 1; g_quad[10] = 1; g_quad[11] = 1;
    g_quad[14] = 1; g_quad[15] = 1;
    g_quad[18] = (float)g_width; g_quad[19] = (float)g_height;
    g_quad[20] = (float)(IV_LAYER_TEX_BASE + 1);

    int p2c[2], c2p[2];
    assert(pipe(p2c) == 0 && pipe(c2p) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      dup2(p2c[0], STDIN_FILENO);
      dup2(c2p[1], STDOUT_FILENO);
      close(p2c[0]); close(p2c[1]); close(c2p[0]); close(c2p[1]);
      char w_s[32], h_s[32];
      snprintf(w_s, sizeof(w_s), "%d", g_width);
      snprintf(h_s, sizeof(h_s), "%d", g_height);
      execl(device_bin, device_bin, "1", "1", w_s, h_s, (char *)NULL);
      _exit(127);
    }
    close(p2c[0]);
    close(c2p[1]);

    const int n_verts = (kSegs + 1) * 2;
    const int n_indices = kSegs * 2 * 3;
    float rib[10 * 2];
    for (int s = 0; s <= kSegs; ++s) {
      float t = (float)s / (float)kSegs;
      rib[s * 4 + 0] = t; rib[s * 4 + 1] = -1.0f;
      rib[s * 4 + 2] = t; rib[s * 4 + 3] = 1.0f;
    }
    uint16_t idx[24];
    for (int s = 0; s < kSegs; ++s) {
      uint16_t v0 = (uint16_t)(s * 2), v1 = v0 + 1, v2 = v0 + 2, v3 = v0 + 3;
      idx[s * 6 + 0] = v0; idx[s * 6 + 1] = v1; idx[s * 6 + 2] = v2;
      idx[s * 6 + 3] = v2; idx[s * 6 + 4] = v1; idx[s * 6 + 5] = v3;
    }
    float *inst = (float *)malloc((size_t)kStrands * 8 * sizeof(float));
    assert(inst != NULL);
    int64_t seed = 0x123456789ABCDEF1LL;
    const double golden = 2.399963229728653;
    for (int i = 0; i < kStrands; ++i) {
      seed = (int64_t)((uint64_t)seed * 6364136223846793005ULL + 1442695040888963407ULL);
      double r1 = (double)((seed >> 33) & 0xFFFFLL) / 65535.0;
      seed = (int64_t)((uint64_t)seed * 6364136223846793005ULL + 1442695040888963407ULL);
      double r2 = (double)((seed >> 33) & 0xFFFFLL) / 65535.0;
      double u = ((double)i + 0.5) / (double)kStrands;
      double y = 1.0 - 1.65 * u;
      double rad = sqrt(1.0 - y * y);
      double theta = (double)i * golden;
      double nx = cos(theta) * rad;
      double nz = sin(theta) * rad;
      double ny = y;
      double rx = nx * 0.62;
      double ry = ny * 0.62 + 0.05;
      double rz = nz * 0.62;
      double len = 0.24 + 0.14 * r1;
      double phase = r2 * 6.2831853;
      inst[i * 8 + 0] = (float)rx;
      inst[i * 8 + 1] = (float)ry;
      inst[i * 8 + 2] = (float)rz;
      inst[i * 8 + 3] = (float)len;
      inst[i * 8 + 4] = (float)nx;
      inst[i * 8 + 5] = (float)ny;
      inst[i * 8 + 6] = (float)nz;
      inst[i * 8 + 7] = (float)phase;
    }

    BinBuf pipe_desc = build_hair_pipeline();
    g_pass_buf = build_hair_pass(g_width, g_height);

    // --- UPLOAD + FIRST FRAME (until its pipeline is compiled and the unacked op window empty) ---
    double upload_t0 = now_ms();
    assert(ivr_gpu3d_buffer_create(1, 1, 0, (const uint8_t *)rib, n_verts * 8) == 1);
    assert(ivr_gpu3d_buffer_create(1, 2, 0, (const uint8_t *)inst, kStrands * 32) == 1);
    assert(ivr_gpu3d_buffer_create(1, 3, 1, (const uint8_t *)idx, n_indices * 2) == 1);
    assert(ivr_gpu3d_buffer_create(1, 4, 3, (const uint8_t *)g_ub_floats, 16) == 1);
    assert(ivr_gpu3d_pipeline_create(1, 1, pipe_desc.buf, (int)pipe_desc.len) == 1);

    size_t upload_wire_bytes = 0;
    int upload_packets = 0;
    bench_reply_hdr first_hdr = {0};
    g_frame_idx = 0;
    do {
      if (upload_packets >= 32) usleep(2000);
      iv_remote_invalidate(1);
      assert(iv_remote_tick(1.0 + upload_packets * 1.0) == IV_OK);
      upload_wire_bytes += g_last_pkt_len;
      ++upload_packets;
      first_hdr = send_packet_and_recv(p2c[1], c2p[0]);
    } while ((ivo_g.unacked_ops.count > 0 || !g_passes) && upload_packets < 5000);
    assert(ivo_g.unacked_ops.count == 0 && g_passes);
    double upload_total_ms = now_ms() - upload_t0;
    assert((first_hdr.center_bgra >> 24) == 255);

    // --- WARMUP (20 frames) ---
    for (int f = 1; f <= 20; ++f) {
      g_frame_idx = f;
      iv_remote_invalidate(1);
      assert(iv_remote_tick(100.0 + f * 16.6667) == IV_OK);
      send_packet_and_recv(p2c[1], c2p[0]);
    }

    // --- STEADY STATE (300 frames) ---
    enum { kFrames = 300 };
    double guest_cpu_ms[kFrames];
    double gpu_ms[kFrames];
    double dev_enc_ms[kFrames];
    double e2e_ms[kFrames];
    size_t steady_min_bytes = (size_t)-1, steady_max_bytes = 0;
    uint64_t rt_mem_bytes = 0;

    for (int f = 0; f < kFrames; ++f) {
      g_frame_idx = 21 + f;
      double t_frame0 = now_ms();
      iv_remote_invalidate(1);
      assert(iv_remote_tick(100.0 + g_frame_idx * 16.6667) == IV_OK);
      double t_guest1 = now_ms();

      size_t pkt_len = g_last_pkt_len;
      assert(pkt_len < 4096);
      if (pkt_len < steady_min_bytes) steady_min_bytes = pkt_len;
      if (pkt_len > steady_max_bytes) steady_max_bytes = pkt_len;

      bench_reply_hdr hdr = send_packet_and_recv(p2c[1], c2p[0]);
      double t_frame1 = now_ms();

      guest_cpu_ms[f] = t_guest1 - t_frame0;
      gpu_ms[f] = hdr.gpu_ms;
      dev_enc_ms[f] = hdr.dev_encode_ms;
      e2e_ms[f] = t_frame1 - t_frame0;
      rt_mem_bytes = hdr.rt_mem_bytes;
    }

    close(p2c[1]);
    close(c2p[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    free(inst);
    if (g_last_pkt) free(g_last_pkt);
    ivr_detach(1);

    qsort(guest_cpu_ms, kFrames, sizeof(double), cmp_double);
    qsort(gpu_ms, kFrames, sizeof(double), cmp_double);
    qsort(dev_enc_ms, kFrames, sizeof(double), cmp_double);
    qsort(e2e_ms, kFrames, sizeof(double), cmp_double);

    int under_16_gpu = 0, under_16_e2e = 0;
    for (int f = 0; f < kFrames; ++f) {
      if (gpu_ms[f] <= 16.6667) ++under_16_gpu;
      if (e2e_ms[f] <= 16.6667) ++under_16_e2e;
    }

    printf("remote_hair_bench: strands=%d segs=%d tris=%d res=%dx%d msaa=4x depth=true frames=%d\n",
           kStrands, kSegs, kStrands * kSegs * 2, g_width, g_height, kFrames);
    printf("remote_hair_bench: upload_wire_bytes=%zu upload_packets=%d first_frame_wall_ms=%.3f first_gpu_ms=%.3f\n",
           upload_wire_bytes, upload_packets, upload_total_ms, first_hdr.gpu_ms);
    printf("remote_hair_bench: steady_wire_bytes min=%zu max=%zu (asserted < 4096)\n",
           steady_min_bytes, steady_max_bytes);
    printf("remote_hair_bench: device_gpu_pass_plus_composite_ms p50=%.3f p95=%.3f max=%.3f under_16.67ms=%d/%d\n",
           pct(gpu_ms, kFrames, 50.0), pct(gpu_ms, kFrames, 95.0), gpu_ms[kFrames - 1], under_16_gpu, kFrames);
    printf("remote_hair_bench: device_encode_ms p50=%.3f p95=%.3f max=%.3f\n",
           pct(dev_enc_ms, kFrames, 50.0), pct(dev_enc_ms, kFrames, 95.0), dev_enc_ms[kFrames - 1]);
    printf("remote_hair_bench: guest_c_stub_tick_ms p50=%.3f p95=%.3f max=%.3f\n",
           pct(guest_cpu_ms, kFrames, 50.0), pct(guest_cpu_ms, kFrames, 95.0), guest_cpu_ms[kFrames - 1]);
    printf("remote_hair_bench: e2e_roundtrip_ms p50=%.3f p95=%.3f max=%.3f under_16.67ms=%d/%d\n",
           pct(e2e_ms, kFrames, 50.0), pct(e2e_ms, kFrames, 95.0), e2e_ms[kFrames - 1], under_16_e2e, kFrames);
    printf("remote_hair_bench: rt_mem_bytes=%llu center_bgra=0x%08x\n",
           (unsigned long long)rt_mem_bytes, first_hdr.center_bgra);
  }
  return 0;
}
