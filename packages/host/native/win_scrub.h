// Real-time video scrubbing on Windows (op 9, NativeView::scrub), mirroring apple_scrub.h with a persistent
// hardware-accelerated IMFSourceReader session:
// - While scrubbing is active, a single persistent background worker keeps one IMFSourceReader open (sharing
//   WinMediaCache so bytes are never fetched twice), using MF_SOURCE_READER_D3D_MANAGER + ID3D11VideoProcessor
//   for GPU NV12/BGRA decode & blit straight to standalone D3D11 textures (with automatic CPU RGB32 fallback on
//   WARP or unsupported codecs).
// - Every pointer move updates a latest-wins mailbox; in-flight decodes preempt immediately when the cursor moves
//   outside the active decode range, forward drags inside a GOP chase sequentially using a 1-sample lookahead
//   (exact half-open frame interval PTS <= target + 0.5 < nextPTS), backward drags cache decoded GOP frames
//   monotonically into a 3-way-budgeted double-buffered LRU window (current + prev + in-progress <= 256 MiB,
//   longest side capped at 1280 px) with adjacent-window prefetch and settle-to-exact refinement when sparse.
// - The player thread adjudicates monotonicity, direction reversals, and exact-vs-preview state using its actual
//   last-presented PTS; prefetch failures never disable scrubbing or corrupt user landing state; worker lifecycle
//   pins module + Media Foundation references and drains cleanly on fail/close/device-lost. Included by win_player.h.
#pragma once

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

static constexpr double kWinScrubKeep = 256.0 * 1024.0 * 1024.0;
static constexpr double kWinScrubGpuKeep = 256.0 * 1024.0 * 1024.0;
static constexpr double kWinScrubSlack = 0.5;
static constexpr int kWinScrubMaxFrames = 360;
static constexpr int kWinScrubMaxSide = 1280;
static constexpr double kWinScrubForwardChaseHwMs = 2500.0;
static constexpr double kWinScrubForwardChaseSwMs = 450.0;
static constexpr ULONGLONG kWinScrubLiveIntervalMs = 16;

// Active threadpool scrub workers (tracked so tests can wait for teardown before MFShutdown).
static std::atomic<int> win_scrub_workers{0};

struct WinScrubCancel {
  std::atomic<int> gen{0};
  std::mutex mu;
  ComPtr<WinByteStream> active_stream;

  bool attach(WinByteStream *s, int expected_gen) {
    std::lock_guard<std::mutex> lk(mu);
    if (gen.load() != expected_gen) return false;
    active_stream = s;
    return true;
  }

  void detach(WinByteStream *s) {
    std::lock_guard<std::mutex> lk(mu);
    if (active_stream.Get() == s) active_stream.Reset();
  }

  int bump() {
    ComPtr<WinByteStream> closing;
    int next_gen = 0;
    {
      std::lock_guard<std::mutex> lk(mu);
      next_gen = gen.fetch_add(1) + 1;
      closing.Swap(active_stream);
    }
    if (closing) closing->Close();
    return next_gen;
  }
};

struct WinScrubFrames {
  double from_ms = 0.0;
  double to_ms = 0.0;
  int width = 0;
  int height = 0;
  bool sparse = false;  // true when subsampled (keep_stride > 1): hits render immediately, settle refines exact
  std::vector<double> times;
  std::vector<double> end_times;  // optional per-frame exact coverage end (PTS + dur); empty => dense/consecutive
  std::vector<std::vector<uint8_t>> frames;
  std::vector<ComPtr<ID3D11Texture2D>> gpu_frames;
  std::shared_ptr<WinScrubFrames> prev;  // 1-deep double buffer so prefetch never evicts the active window

  size_t total_bytes() const {
    size_t total = 0;
    for (const auto &f : frames) total += f.size();
    if (total == 0 && !gpu_frames.empty() && width > 0 && height > 0) {
      total = gpu_frames.size() * (size_t)width * (size_t)height * 4u;
    }
    return total;
  }

  // Binary search for the latest frame with times[i] <= ms + kWinScrubSlack.
  // Returns -1 when empty, outside [from_ms - kWinScrubSlack, to_ms), or at/past the last frame's known end_time.
  int find_frame(double ms) const {
    if (times.empty()) return -1;
    bool has_cpu = frames.size() == times.size();
    bool has_gpu = gpu_frames.size() == times.size();
    if (!has_cpu && !has_gpu) return -1;
    if (ms < from_ms - kWinScrubSlack || ms >= to_ms) return -1;
    size_t lo = 0;
    size_t hi = times.size();
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (times[mid] <= ms + kWinScrubSlack) lo = mid + 1;
      else hi = mid;
    }
    if (lo == 0) return -1;
    size_t idx = lo - 1;
    if (idx + 1 == times.size() && end_times.size() == times.size() && end_times[idx] > times[idx] &&
        ms + kWinScrubSlack >= end_times[idx]) {
      return -1;
    }
    return (int)idx;
  }

  // True when frame `idx` is an exact hit for `ms`. When `end_times` is populated, enforce its half-open
  // coverage even on dense windows so internal gaps or missing-duration frames never falsely claim exact.
  bool is_exact_at(int idx, double ms) const {
    if (idx < 0 || (size_t)idx >= times.size()) return false;
    if (fabs(ms - times[(size_t)idx]) <= kWinScrubSlack) return true;
    if ((size_t)idx < end_times.size()) {
      if (end_times[(size_t)idx] > times[(size_t)idx]) {
        return ms + kWinScrubSlack < end_times[(size_t)idx];
      }
      return false;
    }
    return !sparse;
  }
};

// Strict half-open frame match: PTS <= target + 0.5 < nextPTS (never inclusive of right boundary!).
// When per-sample duration `fdur <= 0` (missing on VFR) and no peek/EOS is known, only match exact PTS
// so the worker reads the next sample or EOS to confirm the interval instead of trusting an estimate.
static bool win_scrub_sample_covers_exact(double ts_ms, double fdur, bool has_peek, double peek_pts_ms,
                                          double req_ms, bool known_eos) {
  if (ts_ms > req_ms + kWinScrubSlack) return false;
  if (known_eos) return true;
  if (has_peek && peek_pts_ms > ts_ms) return req_ms + kWinScrubSlack < peek_pts_ms;
  if (fdur > 0.0) return req_ms + kWinScrubSlack < ts_ms + fdur;
  return fabs(req_ms - ts_ms) <= kWinScrubSlack;
}

// Find an exact frame inside the in-progress raw window using per-frame half-open `raw_ends`, so gaps from
// skipped/failed frames inside a stride-1 window are never falsely treated as exact hits.
static int win_scrub_find_raw_exact(const std::vector<double> &raw_times, const std::vector<double> &raw_ends,
                                    double target_ms) {
  if (raw_times.empty() || raw_ends.size() != raw_times.size()) return -1;
  if (target_ms < raw_times.front() - kWinScrubSlack) return -1;
  size_t best = 0;
  bool found = false;
  for (size_t i = 0; i < raw_times.size(); ++i) {
    if (raw_times[i] <= target_ms + kWinScrubSlack) {
      best = i;
      found = true;
    }
  }
  if (!found) return -1;
  if (fabs(target_ms - raw_times[best]) <= kWinScrubSlack) return (int)best;
  if (raw_ends[best] > raw_times[best] && target_ms + kWinScrubSlack < raw_ends[best]) return (int)best;
  return -1;
}

enum WinScrubCrossedAction {
  WIN_SCRUB_CROSS_USE_PREV = 0,
  WIN_SCRUB_CROSS_USE_CACHED_PREV = 1,
  WIN_SCRUB_CROSS_USE_CURRENT = 2,
  WIN_SCRUB_CROSS_ERROR = 3,
};

// Decide what to present when decoding in fill_window crosses past `req_ms` (`ts_ms > req_ms + kWinScrubSlack`).
// If an immediately preceding decoded frame `prev_sample <= req_ms + 0.5` exists but fails extraction and is not
// already cached, fail into retry/fallback rather than promoting a future frame as exact.
static WinScrubCrossedAction win_scrub_resolve_crossed_past(bool has_prev, double prev_pts_ms, bool prev_extracted,
                                                            bool has_cached_last, double cached_last_ms,
                                                            double req_ms) {
  if (has_prev && prev_pts_ms <= req_ms + kWinScrubSlack) {
    if (prev_extracted) return WIN_SCRUB_CROSS_USE_PREV;
    if (has_cached_last && fabs(cached_last_ms - prev_pts_ms) <= kWinScrubSlack) {
      return WIN_SCRUB_CROSS_USE_CACHED_PREV;
    }
    return WIN_SCRUB_CROSS_ERROR;
  }
  if (has_cached_last && cached_last_ms <= req_ms + kWinScrubSlack) {
    return WIN_SCRUB_CROSS_USE_CACHED_PREV;
  }
  return WIN_SCRUB_CROSS_USE_CURRENT;
}

static void win_scrub_target_size(int rot_w, int rot_h, double place_w, double place_h, int &tw, int &th) {
  if (rot_w <= 0 || rot_h <= 0) {
    tw = 0;
    th = 0;
    return;
  }
  double k = 1.0;
  if (place_w > 0.0 && place_h > 0.0) {
    k = (std::min)(1.0, (std::max)(place_w / (double)rot_w, place_h / (double)rot_h));
  }
  int w = (std::max)(2, (int)llround((double)rot_w * k));
  int h = (std::max)(2, (int)llround((double)rot_h * k));
  if (w > rot_w) w = rot_w;
  if (h > rot_h) h = rot_h;
  if (w > kWinScrubMaxSide || h > kWinScrubMaxSide) {
    double cap_k = (double)kWinScrubMaxSide / (double)(std::max)(w, h);
    w = (std::max)(2, (int)llround((double)w * cap_k) & ~1);
    h = (std::max)(2, (int)llround((double)h * cap_k) & ~1);
    if (w > rot_w) w = rot_w;
    if (h > rot_h) h = rot_h;
  }
  tw = w;
  th = h;
}

// Extract a cropped, rotated (0/90/180/270 CW), optionally downscaled tight BGRA buffer (alpha forced 0xFF)
// from a 32-bit BGRA/RGB32 surface with positive or negative row pitch.
static bool win_scrub_extract_bgra(const uint8_t *scan0, int pitch, int crop_x, int crop_y, int cw, int ch, int rot,
                                   int tw, int th, std::vector<uint8_t> &out) {
  if (!scan0 || pitch == 0 || pitch == INT_MIN || crop_x < 0 || crop_y < 0 || cw <= 0 || ch <= 0 || tw <= 0 ||
      th <= 0) {
    return false;
  }
  int64_t abs_pitch = pitch > 0 ? (int64_t)pitch : -(int64_t)pitch;
  if (abs_pitch < (int64_t)(crop_x + cw) * 4) return false;
  rot = ((rot % 360) + 360) % 360;
  int rot_w = (rot == 90 || rot == 270) ? ch : cw;
  int rot_h = (rot == 90 || rot == 270) ? cw : ch;

  auto src_px = [&](int rx, int ry) -> const uint8_t * {
    int sx = rx;
    int sy = ry;
    if (rot == 90) {
      sx = ry;
      sy = ch - 1 - rx;
    } else if (rot == 180) {
      sx = cw - 1 - rx;
      sy = ch - 1 - ry;
    } else if (rot == 270) {
      sx = cw - 1 - ry;
      sy = rx;
    }
    return scan0 + (ptrdiff_t)(crop_y + sy) * (ptrdiff_t)pitch + (ptrdiff_t)(crop_x + sx) * 4;
  };

  out.resize((size_t)tw * (size_t)th * 4u);

  if (tw == rot_w && th == rot_h) {
    if (rot == 0) {
      for (int y = 0; y < th; ++y) {
        const uint8_t *srow = scan0 + (ptrdiff_t)(crop_y + y) * (ptrdiff_t)pitch + (ptrdiff_t)crop_x * 4;
        uint8_t *drow = out.data() + (size_t)y * (size_t)tw * 4u;
        for (int x = 0; x < tw; ++x) {
          drow[(size_t)x * 4u + 0u] = srow[(ptrdiff_t)x * 4 + 0];
          drow[(size_t)x * 4u + 1u] = srow[(ptrdiff_t)x * 4 + 1];
          drow[(size_t)x * 4u + 2u] = srow[(ptrdiff_t)x * 4 + 2];
          drow[(size_t)x * 4u + 3u] = 0xFF;
        }
      }
    } else {
      for (int y = 0; y < th; ++y) {
        uint8_t *drow = out.data() + (size_t)y * (size_t)tw * 4u;
        for (int x = 0; x < tw; ++x) {
          const uint8_t *s = src_px(x, y);
          drow[(size_t)x * 4u + 0u] = s[0];
          drow[(size_t)x * 4u + 1u] = s[1];
          drow[(size_t)x * 4u + 2u] = s[2];
          drow[(size_t)x * 4u + 3u] = 0xFF;
        }
      }
    }
    return true;
  }

  std::vector<int> x0_lut((size_t)tw);
  std::vector<int> x1_lut((size_t)tw);
  std::vector<int> wx_lut((size_t)tw);
  double sx_scale = (double)rot_w / (double)tw;
  double sy_scale = (double)rot_h / (double)th;

  for (int x = 0; x < tw; ++x) {
    double fx = ((double)x + 0.5) * sx_scale - 0.5;
    if (fx < 0.0) fx = 0.0;
    if (fx > (double)(rot_w - 1)) fx = (double)(rot_w - 1);
    int ix0 = (int)floor(fx);
    int ix1 = (std::min)(ix0 + 1, rot_w - 1);
    int wx = (int)llround((fx - (double)ix0) * 256.0);
    if (wx < 0) wx = 0;
    if (wx > 256) wx = 256;
    x0_lut[(size_t)x] = ix0;
    x1_lut[(size_t)x] = ix1;
    wx_lut[(size_t)x] = wx;
  }

  for (int y = 0; y < th; ++y) {
    double fy = ((double)y + 0.5) * sy_scale - 0.5;
    if (fy < 0.0) fy = 0.0;
    if (fy > (double)(rot_h - 1)) fy = (double)(rot_h - 1);
    int iy0 = (int)floor(fy);
    int iy1 = (std::min)(iy0 + 1, rot_h - 1);
    int wy = (int)llround((fy - (double)iy0) * 256.0);
    if (wy < 0) wy = 0;
    if (wy > 256) wy = 256;
    int iwy0 = 256 - wy;
    int iwy1 = wy;
    uint8_t *drow = out.data() + (size_t)y * (size_t)tw * 4u;
    for (int x = 0; x < tw; ++x) {
      int ix0 = x0_lut[(size_t)x];
      int ix1 = x1_lut[(size_t)x];
      int wx = wx_lut[(size_t)x];
      int iwx0 = 256 - wx;
      int iwx1 = wx;
      int w00 = iwx0 * iwy0;
      int w10 = iwx1 * iwy0;
      int w01 = iwx0 * iwy1;
      int w11 = iwx1 * iwy1;
      const uint8_t *p00 = src_px(ix0, iy0);
      const uint8_t *p10 = src_px(ix1, iy0);
      const uint8_t *p01 = src_px(ix0, iy1);
      const uint8_t *p11 = src_px(ix1, iy1);
      uint8_t *d = drow + (size_t)x * 4u;
      d[0] = (uint8_t)((p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 32768) >> 16);
      d[1] = (uint8_t)((p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 32768) >> 16);
      d[2] = (uint8_t)((p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 32768) >> 16);
      d[3] = 0xFF;
    }
  }
  return true;
}

