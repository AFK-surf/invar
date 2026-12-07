// Shared pure-C microphone DSP and thread-safe snapshot state (macOS, iOS, Linux, Windows, Android).
// Caller synchronizes all calls with a platform mutex / lock (zero platform lock headers here).
// Computes DC-blocked RMS, peak, and 1..16 contiguous log-spaced FFT energy bands (85 Hz .. 6400 Hz)
// over a 512-sample Hann-windowed ring buffer with 60 Hz wake throttling.
#pragma once

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef MB_MIC_MAX_BANDS
#define MB_MIC_MAX_BANDS 16
#endif

#ifndef MB_MIC_WIN
#define MB_MIC_WIN 512
#endif

#ifndef MB_MIC_HOP
#define MB_MIC_HOP 256
#endif

#ifndef MB_MIC_PCM_RATE
#define MB_MIC_PCM_RATE 16000
#endif

#ifndef MB_MIC_PCM_CAP
#define MB_MIC_PCM_CAP 16000
#endif

enum {
  MB_MIC_STATE_IDLE = 0,
  MB_MIC_STATE_STARTING = 1,
  MB_MIC_STATE_ACTIVE = 2,
  MB_MIC_STATE_DENIED = 3,
  MB_MIC_STATE_UNAVAILABLE = 4,
  MB_MIC_STATE_ERROR = 5,
};

typedef struct MBMicDSP {
  int32_t state;
  int32_t bands;
  uint32_t seq;
  int32_t wake_pending;
  double sample_rate;
  double last_wake_ms;
  double rms;
  double peak;
  double band_vals[MB_MIC_MAX_BANDS];
  int32_t band_lo[MB_MIC_MAX_BANDS];
  int32_t band_hi[MB_MIC_MAX_BANDS];
  double hann[MB_MIC_WIN];
  double fft_norm;
  float ring[MB_MIC_WIN];
  int32_t write_pos;
  int32_t filled;
  int32_t since_eval;
  double dc_prev_x;
  double dc_prev_y;
  int16_t pcm_ring[MB_MIC_PCM_CAP];
  int32_t pcm_read_pos;
  int32_t pcm_write_pos;
  int32_t pcm_count;
  double pcm_phase;
  double pcm_prev_y;
  int32_t pcm_has_prev;
  double pcm_lp_rate;
  double pcm_lp1_b0, pcm_lp1_b1, pcm_lp1_b2, pcm_lp1_a1, pcm_lp1_a2;
  double pcm_lp2_b0, pcm_lp2_b1, pcm_lp2_b2, pcm_lp2_a1, pcm_lp2_a2;
  double pcm_lp1_x1, pcm_lp1_x2, pcm_lp1_y1, pcm_lp1_y2;
  double pcm_lp2_x1, pcm_lp2_x2, pcm_lp2_y1, pcm_lp2_y2;
} MBMicDSP;

static inline double mb_mic_clamp01(double v) {
  if (!(v > 0.0)) return 0.0;
  return v > 1.0 ? 1.0 : v;
}

static inline int32_t mb_mic_clamp_bands(int32_t bands) {
  if (bands < 1) return 1;
  if (bands > MB_MIC_MAX_BANDS) return MB_MIC_MAX_BANDS;
  return bands;
}

static inline void mb_mic_dsp_recompute_bands(MBMicDSP *d) {
  double sr = d->sample_rate;
  if (!(sr >= 8000.0 && sr <= 192000.0)) sr = 48000.0;
  d->sample_rate = sr;
  double f_min = 85.0;
  double f_max = 6400.0;
  double nyquist_cap = sr * 0.45;
  if (f_max > nyquist_cap) f_max = nyquist_cap;
  if (f_min > f_max * 0.5) f_min = f_max * 0.5;
  int32_t nb = mb_mic_clamp_bands(d->bands);
  d->bands = nb;
  int32_t max_bin = MB_MIC_WIN / 2 - 1;
  double ratio = f_max / f_min;
  double bin_hz = sr / (double)MB_MIC_WIN;
  int32_t prev_hi = 0;
  for (int32_t k = 0; k < nb; k++) {
    int32_t rem = nb - 1 - k;
    int32_t b0 = (k == 0) ? 1 : (prev_hi + 1);
    if (b0 > max_bin - rem) b0 = max_bin - rem;
    if (b0 < 1) b0 = 1;
    double f1 = f_min * pow(ratio, (double)(k + 1) / (double)nb);
    int32_t b1 = (int32_t)floor(f1 / bin_hz + 0.5);
    if (b1 < b0) b1 = b0;
    if (b1 > max_bin - rem) b1 = max_bin - rem;
    d->band_lo[k] = b0;
    d->band_hi[k] = b1;
    prev_hi = b1;
  }
}

