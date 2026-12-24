// Run in a separate process with the renderer fixture and the locked gpu host ABI.
#include <pion_gpu_host.h>

// (ends at once: `exit` would wait for a compile this test itself holds)
#define REQUIRE3(expr) do { if (!(expr)) { \
  fprintf(stderr, "GLES3 line %d: %s (GL error %#x)\n", __LINE__, #expr, glGetError()); \
  fflush(stdout); \
  _Exit(1); \
} } while (0)

enum { SIDE3 = 32, BYTES3 = SIDE3 * SIDE3 * 4 };
typedef struct { uint8_t bytes[2048]; size_t n; } Wire3;

static void words3(Wire3 *b, const void *data, size_t n) {
  REQUIRE3(b->n + n <= sizeof b->bytes);
  memcpy(b->bytes + b->n, data, n);
  b->n += n;
}
#define INTS3(b, ...) words3(b, (int32_t[]){__VA_ARGS__}, sizeof((int32_t[]){__VA_ARGS__}))

static void str3(Wire3 *b, const char *s) {
  INTS3(b, (int)strlen(s));
  words3(b, s, strlen(s));
}

enum { BANDS3 = 1, GREEN3, COPY3, NEAR3, FAR3, HALF3 };
static void desc3(Wire3 *b, int id) {
  int depth = id == NEAR3 || id == FAR3;
  char vs[512], fs[512];
  snprintf(vs, sizeof vs, "#version 300 es\nlayout(location=0) in vec2 pos; out vec2 uv;\n"
           "void main(){uv=vec2(.5+.5*pos.x,.5-.5*pos.y);gl_Position=vec4(pos,%s,1.);}",
           id == FAR3 ? ".8" : ".2");
  snprintf(fs, sizeof fs, "#version 300 es\nprecision highp float; in vec2 uv; out vec4 col; %s\n"
           "void main(){col=%s;}", id == COPY3 ? "uniform sampler2D u_tex;" : "",
           id == COPY3 ? "texture(u_tex,uv)" : id == GREEN3 || id == FAR3 ? "vec4(0,1,0,1)" :
           "uv.y<.5 ? vec4(1,0,0,1) : vec4(0,0,1,1)");
  str3(b, vs);
  str3(b, fs);
  INTS3(b, 0,0,0, 0,id == COPY3);
  if (id == COPY3) {
    INTS3(b, 0,0);
    str3(b, "u_tex");
  }
  INTS3(b, 8,1,0,1,0, id == HALF3 ? 3 : 0,depth,depth ? 4 : 1,0,0,0,depth,depth,2,0,1,0,0,1,0,0);
}

static void pipe3(int id) {
  Wire3 b = {0};
  desc3(&b, id);
  REQUIRE3(mb_host_gpu3d_pipeline_create(id, b.bytes, b.n));
}

static int try_pass3(int layer, int pipe, int source) {
  int depth = pipe == NEAR3, keep = pipe == GREEN3;
  int flags = depth ? MB_GPU3D_TARGET_DEPTH | MB_GPU3D_TARGET_MSAA_4X :
              pipe == HALF3 ? MB_GPU3D_TARGET_FLOAT16 | MB_GPU3D_TARGET_MIPMAPS : 0;
  Wire3 b = {0};
  INTS3(&b, !keep,0,0,0,0,depth,0x3f800000,0,0,SIDE3,SIDE3,1+depth);
  for (int i = 0; i <= depth; i++) {
    INTS3(&b, pipe+i,1,1,0,0,3,0,1,0,source != 0);
    if (source) INTS3(&b, 0,0,MB_LAYER_TEX+source,1);
    INTS3(&b, keep,0,0,4,4);
  }
  return mb_host_gpu3d_pass_run(layer, SIDE3, SIDE3, flags, b.bytes, b.n);
}

static void pass3(int layer, int pipe, int source) {
  REQUIRE3(try_pass3(layer, pipe, source));
#ifdef MB_GLES_RENDER
  REQUIRE3(gl_layer_find(layer)->top_down);
#endif
}

static void triangle3(void) {
  float v[] = {-1,-1, 3,-1, -1,3};
  REQUIRE3(mb_host_gpu3d_buffer_create(1, 0, (const uint8_t *)v, sizeof v));
}