// GPU NV12/BGRA -> standalone BGRA D3D11 texture converter via ID3D11VideoProcessor (zero CPU readback).
struct WinScrubGpuBlit {
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  ComPtr<ID3D10Multithread> mt;
  ComPtr<IMFDXGIDeviceManager> dxgi_mgr;
  HANDLE dev_handle = NULL;
  ComPtr<ID3D11VideoDevice> vdev;
  ComPtr<ID3D11VideoContext> vctx;
  ComPtr<ID3D11VideoProcessorEnumerator> vpenum;
  ComPtr<ID3D11VideoProcessor> vp;
  int in_w = 0;
  int in_h = 0;
  int out_w = 0;
  int out_h = 0;
  bool supports_rotation = false;

  ~WinScrubGpuBlit() { reset(); }

  void reset() {
    vp.Reset();
    vpenum.Reset();
    vctx.Reset();
    vdev.Reset();
    if (dxgi_mgr && dev_handle) dxgi_mgr->CloseDeviceHandle(dev_handle);
    dev_handle = NULL;
    dxgi_mgr.Reset();
    mt.Reset();
    ctx.Reset();
    dev.Reset();
    in_w = in_h = out_w = out_h = 0;
    supports_rotation = false;
  }

  bool init(ID3D11Device *d, ID3D11DeviceContext *c, IMFDXGIDeviceManager *mgr) {
    reset();
    if (!d || !c || !mgr) return false;
    if (FAILED(d->QueryInterface(IID_PPV_ARGS(&vdev))) || FAILED(c->QueryInterface(IID_PPV_ARGS(&vctx))) || !vdev ||
        !vctx) {
      reset();
      return false;
    }
    if (FAILED(mgr->OpenDeviceHandle(&dev_handle)) || !dev_handle) {
      reset();
      return false;
    }
    dev = d;
    ctx = c;
    dxgi_mgr = mgr;
    dev.As(&mt);
    return true;
  }

  bool ensure(int iw, int ih, int ow, int oh) {
    if (!vdev || !vctx || iw <= 0 || ih <= 0 || ow <= 0 || oh <= 0) return false;
    if (vp && vpenum && in_w == iw && in_h == ih && out_w == ow && out_h == oh) return true;
    vp.Reset();
    vpenum.Reset();
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc = {};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = (UINT)iw;
    desc.InputHeight = (UINT)ih;
    desc.OutputWidth = (UINT)ow;
    desc.OutputHeight = (UINT)oh;
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (FAILED(vdev->CreateVideoProcessorEnumerator(&desc, &vpenum)) || !vpenum) return false;
    D3D11_VIDEO_PROCESSOR_CAPS caps = {};
    supports_rotation = false;
    if (SUCCEEDED(vpenum->GetVideoProcessorCaps(&caps))) {
      supports_rotation = (caps.FeatureCaps & D3D11_VIDEO_PROCESSOR_FEATURE_CAPS_ROTATION) != 0;
    }
    if (FAILED(vdev->CreateVideoProcessor(vpenum.Get(), 0, &vp)) || !vp) {
      vpenum.Reset();
      return false;
    }
    in_w = iw;
    in_h = ih;
    out_w = ow;
    out_h = oh;
    return true;
  }

  bool blit_sample(IMFSample *sample, int crop_x, int crop_y, int cw, int ch, int rot, int tw, int th,
                   UINT32 yuv_matrix, bool full_range, ComPtr<ID3D11Texture2D> &out_tex) {
    out_tex.Reset();
    if (!sample || !dev || !ctx || !dxgi_mgr || !dev_handle || !vdev || !vctx || cw <= 0 || ch <= 0 || tw <= 0 ||
        th <= 0) {
      return false;
    }
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->GetBufferByIndex(0, &buf)) || !buf) return false;
    ComPtr<IMFDXGIBuffer> dxgi_buf;
    if (FAILED(buf.As(&dxgi_buf)) || !dxgi_buf) return false;
    ComPtr<ID3D11Texture2D> src_tex;
    UINT sub = 0;
    if (FAILED(dxgi_buf->GetResource(IID_PPV_ARGS(&src_tex))) || !src_tex ||
        FAILED(dxgi_buf->GetSubresourceIndex(&sub))) {
      return false;
    }
    D3D11_TEXTURE2D_DESC sd = {};
    src_tex->GetDesc(&sd);
    if (sd.Width == 0 || sd.Height == 0 || crop_x < 0 || crop_y < 0 || crop_x + cw > (int)sd.Width ||
        crop_y + ch > (int)sd.Height) {
      return false;
    }

    rot = ((rot % 360) + 360) % 360;
    ComPtr<ID3D11Device> src_dev;
    src_tex->GetDevice(&src_dev);
    if (src_dev.Get() != dev.Get()) return false;
    ComPtr<ID3D11Device> locked_dev;
    if (FAILED(dxgi_mgr->LockDevice(dev_handle, IID_PPV_ARGS(&locked_dev), TRUE))) return false;
    if (locked_dev.Get() != dev.Get()) {
      dxgi_mgr->UnlockDevice(dev_handle, FALSE);
      return false;
    }
    bool ok = false;
    if (mt) mt->Enter();

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)tw;
    td.Height = (UINT)th;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    if (SUCCEEDED(dev->CreateTexture2D(&td, NULL, &out_tex)) && out_tex) {
      if (sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM && rot == 0 && crop_x == 0 && crop_y == 0 && cw == tw && ch == th &&
          (int)sd.Width >= tw && (int)sd.Height >= th) {
        D3D11_BOX box = {0, 0, 0, (UINT)tw, (UINT)th, 1};
        ctx->CopySubresourceRegion(out_tex.Get(), 0, 0, 0, 0, src_tex.Get(), sub, &box);
        ctx->Flush();
        ok = true;
      } else if (ensure((int)sd.Width, (int)sd.Height, tw, th) && (rot == 0 || supports_rotation)) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.ArraySlice = sub;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd = {};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorInputView> iv;
        ComPtr<ID3D11VideoProcessorOutputView> ov;
        if (SUCCEEDED(vdev->CreateVideoProcessorInputView(src_tex.Get(), vpenum.Get(), &ivd, &iv)) && iv &&
            SUCCEEDED(vdev->CreateVideoProcessorOutputView(out_tex.Get(), vpenum.Get(), &ovd, &ov)) && ov) {
          RECT src_rect = {crop_x, crop_y, crop_x + cw, crop_y + ch};
          RECT dst_rect = {0, 0, tw, th};
          vctx->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
          vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &src_rect);
          vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dst_rect);
          vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &dst_rect);
          if (supports_rotation) {
            D3D11_VIDEO_PROCESSOR_ROTATION vp_rot = D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY;
            if (rot == 90) vp_rot = D3D11_VIDEO_PROCESSOR_ROTATION_90;
            else if (rot == 180) vp_rot = D3D11_VIDEO_PROCESSOR_ROTATION_180;
            else if (rot == 270) vp_rot = D3D11_VIDEO_PROCESSOR_ROTATION_270;
            vctx->VideoProcessorSetStreamRotation(vp.Get(), 0, rot != 0, vp_rot);
          }
          D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs = {};
          in_cs.Usage = 0;
          in_cs.RGB_Range = 0;
          in_cs.YCbCr_Matrix = (yuv_matrix == MFVideoTransferMatrix_BT601)
                                   ? 0u
                                   : ((yuv_matrix == MFVideoTransferMatrix_BT709 || ch >= 720) ? 1u : 0u);
          in_cs.Nominal_Range = full_range ? 2u : 1u;
          vctx->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &in_cs);
          D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs = {};
          out_cs.RGB_Range = 0;
          vctx->VideoProcessorSetOutputColorSpace(vp.Get(), &out_cs);
          D3D11_VIDEO_COLOR black = {};
          black.RGBA = {0.0f, 0.0f, 0.0f, 1.0f};
          vctx->VideoProcessorSetOutputBackgroundColor(vp.Get(), FALSE, &black);
          D3D11_VIDEO_PROCESSOR_STREAM st = {};
          st.Enable = TRUE;
          st.pInputSurface = iv.Get();
          if (SUCCEEDED(vctx->VideoProcessorBlt(vp.Get(), ov.Get(), 0, 1, &st))) {
            ctx->Flush();
            ok = true;
          }
        }
      }
    }

    if (mt) mt->Leave();
    dxgi_mgr->UnlockDevice(dev_handle, FALSE);
    if (!ok) out_tex.Reset();
    return ok;
  }
};

static bool win_player_present_bgra(View *v, int w, int h, const uint8_t *bgra) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !bgra || w <= 0 || h <= 0) return false;
  if (!win_player_layer_ok(v) || p->device_removed || p->layer_waiting || !p->visible || !p->layer_there ||
      !win_player_device()) {
    return false;
  }
  ID3D11DeviceContext *ctx = win_player_context();
  if (!ctx) return false;

  auto upload_and_present = [&]() -> HRESULT {
    if (!win_player_chain_ready(v, w, h)) return E_FAIL;
    ComPtr<ID3D11Texture2D> back;
    HRESULT hr = p->chain->GetBuffer(0, IID_PPV_ARGS(&back));
    if (FAILED(hr)) return hr;
    ctx->UpdateSubresource(back.Get(), 0, NULL, bgra, (UINT)(w * 4), 0);
#ifdef MB_WIN_PLAYER_TEST
    {
      ComPtr<IWICImagingFactory> wic;
      if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        ComPtr<IWICBitmap> bmp;
        if (SUCCEEDED(wic->CreateBitmapFromMemory((UINT)w, (UINT)h, GUID_WICPixelFormat32bppBGRA, (UINT)(w * 4),
                                                  (UINT)(w * h * 4), const_cast<BYTE *>(bgra), &bmp))) {
          p->wic_frame = bmp;
          p->wic_w = w;
          p->wic_h = h;
        }
      }
    }
    hr = win_player_test_before_present(v, back.Get());
    if (hr != S_OK) return hr;
#endif
    return p->chain->Present(0, 0);
  };

  HRESULT hr = upload_and_present();
  if (FAILED(hr)) {
    if (win_player_device_removed(p)) return false;
    p->chain.Reset();
    p->chain_w = p->chain_h = 0;
    hr = upload_and_present();
  }
  if (hr != S_OK) return false;
  p->presented = false;
#ifdef MB_WIN_PLAYER_TEST
  win_player_test_presented(v);
#endif
  win_player_shown(v);
  if (!v->drawn) {
    v->drawn = 1;
    win_player_stood(v);
  }
  return true;
}

static bool win_player_present_texture(View *v, int w, int h, ID3D11Texture2D *tex) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !tex || w <= 0 || h <= 0) return false;
  ID3D11Device *dev = win_player_device();
  if (!win_player_layer_ok(v) || p->device_removed || p->layer_waiting || !p->visible || !p->layer_there || !dev) {
    return false;
  }
  ComPtr<ID3D11Device> tex_dev;
  tex->GetDevice(&tex_dev);
  if (tex_dev.Get() != dev) return false;
  ID3D11DeviceContext *ctx = win_player_context();
  if (!ctx) return false;

  auto copy_and_present = [&]() -> HRESULT {
    if (!win_player_chain_ready(v, w, h)) return E_FAIL;
    ComPtr<ID3D11Texture2D> back;
    HRESULT hr = p->chain->GetBuffer(0, IID_PPV_ARGS(&back));
    if (FAILED(hr)) return hr;
    ctx->CopyResource(back.Get(), tex);
#ifdef MB_WIN_PLAYER_TEST
    hr = win_player_test_before_present(v, back.Get());
    if (hr != S_OK) return hr;
#endif
    return p->chain->Present(0, 0);
  };

  HRESULT hr = copy_and_present();
  if (FAILED(hr)) {
    if (win_player_device_removed(p)) return false;
    p->chain.Reset();
    p->chain_w = p->chain_h = 0;
    hr = copy_and_present();
  }
  if (hr != S_OK) return false;
  p->presented = false;
#ifdef MB_WIN_PLAYER_TEST
  win_player_test_presented(v);
#endif
  win_player_shown(v);
  if (!v->drawn) {
    v->drawn = 1;
    win_player_stood(v);
  }
  return true;
}

struct WinScrubFrameMsg {
  int vid = 0;
  int player_gen = 0;
  int scrub_gen = 0;
  uint64_t target_seq = 0;
  double target_ms = 0.0;
  double frame_ms = 0.0;
  bool exact = false;
  int width = 0;
  int height = 0;
  std::shared_ptr<std::atomic<int>> inflight;
  ComPtr<ID3D11Texture2D> gpu_tex;
  std::vector<uint8_t> bgra;