static inline void mb_mic_dsp_init(MBMicDSP *d, int32_t bands, double sample_rate) {
  uint32_t prev_seq = d->seq;
  memset(d, 0, sizeof(*d));
  d->seq = prev_seq;
  d->state = MB_MIC_STATE_IDLE;
  d->bands = mb_mic_clamp_bands(bands);
  d->sample_rate = (sample_rate >= 8000.0 && sample_rate <= 192000.0) ? sample_rate : 48000.0;
  const double pi = 3.14159265358979323846;
  double sum_w2 = 0.0;
  for (int32_t i = 0; i < MB_MIC_WIN; i++) {
    double w = 0.5 * (1.0 - cos((2.0 * pi * (double)i) / (double)(MB_MIC_WIN - 1)));
    d->hann[i] = w;
    sum_w2 += w * w;
  }
  // Parseval normalization: a full-scale sine A=1.0 anywhere inside a band sums to ~1.0.
  d->fft_norm = 0.5 * sqrt((double)MB_MIC_WIN * sum_w2);
  if (!(d->fft_norm > 1e-6)) d->fft_norm = (double)MB_MIC_WIN * 0.25;
  mb_mic_dsp_recompute_bands(d);
}

static inline void mb_mic_dsp_set_state(MBMicDSP *d, int32_t state) {
  if (state < MB_MIC_STATE_IDLE || state > MB_MIC_STATE_ERROR) state = MB_MIC_STATE_ERROR;
  if (d->bands < 1 || d->bands > MB_MIC_MAX_BANDS) {
    mb_mic_dsp_init(d, 8, 48000.0);
  }
  d->state = state;
  if (state != MB_MIC_STATE_ACTIVE) {
    d->rms = 0.0;
    d->peak = 0.0;
    for (int32_t k = 0; k < MB_MIC_MAX_BANDS; k++) d->band_vals[k] = 0.0;
    d->filled = 0;
    d->write_pos = 0;
    d->since_eval = 0;
    d->dc_prev_x = 0.0;
    d->dc_prev_y = 0.0;
    d->pcm_read_pos = 0;
    d->pcm_write_pos = 0;
    d->pcm_count = 0;
    d->pcm_phase = 0.0;
    d->pcm_prev_y = 0.0;
    d->pcm_has_prev = 0;
    d->pcm_lp1_x1 = 0.0; d->pcm_lp1_x2 = 0.0; d->pcm_lp1_y1 = 0.0; d->pcm_lp1_y2 = 0.0;
    d->pcm_lp2_x1 = 0.0; d->pcm_lp2_x2 = 0.0; d->pcm_lp2_y1 = 0.0; d->pcm_lp2_y2 = 0.0;
  }
  d->seq += 1;
  d->wake_pending = 1;
}

static inline void mb_mic_fft_512(double *re, double *im) {
  const int32_t n = MB_MIC_WIN;
  const double pi = 3.14159265358979323846;
  for (int32_t i = 1, j = 0; i < n; i++) {
    int32_t bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) {
      double tr = re[i]; re[i] = re[j]; re[j] = tr;
      double ti = im[i]; im[i] = im[j]; im[j] = ti;
    }
  }
  for (int32_t len = 2; len <= n; len <<= 1) {
    double ang = -2.0 * pi / (double)len;
    double wlen_r = cos(ang);
    double wlen_i = sin(ang);
    int32_t half = len >> 1;
    for (int32_t i = 0; i < n; i += len) {
      double wr = 1.0, wi = 0.0;
      for (int32_t j = 0; j < half; j++) {
        int32_t u = i + j;
        int32_t v = u + half;
        double vr = re[v] * wr - im[v] * wi;
        double vi = re[v] * wi + im[v] * wr;
        re[v] = re[u] - vr;
        im[v] = im[u] - vi;
        re[u] += vr;
        im[u] += vi;
        double nwr = wr * wlen_r - wi * wlen_i;
        wi = wr * wlen_i + wi * wlen_r;
        wr = nwr;
      }
    }
  }
}

