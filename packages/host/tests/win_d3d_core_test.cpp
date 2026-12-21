// native/win_d3d_core.h on its own: built with d3d11.lib and d3dcompiler.lib alone (no window, swap chain,
// composition, DXGI factory or host linked), so what the core needs of a window would fail the link here. On WARP:
// its arguments checked, two cores on two devices side by side (one making the kinds' pixel shaders before init
// returns, one on its own thread), each with every shader and state made as the renderer draws with them and the
// device given back whole when it is let go of; a core made again on the device only it still holds, and let go of by
// an init given none; a core let go of right after init with its kinds' thread started, again and again; a host's word
// to stop said before and during init; and a shader that is not baked refused where baked ones are required.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <stdio.h>
#include <string.h>
#include "win_d3d_core.h"

static int failed;
static int checks;
#define CHECK(x)                                                         \
  do {                                                                   \
    checks++;                                                            \
    if (!(x)) {                                                          \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);       \
      failed++;                                                          \
    }                                                                    \
  } while (0)

static ID3D11Device *warp_device(void) {
  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  ID3D11Device *d = NULL;
  HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 3,
                                 D3D11_SDK_VERSION, &d, NULL, NULL);
  if (FAILED(hr) || !d) {
    fprintf(stderr, "FAIL: WARP device: 0x%08lx\n", (unsigned long)hr);
    return NULL;
  }
  return d;
}

// How many hold `u` (one more taken and given back to read it).
static ULONG refs_of(IUnknown *u) {
  u->AddRef();
  return u->Release();
}

static bool all_zero(const WinD3DCore *c) {
  const unsigned char *b = (const unsigned char *)c;
  for (size_t i = 0; i < sizeof *c; i++) {
    if (b[i]) return false;
  }
  return true;
}

// Whether `child` was made on `dev`.
static bool made_on(ID3D11DeviceChild *child, ID3D11Device *dev) {
  if (!child) return false;
  ID3D11Device *of = NULL;
  child->GetDevice(&of);
  bool same = of == dev;
  if (of) of->Release();
  return same;
}

static void opts_baked_only(WinD3DCoreOpts *o, bool async_kinds, WinD3DShaderStats *stats) {
  memset(o, 0, sizeof *o);
  o->cache_dir = L"";
  o->ignore_baked = false;
  o->require_baked = true;
  o->async_kinds = async_kinds;
  o->stats = stats;
}

static void test_args(void) {
  WinD3DCore c;
  memset(&c, 0, sizeof c);
  ID3D11Device *d = warp_device();
  CHECK(d != NULL);
  if (!d) return;
  ULONG before = refs_of(d);
  CHECK(!win_d3d_core_init(NULL, d, NULL));
  CHECK(!win_d3d_core_init(&c, NULL, NULL));
  CHECK(all_zero(&c));
  CHECK(refs_of(d) == before);
  win_d3d_core_release(NULL);
  win_d3d_core_release(&c);
  win_d3d_core_release(&c);
  CHECK(all_zero(&c));
  win_d3d_core_join_kinds(&c);
  win_d3d_core_wait_kinds(&c, true);
  win_d3d_core_wait_kinds(NULL, false);
  CHECK(all_zero(&c));
  d->Release();
}

static void test_env_opts(void) {
  wchar_t was_ign[64], was_req[64];
  DWORD had_ign = GetEnvironmentVariableW(L"INVAR_IGNORE_BAKED", was_ign, 64);
  DWORD had_req = GetEnvironmentVariableW(L"INVAR_REQUIRE_BAKED", was_req, 64);
  WinD3DCoreOpts o;
  struct {
    const wchar_t *ign, *req;
    bool want_ign, want_req;
  } cases[] = {
      {NULL, NULL, false, false},   {L"1", L"1", true, true},     {L"0", L"10", false, false},
      {L"yes", L"0", true, false},  {L"0x", L"2", false, false},  {L"", L"", false, false},
      {L"a-long-value-past-the-first-read", L"1", true, true},
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    SetEnvironmentVariableW(L"INVAR_IGNORE_BAKED", cases[i].ign);
    SetEnvironmentVariableW(L"INVAR_REQUIRE_BAKED", cases[i].req);
    win_d3d_core_opts_from_env(&o);
    CHECK(o.ignore_baked == cases[i].want_ign);
    CHECK(o.require_baked == cases[i].want_req);
    CHECK(o.async_kinds);
    CHECK(o.cache_dir == NULL && o.cache_dir_fn == NULL && o.stats == NULL);
  }
  SetEnvironmentVariableW(L"INVAR_IGNORE_BAKED", had_ign > 0 && had_ign < 64 ? was_ign : NULL);
  SetEnvironmentVariableW(L"INVAR_REQUIRE_BAKED", had_req > 0 && had_req < 64 ? was_req : NULL);
}

