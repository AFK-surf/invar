#import <Metal/Metal.h>
#include <CommonCrypto/CommonDigest.h>
#include <assert.h>
#include <time.h>
#include "../../host/remote/iv_gpu.h"
#include "pion_gpu_host.h"
#ifdef IV_METAL_TEST_STATS
extern void iv_gpu_test_shader_stats(iv_gpu *gpu, uint32_t *programs, uint32_t *layers, uint64_t *layer_bytes);
extern uint64_t iv_gpu_test_ops_applied(iv_gpu *gpu);
extern void iv_gpu_test_force_next_retire_error(void);
extern uint32_t iv_gpu_test_quota_stops(void);
extern void iv_gpu_test_cache_stats(uint32_t *kpipe_hits, uint32_t *kpipe_misses,
                                     uint32_t *mesh_hits, uint32_t *mesh_misses,
                                     uint32_t *custom_hits, uint32_t *custom_misses);
#endif

static double mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

enum { W = 384, H = 256 };
#define IV_TEST_RESET_MAGIC 0x7fffffffU
_Static_assert(IV_MAX_BYTES < IV_TEST_RESET_MAGIC, "reset magic must exceed IV_MAX_BYTES");
static uint8_t packet[IV_MAX_BYTES], pixels[H][W][4], report_buf[IV_REPORT_MAX];

static void parse_mode(const char *mode, int *v2gpu3d_noapi, int *v2gpu3d, int *v2mesh,
                       int *v2import, int *v2layer, int *v2) {
  *v2gpu3d_noapi = mode && strcmp(mode, "v2gpu3d_noapi") == 0;
  *v2gpu3d = *v2gpu3d_noapi || (mode && strcmp(mode, "v2gpu3d") == 0);
  *v2mesh = mode && strcmp(mode, "v2mesh") == 0;
  *v2import = mode && strcmp(mode, "v2import") == 0;
  *v2layer = *v2gpu3d || *v2mesh || (mode && strcmp(mode, "v2layer") == 0);
  *v2 = *v2layer || *v2import || (mode && strcmp(mode, "v2") == 0);
}

static id<MTLTexture> make_target(id<MTLDevice> device, MTLTextureDescriptor *desc) {
  desc.width = W;
  desc.height = H;
  id<MTLTexture> t = [device newTextureWithDescriptor:desc];
  assert(t);
  return t;
}

static id<MTLTexture> make_import_tex(id<MTLDevice> device, int v2import) {
  if (!v2import) return nil;
  MTLTextureDescriptor *idesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
      width:32 height:32 mipmapped:NO];
  idesc.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> import_tex = [device newTextureWithDescriptor:idesc];
  assert(import_tex);
  uint8_t imp_px[32 * 32 * 4];
  for (int p = 0; p < 32 * 32; ++p) {
    imp_px[p * 4 + 0] = 0x33;
    imp_px[p * 4 + 1] = 0xcc;
    imp_px[p * 4 + 2] = 0x99;
    imp_px[p * 4 + 3] = 0xff;
  }
  [import_tex replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:imp_px bytesPerRow:32 * 4];
  return import_tex;
}

static iv_gpu *open_gpu(id<MTLDevice> device, id<MTLCommandQueue> queue, uint64_t epoch, uint64_t gen,
                        int v2gpu3d_noapi, int v2gpu3d, int v2mesh, int v2import, int v2layer, int v2) {
  uint32_t caps = v2gpu3d ? (IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_GPU3D)
                          : (v2mesh ? (IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH)
                                    : (v2import ? (IV_CAP_SHADER | IV_CAP_IMPORT)
                                                : (v2layer ? (IV_CAP_SHADER | IV_CAP_LAYER)
                                                           : (v2 ? IV_CAP_SHADER : 0))));
  iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = v2 ? IV_WIRE_V2 : IV_WIRE_V1,
    .capabilities = caps, .backend = IV_GPU_METAL,
    .epoch = epoch, .native.metal = {(__bridge void *)device, (__bridge void *)queue},
    .gpu3d_api = (v2gpu3d && !v2gpu3d_noapi) ? pion_gpu_host_api_v1() : NULL};
  iv_gpu *gpu = NULL;
  assert(iv_gpu_create(&d, &gpu) == IV_OK);
  assert(iv_gpu_bind(gpu, 1, gen) == IV_OK);
  return gpu;
}

static uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

static void complete_at(id<MTLCommandBuffer> cb, const char *file, int line) {
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) {
    NSError *err = cb.error;
    NSString *info = (err && err.userInfo) ? err.userInfo.description : nil;
    fprintf(stderr, "%s:%d: MTLCommandBuffer failed: status=%lu domain=%s code=%ld desc=%s userInfo=%s\n",
            file, line, (unsigned long)cb.status,
            (err && err.domain) ? err.domain.UTF8String : "(nil)",
            err ? (long)err.code : 0L,
            (err && err.localizedDescription) ? err.localizedDescription.UTF8String : "(nil)",
            info ? info.UTF8String : "(nil)");
    fflush(stderr);
    assert(cb.status == MTLCommandBufferStatusCompleted);
  }
}

#define complete(cb) complete_at((cb), __FILE__, __LINE__)

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static void sync_managed_target(id<MTLCommandBuffer> cb, id<MTLTexture> t) {
#if TARGET_OS_OSX
  if (t && t.storageMode == MTLStorageModeManaged) {
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    assert(bl);
    [bl synchronizeResource:t];
    [bl endEncoding];
  }
#else
  (void)cb;
  (void)t;
#endif
}

static void read_synced_region(id<MTLTexture> t, void *dst, NSUInteger bytes_per_row, MTLRegion region) {
#if TARGET_OS_OSX
  assert(t.storageMode == MTLStorageModeManaged);
#endif
  [t getBytes:dst bytesPerRow:bytes_per_row fromRegion:region mipmapLevel:0];
}
#pragma clang diagnostic pop