  ~WinScrubFrameMsg() {
    if (inflight) inflight->fetch_sub(1);
  }
};

struct WinScrubWindowMsg {
  int vid = 0;
  int player_gen = 0;
  int scrub_gen = 0;
  uint64_t target_seq = 0;
  bool is_prefetch = false;
  bool reader_failed = false;
  bool done_idle = false;
  std::shared_ptr<std::atomic<int>> inflight_windows;
  std::shared_ptr<WinScrubFrames> frames;

  ~WinScrubWindowMsg() {
    if (inflight_windows) inflight_windows->fetch_sub(1);
  }
};

static bool win_scrub_show(View *v, double ms, std::shared_ptr<WinScrubFrames> *hit_out = NULL,
                           bool *exact_out = NULL, bool require_exact = false);
static void win_scrub_stop_session(WinPlayer *p);
static void win_scrub_schedule(View *v, double ms, int dir, bool prefetch = false, bool settle = false);

static bool win_scrub_preview_monotonic(const WinPlayer *p, double frame_ms) {
  if (!p || p->scrub_frame_ms < 0.0) return true;
  if (p->scrub_last_dir > 0) {
    if (frame_ms < p->scrub_frame_ms - kWinScrubSlack) return false;
    if (p->scrub_last_ms >= 0.0 && frame_ms > p->scrub_last_ms + kWinScrubSlack) return false;
  } else if (p->scrub_last_dir < 0) {
    if (frame_ms > p->scrub_frame_ms + kWinScrubSlack) return false;
  }
  return true;
}

static bool win_scrub_accept_frame(const WinPlayer *p, const WinScrubFrameMsg *m) {
  if (!p || !m || !p->scrubbing || !p->scrub_cancel) return false;
  if (p->gen != m->player_gen || p->scrub_cancel->gen.load() != m->scrub_gen) return false;
  if (m->width <= 0 || m->height <= 0) return false;
  bool fresh_seq = m->target_seq >= p->scrub_presented_seq && m->target_seq >= p->scrub_dir_seq;
  if (!fresh_seq) return false;
  bool is_current_exact = m->exact && m->target_seq >= p->scrub_target_seq;
  return is_current_exact || win_scrub_preview_monotonic(p, m->frame_ms);
}

static void win_scrub_frame_ui(void *arg) {
  WinScrubFrameMsg *m = (WinScrubFrameMsg *)arg;
  View *v = win_player_view(m->vid);
  if (v && !v->closed && !v->failed && v->kind == 1 && v->player) {
    WinPlayer *p = v->player;
    if (win_scrub_accept_frame(p, m)) {
      bool presented = false;
      double prev_frame_ms = p->scrub_frame_ms;
      if (m->gpu_tex) {
        p->scrub_frame_ms = m->frame_ms;
        presented = win_player_present_texture(v, m->width, m->height, m->gpu_tex.Get());
      } else if (m->bgra.size() == (size_t)m->width * (size_t)m->height * 4u) {
        p->scrub_frame_ms = m->frame_ms;
        presented = win_player_present_bgra(v, m->width, m->height, m->bgra.data());
      }
      if (!presented) {
        p->scrub_frame_ms = prev_frame_ms;
        if (m->exact && m->target_seq >= p->scrub_target_seq) {
          p->scrub_decoding = false;
          // If visible & ready yet Present still failed, hand off cleanly to IMFMediaEngine so owed never wedges.
          if (p->visible && !p->layer_waiting && !p->device_removed && p->scrub_owed_ms >= 0.0) {
            double handoff = p->scrub_owed_ms;
            p->scrub_owed_ms = -1.0;
            p->scrub_served = false;
            p->scrub_shown_ms = -1.0;
            win_player_seek_to(v, handoff, false);
          }
        }
      } else {
        p->scrub_presented_seq = m->target_seq;
        if (m->exact && m->target_seq >= p->scrub_target_seq) {
          p->scrub_served = true;
          p->scrub_owed_ms = -1.0;
          p->scrub_shown_ms = p->scrub_last_ms >= 0.0 ? p->scrub_last_ms : m->frame_ms;
          v->pos = p->scrub_shown_ms;
          v->ended = 0;
          p->scrub_decoding = false;
        }
        win_player_stood(v);
        win_player_ask_frame();
      }
    }
  }
  delete m;
}

static void win_scrub_window_ui(void *arg) {
  WinScrubWindowMsg *m = (WinScrubWindowMsg *)arg;
  View *v = win_player_view(m->vid);
  if (v && !v->closed && !v->failed && v->kind == 1 && v->player) {
    WinPlayer *p = v->player;
    if (p->gen == m->player_gen && p->scrub_cancel && p->scrub_cancel->gen.load() == m->scrub_gen) {
      if (p->scrubbing) {
        if (m->is_prefetch) p->scrub_prefetch_ms = -1.0;
        if (m->frames && !m->frames->times.empty()) {
          auto old = p->scrub_frames;
          if (old && old->width == m->frames->width && old->height == m->frames->height &&
              old->gpu_frames.empty() == m->frames->gpu_frames.empty()) {
            old->prev.reset();  // keep double-buffer depth strictly <= 2
            m->frames->prev = std::move(old);
          }
          p->scrub_frames = std::move(m->frames);
          vlog("view %d: scrub frames %.0f-%.0f ms (%u at %dx%d%s%s)", v->vid, p->scrub_frames->from_ms,
               p->scrub_frames->to_ms, (unsigned)p->scrub_frames->times.size(), p->scrub_frames->width,
               p->scrub_frames->height, p->scrub_frames->gpu_frames.empty() ? "" : " hw",
               p->scrub_frames->sparse ? " sparse" : "");
        } else if (m->reader_failed && !m->is_prefetch) {
          // Only a real user-target failure disables scrubbing; a prefetch failure simply drops the prefetch.
          p->scrub_unavailable = true;
          p->scrub_served = false;
          p->scrub_shown_ms = -1.0;
          p->scrub_frames.reset();
          win_scrub_stop_session(p);
        }
        if (m->done_idle && !m->is_prefetch && m->target_seq >= p->scrub_target_seq) {
          p->scrub_decoding = false;
        }
        double now = p->scrub_last_ms;
        bool needs_exact = p->scrub_owed_ms >= 0.0 || !p->scrub_served || p->scrub_presented_seq < p->scrub_target_seq;
        if (now >= 0.0 && needs_exact) {
          bool hit_exact = false;
          if (p->scrub_frames && win_scrub_show(v, now, NULL, &hit_exact)) {
            if (hit_exact) {
              p->scrub_presented_seq = p->scrub_target_seq;
              p->scrub_want_ms = -1.0;
              p->scrub_want_dir = 0;
              p->has_pending_seek = false;
              v->pos = now;
              v->ended = 0;
              win_player_stood(v);
            } else if (!p->scrub_decoding) {
              win_scrub_schedule(v, now, 0, false, true);
            }
          } else if (!p->scrub_decoding && p->scrub_owed_ms >= 0.0 && !p->scrub_unavailable &&
                     (m->is_prefetch || m->target_seq < p->scrub_target_seq)) {
            // Prefetch (or an older window) evicted the only cache window covering `now` while `now` still
            // owes an exact frame: schedule settle-to-exact independently of cache residency.
            win_scrub_schedule(v, now, 0, false, true);
          }
        }
        // If scrubbing became unavailable (or an active target went idle without clearing owed, e.g. empty EOS tail),
        // hand off cleanly to IMFMediaEngine without leaving scrub_holding() blocking it.
        if (p->scrubbing && p->scrub_unavailable && (p->scrub_owed_ms >= 0.0 || p->scrub_last_ms >= 0.0)) {
          double handoff = p->scrub_owed_ms >= 0.0 ? p->scrub_owed_ms : p->scrub_last_ms;
          p->scrub_decoding = false;
          p->scrub_served = false;
          p->scrub_shown_ms = -1.0;
          p->scrub_owed_ms = -1.0;
          win_player_seek_to(v, handoff, false);
        } else if (p->scrubbing && !m->is_prefetch && m->done_idle && m->target_seq >= p->scrub_target_seq &&
                   !p->scrub_decoding && p->scrub_owed_ms >= 0.0) {
          double handoff = p->scrub_owed_ms;
          p->scrub_owed_ms = -1.0;
          p->scrub_served = false;
          p->scrub_shown_ms = -1.0;
          win_player_seek_to(v, handoff, false);
        }
      }
    }
  }
  delete m;
}

// Persistent per-scrub-gesture background decode session. Never touches View* or WinPlayer*.
struct WinScrubSession : std::enable_shared_from_this<WinScrubSession> {
  int vid = 0;
  int player_gen = 0;
  int scrub_gen = 0;
  double dur_ms = 0.0;
  double frame_ms_hint = 1000.0 / 30.0;
  std::atomic<bool> all_bytes{false};
  std::wstring mime;
  WinMediaCache *cache = NULL;
  std::shared_ptr<WinPlayerThread> home;
  std::shared_ptr<WinScrubCancel> cancel;
  std::shared_ptr<std::atomic<int>> inflight = std::make_shared<std::atomic<int>>(0);
  std::shared_ptr<std::atomic<int>> inflight_windows = std::make_shared<std::atomic<int>>(0);
  ComPtr<ID3D11Device> hw_dev;
  ComPtr<ID3D11DeviceContext> hw_ctx;
  ComPtr<IMFDXGIDeviceManager> hw_mgr;

  SRWLOCK mu = SRWLOCK_INIT;
  CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
  bool stop = false;
  double place_w = 0.0;
  double place_h = 0.0;
  double target_ms = -1.0;
  double prev_target_ms = -1.0;
  double player_shown_pts_ms = -1.0;
  int target_dir = 0;
  uint64_t target_seq = 0;   // user-target sequence (not bumped by prefetch)
  uint64_t work_seq = 0;     // internal worker wakeup sequence (bumped on user targets and prefetches)
  ULONGLONG target_wall_ms = 0;
  double velocity_ms_per_s = 0.0;
  int fast_dir = 0;
  int fast_streak = 0;
  bool prefetch_only = false;
  bool settle_refine = false;  // sparse cache hit: wait briefly before decoding exact so active drag stays fast
  bool io_cancellable = false;
  double decoding_target_ms = -1.0;
  ComPtr<WinByteStream> io_stream;

  void set_target(double ms, int dir, uint64_t seq, bool prefetch, double pw, double ph, double shown_pts_ms,
                  bool settle = false) {
    ComPtr<WinByteStream> cancel_stream;
    AcquireSRWLockExclusive(&mu);
    if (!stop) {
      place_w = pw;
      place_h = ph;
      if (shown_pts_ms >= 0.0) player_shown_pts_ms = shown_pts_ms;
      ULONGLONG now = GetTickCount64();
      if (!prefetch) {
        if (target_wall_ms != 0 && prev_target_ms >= 0.0) {
          double dt_s = (double)(now > target_wall_ms ? (now - target_wall_ms) : 16ull) / 1000.0;
          double inst_vel = fabs(ms - prev_target_ms) / (std::max)(dt_s, 0.016);
          if (dt_s > 0.25 || (dir != 0 && fast_dir != 0 && dir != fast_dir)) {
            velocity_ms_per_s = inst_vel;
            fast_streak = 0;
          } else {
            velocity_ms_per_s = velocity_ms_per_s > 0.0 ? (velocity_ms_per_s * 0.5 + inst_vel * 0.5) : inst_vel;
          }
          if (dir != 0 && inst_vel >= 15000.0 && dt_s <= 0.15) {
            fast_streak = (dir == fast_dir) ? (fast_streak + 1) : 1;
            fast_dir = dir;
          } else {
            fast_streak = 0;
            fast_dir = dir;
          }
        } else {
          velocity_ms_per_s = 0.0;
          fast_streak = 0;
          fast_dir = dir;
        }
        prev_target_ms = ms;
        target_wall_ms = now;
      }
      target_ms = ms;
      target_dir = dir;
      target_seq = seq;
      ++work_seq;
      prefetch_only = prefetch;
      settle_refine = settle;
      // If the worker is blocked waiting on network bytes for a far-away stale target, cancel that read now.
      // Never cancel while open_reader() is still parsing container headers (which does not depend on target_ms).
      if (!prefetch && !settle && io_cancellable && io_stream && decoding_target_ms >= 0.0 &&
          fabs(ms - decoding_target_ms) > 500.0) {
        EnterCriticalSection(&cache->mu);
        bool blocked = io_stream->sync_waiters > 0;
        if (!blocked) {
          for (const auto &pr : cache->pending_async) {
            if (pr.owner == io_stream.Get()) {
              blocked = true;
              break;
            }
          }
        }
        LeaveCriticalSection(&cache->mu);
        if (blocked) cancel_stream = io_stream;
      }
      WakeConditionVariable(&cv);
    }
    ReleaseSRWLockExclusive(&mu);
    if (cancel_stream) cancel_stream->Close();
  }

  // Notify worker that a cache hit superseded any older non-prefetch miss and updated the player's shown PTS.
  void note_cache_hit(double ms, int dir, uint64_t seq, double shown_pts_ms) {
    ComPtr<WinByteStream> cancel_stream;
    AcquireSRWLockExclusive(&mu);
    if (!stop) {
      if (shown_pts_ms >= 0.0) player_shown_pts_ms = shown_pts_ms;
      prev_target_ms = ms;
      target_wall_ms = GetTickCount64();
      if (!prefetch_only && target_seq < seq) {
        target_ms = -1.0;
        target_dir = dir;
        target_seq = seq;
        ++work_seq;
        settle_refine = false;
        if (io_cancellable && io_stream && decoding_target_ms >= 0.0 && fabs(ms - decoding_target_ms) > 500.0) {
          EnterCriticalSection(&cache->mu);
          bool blocked = io_stream->sync_waiters > 0;
          if (!blocked) {
            for (const auto &pr : cache->pending_async) {
              if (pr.owner == io_stream.Get()) {
                blocked = true;
                break;
              }
            }
          }
          LeaveCriticalSection(&cache->mu);
          if (blocked) cancel_stream = io_stream;
        }
        WakeConditionVariable(&cv);
      }
    }
    ReleaseSRWLockExclusive(&mu);
    if (cancel_stream) cancel_stream->Close();
  }