static void check_buffer(ID3D11Buffer *b, UINT width) {
  CHECK(b != NULL);
  if (!b) return;
  D3D11_BUFFER_DESC d;
  b->GetDesc(&d);
  CHECK(d.ByteWidth == width);
  CHECK(d.Usage == D3D11_USAGE_DEFAULT);
  CHECK(d.BindFlags == D3D11_BIND_CONSTANT_BUFFER);
}

// Every shader and state the renderer draws with, made on `dev` and as it is described.
static void check_made(WinD3DCore *c, ID3D11Device *dev) {
  CHECK(c->dev == dev);
  ID3D11DeviceChild *core[12] = {c->vs, c->ps, c->ps_flat, c->rect_ps, c->pvs, c->pps, c->edge_ps, c->prog_ps,
                                 c->ad_ps, c->ad_peak_ps, c->veil_ps, c->under_ps};
  for (int i = 0; i < 12; i++) CHECK(made_on(core[i], dev));
  for (int i = 0; i < KIND_PS_N; i++) CHECK(made_on(c->kps[kind_ps_order[i]], dev));
  for (int k = 0; k < MB_KINDS; k++) {
    CHECK((c->kps[k] != NULL) == (has_own_ps(k) != 0));
    CHECK(win_d3d_core_kind_ps(c, k) == (has_own_ps(k) ? c->kps[k] : c->ps));
  }
  CHECK(win_d3d_core_kind_ps(c, -1) == c->ps);
  CHECK(win_d3d_core_kind_ps(c, 9) == c->ps);
  CHECK(made_on(c->layout, dev));
  check_buffer(c->ubuf, 48);
  check_buffer(c->pbuf, (UINT)(32 + sizeof(MBContained)));
  check_buffer(c->gbuf, (UINT)sizeof(GU));
  check_buffer(c->ad_cb, 64);
  check_buffer(c->veil_cb, 48);
  CHECK(made_on(c->stand_tex, dev) && made_on(c->stand_srv, dev));
  if (c->stand_tex) {
    D3D11_TEXTURE2D_DESC t;
    c->stand_tex->GetDesc(&t);
    CHECK(t.Width == 1 && t.Height == 1 && t.MipLevels == 1 && t.ArraySize == 1);
    CHECK(t.Format == DXGI_FORMAT_R8G8B8A8_UNORM && t.BindFlags == D3D11_BIND_SHADER_RESOURCE);
  }
  CHECK(made_on(c->sampler, dev));
  if (c->sampler) {
    D3D11_SAMPLER_DESC s;
    c->sampler->GetDesc(&s);
    CHECK(s.Filter == D3D11_FILTER_MIN_MAG_MIP_LINEAR);
    CHECK(s.AddressU == D3D11_TEXTURE_ADDRESS_CLAMP && s.AddressV == D3D11_TEXTURE_ADDRESS_CLAMP &&
          s.AddressW == D3D11_TEXTURE_ADDRESS_CLAMP);
  }
  D3D11_BLEND_DESC bd;
  CHECK(made_on(c->blend, dev));
  if (c->blend) {
    c->blend->GetDesc(&bd);
    const D3D11_RENDER_TARGET_BLEND_DESC &b = bd.RenderTarget[0];
    CHECK(b.BlendEnable && b.SrcBlend == D3D11_BLEND_ONE && b.DestBlend == D3D11_BLEND_INV_SRC1_COLOR);
    CHECK(b.SrcBlendAlpha == D3D11_BLEND_ONE && b.DestBlendAlpha == D3D11_BLEND_INV_SRC1_ALPHA);
    CHECK(b.BlendOp == D3D11_BLEND_OP_ADD && b.BlendOpAlpha == D3D11_BLEND_OP_ADD);
  }
  CHECK(made_on(c->blend_under, dev));
  if (c->blend_under) {
    c->blend_under->GetDesc(&bd);
    const D3D11_RENDER_TARGET_BLEND_DESC &b = bd.RenderTarget[0];
    CHECK(b.BlendEnable && b.SrcBlend == D3D11_BLEND_INV_DEST_ALPHA && b.DestBlend == D3D11_BLEND_ONE);
    CHECK(b.SrcBlendAlpha == D3D11_BLEND_INV_DEST_ALPHA && b.DestBlendAlpha == D3D11_BLEND_ONE);
  }
  CHECK(made_on(c->blend_hole, dev));
  if (c->blend_hole) {
    c->blend_hole->GetDesc(&bd);
    const D3D11_RENDER_TARGET_BLEND_DESC &b = bd.RenderTarget[0];
    CHECK(b.BlendEnable && b.SrcBlend == D3D11_BLEND_ZERO && b.DestBlend == D3D11_BLEND_INV_SRC_ALPHA);
    CHECK(b.SrcBlendAlpha == D3D11_BLEND_ZERO && b.DestBlendAlpha == D3D11_BLEND_INV_SRC_ALPHA);
  }
  D3D11_RASTERIZER_DESC rd;
  CHECK(made_on(c->raster, dev) && made_on(c->raster_cut, dev));
  if (c->raster) {
    c->raster->GetDesc(&rd);
    CHECK(!rd.ScissorEnable && rd.CullMode == D3D11_CULL_NONE && rd.FillMode == D3D11_FILL_SOLID);
  }
  if (c->raster_cut) {
    c->raster_cut->GetDesc(&rd);
    CHECK(rd.ScissorEnable && rd.CullMode == D3D11_CULL_NONE && rd.FillMode == D3D11_FILL_SOLID);
  }
}

