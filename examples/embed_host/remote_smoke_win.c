// Minimal Windows smoke host for the compiled host_remote Pion guest DLL (remote_guest.dll).
// Verifies configure->install, V2->V1 hook teardown, install->configure, HLSL source selection
// (and empty-HLSL rejection with no MSL fallback), gpu3d_caps propagation, and the first import callback.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iv_remote.h"
#include "iv_wire.h"

typedef void (*fn_void)(void);
typedef int (*fn_int_void)(void);
typedef int (*fn_shader_create)(int, int);
typedef int (*fn_import_start)(int);
typedef int (*fn_g3d_buffer_create)(int, int);
typedef iv_result (*fn_configure)(const iv_remote_sink *, uint64_t);
typedef int (*fn_attach)(void *, const char *, int);
typedef void (*fn_detach)(int);
typedef iv_result (*fn_resize)(int, double, double, double);
typedef iv_result (*fn_tick)(double);
typedef void (*fn_retire)(const iv_gpu_lease *, int);
typedef void (*fn_ops_report)(const uint8_t *, size_t);

static int failed;
#define CHECK(c)                                             \
  do {                                                       \
    if (!(c)) {                                              \
      printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                            \
    }                                                        \
  } while (0)

static uint8_t last_pkt[IV_MAX_BYTES];
static size_t last_pkt_len;
static iv_gpu_lease last_lease;
static int pkt_count;
static int wake_count;

static void on_wake(void *ctx) {
  (void)ctx;
  wake_count++;
}

static int on_packet(void *ctx, const iv_gpu_lease *lease, const uint8_t *bytes, size_t len) {
  (void)ctx;
  if (len > sizeof(last_pkt)) return 0;
  memcpy(last_pkt, bytes, len);
  last_pkt_len = len;
  last_lease = *lease;
  pkt_count++;
  return 1;
}

static void put_u32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffU);
  p[1] = (uint8_t)((v >> 8) & 0xffU);
  p[2] = (uint8_t)((v >> 16) & 0xffU);
  p[3] = (uint8_t)((v >> 24) & 0xffU);
}

static void put_u64(uint8_t *p, uint64_t v) {
  put_u32(p, (uint32_t)(v & 0xffffffffULL));
  put_u32(p + 4, (uint32_t)(v >> 32));
}

static size_t make_report(uint8_t *buf, uint64_t epoch, uint64_t dev_inst, uint64_t applied, uint32_t g3d_caps) {
  memset(buf, 0, IV_REPORT_HEADER_BYTES);
  put_u32(buf + 0, IV_REPORT_V3);
  put_u32(buf + 4, 0);
  put_u32(buf + 8, 0);
  put_u32(buf + 12, g3d_caps);
  put_u64(buf + 16, epoch);
  put_u64(buf + 24, dev_inst);
  put_u64(buf + 32, applied);
  put_u64(buf + 40, 0);
  put_u64(buf + 48, 0);
  return IV_REPORT_HEADER_BYTES;
}

static double now_ms(void) {
  static LARGE_INTEGER hz;
  LARGE_INTEGER t;
  if (!hz.QuadPart) QueryPerformanceFrequency(&hz);
  QueryPerformanceCounter(&t);
  return (double)t.QuadPart * 1000.0 / (double)hz.QuadPart;
}

