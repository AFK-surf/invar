// Real-time frame-accurate video scrubbing on Windows (op 9, NativeView::scrub), mirroring apple_scrub.h:
// each exact seek while scrubbing decodes a bounded window of frames in order on a background threadpool worker
// via IMFSourceReader (sharing WinMediaCache so bytes are never fetched twice), stores tight BGRA frames sized
// to the view's placed rect (capped at 256 MB / 360 frames), and presents hits directly to the player's swap chain
// on its thread without seeking IMFMediaEngine. Releasing the scrubber drops the cache immediately and hands
// off a single exact landing seek to IMFMediaEngine without flashing black. Included by win_player.h.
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
static constexpr double kWinScrubSlack = 0.5;
static constexpr int kWinScrubMaxFrames = 360;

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
  std::vector<double> times;
  std::vector<std::vector<uint8_t>> frames;

  size_t total_bytes() const {
    size_t total = 0;
    for (const auto &f : frames) total += f.size();
    return total;
  }

  // Binary search for the latest frame with times[i] <= ms + kWinScrubSlack.
  // Returns -1 when empty or outside [from_ms - kWinScrubSlack, to_ms).
  int find_frame(double ms) const {
    if (times.empty() || frames.size() != times.size()) return -1;
    if (ms < from_ms - kWinScrubSlack || ms >= to_ms) return -1;
    size_t lo = 0;
    size_t hi = times.size();
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (times[mid] <= ms + kWinScrubSlack) lo = mid + 1;
      else hi = mid;
    }
    if (lo == 0) return -1;
    return (int)(lo - 1);
  }
};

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