static void check_all_baked(const WinD3DCore *c, const char *name) {
  LONG baked = InterlockedCompareExchange((volatile LONG *)&c->baked_hits, 0, 0);
  LONG disk = InterlockedCompareExchange((volatile LONG *)&c->disk_hits, 0, 0);
  LONG compiled = InterlockedCompareExchange((volatile LONG *)&c->runtime_compiles, 0, 0);
  LONG miss = InterlockedCompareExchange((volatile LONG *)&c->baked_miss, 0, 0);
  printf("win_d3d_core_test: %s baked_hits=%ld disk_hits=%ld runtime_compiles=%ld baked_miss=%ld\n", name, baked, disk,
         compiled, miss);
  CHECK(baked == CORE_SHADER_N + KIND_PS_N);
  CHECK(disk == 0 && compiled == 0 && miss == 0);
}

static void test_two_cores(void) {
  ID3D11Device *da = warp_device(), *db = warp_device();
  CHECK(da && db && da != db);
  if (!da || !db) {
    if (da) da->Release();
    if (db) db->Release();
    return;
  }
  ULONG before_a = refs_of(da), before_b = refs_of(db);
  WinD3DShaderStats both;
  memset(&both, 0, sizeof both);
  WinD3DCoreOpts oa, ob;
  opts_baked_only(&oa, /*async_kinds=*/false, &both);
  opts_baked_only(&ob, /*async_kinds=*/true, &both);
  WinD3DCore a, b;
  memset(&a, 0, sizeof a);
  memset(&b, 0, sizeof b);
  CHECK(win_d3d_core_init(&a, da, &oa));
  CHECK(win_d3d_core_init(&b, db, &ob));
  // (made before init returned: no thread of its own)
  CHECK(a.kinds_thread == NULL);
  CHECK(InterlockedCompareExchange(&a.kinds_ready, 0, 0) == 1);
  win_d3d_core_wait_kinds(&b, /*close=*/true);
  CHECK(b.kinds_thread == NULL);
  CHECK(InterlockedCompareExchange(&b.kinds_ready, 0, 0) == 1);
  CHECK(InterlockedCompareExchange(&b.kinds_stop, 0, 0) == 0);
  CHECK(refs_of(da) > before_a && refs_of(db) > before_b);
  check_made(&a, da);
  check_made(&b, db);
  CHECK(a.ps != b.ps && a.kps[6] != b.kps[6] && a.blend != b.blend);
  check_all_baked(&a, "sync");
  check_all_baked(&b, "async");
  CHECK(InterlockedCompareExchange(&both.baked_hits, 0, 0) == 2 * (CORE_SHADER_N + KIND_PS_N));
  CHECK(both.disk_hits == 0 && both.runtime_compiles == 0 && both.baked_miss == 0);

  // (one let go of, the other untouched)
  win_d3d_core_release(&a);
  CHECK(all_zero(&a));
  CHECK(refs_of(da) == before_a);
  check_made(&b, db);
  win_d3d_core_release(&a);
  CHECK(all_zero(&a));
  CHECK(refs_of(da) == before_a);

  // (init over a core that holds: what it held let go of first)
  CHECK(win_d3d_core_init(&b, db, &oa));
  check_made(&b, db);
  win_d3d_core_release(&b);
  win_d3d_core_release(&b);
  CHECK(all_zero(&b));
  CHECK(refs_of(db) == before_b);
  da->Release();
  db->Release();
}