  void request_stop() {
    ComPtr<WinByteStream> closing;
    AcquireSRWLockExclusive(&mu);
    stop = true;
    io_cancellable = false;
    closing.Swap(io_stream);
    WakeConditionVariable(&cv);
    ReleaseSRWLockExclusive(&mu);
    if (closing) closing->Close();
  }

  bool is_stopped() const {
    return !cancel || cancel->gen.load() != scrub_gen;
  }

  void snapshot_target(double &ms, int &dir, uint64_t &seq, uint64_t &wseq, double &vel, bool &prefetch,
                       bool &stopped, double &pw, double &ph, double &shown_pts, bool &settle) {
    AcquireSRWLockExclusive(&mu);
    ms = target_ms;
    dir = target_dir;
    seq = target_seq;
    wseq = work_seq;
    vel = velocity_ms_per_s;
    prefetch = prefetch_only;
    stopped = stop;
    pw = place_w;
    ph = place_h;
    shown_pts = player_shown_pts_ms;
    settle = settle_refine;
    ReleaseSRWLockExclusive(&mu);
  }

  void update_decoding_target(double ms) {
    AcquireSRWLockExclusive(&mu);
    decoding_target_ms = ms;
    ReleaseSRWLockExclusive(&mu);
  }

  bool post_frame(uint64_t seq, double tgt_ms, double fms, bool exact, int w, int h,
                  ComPtr<ID3D11Texture2D> gpu_tex, std::vector<uint8_t> bgra) {
    if (is_stopped() || w <= 0 || h <= 0) return false;
    if (!gpu_tex && bgra.size() != (size_t)w * (size_t)h * 4u) return false;
    // Coalesce non-exact live previews when player thread already has 2 frames queued (bounds in-flight VRAM).
    if (!exact && inflight->load() >= 2) return false;
    inflight->fetch_add(1);
    WinScrubFrameMsg *fm = new WinScrubFrameMsg();
    fm->vid = vid;
    fm->player_gen = player_gen;
    fm->scrub_gen = scrub_gen;
    fm->target_seq = seq;
    fm->target_ms = tgt_ms;
    fm->frame_ms = fms;
    fm->exact = exact;
    fm->width = w;
    fm->height = h;
    fm->inflight = inflight;
    fm->gpu_tex = std::move(gpu_tex);
    fm->bgra = std::move(bgra);
    if (!win_player_post(home, win_scrub_frame_ui, fm)) {
      delete fm;
      return false;
    }
    return true;
  }

  void post_window(uint64_t seq, std::shared_ptr<WinScrubFrames> frames, bool reader_failed, bool done_idle,
                   bool is_prefetch) {
    if (is_stopped()) return;
    bool has_frames = frames && !frames->times.empty();
    if (has_frames) inflight_windows->fetch_add(1);
    WinScrubWindowMsg *wm = new WinScrubWindowMsg();
    wm->vid = vid;
    wm->player_gen = player_gen;
    wm->scrub_gen = scrub_gen;
    wm->target_seq = seq;
    wm->is_prefetch = is_prefetch;
    wm->reader_failed = reader_failed;
    wm->done_idle = done_idle;
    if (has_frames) wm->inflight_windows = inflight_windows;
    wm->frames = std::move(frames);
    if (!win_player_post(home, win_scrub_window_ui, wm)) delete wm;
  }