static inline void mb_mic_dsp_eval(MBMicDSP *d) {
  int32_t n = d->filled < MB_MIC_WIN ? d->filled : MB_MIC_WIN;
  if (n <= 0) {
    d->rms = 0.0;
    d->peak = 0.0;
    for (int32_t k = 0; k < d->bands; k++) d->band_vals[k] = 0.0;
    return;
  }
  double re[MB_MIC_WIN];
  double im[MB_MIC_WIN];
  int32_t start = (d->write_pos - n + MB_MIC_WIN) % MB_MIC_WIN;
  double sum_sq = 0.0;
  double peak = 0.0;
  for (int32_t i = 0; i < n; i++) {
    double s = (double)d->ring[(start + i) % MB_MIC_WIN];
    sum_sq += s * s;
    double a = s < 0.0 ? -s : s;
    if (a > peak) peak = a;
    re[i] = s * d->hann[i];
    im[i] = 0.0;
  }
  for (int32_t i = n; i < MB_MIC_WIN; i++) {
    re[i] = 0.0;
    im[i] = 0.0;
  }
  d->rms = mb_mic_clamp01(sqrt(sum_sq / (double)n));
  d->peak = mb_mic_clamp01(peak);

  mb_mic_fft_512(re, im);

  double norm = d->fft_norm;
  for (int32_t k = 0; k < d->bands; k++) {
    int32_t b0 = d->band_lo[k];
    int32_t b1 = d->band_hi[k];
    double e = 0.0;
    for (int32_t b = b0; b <= b1; b++) {
      e += re[b] * re[b] + im[b] * im[b];
    }
    d->band_vals[k] = mb_mic_clamp01(e > 0.0 ? sqrt(e) / norm : 0.0);
  }
  d->seq += 1;
}

static inline void mb_mic_biquad_lpf(double sr, double fc, double q,
                                     double *b0, double *b1, double *b2, double *a1, double *a2) {
  const double pi = 3.14159265358979323846;
  double w0 = 2.0 * pi * fc / sr;
  double cw = cos(w0);
  double sw = sin(w0);
  double alpha = sw / (2.0 * q);
  double a0 = 1.0 + alpha;
  *b0 = ((1.0 - cw) * 0.5) / a0;
  *b1 = (1.0 - cw) / a0;
  *b2 = ((1.0 - cw) * 0.5) / a0;
  *a1 = (-2.0 * cw) / a0;
  *a2 = (1.0 - alpha) / a0;
}