static bool win_player_present_bgra(View *v, int w, int h, const uint8_t *bgra) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !bgra || w <= 0 || h <= 0) return false;
  if (!win_player_layer_ok(v) || p->device_removed || p->layer_waiting || !p->visible || !p->has_layer() ||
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
    if (p->pic) p->pic->SetContent(NULL);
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

struct WinScrubPreviewMsg {
  int vid = 0;
  int player_gen = 0;
  int scrub_gen = 0;
  double target_ms = 0.0;
  double frame_ms = 0.0;
  int width = 0;
  int height = 0;
  std::vector<uint8_t> bgra;
};

struct WinScrubWindowMsg {
  int vid = 0;
  int player_gen = 0;
  int scrub_gen = 0;
  bool reader_failed = false;
  std::shared_ptr<WinScrubFrames> frames;
};

struct WinScrubJob {
  int vid = 0;
  int player_gen = 0;
  int scrub_gen = 0;
  double from_ms = 0.0;
  double to_ms = 0.0;
  double target_ms = 0.0;
  double dur_ms = 0.0;
  double place_w = 0.0;
  double place_h = 0.0;
  std::wstring mime;
  WinMediaCache *cache = NULL;
  std::shared_ptr<WinScrubCancel> cancel;
};

static bool win_scrub_show(View *v, double ms);
static void win_scrub_schedule(View *v, double ms, int dir);

static void win_scrub_preview_ui(void *arg) {
  WinScrubPreviewMsg *m = (WinScrubPreviewMsg *)arg;
  View *v = win_player_view(m->vid);
  if (v && !v->closed && !v->failed && v->kind == 1 && v->player) {
    WinPlayer *p = v->player;
    if (p->gen == m->player_gen && p->scrubbing && p->scrub_cancel &&
        p->scrub_cancel->gen.load() == m->scrub_gen && !p->scrub_served &&
        (p->scrub_last_ms < 0.0 || fabs(m->target_ms - p->scrub_last_ms) <= 200.0) &&
        m->width > 0 && m->height > 0 && m->bgra.size() == (size_t)m->width * (size_t)m->height * 4u) {
      if (win_player_present_bgra(v, m->width, m->height, m->bgra.data())) {
        p->scrub_served = true;
        p->scrub_owed_ms = -1.0;  // the release lands where this shows
        p->scrub_shown_ms = p->scrub_last_ms >= 0.0 ? p->scrub_last_ms : m->frame_ms;
        v->pos = p->scrub_shown_ms;
        v->ended = 0;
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
      p->scrub_decoding = false;
      if (p->scrubbing) {
        if (m->frames && !m->frames->times.empty()) {
          p->scrub_frames = std::move(m->frames);
          vlog("view %d: scrub frames %.0f-%.0f ms (%u at %dx%d)", v->vid, p->scrub_frames->from_ms,
               p->scrub_frames->to_ms, (unsigned)p->scrub_frames->times.size(), p->scrub_frames->width,
               p->scrub_frames->height);
        } else if (m->reader_failed) {
          p->scrub_unavailable = true;
        }
        double now = p->scrub_last_ms;
        if (now >= 0.0 && win_scrub_show(v, now)) {
          p->scrub_want_ms = -1.0;
          p->scrub_want_dir = 0;
          p->has_pending_seek = false;
          v->pos = now;
          v->ended = 0;
          win_player_stood(v);
        } else if (p->scrub_want_ms >= 0.0 && !p->scrub_unavailable) {
          double want = p->scrub_want_ms;
          int dir = p->scrub_want_dir;
          p->scrub_want_ms = -1.0;
          p->scrub_want_dir = 0;
          win_scrub_schedule(v, want, dir);
        }
        // No window holds the target and none is decoding it (no frame there, the reader failed, a decode could not
        // start): the engine is taken there after all.
        if (p->scrubbing && !p->scrub_decoding && p->scrub_owed_ms >= 0.0)
          win_player_seek_to(v, p->scrub_owed_ms, false);
      }
    }
  }
  delete m;
}

// Decode a window of video frames [from_ms, to_ms] on a background threadpool worker via IMFSourceReader.
// Never touches View* or WinPlayer* or any D3D11 device context.
static std::shared_ptr<WinScrubFrames> win_scrub_decode(const WinScrubJob &job, bool &reader_failed) {
  reader_failed = false;
  auto stale = [&]() -> bool {
    return !job.cancel || job.cancel->gen.load() != job.scrub_gen;
  };
  if (stale() || !job.cache || job.cache->wait_total() <= 0 || stale()) return nullptr;

  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  bool co_init = SUCCEEDED(co);

  std::shared_ptr<WinScrubFrames> result;
  {
    std::wstring url = win_player_url_for_mime(job.mime);
    ComPtr<WinByteStream> stream;
    ComPtr<IMFSourceReader> reader;

    auto open_reader = [&]() -> bool {
      stream.Attach(new WinByteStream(job.cache, job.mime, url));
      if (!job.cancel->attach(stream.Get(), job.scrub_gen)) {
        stream->Close();
        stream.Reset();
        return false;
      }
      ComPtr<IMFAttributes> attrs;
      if (FAILED(MFCreateAttributes(&attrs, 2))) return false;
      attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
      attrs->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, FALSE);
      if (FAILED(MFCreateSourceReaderFromByteStream(stream.Get(), attrs.Get(), &reader)) || !reader) return false;
      reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
      reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
      ComPtr<IMFMediaType> want;
      if (FAILED(MFCreateMediaType(&want)) || FAILED(want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
          FAILED(want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32)) ||
          FAILED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, want.Get()))) {
        reader.Reset();
        return false;
      }
      return true;
    };

    bool opened = open_reader();
    if (!opened) {
      if (!stale()) reader_failed = true;
    } else if (!stale()) {
      UINT32 fw = 0, fh = 0;
      INT32 def_stride = 0;
      int crop_x = 0, crop_y = 0, cw = 0, ch = 0, rot = 0, tw = 0, th = 0;

      auto refresh_type = [&]() -> bool {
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
        int rot_w = (rot == 90 || rot == 270) ? ch : cw;
        int rot_h = (rot == 90 || rot == 270) ? cw : ch;
        win_scrub_target_size(rot_w, rot_h, job.place_w, job.place_h, tw, th);
        return tw > 0 && th > 0;
      };

      auto extract_sample = [&](IMFSample *sample, std::vector<uint8_t> &bgra) -> bool {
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

      if (!refresh_type()) {
        if (!stale()) reader_failed = true;
      } else {
        LONGLONG from_hns = job.from_ms > 0.0 ? (LONGLONG)llround(job.from_ms * 10000.0) : 0;
        if (from_hns > 0) {
          PROPVARIANT var;
          PropVariantInit(&var);
          var.vt = VT_I8;
          var.hVal.QuadPart = from_hns;
          reader->SetCurrentPosition(GUID_NULL, var);
          PropVariantClear(&var);
        }

        std::vector<double> raw_times;
        std::vector<std::vector<uint8_t>> raw_frames;
        int out_w = tw;
        int out_h = th;
        size_t kept_bytes = 0;
        double last_frame_dur_ms = 0.0;
        bool hit_eos = false;
        bool gave_up = false;
        bool preview_sent = false;

        ComPtr<IMFSample> pre_sample;
        double pre_sample_ms = -1.0;

        auto send_preview = [&](double fms, int pw, int ph, const std::vector<uint8_t> &bgra) {
          if (preview_sent || stale() || pw <= 0 || ph <= 0 || bgra.size() != (size_t)pw * (size_t)ph * 4u) return;
          preview_sent = true;
          WinScrubPreviewMsg *pm = new WinScrubPreviewMsg();
          pm->vid = job.vid;
          pm->player_gen = job.player_gen;
          pm->scrub_gen = job.scrub_gen;
          pm->target_ms = job.target_ms;
          pm->frame_ms = fms;
          pm->width = pw;
          pm->height = ph;
          pm->bgra = bgra;
          if (!win_player_post(job.cache->home, win_scrub_preview_ui, pm)) delete pm;
        };

        auto push_frame = [&](double fms, std::vector<uint8_t> &&bgra) {
          if (raw_frames.empty()) {
            out_w = tw;
            out_h = th;
          }
          kept_bytes += bgra.size();
          raw_times.push_back(fms);
          raw_frames.push_back(std::move(bgra));
        };

        for (int reads = 0; reads < 4000; ++reads) {
          if (stale()) {
            gave_up = true;
            break;
          }
          DWORD flags = 0;
          LONGLONG ts = 0;
          ComPtr<IMFSample> sample;
          HRESULT hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &ts, &sample);
          if (stale()) {
            gave_up = true;
            break;
          }
          if (FAILED(hr)) break;
          if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            if (!refresh_type()) break;
            pre_sample.Reset();
            pre_sample_ms = -1.0;
            if (raw_frames.empty()) {
              out_w = tw;
              out_h = th;
            } else if (tw != out_w || th != out_h) {
              break;
            }
          }
          if (sample) {
            double ts_ms = (double)ts / 10000.0;
            LONGLONG sdur = 0;
            sample->GetSampleDuration(&sdur);
            double frame_dur_ms = sdur > 0 ? (double)sdur / 10000.0 : 0.0;

            if (ts_ms < job.from_ms - kWinScrubSlack) {
              pre_sample = sample;
              pre_sample_ms = ts_ms;
            } else {
              if (pre_sample) {
                if (ts_ms > job.from_ms + kWinScrubSlack) {
                  std::vector<uint8_t> pre_bgra;
                  if (extract_sample(pre_sample.Get(), pre_bgra)) {
                    push_frame(pre_sample_ms, std::move(pre_bgra));
                  }
                }
                pre_sample.Reset();
                pre_sample_ms = -1.0;
              }

              if (ts_ms > job.to_ms) {
                if (!preview_sent && job.target_ms >= 0.0 && !raw_frames.empty()) {
                  send_preview(raw_times.back(), out_w, out_h, raw_frames.back());
                }
                break;
              }

              std::vector<uint8_t> bgra;
              if (extract_sample(sample.Get(), bgra)) {
                if (!preview_sent && job.target_ms >= 0.0) {
                  if (ts_ms <= job.target_ms + kWinScrubSlack &&
                      (ts_ms + frame_dur_ms >= job.target_ms - kWinScrubSlack ||
                       ts_ms >= job.target_ms - kWinScrubSlack)) {
                    send_preview(ts_ms, tw, th, bgra);
                  } else if (ts_ms > job.target_ms + kWinScrubSlack) {
                    if (!raw_frames.empty()) send_preview(raw_times.back(), out_w, out_h, raw_frames.back());
                    else send_preview(ts_ms, tw, th, bgra);
                  }
                }
                push_frame(ts_ms, std::move(bgra));
                if (frame_dur_ms > 0.0) last_frame_dur_ms = frame_dur_ms;
                if ((int)raw_frames.size() >= kWinScrubMaxFrames || (double)kept_bytes >= kWinScrubKeep) break;
              }
            }
          }
          if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            hit_eos = true;
            if (raw_frames.empty() && pre_sample) {
              std::vector<uint8_t> pre_bgra;
              if (extract_sample(pre_sample.Get(), pre_bgra)) {
                push_frame(pre_sample_ms, std::move(pre_bgra));
                if (!preview_sent && job.target_ms >= 0.0) {
                  send_preview(raw_times.back(), out_w, out_h, raw_frames.back());
                }
              }
              pre_sample.Reset();
              pre_sample_ms = -1.0;
            }
            break;
          }
        }

        if (!gave_up && !stale()) {
          if (raw_times.empty()) {
            reader_failed = true;
          } else {
            std::vector<size_t> order(raw_times.size());
            for (size_t i = 0; i < order.size(); ++i) order[i] = i;
            std::sort(order.begin(), order.end(),
                      [&](size_t a, size_t b) { return raw_times[a] < raw_times[b]; });

            auto out = std::make_shared<WinScrubFrames>();
            out->width = out_w;
            out->height = out_h;
            out->times.reserve(order.size());
            out->frames.reserve(order.size());
            for (size_t idx : order) {
              out->times.push_back(raw_times[idx]);
              out->frames.push_back(std::move(raw_frames[idx]));
            }
            out->from_ms = out->times.front();
            double last = out->times.back();
            double step = out->times.size() > 1 ? (last - out->times[out->times.size() - 2])
                                                : (last_frame_dur_ms > 0.0 ? last_frame_dur_ms : 1000.0 / 60.0);
            if (!(step > 0.0)) step = 1000.0 / 60.0;
            if (hit_eos && job.dur_ms > last) {
              out->to_ms = (std::max)(last + step, job.dur_ms + kWinScrubSlack);
            } else if (hit_eos) {
              out->to_ms = last + step + kWinScrubSlack;
            } else {
              out->to_ms = (std::min)(job.to_ms, last + step);
              if (out->to_ms <= out->from_ms) out->to_ms = last + step;
            }
            result = std::move(out);
          }
        }
      }
    }

    if (stream) {
      job.cancel->detach(stream.Get());
      stream->Close();
    }
  }

  if (co_init) CoUninitialize();
  return result;
}