  void run() {
    auto stale = [&]() -> bool {
      if (is_stopped()) return true;
      AcquireSRWLockExclusive(&mu);
      bool s = stop;
      ReleaseSRWLockExclusive(&mu);
      return s;
    };

    if (stale() || !cache) return;
    if (cache->wait_total() <= 0) {
      if (stale()) return;
      uint64_t seq = 0;
      bool pf = false;
      AcquireSRWLockExclusive(&mu);
      seq = target_seq;
      pf = prefetch_only;
      ReleaseSRWLockExclusive(&mu);
      post_window(seq, nullptr, true, true, pf);
      return;
    }
    if (stale()) return;

    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool co_init = SUCCEEDED(co);
    HRESULT mf = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    bool mf_init = SUCCEEDED(mf);
    if (!mf_init && !stale()) {
      uint64_t seq = 0;
      bool pf = false;
      AcquireSRWLockExclusive(&mu);
      seq = target_seq;
      pf = prefetch_only;
      ReleaseSRWLockExclusive(&mu);
      post_window(seq, nullptr, true, true, pf);
    }

    if (mf_init) {
      std::wstring url = win_player_url_for_mime(mime);
      ComPtr<WinByteStream> stream;
      ComPtr<IMFSourceReader> reader;
      WinScrubGpuBlit gpu_blit;
      bool hw_active = false;
      bool hw_disabled = !(hw_dev && hw_ctx && hw_mgr);

      UINT32 fw = 0, fh = 0;
      INT32 def_stride = 0;
      UINT32 yuv_matrix = MFVideoTransferMatrix_Unknown;
      bool full_range = false;
      int crop_x = 0, crop_y = 0, cw = 0, ch = 0, rot = 0, tw = 0, th = 0;
      double cur_place_w = 0.0, cur_place_h = 0.0;
      // Persistent 1-sample current + 1-sample lookahead buffer so exact half-open frame matching
      // (cur_ms <= target + 0.5 < next_ms) works accurately across VFR, 25fps boundaries, and same-frame moves.
      ComPtr<IMFSample> cur_sample;
      double cur_pts_ms = -1.0;
      double cur_dur_ms = 0.0;
      ComPtr<IMFSample> peek_sample;
      double peek_pts_ms = -1.0;
      double peek_dur_ms = 0.0;
      bool reader_hit_eos = false;
      bool reader_pos_valid = false;
      double last_shown_pts_ms = -1.0;
      double measured_frame_ms = frame_ms_hint > 1.0 ? frame_ms_hint : (1000.0 / 30.0);
      ULONGLONG last_present_wall = 0;

      auto reset_sample_cursor = [&]() {
        cur_sample.Reset();
        cur_pts_ms = -1.0;
        cur_dur_ms = 0.0;
        peek_sample.Reset();
        peek_pts_ms = -1.0;
        peek_dur_ms = 0.0;
        reader_hit_eos = false;
      };

      auto update_target_dims = [&](double pw, double ph) {
        cur_place_w = pw;
        cur_place_h = ph;
        if (cw > 0 && ch > 0) {
          int rot_w = (rot == 90 || rot == 270) ? ch : cw;
          int rot_h = (rot == 90 || rot == 270) ? cw : ch;
          win_scrub_target_size(rot_w, rot_h, cur_place_w, cur_place_h, tw, th);
        }
      };

      auto close_reader = [&]() {
        if (stream) {
          cancel->detach(stream.Get());
          AcquireSRWLockExclusive(&mu);
          io_cancellable = false;
          if (io_stream.Get() == stream.Get()) io_stream.Reset();
          ReleaseSRWLockExclusive(&mu);
          stream->Close();
          stream.Reset();
        }
        reader.Reset();
        gpu_blit.reset();
        hw_active = false;
        reader_pos_valid = false;
        reset_sample_cursor();
      };

      auto refresh_type = [&]() -> bool {
        if (!reader) return false;
        ComPtr<IMFMediaType> cur;
        UINT32 nfw = 0, nfh = 0;
        if (FAILED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) ||
            FAILED(MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &nfw, &nfh)) || nfw == 0 || nfh == 0) {
          return false;
        }
        fw = nfw;
        fh = nfh;
        def_stride = (INT32)(fw * 4u);
        UINT32 raw_stride = 0;
        if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride))) def_stride = (INT32)raw_stride;
        yuv_matrix = MFVideoTransferMatrix_Unknown;
        cur->GetUINT32(MF_MT_YUV_MATRIX, &yuv_matrix);
        UINT32 nrange = 0;
        full_range = SUCCEEDED(cur->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &nrange)) && nrange == MFNominalRange_0_255;
        UINT32 fr_num = 0, fr_den = 0;
        if (SUCCEEDED(MFGetAttributeRatio(cur.Get(), MF_MT_FRAME_RATE, &fr_num, &fr_den)) && fr_num > 0 &&
            fr_den > 0) {
          double fms = 1000.0 * (double)fr_den / (double)fr_num;
          if (fms >= 4.0 && fms <= 250.0) measured_frame_ms = fms;
        }
        crop_x = 0;
        crop_y = 0;
        cw = (int)fw;
        ch = (int)fh;
        MFVideoArea area = {};
        if (SUCCEEDED(cur->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8 *)&area, sizeof area, NULL)) &&
            area.Area.cx > 0 && area.Area.cy > 0 && area.OffsetX.value >= 0 && area.OffsetY.value >= 0 &&
            area.OffsetX.value + area.Area.cx <= (LONG)fw && area.OffsetY.value + area.Area.cy <= (LONG)fh) {
          crop_x = area.OffsetX.value;
          crop_y = area.OffsetY.value;
          cw = area.Area.cx;
          ch = area.Area.cy;
        }
        UINT32 raw_rot = 0;
        cur->GetUINT32(MF_MT_VIDEO_ROTATION, &raw_rot);
        rot = ((int)(raw_rot % 360u) + 360) % 360;
        double pw = 0.0, ph = 0.0;
        AcquireSRWLockExclusive(&mu);
        pw = place_w;
        ph = place_h;
        ReleaseSRWLockExclusive(&mu);
        update_target_dims(pw, ph);
        return tw > 0 && th > 0;
      };

      auto open_reader = [&]() -> bool {
        close_reader();
        auto try_mode = [&](bool use_hw, bool use_nv12) -> bool {
          if (stale()) return false;
          ComPtr<WinByteStream> s;
          s.Attach(new WinByteStream(cache, mime, url));
          if (!cancel->attach(s.Get(), scrub_gen)) {
            s->Close();
            return false;
          }
          AcquireSRWLockExclusive(&mu);
          io_stream = s;
          ReleaseSRWLockExclusive(&mu);

          auto abort_stream = [&]() {
            cancel->detach(s.Get());
            AcquireSRWLockExclusive(&mu);
            if (io_stream.Get() == s.Get()) io_stream.Reset();
            ReleaseSRWLockExclusive(&mu);
            s->Close();
          };

          ComPtr<IMFAttributes> attrs;
          if (FAILED(MFCreateAttributes(&attrs, 4))) {
            abort_stream();
            return false;
          }
          if (use_hw) {
            attrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, hw_mgr.Get());
            attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
            if (!use_nv12) attrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
          } else {
            attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
            attrs->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, FALSE);
          }
          ComPtr<IMFSourceReader> r;
          if (FAILED(MFCreateSourceReaderFromByteStream(s.Get(), attrs.Get(), &r)) || !r) {
            abort_stream();
            return false;
          }
          r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
          r->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
          ComPtr<IMFMediaType> want;
          if (FAILED(MFCreateMediaType(&want)) || FAILED(want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
              FAILED(want->SetGUID(MF_MT_SUBTYPE, (use_hw && use_nv12) ? MFVideoFormat_NV12 : MFVideoFormat_RGB32)) ||
              FAILED(r->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, want.Get()))) {
            abort_stream();
            return false;
          }
          stream = s;
          reader = r;
          hw_active = use_hw;
          if (!refresh_type()) {
            close_reader();
            return false;
          }
          if (use_hw) {
            if (!gpu_blit.init(hw_dev.Get(), hw_ctx.Get(), hw_mgr.Get())) {
              close_reader();
              return false;
            }
          }
          AcquireSRWLockExclusive(&mu);
          io_cancellable = true;
          ReleaseSRWLockExclusive(&mu);
          return true;
        };

        if (!hw_disabled) {
          if (try_mode(true, true)) return true;
          if (try_mode(true, false)) return true;
          hw_disabled = true;
        }
        return try_mode(false, false);
      };

      auto extract_cpu = [&](IMFSample *sample, std::vector<uint8_t> &bgra) -> bool {
        if (!sample || tw <= 0 || th <= 0) return false;
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return false;
        ComPtr<IMF2DBuffer> buf2d;
        if (SUCCEEDED(buf.As(&buf2d))) {
          BYTE *scan0 = NULL;
          LONG pitch = 0;
          if (FAILED(buf2d->Lock2D(&scan0, &pitch))) return false;
          bool ok = false;
          if (scan0 != NULL && pitch != 0 && pitch != LONG_MIN) {
            int64_t abs_p = pitch > 0 ? (int64_t)pitch : -(int64_t)pitch;
            if (abs_p >= (int64_t)(crop_x + cw) * 4) {
              ok = win_scrub_extract_bgra(scan0, (int)pitch, crop_x, crop_y, cw, ch, rot, tw, th, bgra);
            }
          }
          buf2d->Unlock2D();
          return ok;
        }
        BYTE *data = NULL;
        DWORD max_len = 0, cur_len = 0;
        if (FAILED(buf->Lock(&data, &max_len, &cur_len))) return false;
        bool ok = false;
        if (data != NULL && def_stride != 0 && def_stride != INT32_MIN) {
          uint64_t abs_s = def_stride > 0 ? (uint64_t)def_stride : (uint64_t)(-(int64_t)def_stride);
          if (abs_s >= (uint64_t)(crop_x + cw) * 4u && (uint64_t)cur_len >= abs_s * (uint64_t)fh) {
            const uint8_t *scan0 = def_stride >= 0 ? data : data + (ptrdiff_t)(fh - 1) * (ptrdiff_t)abs_s;
            ok = win_scrub_extract_bgra(scan0, (int)def_stride, crop_x, crop_y, cw, ch, rot, tw, th, bgra);
          }
        }
        buf->Unlock();
        return ok;
      };

      auto extract_any = [&](IMFSample *sample, ComPtr<ID3D11Texture2D> &gpu_tex, std::vector<uint8_t> &bgra) -> bool {
        gpu_tex.Reset();
        bgra.clear();
        if (hw_active) {
          if (gpu_blit.blit_sample(sample, crop_x, crop_y, cw, ch, rot, tw, th, yuv_matrix, full_range, gpu_tex)) {
            return true;
          }
          return false;
        }
        return extract_cpu(sample, bgra);
      };

      auto seek_reader = [&](double ms) -> bool {
        if (!reader) return false;
        LONGLONG hns = ms > 0.0 ? (LONGLONG)llround(ms * 10000.0) : 0;
        PROPVARIANT var;
        PropVariantInit(&var);
        var.vt = VT_I8;
        var.hVal.QuadPart = hns;
        HRESULT hr = reader->SetCurrentPosition(GUID_NULL, var);
        PropVariantClear(&var);
        reset_sample_cursor();
        reader_pos_valid = SUCCEEDED(hr);
        return reader_pos_valid;
      };

      // Pull the next sample (from 1-sample lookahead peek_sample if present, else reader->ReadSample).
      // Returns 1 if sample returned, 0 if EOS (without sample), -1 on error, -2 on type-changed without sample.
      auto next_sample = [&](ComPtr<IMFSample> &out_s, double &out_ms, double &out_dur, bool &out_type_changed,
                             bool &out_eos) -> int {
        out_s.Reset();
        out_type_changed = false;
        out_eos = false;
        if (peek_sample) {
          out_s.Swap(peek_sample);
          out_ms = peek_pts_ms;
          out_dur = peek_dur_ms;
          peek_pts_ms = -1.0;
          peek_dur_ms = 0.0;
          return 1;
        }
        if (reader_hit_eos) {
          out_eos = true;
          return 0;
        }
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> s;
        HRESULT hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &ts, &s);
        if (FAILED(hr)) return -1;
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
          if (!refresh_type()) return -1;
          out_type_changed = true;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
          reader_hit_eos = true;
          out_eos = true;
        }
        if (s) {
          double ts_ms = (double)ts / 10000.0;
          LONGLONG sdur = 0;
          HRESULT dhr = s->GetSampleDuration(&sdur);
          // Preserve 0.0 when per-sample duration is absent so exact matching reads the next PTS/EOS instead of guessing.
          double fdur = (SUCCEEDED(dhr) && sdur > 0) ? (double)sdur / 10000.0 : 0.0;
          if (fdur > 1.0 && fdur < 250.0) measured_frame_ms = fdur;
          out_s = std::move(s);
          out_ms = ts_ms;
          out_dur = fdur;
          return 1;
        }
        return out_eos ? 0 : -2;
      };

      // Strict half-open frame match: PTS <= target + 0.5 < nextPTS (never inclusive of right boundary!).
      auto sample_covers_exact = [&](double ts_ms, double fdur, double req_ms, bool known_eos) -> bool {
        return win_scrub_sample_covers_exact(ts_ms, fdur, peek_sample != nullptr, peek_pts_ms, req_ms, known_eos);
      };

      auto compute_window = [&](double ms, int dir, double &from_ms, double &to_ms, int &max_keep_frames,
                                double &byte_cap) {
        double fms = measured_frame_ms > 1.0 ? measured_frame_ms : (1000.0 / 30.0);
        double bytes_per_frame = (double)tw * (double)th * 4.0;
        // Budget 1/3 per window so the 3 window slots (current + prev + 1 in-flight/building) stay <= 256 MiB;
        // transient single-frame callbacks on the player queue are bounded separately.
        byte_cap = (hw_active ? kWinScrubGpuKeep : kWinScrubKeep) / 3.0;
        double max_f = all_bytes.load() ? floor((double)kWinScrubMaxFrames / 3.0) : 60.0;
        double count_cap = bytes_per_frame > 0.0 ? floor(byte_cap / bytes_per_frame) : max_f;
        double count = (std::min)(max_f, (std::max)(2.0, count_cap));
        max_keep_frames = (int)count;
        // Leave 2 frames headroom so normal non-long-GOP backward windows stay dense (keep_stride == 1).
        double span_ms = (std::max)(2.0, count - 2.0) * fms;
        double margin_ms = (std::max)(100.0, 2.0 * fms);
        if (dir < 0) {
          from_ms = (std::max)(0.0, ms - span_ms);
          to_ms = ms + margin_ms;
        } else if (dir > 0) {
          from_ms = (std::max)(0.0, ms - margin_ms);
          to_ms = ms + span_ms;
        } else {
          from_ms = (std::max)(0.0, ms - span_ms * 0.5);
          to_ms = ms + span_ms * 0.5;
        }
        if (dur_ms > 0.0) {
          if (to_ms > dur_ms) to_ms = dur_ms;
          if (from_ms > dur_ms) from_ms = dur_ms;
        }
        if (to_ms < from_ms + margin_ms) {
          to_ms = dur_ms > 0.0 ? (std::min)(dur_ms, from_ms + margin_ms) : (from_ms + margin_ms);
        }
      };

      auto build_frames = [&](std::vector<double> &raw_times, std::vector<double> &raw_ends,
                              std::vector<std::vector<uint8_t>> &raw_frames,
                              std::vector<ComPtr<ID3D11Texture2D>> &raw_gpu, int out_w, int out_h, double to_ms,
                              bool hit_eos, double eos_last_pts_ms, bool sparse) -> std::shared_ptr<WinScrubFrames> {
        if (raw_times.empty()) return nullptr;
        std::vector<size_t> order(raw_times.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return raw_times[a] < raw_times[b]; });
        auto out = std::make_shared<WinScrubFrames>();
        out->width = out_w;
        out->height = out_h;
        out->sparse = sparse;
        out->times.reserve(order.size());
        if (raw_ends.size() == raw_times.size()) out->end_times.reserve(order.size());
        bool is_gpu = raw_gpu.size() == raw_times.size();
        if (is_gpu) out->gpu_frames.reserve(order.size());
        else out->frames.reserve(order.size());
        for (size_t idx : order) {
          out->times.push_back(raw_times[idx]);
          if (raw_ends.size() == raw_times.size()) out->end_times.push_back(raw_ends[idx]);
          if (is_gpu) out->gpu_frames.push_back(std::move(raw_gpu[idx]));
          else out->frames.push_back(std::move(raw_frames[idx]));
        }
        if (!out->sparse && out->end_times.size() == out->times.size()) {
          for (size_t i = 0; i + 1 < out->times.size(); ++i) {
            if (out->end_times[i] > out->times[i] && out->end_times[i] + kWinScrubSlack < out->times[i + 1]) {
              out->sparse = true;
              break;
            }
          }
        }
        out->from_ms = out->times.front();
        double last = out->times.back();
        double last_end = !out->end_times.empty()
                              ? (out->end_times.back() > last ? out->end_times.back() : (last + kWinScrubSlack))
                              : (last + (measured_frame_ms > 0.0 ? measured_frame_ms : (1000.0 / 30.0)));
        bool has_true_eos_frame = hit_eos && eos_last_pts_ms >= 0.0 && fabs(last - eos_last_pts_ms) <= kWinScrubSlack;
        if (has_true_eos_frame && dur_ms > last) {
          out->to_ms = (std::max)(last_end, dur_ms + kWinScrubSlack);
          if (!out->end_times.empty()) out->end_times.back() = out->to_ms;
        } else if (has_true_eos_frame) {
          out->to_ms = last_end + kWinScrubSlack;
          if (!out->end_times.empty()) out->end_times.back() = out->to_ms;
        } else {
          out->to_ms = (std::min)(to_ms, last_end);
          if (out->to_ms <= out->from_ms) out->to_ms = last_end;
        }
        return out;
      };

      uint64_t handled_work_seq = 0;
      uint64_t error_work_seq = 0;
      int consecutive_errors = 0;
      auto handle_decode_error = [&](uint64_t seq, uint64_t wseq, bool is_pf) -> bool {
        bool was_hw = hw_active;
        close_reader();
        if (stale()) return false;
        double e_ms = 0.0, e_vel = 0.0, e_pw = 0.0, e_ph = 0.0, e_shown = -1.0;
        int e_dir = 0;
        uint64_t e_seq = seq, e_wseq = wseq;
        bool e_pf = false, e_stop = false, e_settle = false;
        snapshot_target(e_ms, e_dir, e_seq, e_wseq, e_vel, e_pf, e_stop, e_pw, e_ph, e_shown, e_settle);
        if (e_stop) return false;
        if (e_wseq != wseq) {
          consecutive_errors = 0;
          return true;
        }
        if (was_hw) hw_disabled = true;
        if (error_work_seq != wseq) {
          error_work_seq = wseq;
          consecutive_errors = 1;
        } else {
          ++consecutive_errors;
        }
        if (consecutive_errors >= 3) {
          if (is_pf) {
            handled_work_seq = wseq;
            consecutive_errors = 0;
            post_window(seq, nullptr, true, true, true);
            return true;
          }
          post_window(seq, nullptr, true, true, false);
          return false;
        }
        return true;
      };

      for (;;) {
        double req_ms = -1.0;
        int req_dir = 0;
        int req_fast_streak = 0;
        uint64_t req_seq = 0;
        uint64_t req_wseq = 0;
        double req_vel = 0.0;
        bool req_prefetch = false;
        bool req_settle = false;
        double req_pw = 0.0, req_ph = 0.0, req_shown = -1.0;
        {
          AcquireSRWLockExclusive(&mu);
          while (!stop && work_seq == handled_work_seq) {
            SleepConditionVariableSRW(&cv, &mu, INFINITE, 0);
          }
          if (stop || is_stopped()) {
            ReleaseSRWLockExclusive(&mu);
            break;
          }
          req_ms = target_ms;
          req_dir = target_dir;
          req_fast_streak = fast_streak;
          req_seq = target_seq;
          req_wseq = work_seq;
          req_vel = velocity_ms_per_s;
          req_prefetch = prefetch_only;
          req_settle = settle_refine;
          req_pw = place_w;
          req_ph = place_h;
          req_shown = player_shown_pts_ms;
          decoding_target_ms = req_ms;
          ReleaseSRWLockExclusive(&mu);
        }
        if (req_ms < 0.0) {
          handled_work_seq = req_wseq;
          consecutive_errors = 0;
          continue;
        }
        if (req_shown >= 0.0) last_shown_pts_ms = req_shown;

        // Bound in-flight window queue: do not allocate another prefetch window while one is still unconsumed.
        if (req_prefetch && inflight_windows->load() > 0) {
          handled_work_seq = req_wseq;
          post_window(req_seq, nullptr, false, true, true);
          continue;
        }

        // For sparse cache hits, wait briefly (55 ms) before decoding exact so active backward drags keep hitting
        // cached frames + adjacent prefetch at full speed, while stopping immediately refines to the exact frame!
        if (req_settle && !req_prefetch) {
          bool superseded = false;
          AcquireSRWLockExclusive(&mu);
          if (!stop && work_seq == req_wseq) {
            SleepConditionVariableSRW(&cv, &mu, 55, 0);
          }
          if (stop || work_seq != req_wseq) superseded = true;
          ReleaseSRWLockExclusive(&mu);
          if (superseded) continue;
        }

        if (!reader && !open_reader()) {
          if (!stale()) {
            if (req_prefetch) {
              handled_work_seq = req_wseq;
              post_window(req_seq, nullptr, true, true, true);
              continue;
            }
            post_window(req_seq, nullptr, true, true, false);
          }
          break;
        }
        update_target_dims(req_pw, req_ph);

        double forward_chase_max = hw_active ? kWinScrubForwardChaseHwMs : kWinScrubForwardChaseSwMs;
        bool fast_forward = !req_prefetch && !req_settle && req_dir >= 0 && req_vel >= 2000.0;
        bool whip_backward = !req_prefetch && !req_settle && req_dir < 0 && req_fast_streak >= 2 && req_vel >= 18000.0;

        // Path 1: Sequential forward chase on the persistent reader (zero seek cost, exact 1-sample lookahead!).
        if (!req_prefetch && req_dir >= 0 && reader_pos_valid && cur_sample && cur_pts_ms >= 0.0 &&
            req_ms >= cur_pts_ms - kWinScrubSlack && req_ms - cur_pts_ms <= forward_chase_max) {
          bool exact_sent = false;
          bool aborted = false;
          bool hit_error = false;

          // Check if current held sample ALREADY covers req_ms (e.g. same-frame micro-move 1000 -> 1010 ms!).
          if (sample_covers_exact(cur_pts_ms, cur_dur_ms, req_ms, reader_hit_eos)) {
            ComPtr<ID3D11Texture2D> gtex;
            std::vector<uint8_t> bgra;
            if (!extract_any(cur_sample.Get(), gtex, bgra)) {
              if (hw_active) hw_disabled = true;
              hit_error = true;
            } else {
              post_frame(req_seq, req_ms, cur_pts_ms, true, tw, th, std::move(gtex), std::move(bgra));
              last_shown_pts_ms = cur_pts_ms;
              last_present_wall = GetTickCount64();
              exact_sent = true;
              handled_work_seq = req_wseq;
              consecutive_errors = 0;
            }
          }

          for (int reads = 0; !exact_sent && !hit_error && reads < 600; ++reads) {
            if (stale()) {
              aborted = true;
              break;
            }
            double l_ms = req_ms, l_vel = req_vel, l_pw = req_pw, l_ph = req_ph, l_shown = -1.0;
            int l_dir = req_dir;
            uint64_t l_seq = req_seq, l_wseq = req_wseq;
            bool l_pf = false, l_stop = false, l_settle = false;
            snapshot_target(l_ms, l_dir, l_seq, l_wseq, l_vel, l_pf, l_stop, l_pw, l_ph, l_shown, l_settle);
            if (l_stop) {
              aborted = true;
              break;
            }
            if (l_shown >= 0.0) last_shown_pts_ms = l_shown;
            if (l_wseq != req_wseq) {
              if (l_pf || l_dir < 0 || l_ms < cur_pts_ms - kWinScrubSlack ||
                  l_ms - cur_pts_ms > forward_chase_max) {
                aborted = true;
                break;
              }
              req_ms = l_ms;
              req_seq = l_seq;
              req_wseq = l_wseq;
              req_dir = l_dir;
              req_vel = l_vel;
              consecutive_errors = 0;
              update_decoding_target(req_ms);
              update_target_dims(l_pw, l_ph);
              if (sample_covers_exact(cur_pts_ms, cur_dur_ms, req_ms, reader_hit_eos)) {
                ComPtr<ID3D11Texture2D> gtex;
                std::vector<uint8_t> bgra;
                if (!extract_any(cur_sample.Get(), gtex, bgra)) {
                  if (hw_active) hw_disabled = true;
                  hit_error = true;
                  break;
                }
                post_frame(req_seq, req_ms, cur_pts_ms, true, tw, th, std::move(gtex), std::move(bgra));
                last_shown_pts_ms = cur_pts_ms;
                last_present_wall = GetTickCount64();
                exact_sent = true;
                handled_work_seq = req_wseq;
                consecutive_errors = 0;
                break;
              }
            }

            ComPtr<IMFSample> s;
            double ts_ms = 0.0, fdur = measured_frame_ms;
            bool type_changed = false, eos = false;
            int rc = next_sample(s, ts_ms, fdur, type_changed, eos);
            if (stale()) {
              aborted = true;
              break;
            }
            if (rc < 0 && rc != -2) {
              hit_error = true;
              break;
            }
            if (rc == 1 && s) {
              if (ts_ms > req_ms + kWinScrubSlack) {
                peek_sample = std::move(s);
                peek_pts_ms = ts_ms;
                peek_dur_ms = fdur;
                ComPtr<ID3D11Texture2D> gtex;
                std::vector<uint8_t> bgra;
                if (!extract_any(cur_sample.Get(), gtex, bgra)) {
                  if (hw_active) hw_disabled = true;
                  hit_error = true;
                  break;
                }
                post_frame(req_seq, req_ms, cur_pts_ms, true, tw, th, std::move(gtex), std::move(bgra));
                last_shown_pts_ms = cur_pts_ms;
                last_present_wall = GetTickCount64();
                exact_sent = true;
                handled_work_seq = req_wseq;
                consecutive_errors = 0;
                break;
              }
              cur_sample = std::move(s);
              cur_pts_ms = ts_ms;
              cur_dur_ms = fdur;

              if (sample_covers_exact(cur_pts_ms, cur_dur_ms, req_ms, eos)) {
                ComPtr<ID3D11Texture2D> gtex;
                std::vector<uint8_t> bgra;
                if (!extract_any(cur_sample.Get(), gtex, bgra)) {
                  if (hw_active) hw_disabled = true;
                  hit_error = true;
                  break;
                }
                post_frame(req_seq, req_ms, cur_pts_ms, true, tw, th, std::move(gtex), std::move(bgra));
                last_shown_pts_ms = cur_pts_ms;
                last_present_wall = GetTickCount64();
                exact_sent = true;
                handled_work_seq = req_wseq;
                consecutive_errors = 0;
                break;
              }

              ULONGLONG now_wall = GetTickCount64();
              if (now_wall - last_present_wall >= kWinScrubLiveIntervalMs &&
                  (last_shown_pts_ms < 0.0 || cur_pts_ms >= last_shown_pts_ms - kWinScrubSlack)) {
                ComPtr<ID3D11Texture2D> gtex;
                std::vector<uint8_t> bgra;
                if (!extract_any(cur_sample.Get(), gtex, bgra)) {
                  if (hw_active) hw_disabled = true;
                  hit_error = true;
                  break;
                }
                if (post_frame(req_seq, req_ms, cur_pts_ms, false, tw, th, std::move(gtex), std::move(bgra))) {
                  last_shown_pts_ms = cur_pts_ms;
                  last_present_wall = now_wall;
                }
              }
            }
            if (eos) {
              if (!exact_sent && cur_sample) {
                ComPtr<ID3D11Texture2D> gtex;
                std::vector<uint8_t> bgra;
                if (extract_any(cur_sample.Get(), gtex, bgra)) {
                  post_frame(req_seq, req_ms, cur_pts_ms, true, tw, th, std::move(gtex), std::move(bgra));
                  last_shown_pts_ms = cur_pts_ms;
                  last_present_wall = GetTickCount64();
                  exact_sent = true;
                }
              }
              handled_work_seq = req_wseq;
              consecutive_errors = 0;
              break;
            }
          }
          if (hit_error) {
            if (!handle_decode_error(req_seq, req_wseq, false)) break;
            continue;
          }
          if (aborted) continue;
          if (!exact_sent && !stale()) {
            handled_work_seq = req_wseq;
            consecutive_errors = 0;
            post_window(req_seq, nullptr, false, true, false);
          }
          continue;
        }

        // Path 2: Seek required (initial scrub, fast sweep jump, backward miss/prefetch, or sparse exact settle).
        double from_ms = req_ms;
        double to_ms = req_ms;
        int max_keep_frames = 60;
        double byte_cap = kWinScrubKeep / 3.0;
        compute_window(req_ms, req_dir, from_ms, to_ms, max_keep_frames, byte_cap);

        // Do not allocate a new window while a previously posted window is still unconsumed on the player thread.
        bool fill_window = (inflight_windows->load() == 0) &&
                           (req_prefetch || (!fast_forward && !whip_backward && !req_settle));
        double seek_ms = req_ms;
        if (fill_window) {
          if (req_dir < 0) {
            double back_cap = dur_ms <= 3000.0 ? dur_ms : (hw_active ? 2200.0 : 900.0);
            if (req_ms - from_ms > back_cap) from_ms = (std::max)(0.0, req_ms - back_cap);
            seek_ms = from_ms;
            to_ms = req_ms + (std::max)(100.0, 2.0 * measured_frame_ms);
            if (dur_ms > 0.0 && to_ms > dur_ms) to_ms = dur_ms;
          } else {
            double back_cap = dur_ms <= 3000.0 ? dur_ms : (hw_active ? 1200.0 : 600.0);
            if (req_ms - from_ms > back_cap) from_ms = (std::max)(0.0, req_ms - back_cap);
            seek_ms = from_ms;
          }
        }

        if (!seek_reader(seek_ms)) {
          if (!handle_decode_error(req_seq, req_wseq, req_prefetch)) break;
          continue;
        }

        std::vector<double> raw_times;
        std::vector<double> raw_ends;
        std::vector<std::vector<uint8_t>> raw_frames;
        std::vector<ComPtr<ID3D11Texture2D>> raw_gpu;
        int out_w = tw;
        int out_h = th;
        size_t kept_bytes = 0;
        bool hit_eos = false;
        double eos_last_pts_ms = -1.0;
        bool raw_last_end_sealed = false;
        bool hit_error = false;
        bool preempted = false;
        bool target_presented = false;
        bool presented_any = false;
        bool first_sample = true;
        double kf_ms = -1.0;
        int keep_stride = 1;
        int in_range_idx = 0;
        ComPtr<IMFSample> pre_sample;
        double pre_sample_ms = -1.0;
        double pre_sample_dur = 0.0;
        ComPtr<IMFSample> prev_sample;
        double prev_pts_ms = -1.0;

        auto push_cached = [&](double fms, double fend, ComPtr<ID3D11Texture2D> gtex, std::vector<uint8_t> &&bgra) {
          if (raw_times.empty()) {
            out_w = tw;
            out_h = th;
          }
          if (gtex) {
            kept_bytes += (size_t)tw * (size_t)th * 4u;
            raw_gpu.push_back(std::move(gtex));
          } else {
            kept_bytes += bgra.size();
            raw_frames.push_back(std::move(bgra));
          }
          raw_times.push_back(fms);
          raw_ends.push_back(fend);
          raw_last_end_sealed = false;
        };

        for (int reads = 0; reads < 2000; ++reads) {
          if (stale()) {
            preempted = true;
            break;
          }
          double l_ms = req_ms, l_vel = req_vel, l_pw = req_pw, l_ph = req_ph, l_shown = -1.0;
          int l_dir = req_dir;
          uint64_t l_seq = req_seq, l_wseq = req_wseq;
          bool l_pf = false, l_stop = false, l_settle = false;
          snapshot_target(l_ms, l_dir, l_seq, l_wseq, l_vel, l_pf, l_stop, l_pw, l_ph, l_shown, l_settle);
          if (l_stop) {
            preempted = true;
            break;
          }
          if (l_shown >= 0.0) last_shown_pts_ms = l_shown;
          if (l_wseq != req_wseq && !first_sample) {
            int raw_hit = (keep_stride == 1 && !l_pf) ? win_scrub_find_raw_exact(raw_times, raw_ends, l_ms) : -1;
            if (raw_hit >= 0) {
              req_ms = l_ms;
              req_seq = l_seq;
              req_wseq = l_wseq;
              req_dir = l_dir;
              req_vel = l_vel;
              req_prefetch = false;
              consecutive_errors = 0;
              update_decoding_target(req_ms);
              size_t best = (size_t)raw_hit;
              if (best < raw_gpu.size()) {
                post_frame(req_seq, req_ms, raw_times[best], true, out_w, out_h, raw_gpu[best], {});
              } else if (best < raw_frames.size()) {
                post_frame(req_seq, req_ms, raw_times[best], true, out_w, out_h, nullptr, raw_frames[best]);
              }
              presented_any = true;
              last_shown_pts_ms = raw_times[best];
              last_present_wall = GetTickCount64();
              target_presented = true;
              handled_work_seq = req_wseq;
              if (req_dir < 0) break;
            } else if (req_dir < 0 && !l_pf && kf_ms >= 0.0 && l_ms >= kf_ms - kWinScrubSlack &&
                       l_ms >= cur_pts_ms - kWinScrubSlack && l_ms < req_ms) {
              req_ms = l_ms;
              req_seq = l_seq;
              req_wseq = l_wseq;
              req_dir = l_dir;
              req_vel = l_vel;
              req_prefetch = false;
              consecutive_errors = 0;
              update_decoding_target(req_ms);
              to_ms = req_ms + (std::max)(100.0, 2.0 * measured_frame_ms);
            } else if (!l_pf && req_dir >= 0 && l_dir >= 0 && cur_pts_ms >= 0.0 && l_ms >= cur_pts_ms - kWinScrubSlack &&
                       l_ms - cur_pts_ms <= forward_chase_max) {
              // Only a real user target (never a prefetch!) may transition into in-place forward chase.
              req_ms = l_ms;
              req_seq = l_seq;
              req_wseq = l_wseq;
              req_dir = l_dir;
              req_vel = l_vel;
              req_prefetch = false;
              consecutive_errors = 0;
              update_decoding_target(req_ms);
              if (l_vel >= 2000.0 || l_ms > to_ms - measured_frame_ms) {
                fill_window = false;
              }
              target_presented = false;
            } else {
              preempted = true;
              break;
            }
          }

          ComPtr<IMFSample> sample;
          double ts_ms = 0.0, fdur = measured_frame_ms;
          bool type_changed = false, eos = false;
          int rc = next_sample(sample, ts_ms, fdur, type_changed, eos);
          if (stale()) {
            preempted = true;
            break;
          }
          if (rc < 0 && rc != -2) {
            hit_error = true;
            break;
          }
          if (type_changed) {
            pre_sample.Reset();
            pre_sample_ms = -1.0;
            pre_sample_dur = 0.0;
            if (raw_times.empty()) {
              out_w = tw;
              out_h = th;
            } else if (tw != out_w || th != out_h) {
              break;
            }
          }
          if (rc == 1 && sample) {
            if (first_sample) {
              first_sample = false;
              kf_ms = ts_ms;
              prev_sample = cur_sample;
              prev_pts_ms = cur_pts_ms;
              cur_sample = sample;
              cur_pts_ms = ts_ms;
              cur_dur_ms = fdur;
              if (fill_window && req_dir < 0) {
                if (kf_ms < from_ms) from_ms = kf_ms;
                double span = (std::max)(measured_frame_ms, req_ms - from_ms);
                int est_frames = (int)ceil(span / (std::max)(4.0, measured_frame_ms)) + 1;
                int cap = (std::max)(2, max_keep_frames - 1);
                if (est_frames > cap) keep_stride = (est_frames + cap - 1) / cap;
              }
              bool exact_kf = sample_covers_exact(ts_ms, fdur, req_ms, eos) || ts_ms > req_ms + kWinScrubSlack;
              bool mono_ok = last_shown_pts_ms < 0.0 ||
                             (req_dir >= 0 ? (ts_ms >= last_shown_pts_ms - kWinScrubSlack &&
                                              ts_ms <= req_ms + kWinScrubSlack)
                                           : (whip_backward && ts_ms < last_shown_pts_ms - kWinScrubSlack));
              if (!req_prefetch && (exact_kf || (mono_ok && (!fill_window || req_ms - ts_ms > 200.0)))) {
                ComPtr<ID3D11Texture2D> gtex;
                std::vector<uint8_t> bgra;
                if (!extract_any(sample.Get(), gtex, bgra)) {
                  if (hw_active) hw_disabled = true;
                  hit_error = true;
                  break;
                }
                if (post_frame(req_seq, req_ms, ts_ms, exact_kf, tw, th, gtex, bgra)) {
                  presented_any = true;
                  last_shown_pts_ms = ts_ms;
                  last_present_wall = GetTickCount64();
                }
                if (exact_kf) {
                  target_presented = true;
                  handled_work_seq = req_wseq;
                  consecutive_errors = 0;
                }
                if (fill_window && ts_ms >= from_ms - kWinScrubSlack && ts_ms <= to_ms) {
                  push_cached(ts_ms, ts_ms + fdur, std::move(gtex), std::move(bgra));
                  ++in_range_idx;
                }
                if (whip_backward) {
                  bool moved_on = false;
                  AcquireSRWLockExclusive(&mu);
                  if (!stop && work_seq == req_wseq) {
                    SleepConditionVariableSRW(&cv, &mu, 50, 0);
                  }
                  if (stop || work_seq != req_wseq) moved_on = true;
                  ReleaseSRWLockExclusive(&mu);
                  if (moved_on) {
                    preempted = true;
                    break;
                  }
                }
                if (!fill_window && exact_kf) break;
                if (!eos) continue;
              }
            } else {
              // Not first_sample: check if this sample crossed past req_ms in non-prefetch fast/settle chase mode!
              if (!fill_window && !req_prefetch && ts_ms > req_ms + kWinScrubSlack && cur_sample) {
                peek_sample = std::move(sample);
                peek_pts_ms = ts_ms;
                peek_dur_ms = fdur;
                ComPtr<ID3D11Texture2D> gtex;
                std::vector<uint8_t> bgra;
                if (!extract_any(cur_sample.Get(), gtex, bgra)) {
                  if (hw_active) hw_disabled = true;
                  hit_error = true;
                  break;
                }
                post_frame(req_seq, req_ms, cur_pts_ms, true, tw, th, std::move(gtex), std::move(bgra));
                presented_any = true;
                last_shown_pts_ms = cur_pts_ms;
                last_present_wall = GetTickCount64();
                target_presented = true;
                handled_work_seq = req_wseq;
                consecutive_errors = 0;
                break;
              }
              prev_sample = cur_sample;
              prev_pts_ms = cur_pts_ms;
              cur_sample = sample;
              cur_pts_ms = ts_ms;
              cur_dur_ms = fdur;
            }

            if (!fill_window && !req_prefetch) {
              bool reached = sample_covers_exact(ts_ms, fdur, req_ms, eos);
              ULONGLONG now_wall = GetTickCount64();
              bool live_due = !reached && req_dir >= 0 && (now_wall - last_present_wall >= kWinScrubLiveIntervalMs) &&
                              (last_shown_pts_ms < 0.0 || ts_ms >= last_shown_pts_ms - kWinScrubSlack) &&
                              ts_ms <= req_ms + kWinScrubSlack;
              if (reached || live_due) {
                ComPtr<ID3D11Texture2D> gtex;
                std::vector<uint8_t> bgra;
                if (!extract_any(sample.Get(), gtex, bgra)) {
                  if (hw_active) hw_disabled = true;
                  hit_error = true;
                  break;
                }
                if (post_frame(req_seq, req_ms, ts_ms, reached, tw, th, std::move(gtex), std::move(bgra))) {
                  presented_any = true;
                  last_shown_pts_ms = ts_ms;
                  last_present_wall = now_wall;
                }
                if (reached) {
                  target_presented = true;
                  handled_work_seq = req_wseq;
                  consecutive_errors = 0;
                  break;
                }
              }
              if (!eos) continue;
            }

            if (fill_window) {
              // Window-fill mode (slow/initial/backward scrub & prefetch).
              if (ts_ms < from_ms - kWinScrubSlack) {
                pre_sample = sample;
                pre_sample_ms = ts_ms;
                pre_sample_dur = fdur;
                if (!req_prefetch && !target_presented && req_dir >= 0 &&
                    (last_shown_pts_ms < 0.0 || ts_ms >= last_shown_pts_ms - kWinScrubSlack) &&
                    ts_ms <= req_ms + kWinScrubSlack &&
                    GetTickCount64() - last_present_wall >= kWinScrubLiveIntervalMs * 2) {
                  ComPtr<ID3D11Texture2D> gtex;
                  std::vector<uint8_t> bgra;
                  if (extract_any(sample.Get(), gtex, bgra)) {
                    if (post_frame(req_seq, req_ms, ts_ms, false, tw, th, std::move(gtex), std::move(bgra))) {
                      presented_any = true;
                      last_shown_pts_ms = ts_ms;
                      last_present_wall = GetTickCount64();
                    }
                  }
                }
                if (!eos) continue;
              }

              if (pre_sample) {
                if (ts_ms > from_ms + kWinScrubSlack &&
                    !((int)raw_times.size() >= max_keep_frames || (double)kept_bytes >= byte_cap)) {
                  ComPtr<ID3D11Texture2D> gtex;
                  std::vector<uint8_t> bgra;
                  if (extract_any(pre_sample.Get(), gtex, bgra)) {
                    push_cached(pre_sample_ms, ts_ms, std::move(gtex), std::move(bgra));
                    raw_last_end_sealed = true;
                  }
                }
                pre_sample.Reset();
                pre_sample_ms = -1.0;
                pre_sample_dur = 0.0;
              } else if (!raw_ends.empty() && !raw_last_end_sealed && ts_ms > raw_times.back()) {
                // Only the immediately following decoded frame may seal the last cached frame's exact end_time.
                raw_ends.back() = ts_ms;
                raw_last_end_sealed = true;
              }

              if (ts_ms > to_ms && (req_prefetch || target_presented || ts_ms > req_ms + kWinScrubSlack)) {
                if (!req_prefetch && !target_presented) {
                  ComPtr<ID3D11Texture2D> pgtex;
                  std::vector<uint8_t> pbgra;
                  bool has_prev = prev_sample != nullptr;
                  bool prev_ok = has_prev && prev_pts_ms <= req_ms + kWinScrubSlack &&
                                 extract_any(prev_sample.Get(), pgtex, pbgra);
                  bool has_cached = !raw_times.empty();
                  double cached_last = has_cached ? raw_times.back() : -1.0;
                  WinScrubCrossedAction act =
                      win_scrub_resolve_crossed_past(has_prev, prev_pts_ms, prev_ok, has_cached, cached_last, req_ms);
                  if (act == WIN_SCRUB_CROSS_USE_PREV) {
                    post_frame(req_seq, req_ms, prev_pts_ms, true, tw, th, std::move(pgtex), std::move(pbgra));
                    presented_any = true;
                    last_shown_pts_ms = prev_pts_ms;
                    last_present_wall = GetTickCount64();
                    target_presented = true;
                    handled_work_seq = req_wseq;
                    consecutive_errors = 0;
                  } else if (act == WIN_SCRUB_CROSS_USE_CACHED_PREV && !raw_times.empty()) {
                    size_t last_i = raw_times.size() - 1;
                    if (last_i < raw_gpu.size()) {
                      post_frame(req_seq, req_ms, raw_times[last_i], true, out_w, out_h, raw_gpu[last_i], {});
                    } else if (last_i < raw_frames.size()) {
                      post_frame(req_seq, req_ms, raw_times[last_i], true, out_w, out_h, nullptr, raw_frames[last_i]);
                    }
                    presented_any = true;
                    last_shown_pts_ms = raw_times[last_i];
                    last_present_wall = GetTickCount64();
                    target_presented = true;
                    handled_work_seq = req_wseq;
                    consecutive_errors = 0;
                  } else if (act == WIN_SCRUB_CROSS_ERROR) {
                    if (hw_active) hw_disabled = true;
                    hit_error = true;
                  }
                }
                break;
              }

              bool exact_now = !target_presented && sample_covers_exact(ts_ms, fdur, req_ms, eos);
              bool crossed_past = !target_presented && ts_ms > req_ms + kWinScrubSlack;
              bool is_target = exact_now || crossed_past;
              bool at_cap = (int)raw_times.size() >= max_keep_frames || (double)kept_bytes >= byte_cap;
              if (!is_target && at_cap) {
                if (!eos && (req_prefetch || target_presented)) break;
                if (!eos) continue;
              }
              bool keep_this = is_target || (in_range_idx % keep_stride == 0);
              ++in_range_idx;
              if (!keep_this && !eos) continue;

              if (keep_this && (!at_cap || is_target)) {
                ComPtr<ID3D11Texture2D> gtex;
                std::vector<uint8_t> bgra;
                if (!extract_any(sample.Get(), gtex, bgra)) {
                  if (hw_active) {
                    hw_disabled = true;
                    hit_error = true;
                    break;
                  }
                  if (!eos) continue;
                } else {
                  if (!req_prefetch && is_target) {
                    if (exact_now) {
                      post_frame(req_seq, req_ms, ts_ms, true, tw, th, gtex, bgra);
                      last_shown_pts_ms = ts_ms;
                    } else {
                      ComPtr<ID3D11Texture2D> pgtex;
                      std::vector<uint8_t> pbgra;
                      bool has_prev = prev_sample != nullptr;
                      bool prev_ok = has_prev && prev_pts_ms <= req_ms + kWinScrubSlack &&
                                     extract_any(prev_sample.Get(), pgtex, pbgra);
                      bool has_cached = !raw_times.empty();
                      double cached_last = has_cached ? raw_times.back() : -1.0;
                      WinScrubCrossedAction act = win_scrub_resolve_crossed_past(has_prev, prev_pts_ms, prev_ok,
                                                                                 has_cached, cached_last, req_ms);
                      if (act == WIN_SCRUB_CROSS_USE_PREV) {
                        post_frame(req_seq, req_ms, prev_pts_ms, true, tw, th, std::move(pgtex), std::move(pbgra));
                        last_shown_pts_ms = prev_pts_ms;
                      } else if (act == WIN_SCRUB_CROSS_USE_CACHED_PREV && !raw_times.empty()) {
                        size_t last_i = raw_times.size() - 1;
                        if (last_i < raw_gpu.size()) {
                          post_frame(req_seq, req_ms, raw_times[last_i], true, out_w, out_h, raw_gpu[last_i], {});
                        } else if (last_i < raw_frames.size()) {
                          post_frame(req_seq, req_ms, raw_times[last_i], true, out_w, out_h, nullptr, raw_frames[last_i]);
                        }
                        last_shown_pts_ms = raw_times[last_i];
                      } else if (act == WIN_SCRUB_CROSS_USE_CURRENT) {
                        post_frame(req_seq, req_ms, ts_ms, true, tw, th, gtex, bgra);
                        last_shown_pts_ms = ts_ms;
                      } else {
                        if (hw_active) hw_disabled = true;
                        hit_error = true;
                        break;
                      }
                    }
                    presented_any = true;
                    last_present_wall = GetTickCount64();
                    target_presented = true;
                    handled_work_seq = req_wseq;
                    consecutive_errors = 0;
                  }
                  if (!at_cap) push_cached(ts_ms, ts_ms + fdur, std::move(gtex), std::move(bgra));
                }
              }
              if (!eos && req_dir < 0 && ts_ms >= req_ms - kWinScrubSlack && (req_prefetch || target_presented)) break;
              if (!eos && ((int)raw_times.size() >= max_keep_frames || (double)kept_bytes >= byte_cap) &&
                  (req_prefetch || target_presented)) {
                break;
              }
            }
          }

          if (eos) {
            hit_eos = true;
            IMFSample *tail = cur_sample ? cur_sample.Get() : pre_sample.Get();
            double tail_ms = cur_sample ? cur_pts_ms : pre_sample_ms;
            double tail_dur = cur_sample ? cur_dur_ms : pre_sample_dur;
            if (tail_ms >= 0.0) eos_last_pts_ms = tail_ms;
            bool need_tail_present = !req_prefetch && !target_presented;
            bool need_tail_cache = fill_window && tail && tail_ms >= 0.0 &&
                                   (raw_times.empty() || fabs(raw_times.back() - tail_ms) > kWinScrubSlack);
            if ((need_tail_present || need_tail_cache) && tail && tail_ms >= 0.0) {
              ComPtr<ID3D11Texture2D> gtex;
              std::vector<uint8_t> bgra;
              if (extract_any(tail, gtex, bgra)) {
                if (need_tail_present) {
                  post_frame(req_seq, req_ms, tail_ms, true, tw, th, gtex, bgra);
                  presented_any = true;
                  last_shown_pts_ms = tail_ms;
                  last_present_wall = GetTickCount64();
                  target_presented = true;
                  handled_work_seq = req_wseq;
                  consecutive_errors = 0;
                }
                if (need_tail_cache) {
                  // Ensure the true final video frame is cached (replacing the last slot if full) so audio-tail
                  // queries never mistakenly hit the penultimate frame.
                  bool at_cap = (int)raw_times.size() >= max_keep_frames || (double)kept_bytes >= byte_cap;
                  if (at_cap && !raw_times.empty()) {
                    if (!raw_gpu.empty()) {
                      kept_bytes -= (size_t)out_w * (size_t)out_h * 4u;
                      raw_gpu.pop_back();
                    } else if (!raw_frames.empty()) {
                      kept_bytes -= raw_frames.back().size();
                      raw_frames.pop_back();
                    }
                    raw_times.pop_back();
                    raw_ends.pop_back();
                  }
                  push_cached(tail_ms, tail_ms + (tail_dur > 0.0 ? tail_dur : measured_frame_ms), std::move(gtex),
                              std::move(bgra));
                }
              }
            }
            pre_sample.Reset();
            pre_sample_ms = -1.0;
            pre_sample_dur = 0.0;
            break;
          }
        }

        if (hit_error) {
          if (!handle_decode_error(req_seq, req_wseq, req_prefetch)) break;
          continue;
        }

        if (!stale()) {
          if (!raw_times.empty() && (!preempted || inflight_windows->load() == 0)) {
            auto frames = build_frames(raw_times, raw_ends, raw_frames, raw_gpu, out_w, out_h, to_ms, hit_eos,
                                       eos_last_pts_ms, keep_stride > 1);
            if (!preempted) {
              handled_work_seq = req_wseq;
              consecutive_errors = 0;
            }
            post_window(req_seq, std::move(frames), false, !preempted, req_prefetch);
          } else if (!preempted) {
            handled_work_seq = req_wseq;
            consecutive_errors = 0;
            if (!presented_any && !target_presented && !req_prefetch && !hit_eos) {
              post_window(req_seq, nullptr, true, true, false);
              break;
            }
            post_window(req_seq, nullptr, false, true, req_prefetch);
          }
        }
      }

      close_reader();
    }

    if (mf_init) MFShutdown();
    if (co_init) CoUninitialize();
  }
};