int main(int argc, char **argv) {
  if (argc < 2) {
    printf("usage: remote_smoke_win <remote_guest.dll>\n");
    return 2;
  }
  HMODULE mod = LoadLibraryA(argv[1]);
  if (!mod) {
    printf("LoadLibraryA(%s) failed: %lu\n", argv[1], (unsigned long)GetLastError());
    return 1;
  }
  fn_void smoke_install = (fn_void)GetProcAddress(mod, "remote_smoke_install");
  fn_void smoke_start = (fn_void)GetProcAddress(mod, "remote_smoke_start");
  fn_int_void smoke_caps_mask = (fn_int_void)GetProcAddress(mod, "remote_smoke_caps_mask");
  fn_int_void smoke_gpu3d_caps = (fn_int_void)GetProcAddress(mod, "remote_smoke_gpu3d_caps");
  fn_shader_create smoke_shader_create = (fn_shader_create)GetProcAddress(mod, "remote_smoke_shader_create");
  fn_import_start smoke_import_start = (fn_import_start)GetProcAddress(mod, "remote_smoke_import_start");
  fn_int_void smoke_import_done_count = (fn_int_void)GetProcAddress(mod, "remote_smoke_import_done_count");
  fn_int_void smoke_import_last_ok = (fn_int_void)GetProcAddress(mod, "remote_smoke_import_last_ok");
  fn_g3d_buffer_create smoke_g3d_buffer_create =
      (fn_g3d_buffer_create)GetProcAddress(mod, "remote_smoke_g3d_buffer_create");
  fn_configure configure = (fn_configure)GetProcAddress(mod, "iv_remote_configure");
  fn_attach attach = (fn_attach)GetProcAddress(mod, "iv_remote_attach");
  fn_detach detach = (fn_detach)GetProcAddress(mod, "iv_remote_detach");
  fn_resize resize = (fn_resize)GetProcAddress(mod, "iv_remote_resize");
  fn_tick tick = (fn_tick)GetProcAddress(mod, "iv_remote_tick");
  fn_retire retire = (fn_retire)GetProcAddress(mod, "iv_remote_retire");
  fn_ops_report ops_report = (fn_ops_report)GetProcAddress(mod, "iv_remote_ops_report");
  CHECK(smoke_install && smoke_start && smoke_caps_mask && smoke_gpu3d_caps && smoke_shader_create &&
        smoke_import_start && smoke_import_done_count && smoke_import_last_ok && smoke_g3d_buffer_create &&
        configure && attach && detach && resize && tick && retire && ops_report);
  if (failed) return 1;

  const uint32_t full_caps = IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT;
  const uint32_t g3d_caps = IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_BGRA8_TARGETS;

  iv_remote_sink v2 = {0};
  v2.struct_size = sizeof(v2);
  v2.abi_version = IV_WIRE_V2;
  v2.wake = on_wake;
  v2.packet = on_packet;
  v2.capabilities = full_caps;
  v2.gpu3d_caps = g3d_caps;

  iv_remote_sink v1 = {0};
  v1.struct_size = sizeof(v1);
  v1.abi_version = IV_WIRE_V1;
  v1.wake = on_wake;
  v1.packet = on_packet;

  // 1. configure -> install: hooks installed on install() reflect prior configure()
  CHECK(configure(&v2, 1) == IV_OK);
  smoke_install();
  CHECK(smoke_caps_mask() == 0xF);
  CHECK((uint32_t)smoke_gpu3d_caps() == g3d_caps);

  // 2. V2 -> V1: all four sync hooks tear down global hostapi hooks
  CHECK(configure(&v1, 2) == IV_OK);
  CHECK(smoke_caps_mask() == 0);
  CHECK(smoke_gpu3d_caps() == 0);

  // 3. install -> configure: reconfiguring back to V2 re-installs all hooks
  CHECK(configure(&v2, 3) == IV_OK);
  CHECK(smoke_caps_mask() == 0xF);
  CHECK((uint32_t)smoke_gpu3d_caps() == g3d_caps);

  // 4. HLSL selected over MSL; empty HLSL rejected with no MSL fallback
  smoke_start();
  int wid = attach(NULL, "smoke", 0);
  CHECK(wid > 0);
  CHECK(resize(wid, 64.0, 32.0, 1.0) == IV_OK);
  CHECK(smoke_shader_create(1, 0) == 1);
  CHECK(smoke_shader_create(2, 1) == 0);

  pkt_count = 0;
  CHECK(tick(now_ms()) == IV_OK);
  CHECK(pkt_count == 1);

  iv_base base = {last_lease.epoch, last_lease.generation, 0, last_lease.surface, 0, full_caps, IV_WIRE_V2};
  iv_frame f = {0};
  f.struct_size = sizeof(f);
  float inst_buf[64 * IV_INSTANCE_FLOATS];
  CHECK(iv_wire_decode(last_pkt, last_pkt_len, &base, &f, inst_buf, sizeof(inst_buf) / sizeof(inst_buf[0])) == IV_OK);
  base.serial = f.serial;
  base.atlas_generation = f.atlas_generation;
  CHECK(f.op_count == 1 && f.ops_wire != NULL);
  if (f.op_count >= 1 && f.ops_wire) {
    size_t off = 0;
    iv_op op = {0};
    CHECK(iv_wire_op_read(f.ops_wire, f.ops_bytes, &off, &op) == 1);
    CHECK(op.kind == IV_OP_PROGRAM);
    CHECK(op.u.program.id == 1);
    CHECK(op.u.program.lang == IV_SHADER_LANG_HLSL);
    const char *want = "/* HLSL_SENTINEL */";
    CHECK(op.u.program.length == (uint32_t)strlen(want) &&
          memcmp(op.u.program.source, want, strlen(want)) == 0);
  }
  uint64_t prog_seq = f.ops_first_seq;
  retire(&last_lease, IV_RELEASED);

  // 5. First import callback via ui::texture_import_to_target -> IV_OP_LAYER_IMPORT -> ops_report -> on_done(true)
  CHECK(smoke_import_start(77) == 1);
  pkt_count = 0;
  CHECK(tick(now_ms()) == IV_OK);
  CHECK(pkt_count == 1);
  memset(&f, 0, sizeof(f));
  f.struct_size = sizeof(f);
  CHECK(iv_wire_decode(last_pkt, last_pkt_len, &base, &f, inst_buf, sizeof(inst_buf) / sizeof(inst_buf[0])) == IV_OK);
  base.serial = f.serial;
  base.atlas_generation = f.atlas_generation;
  uint64_t import_seq = 0;
  size_t off = 0;
  iv_op op = {0};
  uint32_t idx = 0;
  while (iv_wire_op_read(f.ops_wire, f.ops_bytes, &off, &op)) {
    if (op.kind == IV_OP_LAYER_IMPORT && op.u.layer_import.frame == 77) {
      import_seq = f.ops_first_seq + idx;
    }
    idx++;
  }
  CHECK(import_seq > prog_seq);
  retire(&last_lease, IV_RELEASED);

  uint8_t rep[IV_REPORT_HEADER_BYTES];
  size_t rep_len = make_report(rep, 3, 1, import_seq, g3d_caps);
  ops_report(rep, rep_len);
  CHECK(smoke_import_done_count() == 1);
  CHECK(smoke_import_last_ok() == 1);

  // 6. Minimal 3D buffer create via hostapi::gpu3d_buffer_create -> IV_OP_G3D_BUFFER
  CHECK(smoke_g3d_buffer_create(42, 0) == 1);
  pkt_count = 0;
  CHECK(tick(now_ms()) == IV_OK);
  CHECK(pkt_count == 1);
  memset(&f, 0, sizeof(f));
  f.struct_size = sizeof(f);
  CHECK(iv_wire_decode(last_pkt, last_pkt_len, &base, &f, inst_buf, sizeof(inst_buf) / sizeof(inst_buf[0])) == IV_OK);
  base.serial = f.serial;
  base.atlas_generation = f.atlas_generation;
  uint64_t g3d_seq = 0;
  int g3d_found = 0;
  off = 0;
  idx = 0;
  while (iv_wire_op_read(f.ops_wire, f.ops_bytes, &off, &op)) {
    if (op.kind == IV_OP_G3D_BUFFER && op.u.g3d_buffer.id == 42) {
      g3d_found = 1;
      g3d_seq = f.ops_first_seq + idx;
      CHECK(op.u.g3d_buffer.usage == 0);
      CHECK(op.u.g3d_buffer.total_length == 16);
      CHECK(op.u.g3d_buffer.offset == 0);
      CHECK(op.u.g3d_buffer.length == 16);
      CHECK(op.u.g3d_buffer.data_wire != NULL && op.u.g3d_buffer.data_wire[0] == 0x5AU &&
            op.u.g3d_buffer.data_wire[1] == 0xA5U && op.u.g3d_buffer.data_wire[15] == 0x3CU);
    }
    idx++;
  }
  CHECK(g3d_found == 1 && g3d_seq > import_seq);
  retire(&last_lease, IV_RELEASED);

  detach(wid);
  if (failed) {
    printf("remote_smoke_win: FAILED\n");
    return 1;
  }
  printf("remote_smoke_win: ok (wakes=%d)\n", wake_count);
  return 0;
}