static void CALLBACK win_scrub_worker(PTP_CALLBACK_INSTANCE, void *arg) {
  WinScrubJob *job = (WinScrubJob *)arg;
  bool reader_failed = false;
  std::shared_ptr<WinScrubFrames> frames = win_scrub_decode(*job, reader_failed);
  std::shared_ptr<WinPlayerThread> home;
  if (job->cache) {
    home = job->cache->home;
    job->cache->release();
  }

  WinScrubWindowMsg *msg = new WinScrubWindowMsg();
  msg->vid = job->vid;
  msg->player_gen = job->player_gen;
  msg->scrub_gen = job->scrub_gen;
  msg->reader_failed = reader_failed;
  msg->frames = std::move(frames);
  delete job;

  if (!win_player_post(home, win_scrub_window_ui, msg)) delete msg;
}

static void win_scrub_reset(WinPlayer *p) {
  if (!p) return;
  p->scrubbing = false;
  p->scrub_served = false;
  p->scrub_landing = false;
  p->scrub_decoding = false;
  p->scrub_unavailable = false;
  p->scrub_last_ms = -1.0;
  p->scrub_shown_ms = -1.0;
  p->scrub_want_ms = -1.0;
  p->scrub_want_dir = 0;
  p->scrub_owed_ms = -1.0;
  if (p->scrub_cancel) p->scrub_cancel->bump();
  p->scrub_frames.reset();
}