static void test_release_while_kinds_run(void) {
  ID3D11Device *d = warp_device();
  CHECK(d != NULL);
  if (!d) return;
  ULONG before = refs_of(d);
  WinD3DCoreOpts o;
  opts_baked_only(&o, /*async_kinds=*/true, NULL);
  int rounds = 0;
  for (int i = 0; i < 24; i++) {
    WinD3DCore c;
    memset(&c, 0, sizeof c);
    if (!win_d3d_core_init(&c, d, &o)) {
      CHECK(false);
      break;
    }
    // (let go of right after init, the kinds' thread started; every sixth a millisecond later)
    if (i % 6 == 5) Sleep(1);
    win_d3d_core_release(&c);
    CHECK(all_zero(&c));
    win_d3d_core_release(&c);
    CHECK(refs_of(d) == before);
    rounds++;
  }
  printf("win_d3d_core_test: %d inits with async kinds let go of at once (every sixth after 1 ms)\n", rounds);
  d->Release();
}

// Made again on its own device when the core holds the last reference to it; an init given no device lets go of all.
static void test_reinit_and_null_device(void) {
  ID3D11Device *d = warp_device();
  CHECK(d != NULL);
  if (!d) return;
  WinD3DCoreOpts o;
  opts_baked_only(&o, /*async_kinds=*/false, NULL);
  WinD3DCore c;
  memset(&c, 0, sizeof c);
  CHECK(win_d3d_core_init(&c, d, &o));
  // (the caller's reference given back: the core's, and its objects', are all that keep the device)
  d->Release();
  ID3D11Device *held = c.dev;
  CHECK(held != NULL);
  if (!held) return;
  printf("win_d3d_core_test: device held by the core alone: %lu references\n", (unsigned long)refs_of(held));
  CHECK(win_d3d_core_init(&c, held, &o));
  check_made(&c, held);
  check_all_baked(&c, "reinit");
  win_d3d_core_release(&c);
  CHECK(all_zero(&c));

  d = warp_device();
  CHECK(d != NULL);
  if (!d) return;
  ULONG before = refs_of(d);
  CHECK(win_d3d_core_init(&c, d, &o));
  CHECK(refs_of(d) > before);
  CHECK(!win_d3d_core_init(&c, NULL, &o));
  CHECK(all_zero(&c));
  CHECK(refs_of(d) == before);
  d->Release();
}

struct Flipper {
  volatile LONG *flag;
  volatile LONG done;
  LONG flips;
};

static DWORD WINAPI flip_stop(void *arg) {
  Flipper *f = (Flipper *)arg;
  while (!InterlockedCompareExchange(&f->done, 0, 0)) {
    InterlockedExchange(f->flag, 1);
    SwitchToThread();
    InterlockedExchange(f->flag, 0);
    SwitchToThread();
    f->flips++;
  }
  return 0;
}