struct WinScrubWorkerArg {
  std::shared_ptr<WinScrubSession> session;
  HMODULE dll = NULL;
};

static void CALLBACK win_scrub_session_worker(PTP_CALLBACK_INSTANCE inst, void *arg) {
  auto *w = (WinScrubWorkerArg *)arg;
  std::shared_ptr<WinScrubSession> session = std::move(w->session);
  HMODULE dll = w->dll;
  delete w;
  session->run();
  if (session->cache) session->cache->release();
  session.reset();
  win_scrub_workers.fetch_sub(1);
  if (dll) FreeLibraryWhenCallbackReturns(inst, dll);
}

static void win_scrub_stop_session(WinPlayer *p) {
  if (!p) return;
  if (p->scrub_session) {
    p->scrub_session->request_stop();
    p->scrub_session.reset();
  }
}

static void win_scrub_on_device_lost(WinPlayer *p) {
  if (!p) return;
  win_scrub_stop_session(p);
  if (p->scrub_cancel) p->scrub_cancel->bump();
  p->scrub_frames.reset();
  p->scrub_decoding = false;
  p->scrub_prefetch_ms = -1.0;
  if (p->scrubbing) {
    p->scrub_served = false;
    if (p->scrub_last_ms >= 0.0) p->scrub_owed_ms = p->scrub_last_ms;
  }
}