static bool win_scrub_show(View *v, double ms) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !p->scrub_frames) return false;
  int idx = p->scrub_frames->find_frame(ms);
  if (idx < 0) return false;
  const auto &frame = p->scrub_frames->frames[(size_t)idx];
  if (frame.size() != (size_t)p->scrub_frames->width * (size_t)p->scrub_frames->height * 4u) return false;
  if (!win_player_present_bgra(v, p->scrub_frames->width, p->scrub_frames->height, frame.data())) return false;
  p->scrub_served = true;
  p->scrub_owed_ms = -1.0;
  p->scrub_shown_ms = ms;
  win_player_ask_frame();
  return true;
}

static void win_scrub_schedule(View *v, double ms, int dir) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !p->cache || p->scrub_unavailable || !v->ready || p->recovering) return;
  if (p->scrub_decoding) {
    p->scrub_want_ms = ms;
    p->scrub_want_dir = dir;
    return;
  }
  if (!p->scrub_cancel) p->scrub_cancel = std::make_shared<WinScrubCancel>();
  int vw = v->vw > 0 ? v->vw : 640;
  int vh = v->vh > 0 ? v->vh : 360;
  int tw = 0, th = 0;
  win_scrub_target_size(vw, vh, p->place_w, p->place_h, tw, th);
  if (tw <= 0 || th <= 0) return;

  double frame_ms = 1000.0 / 60.0;
  double bytes_per_frame = (double)tw * (double)th * 4.0;
  double max_frames = p->all_bytes ? (double)kWinScrubMaxFrames : 60.0;
  double count_cap = bytes_per_frame > 0.0 ? floor(kWinScrubKeep / bytes_per_frame) : max_frames;
  double count = (std::min)(max_frames, (std::max)(2.0, count_cap));
  double span_ms = count * frame_ms;
  double margin_ms = (std::max)(100.0, 2.0 * frame_ms);

  double from_ms = 0.0;
  double to_ms = 0.0;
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
  if (v->dur > 0.0) {
    if (to_ms > v->dur) to_ms = v->dur;
    if (from_ms > v->dur) from_ms = v->dur;
  }
  if (to_ms < from_ms + margin_ms) {
    to_ms = v->dur > 0.0 ? (std::min)(v->dur, from_ms + margin_ms) : (from_ms + margin_ms);
  }

  p->scrub_decoding = true;
  p->scrub_want_ms = -1.0;
  p->scrub_want_dir = 0;
  int sgen = p->scrub_cancel->gen.load();
  p->cache->add_ref();

  WinScrubJob *job = new WinScrubJob();
  job->vid = v->vid;
  job->player_gen = p->gen;
  job->scrub_gen = sgen;
  job->from_ms = from_ms;
  job->to_ms = to_ms;
  job->target_ms = ms;
  job->dur_ms = v->dur;
  job->place_w = p->place_w;
  job->place_h = p->place_h;
  job->mime = v->mime;
  job->cache = p->cache;
  job->cancel = p->scrub_cancel;

  if (!TrySubmitThreadpoolCallback(win_scrub_worker, job, NULL)) {
    p->scrub_decoding = false;
    p->cache->release();
    delete job;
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
    p->scrub_unavailable = false;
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
  if (p->scrub_cancel) p->scrub_cancel->bump();
  p->scrub_frames.reset();
  if (p->engine && !p->recovering && !p->seek_drive) p->engine->SetMuted(p->muted_headless ? TRUE : FALSE);
  p->scrub_served = false;
  p->scrub_shown_ms = -1.0;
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

static bool win_scrub_to(View *v, double ms) {
  WinPlayer *p = v ? v->player : NULL;
  if (!p || !p->scrubbing || p->recovering || !v->ready || p->scrub_unavailable) return false;
  if (!win_player_known_video(v) && (!p->engine || !p->engine->HasVideo())) return false;
  int dir = (p->scrub_last_ms < 0.0) ? 0
                                     : (ms < p->scrub_last_ms - kWinScrubSlack
                                            ? -1
                                            : (ms > p->scrub_last_ms + kWinScrubSlack ? 1 : 0));
  p->scrub_last_ms = ms;
  if (win_scrub_show(v, ms)) {
    p->has_pending_seek = false;
    auto f = p->scrub_frames;
    double span = f->to_ms - f->from_ms;
    if (span > 0.0 && !p->scrub_decoding) {
      if (dir < 0 && f->from_ms > kWinScrubSlack && ms < f->from_ms + span / 3.0) {
        win_scrub_schedule(v, ms, -1);
      } else if (dir > 0 && (v->dur <= 0.0 || f->to_ms < v->dur - kWinScrubSlack) && ms > f->to_ms - span / 3.0) {
        win_scrub_schedule(v, ms, 1);
      }
    }
    return true;
  }
  p->scrub_served = false;
  win_scrub_schedule(v, ms, dir);
  return false;
}