// A host's word to stop: said before init ends, no kinds' thread is started and none is made; said from another
// thread while cores are made and let go of, none hangs and every device is given back whole.
static void test_external_stop(void) {
  ID3D11Device *d = warp_device();
  CHECK(d != NULL);
  if (!d) return;
  ULONG before = refs_of(d);
  volatile LONG stop = 1;
  for (int async = 0; async < 2; async++) {
    WinD3DCoreOpts o;
    opts_baked_only(&o, async != 0, NULL);
    o.external_stop = &stop;
    WinD3DCore c;
    memset(&c, 0, sizeof c);
    CHECK(win_d3d_core_init(&c, d, &o));
    CHECK(c.kinds_thread == NULL);
    CHECK(InterlockedCompareExchange(&c.kinds_ready, 0, 0) == 0);
    for (int k = 0; k < MB_KINDS; k++) CHECK(c.kps[k] == NULL && win_d3d_core_kind_ps(&c, k) == c.ps);
    CHECK(c.ps != NULL && c.vs != NULL && c.blend != NULL);
    win_d3d_core_release(&c);
    CHECK(all_zero(&c));
    CHECK(refs_of(d) == before);
  }

  InterlockedExchange(&stop, 0);
  Flipper f = {&stop, 0, 0};
  HANDLE th = CreateThread(NULL, 0, flip_stop, &f, 0, NULL);
  CHECK(th != NULL);
  int rounds = 0, ready = 0;
  for (int i = 0; i < 24 && th; i++) {
    WinD3DCoreOpts o;
    opts_baked_only(&o, (i & 1) == 0, NULL);
    o.external_stop = &stop;
    WinD3DCore c;
    memset(&c, 0, sizeof c);
    if (!win_d3d_core_init(&c, d, &o)) {
      CHECK(false);
      break;
    }
    win_d3d_core_wait_kinds(&c, /*close=*/true);
    if (InterlockedCompareExchange(&c.kinds_ready, 0, 0)) {
      ready++;
      for (int k = 0; k < MB_KINDS; k++) CHECK((c.kps[k] != NULL) == (has_own_ps(k) != 0));
    }
    win_d3d_core_release(&c);
    CHECK(all_zero(&c));
    CHECK(refs_of(d) == before);
    rounds++;
  }
  if (th) {
    InterlockedExchange(&f.done, 1);
    CHECK(WaitForSingleObject(th, INFINITE) == WAIT_OBJECT_0);
    CloseHandle(th);
  }
  printf("win_d3d_core_test: %d inits under a flipping stop word (%ld flips), %d with every kind made\n", rounds,
         (long)f.flips, ready);
  d->Release();
}

static void test_require_baked(void) {
  WinD3DShaderStats also;
  memset(&also, 0, sizeof also);
  WinD3DCore c;
  memset(&c, 0, sizeof c);
  c.require_baked = true;
  c.stats = &also;
  // (no key of the sources' is this one)
  const UINT64 fake = 0x0123456789abcdefULL;
  CHECK(shader_from_baked(&c, fake) == NULL);
  CHECK(shader_from_baked(NULL, fake) == NULL);
  CHECK(c.baked_hits == 0 && also.baked_hits == 0);
  CHECK(compile_uncached(&c, "fmain", "ps_4_0", shader_src, NULL, fake) == NULL);
  CHECK(c.baked_miss == 1 && also.baked_miss == 1);
  CHECK(c.runtime_compiles == 0 && c.disk_hits == 0 && also.runtime_compiles == 0);
  // (a key the sources make is baked: taken, counted, and never compiled)
  const ShaderSpec *specs = core_shader_specs();
  UINT64 key = shader_key(specs[0].entry, specs[0].target, specs[0].src, specs[0].defines);
  ID3DBlob *blob = shader_from_baked(&c, key);
  CHECK(blob != NULL && blob->GetBufferSize() > 0);
  if (blob) blob->Release();
  CHECK(c.baked_hits == 1 && also.baked_hits == 1);
  // (a batch that misses one: the miss counted, the others taken)
  ShaderSpec batch[2] = {specs[1], {"no_such_entry", "ps_4_0", shader_src, NULL}};
  ID3DBlob *out[2] = {NULL, NULL};
  compile_batch(&c, batch, out, 2);
  CHECK(out[0] != NULL && out[1] == NULL);
  if (out[0]) out[0]->Release();
  CHECK(c.baked_hits == 2 && c.baked_miss == 2 && c.runtime_compiles == 0);
  CHECK(also.baked_hits == 2 && also.baked_miss == 2);
}

int main(void) {
  test_args();
  test_env_opts();
  test_require_baked();
  test_two_cores();
  test_release_while_kinds_run();
  test_reinit_and_null_device();
  test_external_stop();
  if (failed) {
    fprintf(stderr, "win_d3d_core_test: %d of %d checks failed\n", failed, checks);
    return 1;
  }
  printf("win_d3d_core_test: ok (%d checks)\n", checks);
  return 0;
}
