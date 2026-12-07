// Standalone pure-C unit tests for shared microphone DSP (`mic_dsp.h`):
// silence, DC rejection, low-vs-high sine frequency band separation, clipping clamp,
// f32/i16 parity, state transitions, and 60 Hz wake throttling.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "mic_dsp.h"

static int g_failed = 0;

#define CHECK(cond, msg)                                                           \
  do {                                                                             \
    if (!(cond)) {                                                                 \
      fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));            \
      g_failed++;                                                                  \
    }                                                                              \
  } while (0)

static int argmax_band(const double *bands, int n) {
  int best = 0;
  for (int i = 1; i < n; i++) {
    if (bands[i] > bands[best]) best = i;
  }
  return best;
}

int main(void) {
  const double pi = 3.14159265358979323846;
  const double sr = 48000.0;
  MBMicDSP dsp;
  double out[4 + MB_MIC_MAX_BANDS];

  // 1. Silence produces zero RMS, peak, and bands; adjacent FFT bands are strictly disjoint & contiguous.
  mb_mic_dsp_init(&dsp, 8, sr);
  for (int k = 0; k < 8; k++) {
    CHECK(dsp.band_lo[k] <= dsp.band_hi[k], "8-band lo <= hi");
    if (k > 0) CHECK(dsp.band_lo[k] == dsp.band_hi[k - 1] + 1, "8-band adjacent bins strictly disjoint & contiguous");
  }
  {
    MBMicDSP dsp16;
    mb_mic_dsp_init(&dsp16, 16, sr);
    for (int k = 0; k < 16; k++) {
      CHECK(dsp16.band_lo[k] <= dsp16.band_hi[k], "16-band lo <= hi");
      if (k > 0) CHECK(dsp16.band_lo[k] == dsp16.band_hi[k - 1] + 1, "16-band adjacent bins strictly disjoint & contiguous");
    }
  }
  mb_mic_dsp_set_state(&dsp, MB_MIC_STATE_ACTIVE);
  float zeros[512];
  for (int i = 0; i < 512; i++) zeros[i] = 0.0f;
  int woke = mb_mic_dsp_push_f32(&dsp, zeros, 512, 1, sr, 100.0);
  CHECK(woke == 1, "first audio push wakes");
  int n = mb_mic_dsp_read(&dsp, out, 20);
  CHECK(n == 12, "read returns 4 + 8 bands");
  CHECK((int)out[0] == MB_MIC_STATE_ACTIVE, "state is ACTIVE");
  CHECK(out[2] < 1e-6, "silence rms near zero");
  CHECK(out[3] < 1e-6, "silence peak near zero");
  for (int k = 0; k < 8; k++) CHECK(out[4 + k] < 1e-6, "silence band near zero");

  // 2. Wake throttling caps notifications to ~60 Hz (15 ms interval).
  int woke_fast = mb_mic_dsp_push_f32(&dsp, zeros, 256, 1, sr, 105.0);
  CHECK(woke_fast == 0, "push within 5ms is throttled");
  int woke_later = mb_mic_dsp_push_f32(&dsp, zeros, 256, 1, sr, 120.0);
  CHECK(woke_later == 1, "push after 20ms wakes");

  // 3. DC offset rejection: steady +0.8 DC bias decays close to 0 after settling.
  mb_mic_dsp_init(&dsp, 8, sr);
  mb_mic_dsp_set_state(&dsp, MB_MIC_STATE_ACTIVE);
  float dc[2048];
  for (int i = 0; i < 2048; i++) dc[i] = 0.8f;
  (void)mb_mic_dsp_push_f32(&dsp, dc, 2048, 1, sr, 200.0);
  (void)mb_mic_dsp_read(&dsp, out, 20);
  CHECK(out[2] < 0.05, "DC bias blocked from RMS");
  CHECK(out[4] < 0.05, "DC bias blocked from lowest band");

  // 4. Low-frequency sine (200 Hz) concentrates in lower bands; high-frequency sine (3200 Hz) in upper bands.
  mb_mic_dsp_init(&dsp, 8, sr);
  mb_mic_dsp_set_state(&dsp, MB_MIC_STATE_ACTIVE);
  float low_sig[1024];
  for (int i = 0; i < 1024; i++) low_sig[i] = (float)(0.8 * sin(2.0 * pi * 200.0 * (double)i / sr));
  (void)mb_mic_dsp_push_f32(&dsp, low_sig, 1024, 1, sr, 300.0);
  (void)mb_mic_dsp_read(&dsp, out, 20);
  double low_rms = out[2];
  double low_peak = out[3];
  int low_bin = argmax_band(out + 4, 8);
  CHECK(low_rms > 0.45 && low_rms < 0.70, "200 Hz 0.8-amp sine RMS ~ 0.566");
  CHECK(low_peak > 0.70 && low_peak < 0.90, "200 Hz 0.8-amp sine peak ~ 0.80");
  CHECK(low_bin <= 2, "200 Hz sine peaks in lower bands");
  CHECK(out[4 + low_bin] > 0.55, "200 Hz dominant band magnitude > 0.55");
  CHECK(out[4 + 7] < 0.15, "200 Hz top band stays low");

  mb_mic_dsp_init(&dsp, 8, sr);
  mb_mic_dsp_set_state(&dsp, MB_MIC_STATE_ACTIVE);
  float high_sig[1024];
  for (int i = 0; i < 1024; i++) high_sig[i] = (float)(0.8 * sin(2.0 * pi * 3200.0 * (double)i / sr));
  (void)mb_mic_dsp_push_f32(&dsp, high_sig, 1024, 1, sr, 400.0);
  (void)mb_mic_dsp_read(&dsp, out, 20);
  int high_bin = argmax_band(out + 4, 8);
  CHECK(high_bin >= 5, "3200 Hz sine peaks in upper bands");
  CHECK(out[4 + high_bin] > 0.55, "3200 Hz dominant band magnitude > 0.55");
  CHECK(out[4 + 0] < 0.15, "3200 Hz bottom band stays low");

  // 5. f32 vs i16 parity on identical 1000 Hz tone (including stereo averaging).
  MBMicDSP dsp_f32, dsp_i16;
  mb_mic_dsp_init(&dsp_f32, 8, sr);
  mb_mic_dsp_init(&dsp_i16, 8, sr);
  mb_mic_dsp_set_state(&dsp_f32, MB_MIC_STATE_ACTIVE);
  mb_mic_dsp_set_state(&dsp_i16, MB_MIC_STATE_ACTIVE);
  float s_f32[1024];
  int16_t s_i16[2048];
  for (int i = 0; i < 1024; i++) {
    double v = 0.6 * sin(2.0 * pi * 1000.0 * (double)i / sr);
    s_f32[i] = (float)v;
    int16_t q = (int16_t)(v * 32767.0);
    s_i16[i * 2] = q;
    s_i16[i * 2 + 1] = q;
  }
  (void)mb_mic_dsp_push_f32(&dsp_f32, s_f32, 1024, 1, sr, 500.0);
  (void)mb_mic_dsp_push_i16(&dsp_i16, s_i16, 1024, 2, sr, 500.0);
  double o_f32[20], o_i16[20];
  (void)mb_mic_dsp_read(&dsp_f32, o_f32, 20);
  (void)mb_mic_dsp_read(&dsp_i16, o_i16, 20);
  CHECK(fabs(o_f32[2] - o_i16[2]) < 1e-3, "f32 and stereo i16 RMS match");
  CHECK(fabs(o_f32[3] - o_i16[3]) < 1e-3, "f32 and stereo i16 peak match");
  for (int k = 0; k < 8; k++) {
    CHECK(fabs(o_f32[4 + k] - o_i16[4 + k]) < 1e-3, "f32 and stereo i16 band parity");
  }

  // 6. Clipping / NaN resilience + state transition clearing + notify consumption.
  float wild[512];
  for (int i = 0; i < 512; i++) wild[i] = (i % 2 == 0) ? 100.0f : -100.0f;
  wild[10] = (float)NAN;
  (void)mb_mic_dsp_push_f32(&dsp_f32, wild, 512, 1, sr, 600.0);
  (void)mb_mic_dsp_read(&dsp_f32, o_f32, 20);
  CHECK(o_f32[2] >= 0.0 && o_f32[2] <= 1.0, "clamped RMS in [0, 1]");
  CHECK(o_f32[3] >= 0.0 && o_f32[3] <= 1.0, "clamped peak in [0, 1]");
  for (int k = 0; k < 8; k++) CHECK(o_f32[4 + k] >= 0.0 && o_f32[4 + k] <= 1.0, "clamped band in [0, 1]");

  mb_mic_dsp_set_state(&dsp_f32, MB_MIC_STATE_DENIED);
  int32_t st = -1, seq = -1;
  CHECK(mb_mic_dsp_take_notify(&dsp_f32, &st, &seq) == 1, "state change sets wake_pending");
  CHECK(st == MB_MIC_STATE_DENIED && seq > 0, "notify carries DENIED state & seq");
  CHECK(mb_mic_dsp_take_notify(&dsp_f32, &st, &seq) == 0, "take_notify clears wake_pending");
  (void)mb_mic_dsp_read(&dsp_f32, o_f32, 20);
  CHECK((int)o_f32[0] == MB_MIC_STATE_DENIED && o_f32[2] == 0.0 && o_f32[3] == 0.0, "non-active state zeroes levels");

  // 7. 16 kHz mono PCM16 resampling ring buffer: exact 3:1 downsample from 48 kHz, amplitude preservation,
  // drain semantics, overflow drop-oldest, and reset on non-active state transition.
  {
    MBMicDSP pcm_dsp;
    mb_mic_dsp_init(&pcm_dsp, 8, 48000.0);
    mb_mic_dsp_set_state(&pcm_dsp, MB_MIC_STATE_ACTIVE);
    float tone48[4800]; // 100 ms at 48 kHz -> 1600 samples (3200 bytes) at 16 kHz
    for (int i = 0; i < 4800; i++) {
      tone48[i] = (float)(0.5 * sin(2.0 * pi * 440.0 * (double)i / 48000.0));
    }
    (void)mb_mic_dsp_push_f32(&pcm_dsp, tone48, 4800, 1, 48000.0, 700.0);
    uint8_t buf[4096];
    int32_t got = mb_mic_dsp_read_pcm16(&pcm_dsp, buf, (int32_t)sizeof(buf));
    CHECK(got >= 3196 && got <= 3204 && (got % 2) == 0, "48kHz 100ms resamples to ~1600 samples (3200B)");
    int32_t max_abs = 0;
    for (int32_t i = 0; i < got; i += 2) {
      int16_t s = (int16_t)((uint16_t)buf[i] | ((uint16_t)buf[i + 1] << 8));
      int32_t a = s < 0 ? -s : s;
      if (a > max_abs) max_abs = a;
    }
    CHECK(max_abs > 12000 && max_abs < 20000, "0.5-amp 440 Hz PCM16 peak near ~16384");
    CHECK(mb_mic_dsp_read_pcm16(&pcm_dsp, buf, (int32_t)sizeof(buf)) == 0, "second drain returns 0");
    CHECK(mb_mic_dsp_read_pcm16(&pcm_dsp, buf, 1) == 0, "max_bytes < 2 returns 0");

    // Anti-aliasing check: 12 kHz stopband tone at 48 kHz must be strongly attenuated (not aliased at full amp to 4 kHz).
    MBMicDSP aa_dsp;
    mb_mic_dsp_init(&aa_dsp, 8, 48000.0);
    mb_mic_dsp_set_state(&aa_dsp, MB_MIC_STATE_ACTIVE);
    static float stopband[48000];
    for (int i = 0; i < 48000; i++) {
      stopband[i] = (float)(0.5 * sin(2.0 * pi * 12000.0 * (double)i / 48000.0));
    }
    (void)mb_mic_dsp_push_f32(&aa_dsp, stopband, 48000, 1, 48000.0, 900.0);
    static uint8_t aa_out[32000];
    int32_t aa_got = mb_mic_dsp_read_pcm16(&aa_dsp, aa_out, (int32_t)sizeof(aa_out));
    CHECK(aa_got == 32000, "1s 48kHz produces 16000 samples (32000B)");
    double alias_re = 0.0, alias_im = 0.0;
    for (int i = 4000; i < 16000; i++) {
      int16_t s = (int16_t)((uint16_t)aa_out[i * 2] | ((uint16_t)aa_out[i * 2 + 1] << 8));
      double v = (double)s / 32767.0;
      double ph = 2.0 * pi * 4000.0 * (double)i / 16000.0;
      alias_re += v * cos(ph);
      alias_im += v * sin(ph);
    }
    double alias_amp = 2.0 * sqrt(alias_re * alias_re + alias_im * alias_im) / 12000.0;
    CHECK(alias_amp < 0.06, "12kHz->4kHz alias attenuated below 0.06");

    // 44.1 kHz irregular chunks & 8 kHz upsampling checks.
    MBMicDSP r44_dsp;
    mb_mic_dsp_init(&r44_dsp, 8, 44100.0);
    mb_mic_dsp_set_state(&r44_dsp, MB_MIC_STATE_ACTIVE);
    int chunk_lens[5] = {137, 509, 1024, 333, 2407};
    int pos = 0;
    for (int c = 0; c < 5; c++) {
      float ch[2500];
      for (int i = 0; i < chunk_lens[c]; i++) {
        ch[i] = (float)(0.4 * sin(2.0 * pi * 600.0 * (double)(pos + i) / 44100.0));
      }
      pos += chunk_lens[c];
      (void)mb_mic_dsp_push_f32(&r44_dsp, ch, chunk_lens[c], 1, 44100.0, 1000.0 + (double)c * 20.0);
    }
    int32_t g44 = mb_mic_dsp_read_pcm16(&r44_dsp, aa_out, (int32_t)sizeof(aa_out));
    CHECK(g44 >= 3190 && g44 <= 3210 && (g44 % 2) == 0, "44.1kHz 100ms irregular chunks -> ~1600 samples");

    MBMicDSP r8_dsp;
    mb_mic_dsp_init(&r8_dsp, 8, 8000.0);
    mb_mic_dsp_set_state(&r8_dsp, MB_MIC_STATE_ACTIVE);
    float up8[800];
    for (int i = 0; i < 800; i++) up8[i] = (float)(0.5 * sin(2.0 * pi * 400.0 * (double)i / 8000.0));
    (void)mb_mic_dsp_push_f32(&r8_dsp, up8, 800, 1, 8000.0, 1100.0);
    int32_t g8 = mb_mic_dsp_read_pcm16(&r8_dsp, aa_out, (int32_t)sizeof(aa_out));
    CHECK(g8 >= 3196 && g8 <= 3204 && (g8 % 2) == 0, "8kHz 100ms upsamples to ~1600 samples");

    // Ring wrap-around order + odd-byte partial read + rounding parity (-0.25 -> -8192).
    MBMicDSP wrap_dsp;
    mb_mic_dsp_init(&wrap_dsp, 8, 16000.0);
    mb_mic_dsp_set_state(&wrap_dsp, MB_MIC_STATE_ACTIVE);
    mb_mic_dsp_push_pcm16_sample(&wrap_dsp, -0.25);
    uint8_t rbuf[6];
    int32_t rgot = mb_mic_dsp_read_pcm16(&wrap_dsp, rbuf, 3);
    CHECK(rgot == 2, "odd max_bytes=3 reads 2 bytes (1 sample)");
    int16_t rq = (int16_t)((uint16_t)rbuf[0] | ((uint16_t)rbuf[1] << 8));
    CHECK(rq == -8192, "floor(s*32767+0.5) maps -0.25 -> -8192 matching JS");

    for (int i = 0; i < MB_MIC_PCM_CAP + 5; i++) {
      double v = (double)(i % 1000) / 32767.0;
      mb_mic_dsp_push_pcm16_sample(&wrap_dsp, v);
    }
    CHECK(wrap_dsp.pcm_count == MB_MIC_PCM_CAP, "PCM ring caps at MB_MIC_PCM_CAP on overflow");
    int32_t wgot = mb_mic_dsp_read_pcm16(&wrap_dsp, aa_out, (int32_t)sizeof(aa_out));
    CHECK(wgot == MB_MIC_PCM_CAP * 2, "wrapped ring drains full capacity");
    int16_t first_s = (int16_t)((uint16_t)aa_out[0] | ((uint16_t)aa_out[1] << 8));
    int16_t last_s = (int16_t)((uint16_t)aa_out[wgot - 2] | ((uint16_t)aa_out[wgot - 1] << 8));
    CHECK(first_s == 5 && last_s == ((MB_MIC_PCM_CAP + 4) % 1000), "ring wrap preserves exact head/tail order");
    mb_mic_dsp_set_state(&wrap_dsp, MB_MIC_STATE_IDLE);
    CHECK(wrap_dsp.pcm_count == 0, "non-active state clears PCM ring");
    CHECK(mb_mic_dsp_read_pcm16(&wrap_dsp, buf, (int32_t)sizeof(buf)) == 0, "read after reset returns 0");
  }

  if (g_failed != 0) {
    fprintf(stderr, "mic_dsp_test: %d assertion(s) failed\n", g_failed);
    return 1;
  }
  printf("mic_dsp_test: ALL PASSED (low_bin=%d high_bin=%d low_rms=%.3f)\n", low_bin, high_bin, low_rms);
  return 0;
}