static inline void mb_mic_dsp_push_pcm16_sample(MBMicDSP *d, double y) {
  double sr = d->sample_rate;
  if (!(sr >= 8000.0 && sr <= 192000.0)) sr = 48000.0;
  double fy = y;
  if (sr > (double)MB_MIC_PCM_RATE) {
    if (d->pcm_lp_rate != sr) {
      double fc = 6500.0;
      if (fc > sr * 0.45) fc = sr * 0.45;
      mb_mic_biquad_lpf(sr, fc, 0.541196100146197,
                        &d->pcm_lp1_b0, &d->pcm_lp1_b1, &d->pcm_lp1_b2, &d->pcm_lp1_a1, &d->pcm_lp1_a2);
      mb_mic_biquad_lpf(sr, fc, 1.3065629648763766,
                        &d->pcm_lp2_b0, &d->pcm_lp2_b1, &d->pcm_lp2_b2, &d->pcm_lp2_a1, &d->pcm_lp2_a2);
      d->pcm_lp_rate = sr;
    }
    double y1 = d->pcm_lp1_b0 * fy + d->pcm_lp1_b1 * d->pcm_lp1_x1 + d->pcm_lp1_b2 * d->pcm_lp1_x2
                - d->pcm_lp1_a1 * d->pcm_lp1_y1 - d->pcm_lp1_a2 * d->pcm_lp1_y2;
    d->pcm_lp1_x2 = d->pcm_lp1_x1; d->pcm_lp1_x1 = fy;
    d->pcm_lp1_y2 = d->pcm_lp1_y1; d->pcm_lp1_y1 = y1;
    double y2 = d->pcm_lp2_b0 * y1 + d->pcm_lp2_b1 * d->pcm_lp2_x1 + d->pcm_lp2_b2 * d->pcm_lp2_x2
                - d->pcm_lp2_a1 * d->pcm_lp2_y1 - d->pcm_lp2_a2 * d->pcm_lp2_y2;
    d->pcm_lp2_x2 = d->pcm_lp2_x1; d->pcm_lp2_x1 = y1;
    d->pcm_lp2_y2 = d->pcm_lp2_y1; d->pcm_lp2_y1 = y2;
    fy = y2;
  }
  double step = (double)MB_MIC_PCM_RATE / sr;
  if (!d->pcm_has_prev) {
    d->pcm_prev_y = fy;
    d->pcm_has_prev = 1;
    d->pcm_phase = 0.0;
  }
  d->pcm_phase += step;
  while (d->pcm_phase >= 1.0) {
    d->pcm_phase -= 1.0;
    double frac = step > 0.0 ? (1.0 - d->pcm_phase / step) : 1.0;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    double s = d->pcm_prev_y + (fy - d->pcm_prev_y) * frac;
    if (s > 1.0) s = 1.0;
    if (s < -1.0) s = -1.0;
    int32_t q = (int32_t)floor(s * 32767.0 + 0.5);
    if (q > 32767) q = 32767;
    if (q < -32768) q = -32768;
    if (d->pcm_count >= MB_MIC_PCM_CAP) {
      d->pcm_read_pos = (d->pcm_read_pos + 1) % MB_MIC_PCM_CAP;
      d->pcm_count = MB_MIC_PCM_CAP - 1;
    }
    d->pcm_ring[d->pcm_write_pos] = (int16_t)q;
    d->pcm_write_pos = (d->pcm_write_pos + 1) % MB_MIC_PCM_CAP;
    d->pcm_count += 1;
  }
  d->pcm_prev_y = fy;
}

static inline int32_t mb_mic_dsp_push_sample(MBMicDSP *d, double raw) {
  if (!(raw == raw)) raw = 0.0;
  if (raw > 4.0) raw = 4.0;
  if (raw < -4.0) raw = -4.0;
  // 1st-order DC blocker (R = 0.995 -> ~38 Hz -3dB at 48 kHz, rejects hardware DC bias)
  double y = raw - d->dc_prev_x + 0.995 * d->dc_prev_y;
  d->dc_prev_x = raw;
  d->dc_prev_y = y;
  mb_mic_dsp_push_pcm16_sample(d, y);
  d->ring[d->write_pos] = (float)y;
  d->write_pos = (d->write_pos + 1) % MB_MIC_WIN;
  if (d->filled < MB_MIC_WIN) d->filled += 1;
  d->since_eval += 1;
  if (d->since_eval >= MB_MIC_HOP) {
    d->since_eval = 0;
    mb_mic_dsp_eval(d);
    return 1;
  }
  return 0;
}

static inline int32_t mb_mic_dsp_maybe_wake(MBMicDSP *d, int32_t evaluated, double now_ms) {
  if (!evaluated) return 0;
  if (d->last_wake_ms <= 0.0 || (now_ms - d->last_wake_ms) >= 15.0 || now_ms < d->last_wake_ms) {
    d->last_wake_ms = now_ms;
    d->wake_pending = 1;
    return 1;
  }
  return 0;
}