int main(int argc, char **argv) {
  @autoreleasepool {
    assert(argc == 3 || argc == 4);
    int v2gpu3d_noapi = 0, v2gpu3d = 0, v2mesh = 0, v2import = 0, v2layer = 0, v2 = 0;
    parse_mode(argc == 4 ? argv[3] : NULL, &v2gpu3d_noapi, &v2gpu3d, &v2mesh, &v2import, &v2layer, &v2);
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    uint64_t bound_gen[8] = {0};
    bound_gen[1] = strtoull(argv[2], NULL, 10);
    iv_gpu *gpu = open_gpu(device, queue, strtoull(argv[1], NULL, 10), bound_gen[1],
                           v2gpu3d_noapi, v2gpu3d, v2mesh, v2import, v2layer, v2);
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:W height:H mipmapped:NO];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#if TARGET_OS_OSX
    desc.storageMode = MTLStorageModeManaged;
#else
    desc.storageMode = MTLStorageModeShared;
#endif
#pragma clang diagnostic pop
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> target = make_target(device, desc);
    id<MTLTexture> import_tex = make_import_tex(device, v2import);
    uint32_t n;
    int after_drop = 0;
    int ev_idx = 0;
    int frame_count = 0;
    double encode_ms = 0.0, wait_ms = 0.0, readback_ms = 0.0;
    while (fread(&n, sizeof(n), 1, stdin)) @autoreleasepool {
      if (n == IV_TEST_RESET_MAGIC) {
        uint64_t new_epoch = 0, new_gen = 0;
        uint32_t mode_len = 0;
        char mode[32] = {0};
        assert(fread(&new_epoch, sizeof(new_epoch), 1, stdin) == 1);
        assert(fread(&new_gen, sizeof(new_gen), 1, stdin) == 1);
        assert(fread(&mode_len, sizeof(mode_len), 1, stdin) == 1);
        assert(mode_len > 0 && mode_len < sizeof(mode));
        assert(fread(mode, 1, mode_len, stdin) == mode_len);
        mode[mode_len] = '\0';
        assert(iv_gpu_destroy(gpu) == IV_OK);
        gpu = NULL;
        memset(bound_gen, 0, sizeof(bound_gen));
        after_drop = 0;
        ev_idx = 0;
        parse_mode(mode, &v2gpu3d_noapi, &v2gpu3d, &v2mesh, &v2import, &v2layer, &v2);
        target = make_target(device, desc);
        import_tex = make_import_tex(device, v2import);
        bound_gen[1] = new_gen;
        gpu = open_gpu(device, queue, new_epoch, new_gen,
                       v2gpu3d_noapi, v2gpu3d, v2mesh, v2import, v2layer, v2);
        uint8_t ack = 0xAA;
        assert(fwrite(&ack, 1, 1, stdout) == 1);
        fflush(stdout);
        continue;
      }
      int force_err = v2 && ((n & 0x80000000U) != 0);
      n &= 0x7fffffffU;
      assert(n <= sizeof(packet) && fread(packet, 1, n, stdin) == n);
      uint32_t surf = rd32(packet + 32);
      uint64_t gen = rd64(packet + 40);
      assert(surf > 0 && surf < 8);
      if (bound_gen[surf] != gen) {
        if (bound_gen[surf]) assert(iv_gpu_unbind(gpu, surf, bound_gen[surf]) == IV_OK);
        assert(iv_gpu_bind(gpu, surf, gen) == IV_OK);
        bound_gen[surf] = gen;
      }
      uint32_t pw = rd32(packet + 76), ph = rd32(packet + 80);
      if (target.width != pw || target.height != ph) {
        desc.width = pw;
        desc.height = ph;
        target = [device newTextureWithDescriptor:desc];
      }
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      iv_gpu_import imp_list[IV_MAX_IMPORTS];
      uint32_t imp_count = 0;
      if (v2import && import_tex) {
        uint32_t imp_frames[IV_MAX_IMPORTS];
        size_t n_imp = iv_wire_import_frames(packet, n, imp_frames, IV_MAX_IMPORTS);
        size_t cap_imp = n_imp < IV_MAX_IMPORTS ? n_imp : IV_MAX_IMPORTS;
        for (size_t i = 0; i < cap_imp; ++i) {
          if (imp_frames[i] == 777) {
            imp_list[imp_count++] = (iv_gpu_import){.frame = 777, .texture = (__bridge void *)import_tex};
          }
        }
      }
      iv_gpu_pass pass = {.struct_size = sizeof(pass), .backend = IV_GPU_METAL, .surface = surf,
                          .native.metal = {(__bridge void *)cb, (__bridge void *)target, NULL},
                          .import_count = imp_count, .imports = imp_count ? imp_list : NULL};
      iv_gpu_lease lease;
      double t_enc0 = mono_ms();
      iv_result rc = iv_gpu_encode(gpu, &pass, packet, n, &lease);
      encode_ms += mono_ms() - t_enc0;
      if (v2 && rc == IV_NEED_FULL) {
        uint8_t status = 0;
        assert(fwrite(&status, 1, 1, stdout) == 1);
        fflush(stdout);
        continue;
      }
      if (rc != IV_OK) fprintf(stderr, "GPU encode rc=%d\n", rc);
      assert(rc == IV_OK);
      sync_managed_target(cb, target);
      double t_wait0 = mono_ms();
      complete(cb);
      wait_ms += mono_ms() - t_wait0;
      assert(pw <= W && ph <= H);
      double t_rb0 = mono_ms();
      memset(pixels, 0, sizeof(pixels));
      read_synced_region(target, pixels, W * 4, MTLRegionMake2D(0, 0, pw, ph));
#ifdef IV_METAL_TEST_STATS
      if (force_err) iv_gpu_test_force_next_retire_error();
#endif
      assert(iv_gpu_retire(gpu, &lease) == IV_OK);
      uint32_t rep_len = v2 ? (uint32_t)iv_gpu_take_report(gpu, report_buf, sizeof(report_buf)) : 0;
      if (!v2) {
        int ink = 0;
        for (int y = 0; y < 88; y++) for (int x = 0; x < 240; x++)
          ink += pixels[y][x][0] > 64 && pixels[y][x][1] > 64 && pixels[y][x][2] > 64;
        fprintf(stderr, "pixels ink=%d red=%d green=%d blue=%d\n", ink, pixels[46][290][2],
                pixels[180][40][1], pixels[218][40][0]);
        fprintf(stderr, "glass red=%d outside clip green=%d\n", pixels[190][220][2], pixels[248][40][1]);
        int moved = after_drop;
        assert(ink > 80 && pixels[180][40][!moved] > 200 && pixels[218][40][moved] > 200);
        assert(pixels[190][220][2] > 20 && pixels[248][40][1] == 0);
        if (lease.epoch == 2 && pixels[46][290][2] == 0) after_drop = 1;
      } else {
        fprintf(stderr, "v2 surf=%u shader(356,36)=(%u,%u,%u,%u) box2(356,112)=(%u,%u,%u,%u) box3(356,192)=(%u,%u,%u,%u) rep=%u\n",
                surf,
                pixels[36][356][0], pixels[36][356][1], pixels[36][356][2], pixels[36][356][3],
                pixels[112][356][0], pixels[112][356][1], pixels[112][356][2], pixels[112][356][3],
                pixels[192][356][0], pixels[192][356][1], pixels[192][356][2], pixels[192][356][3],
                rep_len);
      }
      uint8_t reply[45];
      CC_SHA256(pixels, sizeof(pixels), reply);
      readback_ms += mono_ms() - t_rb0;
      ++frame_count;
      reply[32] = pixels[46][290][2];
      memcpy(reply + 33, pixels[36][356], 4);
      memcpy(reply + 37, pixels[112][356], 4);
      memcpy(reply + 41, pixels[192][356], 4);
      if (v2mesh) {
        const char *ev_dir = getenv("IV_MESH_EVIDENCE_DIR");
        if (ev_dir && ev_dir[0]) {
          char path[512];
          snprintf(path, sizeof(path), "%s/remote_frame_%02d.bgra", ev_dir, ev_idx++);
          FILE *fp = fopen(path, "wb");
          if (fp) {
            // Dump 128x128 crop of TextureWarp box at physical (240, 16, 128, 128).
            for (int row = 16; row < 144; ++row) {
              fwrite(pixels[row][240], 4, 128, fp);
            }
            fclose(fp);
          }
        }
      }
      if (v2) {
        uint8_t status = 1;
        assert(fwrite(&status, 1, 1, stdout) == 1);
      }
      size_t out_len = v2 ? 45 : 33;
      assert(fwrite(reply, 1, out_len, stdout) == out_len);
      if (v2) {
        assert(fwrite(&rep_len, sizeof(rep_len), 1, stdout) == 1);
        if (rep_len) assert(fwrite(report_buf, 1, rep_len, stdout) == rep_len);
        uint32_t prog_n = 0, layer_n = 0, q_stops = 0;
        uint64_t layer_b = 0, ops_app = 0;
#ifdef IV_METAL_TEST_STATS
        iv_gpu_test_shader_stats(gpu, &prog_n, &layer_n, &layer_b);
        ops_app = iv_gpu_test_ops_applied(gpu);
        q_stops = iv_gpu_test_quota_stops();
#endif
        assert(fwrite(&prog_n, sizeof(prog_n), 1, stdout) == 1);
        assert(fwrite(&layer_n, sizeof(layer_n), 1, stdout) == 1);
        assert(fwrite(&layer_b, sizeof(layer_b), 1, stdout) == 1);
        assert(fwrite(&ops_app, sizeof(ops_app), 1, stdout) == 1);
        assert(fwrite(&q_stops, sizeof(q_stops), 1, stdout) == 1);
        uint8_t a0_px[6][4];
        for (int k = 0; k < 6; ++k) memcpy(a0_px[k], pixels[222][32 + k * 40], 4);
        assert(fwrite(a0_px, 1, sizeof(a0_px), stdout) == sizeof(a0_px));
      }
      fflush(stdout);
    }
    assert(feof(stdin) && iv_gpu_destroy(gpu) == IV_OK);
    uint32_t kh = 0, km = 0, mh = 0, mm = 0, ch = 0, cm = 0;
#ifdef IV_METAL_TEST_STATS
    iv_gpu_test_cache_stats(&kh, &km, &mh, &mm, &ch, &cm);
#endif
    fprintf(stderr,
            "consumer summary: frames=%d encode=%.1fms wait=%.1fms readback=%.1fms "
            "kpipe=%u/%u mesh=%u/%u custom=%u/%u\n",
            frame_count, encode_ms, wait_ms, readback_ms, kh, km, mh, mm, ch, cm);
    fflush(stderr);
  }
}