static void win_scrub_reset(WinPlayer *p) {
  if (!p) return;
  win_scrub_stop_session(p);
  p->scrubbing = false;
  p->scrub_served = false;
  p->scrub_landing = false;
  p->scrub_decoding = false;
  p->scrub_unavailable = false;
  p->scrub_last_ms = -1.0;
  p->scrub_shown_ms = -1.0;
  p->scrub_frame_ms = -1.0;
  p->scrub_last_dir = 0;
  p->scrub_dir_seq = 0;
  p->scrub_prefetch_ms = -1.0;
  p->scrub_want_ms = -1.0;
  p->scrub_want_dir = 0;
  p->scrub_owed_ms = -1.0;
  p->scrub_target_seq = 0;
  p->scrub_presented_seq = 0;
  if (p->scrub_cancel) p->scrub_cancel->bump();
  p->scrub_frames.reset();
}

static int win_scrub_pick_frame(const WinPlayer *p, const std::shared_ptr<WinScrubFrames> &win, double ms,
                                bool require_exact, bool &exact_out) {
  exact_out = false;
  if (!p || !win) return -1;
  int idx = win->find_frame(ms);
  if (idx < 0) return -1;
  bool exact = win->is_exact_at(idx, ms);
  if (require_exact && !exact) return -1;
  double cand_ms = win->times[(size_t)idx];
  // Non-exact (sparse) candidates must pass player-thread monotonicity adjudication BEFORE Present so a
  // micro-move after an exact settle (e.g., 200 -> 210 over a sparse {160, 240} window) never flashes backward!
  if (!exact && !win_scrub_preview_monotonic(p, cand_ms)) return -1;
  exact_out = exact;
  return idx;
}

