// Exercise the production renderer and stream handoff on WARP with a synthetic
// scRGB frame. Do not access an actual desktop on a build runner.
#include "win_display_capture_stream.cpp"

static int capture_updates, capture_errors;
extern "C" void mb_post(const char *, const char *json, size_t, const uint8_t *, size_t) {
  if (strstr(json, "\"ok\":true")) ++capture_updates;
  else ++capture_errors;
}
extern "C" int mb_app_call(void (*)(void *), void *) { return 0; }

static int capture_stream_test() {
  using namespace display_stream;
  if (white_gain(0) != 1.0 || white_gain(1000) != 1.0 || white_gain(2000) != 0.5) return 0;
  if (mb_capture_start(NULL, NULL, 1, 60, 0, 1)) return 0;
  // Production WGC event handlers must implement IAgileObject (CreateFreeThreaded fires on an internal thread)
  // and signal their Feed events on Invoke.
  {
    auto tf = std::make_shared<Feed>();
    auto ah = make_frame_arrived_handler(tf);
    auto ch = make_item_closed_handler(tf);
    if (!ah || !ch) return 0;
    ComPtr<IAgileObject> agile_a, agile_c;
    if (FAILED(ah.As(&agile_a)) || !agile_a || FAILED(ch.As(&agile_c)) || !agile_c) return 0;
    if (WaitForSingleObject(tf->arrived, 0) != WAIT_TIMEOUT ||
        WaitForSingleObject(tf->closed, 0) != WAIT_TIMEOUT) return 0;
    if (ah->Invoke(NULL, NULL) != S_OK || WaitForSingleObject(tf->arrived, 0) != WAIT_OBJECT_0) return 0;
    if (ch->Invoke(NULL, NULL) != S_OK || WaitForSingleObject(tf->closed, 0) != WAIT_OBJECT_0) return 0;
  }
  constexpr int layer = 4000030, out = 4000031;
  auto *device = static_cast<ID3D11Device *>(mb_render_device());
  // Left/right red 0/2, green 0.5, negative blue. White at 160 nits.
  uint16_t pixels[] = {0, 0x3800, 0xbc00, 0, 0x4000, 0x3800, 0xbc00, 0};
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = 2;
  td.Height = td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
  td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA data = {pixels, sizeof pixels, 0};
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<ID3D11ShaderResourceView> input;
  if (FAILED(device->CreateTexture2D(&td, &data, &texture)) ||
      FAILED(device->CreateShaderResourceView(texture.Get(), NULL, &input))) return 0;
  auto &s = streams[0];
  auto prepare = [&]() {
    if (!s.handle) s.handle = next_id();
    s.layer = layer;
    s.mips = 1;
    s.feed = std::make_shared<Feed>();
    s.feed->view = input;
    s.feed->gain = white_gain(2000);
    s.feed->width = 2;
    s.feed->height = 1;
    s.feed->ticket = next_id();
    s.feed->generation = mb_render_device_gen();
    InterlockedExchange(&s.feed->ready, 1);
    return (void *)(intptr_t)s.feed->ticket;
  };
  void *first = prepare();
  int id = s.handle;
  int ok = mb_capture_streaming(layer);
  deliver(first);
  uint8_t rgba[8] = {};
  ok &= capture_updates == 1 && mb_host_layer_read_rgba(layer, rgba, 8) == 8 &&
        rgba[0] == 0 && abs(rgba[1] - 137) <= 1 && rgba[2] == 0 && rgba[3] == 255 && rgba[4] == 255;
  const int32_t inputs[] = {MB_LAYER_TEX + layer, MB_LAYER_TEX + layer, MB_LAYER_TEX + layer, MB_LAYER_TEX + layer};
  ok &= mb_host_shader_create(31, "", "",
      "float4 invar_frag(float2 uv) { float2 p = float2(0,0);"
      "return float4(invar_tex0_lod(p,0).r, invar_tex1_lod(p,1).r, invar_tex2_lod(p,0.5).r, invar_tex3_lod(p,1).a); }") &&
      mb_host_shader_run(31, out, 1, 1, NULL, 0, inputs, 4, 0) &&
      mb_host_layer_read_rgba(out, rgba, 4) == 4 && rgba[0] == 0 && abs(rgba[1] - 128) <= 2 &&
      abs(rgba[2] - 64) <= 2 && rgba[3] == 255;
  mb_host_shader_destroy(31);
  // Minification would average the two texels with implicit derivatives.
  ok &= mb_host_shader_create(31, "", "",
      "float4 invar_frag(float2 uv) { float2 p = uv * 2.0 - float2(0.75, 0.5);"
      "return float4(invar_tex0(p).r, invar_tex1(p).r, invar_tex2(p).r, 1.0 - invar_tex3(p).r); }") &&
      mb_host_shader_run(31, out, 1, 1, NULL, 0, inputs, 4, 0) &&
      mb_host_layer_read_rgba(out, rgba, 4) == 4 && rgba[0] == 0 && rgba[1] == 0 && rgba[2] == 0 && rgba[3] == 255;
  mb_host_shader_destroy(31);
  mb_host_layer_destroy(out);
  auto old = s.feed;
  --old->generation;
  InterlockedExchange(&old->ready, -1);
  deliver(first);
  ok &= s.handle == id && capture_errors == 0;
  device_changed(0);
  ok &= !s.feed && s.handle == id && WaitForSingleObject(old->stop, 0) == WAIT_OBJECT_0;
  void *replacement = prepare();
  deliver(first);
  deliver(replacement);
  ok &= capture_updates == 2 && s.handle == id;
  mb_host_display_capture_stream_stop(id);
  mb_host_display_capture_stream_stop(id);
  ok &= !mb_capture_streaming(layer);
  void *late = prepare();
  mb_render_set_layer_destroy_hook(mb_capture_layer_destroyed);
  mb_host_layer_destroy(layer);
  mb_render_set_layer_destroy_hook(NULL);
  deliver(late);
  ok &= !mb_capture_streaming(layer) && mb_host_layer_read_rgba(layer, rgba, 8) == 0 && capture_updates == 2;
  void *failed = prepare();
  InterlockedExchange(&s.feed->ready, -1);
  deliver(failed);
  ok &= !mb_capture_streaming(layer) && capture_errors == 1;
  prepare();
  mb_capture_window_closed(NULL);
  ok &= !mb_capture_streaming(layer);
  return ok;
}