static inline int32_t mb_mic_dsp_push_f32(
    MBMicDSP *d,
    const float *samples,
    int32_t frames,
    int32_t channels,
    double sample_rate,
    double now_ms) {
  if (!d || !samples || frames <= 0) return 0;
  if (d->bands < 1 || d->bands > MB_MIC_MAX_BANDS) mb_mic_dsp_init(d, 8, sample_rate);
  if (sample_rate >= 8000.0 && sample_rate <= 192000.0 && fabs(sample_rate - d->sample_rate) > 1.0) {
    d->sample_rate = sample_rate;
    mb_mic_dsp_recompute_bands(d);
  }
  int32_t ch = channels > 1 ? channels : 1;
  int32_t evals = 0;
  for (int32_t i = 0; i < frames; i++) {
    double v = 0.0;
    if (ch == 1) {
      v = (double)samples[i];
    } else {
      const float *p = samples + (size_t)i * (size_t)ch;
      for (int32_t c = 0; c < ch; c++) v += (double)p[c];
      v /= (double)ch;
    }
    evals += mb_mic_dsp_push_sample(d, v);
  }
  return mb_mic_dsp_maybe_wake(d, evals > 0, now_ms);
}

static inline int32_t mb_mic_dsp_push_i16(
    MBMicDSP *d,
    const int16_t *samples,
    int32_t frames,
    int32_t channels,
    double sample_rate,
    double now_ms) {
  if (!d || !samples || frames <= 0) return 0;
  if (d->bands < 1 || d->bands > MB_MIC_MAX_BANDS) mb_mic_dsp_init(d, 8, sample_rate);
  if (sample_rate >= 8000.0 && sample_rate <= 192000.0 && fabs(sample_rate - d->sample_rate) > 1.0) {
    d->sample_rate = sample_rate;
    mb_mic_dsp_recompute_bands(d);
  }
  int32_t ch = channels > 1 ? channels : 1;
  int32_t evals = 0;
  const double inv = 1.0 / 32768.0;
  for (int32_t i = 0; i < frames; i++) {
    double v = 0.0;
    if (ch == 1) {
      v = (double)samples[i] * inv;
    } else {
      const int16_t *p = samples + (size_t)i * (size_t)ch;
      for (int32_t c = 0; c < ch; c++) v += (double)p[c];
      v = (v / (double)ch) * inv;
    }
    evals += mb_mic_dsp_push_sample(d, v);
  }
  return mb_mic_dsp_maybe_wake(d, evals > 0, now_ms);
}

static inline int32_t mb_mic_dsp_take_notify(MBMicDSP *d, int32_t *out_state, int32_t *out_seq) {
  if (!d || !d->wake_pending) return 0;
  d->wake_pending = 0;
  if (out_state) *out_state = d->state;
  if (out_seq) *out_seq = (int32_t)(d->seq & 0x7FFFFFFFu);
  return 1;
}

static inline int32_t mb_mic_dsp_read(const MBMicDSP *d, double *out, int32_t max_len) {
  if (!d || !out || max_len < 4) return 0;
  int32_t nb = d->bands;
  if (nb < 1 || nb > MB_MIC_MAX_BANDS) nb = 0;
  int32_t avail = max_len - 4;
  if (nb > avail) nb = avail;
  out[0] = (double)d->state;
  out[1] = (double)(d->seq & 0x7FFFFFFFu);
  out[2] = d->rms;
  out[3] = d->peak;
  for (int32_t k = 0; k < nb; k++) {
    out[4 + k] = d->band_vals[k];
  }
  return 4 + nb;
}

static inline int32_t mb_mic_dsp_read_pcm16(MBMicDSP *d, uint8_t *out, int32_t max_bytes) {
  if (!d || !out || max_bytes < 2 || d->pcm_count <= 0) return 0;
  int32_t max_samples = max_bytes / 2;
  int32_t n = d->pcm_count < max_samples ? d->pcm_count : max_samples;
  for (int32_t i = 0; i < n; i++) {
    uint16_t u = (uint16_t)d->pcm_ring[d->pcm_read_pos];
    d->pcm_read_pos = (d->pcm_read_pos + 1) % MB_MIC_PCM_CAP;
    out[i * 2] = (uint8_t)(u & 0xFFu);
    out[i * 2 + 1] = (uint8_t)((u >> 8) & 0xFFu);
  }
  d->pcm_count -= n;
  return n * 2;
}