static bool win_scrub_show_from(View *v, const std::shared_ptr<WinScrubFrames> &win, double ms, bool *exact_out,
                                bool require_exact = false) {
  WinPlayer *p = v ? v->player : NULL;
  bool exact = false;
  int idx = win_scrub_pick_frame(p, win, ms, require_exact, exact);
  if (idx < 0) return false;
  bool ok = false;
  double prev_frame_ms = p->scrub_frame_ms;
  p->scrub_frame_ms = win->times[(size_t)idx];
  if ((size_t)idx < win->gpu_frames.size() && win->gpu_frames[(size_t)idx]) {
    ok = win_player_present_texture(v, win->width, win->height, win->gpu_frames[(size_t)idx].Get());
  } else if ((size_t)idx < win->frames.size()) {
    const auto &frame = win->frames[(size_t)idx];
    if (frame.size() == (size_t)win->width * (size_t)win->height * 4u) {
      ok = win_player_present_bgra(v, win->width, win->height, frame.data());
    }
  }
  if (!ok) {
    p->scrub_frame_ms = prev_frame_ms;
    return false;
  }
  if (exact_out) *exact_out = exact;
  if (exact) {
    p->scrub_served = true;
    p->scrub_owed_ms = -1.0;
    p->scrub_shown_ms = ms;
  } else {
    p->scrub_served = false;
    p->scrub_owed_ms = ms;
  }
  win_player_ask_frame();
  return true;
}

static bool win_scrub_show(View *v, double ms, std::shared_ptr<WinScrubFrames> *hit_out, bool *exact_out,
                           bool require_exact) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !p->scrub_frames) return false;
  // Pass 1: prefer an exact hit in either current or prev window before falling back to any sparse preview.
  if (win_scrub_show_from(v, p->scrub_frames, ms, exact_out, true)) {
    if (hit_out) *hit_out = p->scrub_frames;
    return true;
  }
  if (p->scrub_frames->prev && win_scrub_show_from(v, p->scrub_frames->prev, ms, exact_out, true)) {
    if (hit_out) *hit_out = p->scrub_frames->prev;
    return true;
  }
  if (require_exact) return false;
  // Pass 2: monotonic sparse preview hit (never flashes backward against last presented PTS).
  if (win_scrub_show_from(v, p->scrub_frames, ms, exact_out, false)) {
    if (hit_out) *hit_out = p->scrub_frames;
    return true;
  }
  if (p->scrub_frames->prev && win_scrub_show_from(v, p->scrub_frames->prev, ms, exact_out, false)) {
    if (hit_out) *hit_out = p->scrub_frames->prev;
    return true;
  }
  return false;
}

static double win_scrub_frame_ms_hint(const WinPlayer *p) {
  if (!p) return 1000.0 / 30.0;
  if (p->timing.each_ms > 4.0 && p->timing.each_ms < 250.0) return p->timing.each_ms;
  if (p->timing.pts_ms.size() >= 2) {
    double avg = (p->timing.pts_ms.back() - p->timing.pts_ms.front()) / (double)(p->timing.pts_ms.size() - 1);
    if (avg > 4.0 && avg < 250.0) return avg;
  }
  return 1000.0 / 30.0;
}

static void win_scrub_schedule(View *v, double ms, int dir, bool prefetch, bool settle) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !p->cache || p->scrub_unavailable || !v->ready || p->recovering) return;
  if (!p->scrub_cancel) p->scrub_cancel = std::make_shared<WinScrubCancel>();

  // Prefetch never bumps user scrub_target_seq and is deduplicated by scrub_prefetch_ms.
  uint64_t seq = prefetch ? p->scrub_target_seq : ++p->scrub_target_seq;
  if (prefetch) p->scrub_prefetch_ms = ms;
  else {
    p->scrub_decoding = true;
    p->scrub_prefetch_ms = -1.0;
  }
  p->scrub_want_ms = -1.0;
  p->scrub_want_dir = 0;

  if (!p->scrub_session) {
    auto session = std::make_shared<WinScrubSession>();
    session->vid = v->vid;
    session->player_gen = p->gen;
    session->scrub_gen = p->scrub_cancel->gen.load();
    session->dur_ms = v->dur;
    session->frame_ms_hint = win_scrub_frame_ms_hint(p);
    session->all_bytes.store(p->all_bytes);
    session->mime = v->mime;
    session->cache = p->cache;
    session->home = p->cache->home;
    session->cancel = p->scrub_cancel;
    if (!p->software_only) {
      IMFDXGIDeviceManager *mgr = win_player_get_dxgi_manager();
      ID3D11Device *dev = win_player_device();
      ID3D11DeviceContext *ctx = win_player_context();
      if (mgr && dev && ctx) {
        session->hw_mgr = mgr;
        session->hw_dev = dev;
        session->hw_ctx = ctx;
      }
    }
    session->set_target(ms, dir, seq, prefetch, p->place_w, p->place_h, p->scrub_frame_ms, settle);
    HMODULE dll = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&win_scrub_session_worker, &dll);
    p->cache->add_ref();
    win_scrub_workers.fetch_add(1);
    auto *warg = new WinScrubWorkerArg{session, dll};
    if (!TrySubmitThreadpoolCallback(win_scrub_session_worker, warg, NULL)) {
      delete warg;
      win_scrub_workers.fetch_sub(1);
      p->cache->release();
      if (dll) FreeLibrary(dll);
      if (!prefetch) p->scrub_decoding = false;
      return;
    }
    p->scrub_session = std::move(session);
  } else {
    p->scrub_session->all_bytes.store(p->all_bytes);
    p->scrub_session->set_target(ms, dir, seq, prefetch, p->place_w, p->place_h, p->scrub_frame_ms, settle);
  }
}

static void win_scrub_on(View *v, bool on, bool land_on_release) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p) return;
  if (on) {
    if (p->scrubbing) return;
    p->scrubbing = true;
    p->io_paused = false;
    p->scrub_last_ms = -1.0;
    p->scrub_frame_ms = -1.0;
    p->scrub_last_dir = 0;
    p->scrub_dir_seq = 0;
    p->scrub_prefetch_ms = -1.0;
    p->scrub_unavailable = false;
    p->scrub_target_seq = 0;
    p->scrub_presented_seq = 0;
    if (p->stream && p->cache) {
      EnterCriticalSection(&p->cache->mu);
      p->stream->allow_prefetch = false;
      LeaveCriticalSection(&p->cache->mu);
    }
    if (p->engine && !p->recovering && !p->seek_drive) p->engine->SetMuted(TRUE);
    return;
  }
  // Land where the scrub showed last or, when its last target was never shown, there (the engine was not asked).
  double final_ms = p->scrub_served ? p->scrub_shown_ms : p->scrub_owed_ms;
  p->scrub_owed_ms = -1.0;
  p->scrubbing = false;
  p->scrub_last_ms = -1.0;
  p->scrub_decoding = false;
  p->scrub_want_ms = -1.0;
  p->scrub_want_dir = 0;
  p->scrub_last_dir = 0;
  p->scrub_dir_seq = 0;
  p->scrub_prefetch_ms = -1.0;
  p->scrub_target_seq = 0;
  p->scrub_presented_seq = 0;
  win_scrub_stop_session(p);
  if (p->scrub_cancel) p->scrub_cancel->bump();
  p->scrub_frames.reset();
  if (p->engine && !p->recovering && !p->seek_drive) p->engine->SetMuted(p->muted_headless ? TRUE : FALSE);
  p->scrub_served = false;
  p->scrub_shown_ms = -1.0;
  p->scrub_frame_ms = -1.0;
  if (land_on_release && final_ms >= 0.0 && p->engine && v->ready && !p->recovering) {
    p->scrub_landing = true;
    p->has_pending_seek = true;
    p->pending_seek_ms = final_ms;
    p->pending_seek_near = false;
    if (!p->seeking) win_player_do_seek(v);
  }
  if (p->stream && p->cache) {
    bool notify_pf = false;
    EnterCriticalSection(&p->cache->mu);
    p->stream->allow_prefetch = v->ready != 0;
    if (p->stream->allow_prefetch && !p->recovering && !v->failed && !v->closed) {
      notify_pf = p->cache->prefetch_ahead_locked(p->stream.Get(), p->stream->pos);
    }
    LeaveCriticalSection(&p->cache->mu);
    if (notify_pf) p->cache->schedule_notify();
  }
  if (land_on_release) win_player_resume_if_paused(v);
}

static bool win_scrub_covers(const std::shared_ptr<WinScrubFrames> &win, double ms) {
  if (!win) return false;
  if (win->find_frame(ms) >= 0) return true;
  if (win->prev && win->prev->find_frame(ms) >= 0) return true;
  return false;
}

static bool win_scrub_to(View *v, double ms) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !p->scrubbing || p->recovering || !v->ready || p->scrub_unavailable) return false;
  if (!win_player_known_video(v) && (!p->engine || !p->engine->HasVideo())) return false;
  int dir = (p->scrub_last_ms < 0.0) ? 0
                                     : (ms < p->scrub_last_ms - kWinScrubSlack
                                            ? -1
                                            : (ms > p->scrub_last_ms + kWinScrubSlack ? 1 : 0));
  if (dir != 0 && p->scrub_last_dir != 0 && dir != p->scrub_last_dir) {
    // Direction reversed: invalidate any in-flight opposite-direction previews immediately.
    p->scrub_dir_seq = ++p->scrub_target_seq;
  }
  if (dir != 0) p->scrub_last_dir = dir;
  p->scrub_last_ms = ms;
  std::shared_ptr<WinScrubFrames> hit;
  bool hit_exact = false;
  if (win_scrub_show(v, ms, &hit, &hit_exact)) {
    // Always advance scrub_presented_seq on any visible cache hit (including sparse preview) so stale queued
    // exact frames from earlier drag positions can never overwrite the newer drag position.
    p->scrub_presented_seq = ++p->scrub_target_seq;
    p->scrub_decoding = false;
    p->has_pending_seek = false;
    if (p->scrub_session) p->scrub_session->note_cache_hit(ms, dir, p->scrub_target_seq, p->scrub_frame_ms);
    double span = hit->to_ms - hit->from_ms;
    double step = win_scrub_frame_ms_hint(p);
    bool prefetched = false;
    if (span > 0.0) {
      if (dir < 0 && hit->from_ms > kWinScrubSlack && ms < hit->from_ms + span * 0.5) {
        double next_ms = (std::max)(0.0, hit->from_ms - step);
        bool dup = p->scrub_prefetch_ms >= 0.0 && fabs(p->scrub_prefetch_ms - next_ms) <= kWinScrubSlack;
        if (!dup && !win_scrub_covers(p->scrub_frames, next_ms)) {
          win_scrub_schedule(v, next_ms, -1, true, false);
          prefetched = true;
        }
      } else if (dir > 0 && (v->dur <= 0.0 || hit->to_ms < v->dur - kWinScrubSlack) &&
                 ms > hit->to_ms - span * 0.5) {
        double next_ms = hit->to_ms;
        if (v->dur > 0.0 && next_ms > v->dur) next_ms = v->dur;
        bool dup = p->scrub_prefetch_ms >= 0.0 && fabs(p->scrub_prefetch_ms - next_ms) <= kWinScrubSlack;
        if (!dup && !win_scrub_covers(p->scrub_frames, next_ms)) {
          win_scrub_schedule(v, next_ms, 1, true, false);
          prefetched = true;
        }
      }
    }
    if (!hit_exact && !prefetched) {
      // Sparse hit already presented visually; schedule a 55 ms settle-to-exact decode if the cursor stops here.
      win_scrub_schedule(v, ms, 0, false, true);
    }
    return true;
  }
  p->scrub_served = false;
  win_scrub_schedule(v, ms, dir, false, false);
  return false;
}
