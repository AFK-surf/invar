// macOS and iOS live microphone amplitude & multi-band capture (AVAudioEngine + shared mic_dsp.h).
// Included from apple_stream.m (which already imports <AVFoundation/AVFoundation.h> and links AVFoundation).
#pragma once

#include "mic_dsp.h"

static os_unfair_lock g_mic_lock = OS_UNFAIR_LOCK_INIT;
static MBMicDSP g_mic_dsp;
static uint64_t g_mic_gen = 0;
static atomic_int g_mic_notify_pending = 0;
static dispatch_queue_t g_mic_queue = nil;
static AVAudioEngine *g_mic_engine = nil;
static id g_mic_cfg_observer = nil;
#if TARGET_OS_IPHONE
static id g_mic_intr_observer = nil;
static BOOL g_mic_ios_session_active = NO;
#endif

static void mb_mic_begin_engine_on_queue(uint64_t gen);

static dispatch_queue_t mb_mic_queue(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    g_mic_queue = dispatch_queue_create("dev.invar.mic", DISPATCH_QUEUE_SERIAL);
  });
  return g_mic_queue;
}

static void mb_mic_schedule_notify(void) {
  if (atomic_exchange(&g_mic_notify_pending, 1) != 0) return;
  dispatch_async(dispatch_get_main_queue(), ^{
    atomic_store(&g_mic_notify_pending, 0);
    int32_t st = 0, seq = 0;
    os_unfair_lock_lock(&g_mic_lock);
    int has = mb_mic_dsp_take_notify(&g_mic_dsp, &st, &seq);
    os_unfair_lock_unlock(&g_mic_lock);
    if (has) {
      mb_host_outside(MB_OUTSIDE_MIC, st, seq);
      mb_host_request_frame();
    }
  });
}

static void mb_mic_set_state_and_notify(uint64_t gen, int32_t state) {
  int changed = 0;
  os_unfair_lock_lock(&g_mic_lock);
  if (gen == g_mic_gen) {
    mb_mic_dsp_set_state(&g_mic_dsp, state);
    changed = 1;
  }
  os_unfair_lock_unlock(&g_mic_lock);
  if (changed) mb_mic_schedule_notify();
}

static void mb_mic_teardown_engine_on_queue(BOOL deactivate_session) {
  if (g_mic_cfg_observer) {
    [[NSNotificationCenter defaultCenter] removeObserver:g_mic_cfg_observer];
    g_mic_cfg_observer = nil;
  }
#if TARGET_OS_IPHONE
  if (g_mic_intr_observer) {
    [[NSNotificationCenter defaultCenter] removeObserver:g_mic_intr_observer];
    g_mic_intr_observer = nil;
  }
#endif
  if (g_mic_engine) {
    AVAudioInputNode *input = g_mic_engine.inputNode;
    if (input) [input removeTapOnBus:0];
    [g_mic_engine stop];
    g_mic_engine = nil;
  }
#if TARGET_OS_IPHONE
  if (deactivate_session && g_mic_ios_session_active) {
    g_mic_ios_session_active = NO;
    [[AVAudioSession sharedInstance] setActive:NO
                                   withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                                         error:nil];
  }
#else
  (void)deactivate_session;
#endif
}

static void mb_mic_begin_engine_on_queue(uint64_t gen) {
  os_unfair_lock_lock(&g_mic_lock);
  int stale = (gen != g_mic_gen);
  os_unfair_lock_unlock(&g_mic_lock);
  if (stale) return;

  mb_mic_teardown_engine_on_queue(NO);

#if TARGET_OS_IPHONE
  {
    NSError *sessErr = nil;
    AVAudioSession *sess = [AVAudioSession sharedInstance];
    AVAudioSessionCategoryOptions opts =
        AVAudioSessionCategoryOptionDefaultToSpeaker | AVAudioSessionCategoryOptionAllowBluetooth;
    [sess setCategory:AVAudioSessionCategoryPlayAndRecord withOptions:opts error:&sessErr];
    if (!sessErr) {
      [sess setActive:YES error:&sessErr];
      if (!sessErr) g_mic_ios_session_active = YES;
    }
    if (sessErr) {
      mb_mic_set_state_and_notify(gen, MB_MIC_STATE_ERROR);
      return;
    }
  }
#endif

  AVAudioEngine *engine = [[AVAudioEngine alloc] init];
  if (!engine) {
    mb_mic_set_state_and_notify(gen, MB_MIC_STATE_UNAVAILABLE);
    return;
  }
  AVAudioInputNode *input = engine.inputNode;
  if (!input) {
    mb_mic_set_state_and_notify(gen, MB_MIC_STATE_UNAVAILABLE);
    return;
  }
  AVAudioFormat *fmt = [input outputFormatForBus:0];
  if (!fmt || fmt.sampleRate <= 0.0 || fmt.channelCount == 0) {
    mb_mic_set_state_and_notify(gen, MB_MIC_STATE_UNAVAILABLE);
    return;
  }
  const double sr = fmt.sampleRate;
  const int32_t ch = (int32_t)fmt.channelCount;

  [input installTapOnBus:0
              bufferSize:1024
                  format:fmt
                   block:^(AVAudioPCMBuffer *buffer, AVAudioTime *when) {
                     (void)when;
                     if (!buffer) return;
                     AVAudioFrameCount frames = buffer.frameLength;
                     if (frames == 0) return;
                     double now = CACurrentMediaTime() * 1000.0;
                     int woke = 0;
                     float *const *fch = buffer.floatChannelData;
                     int16_t *const *ich = buffer.int16ChannelData;
                     float mono[2048];
                     int32_t total = (int32_t)frames;
                     int32_t pos = 0;
                     while (pos < total) {
                       int32_t chunk = total - pos;
                       if (chunk > 2048) chunk = 2048;
                       if (fch && fch[0]) {
                         if (ch <= 1) {
                           memcpy(mono, fch[0] + pos, (size_t)chunk * sizeof(float));
                         } else {
                           float inv = 1.0f / (float)ch;
                           for (int32_t i = 0; i < chunk; i++) {
                             float sum = 0.0f;
                             for (int32_t c = 0; c < ch; c++) sum += fch[c][pos + i];
                             mono[i] = sum * inv;
                           }
                         }
                         os_unfair_lock_lock(&g_mic_lock);
                         if (gen == g_mic_gen && g_mic_dsp.state == MB_MIC_STATE_ACTIVE) {
                           if (mb_mic_dsp_push_f32(&g_mic_dsp, mono, chunk, 1, sr, now)) woke = 1;
                         }
                         os_unfair_lock_unlock(&g_mic_lock);
                       } else if (ich && ich[0]) {
                         os_unfair_lock_lock(&g_mic_lock);
                         if (gen == g_mic_gen && g_mic_dsp.state == MB_MIC_STATE_ACTIVE) {
                           if (mb_mic_dsp_push_i16(&g_mic_dsp, ich[0] + pos, chunk, 1, sr, now)) woke = 1;
                         }
                         os_unfair_lock_unlock(&g_mic_lock);
                       }
                       pos += chunk;
                     }
                     if (woke) mb_mic_schedule_notify();
                   }];

  NSError *startErr = nil;
  if (![engine startAndReturnError:&startErr]) {
    [input removeTapOnBus:0];
    mb_mic_set_state_and_notify(gen, MB_MIC_STATE_ERROR);
    return;
  }

  os_unfair_lock_lock(&g_mic_lock);
  if (gen != g_mic_gen) {
    os_unfair_lock_unlock(&g_mic_lock);
    [input removeTapOnBus:0];
    [engine stop];
    return;
  }
  g_mic_engine = engine;
  mb_mic_dsp_set_state(&g_mic_dsp, MB_MIC_STATE_ACTIVE);
  os_unfair_lock_unlock(&g_mic_lock);

  // Recover automatically from audio route / hardware configuration changes (e.g. Bluetooth / USB mic switch).
  g_mic_cfg_observer = [[NSNotificationCenter defaultCenter]
      addObserverForName:AVAudioEngineConfigurationChangeNotification
                  object:engine
                   queue:nil
              usingBlock:^(NSNotification *note) {
                (void)note;
                dispatch_async(mb_mic_queue(), ^{
                  os_unfair_lock_lock(&g_mic_lock);
                  int active_gen = (gen == g_mic_gen);
                  os_unfair_lock_unlock(&g_mic_lock);
                  if (active_gen) mb_mic_begin_engine_on_queue(gen);
                });
              }];

#if TARGET_OS_IPHONE
  g_mic_intr_observer = [[NSNotificationCenter defaultCenter]
      addObserverForName:AVAudioSessionInterruptionNotification
                  object:[AVAudioSession sharedInstance]
                   queue:nil
              usingBlock:^(NSNotification *note) {
                NSNumber *typeNum = note.userInfo[AVAudioSessionInterruptionTypeKey];
                NSUInteger type = typeNum ? [typeNum unsignedIntegerValue] : 0;
                dispatch_async(mb_mic_queue(), ^{
                  os_unfair_lock_lock(&g_mic_lock);
                  int active_gen = (gen == g_mic_gen);
                  os_unfair_lock_unlock(&g_mic_lock);
                  if (!active_gen) return;
                  if (type == AVAudioSessionInterruptionTypeBegan) {
                    mb_mic_set_state_and_notify(gen, MB_MIC_STATE_STARTING);
                  } else if (type == AVAudioSessionInterruptionTypeEnded) {
                    mb_mic_begin_engine_on_queue(gen);
                  }
                });
              }];
#endif

  mb_mic_schedule_notify();
}

int32_t mb_host_mic_start(int32_t bands) {
  int32_t nb = mb_mic_clamp_bands(bands);
  os_unfair_lock_lock(&g_mic_lock);
  g_mic_gen += 1;
  uint64_t gen = g_mic_gen;
  mb_mic_dsp_init(&g_mic_dsp, nb, 48000.0);
  mb_mic_dsp_set_state(&g_mic_dsp, MB_MIC_STATE_STARTING);
  os_unfair_lock_unlock(&g_mic_lock);

  dispatch_async(mb_mic_queue(), ^{
    os_unfair_lock_lock(&g_mic_lock);
    int stale = (gen != g_mic_gen);
    os_unfair_lock_unlock(&g_mic_lock);
    if (stale) return;

#if TARGET_OS_IPHONE
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    AVAudioSessionRecordPermission perm = [[AVAudioSession sharedInstance] recordPermission];
    if (perm == AVAudioSessionRecordPermissionGranted) {
      mb_mic_begin_engine_on_queue(gen);
    } else if (perm == AVAudioSessionRecordPermissionDenied) {
      mb_mic_set_state_and_notify(gen, MB_MIC_STATE_DENIED);
    } else {
      [[AVAudioSession sharedInstance] requestRecordPermission:^(BOOL granted) {
        dispatch_async(mb_mic_queue(), ^{
          if (granted) {
            mb_mic_begin_engine_on_queue(gen);
          } else {
            mb_mic_set_state_and_notify(gen, MB_MIC_STATE_DENIED);
          }
        });
      }];
    }
#pragma clang diagnostic pop
#else
    AVAuthorizationStatus st = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
    if (st == AVAuthorizationStatusAuthorized) {
      mb_mic_begin_engine_on_queue(gen);
    } else if (st == AVAuthorizationStatusDenied || st == AVAuthorizationStatusRestricted) {
      mb_mic_set_state_and_notify(gen, MB_MIC_STATE_DENIED);
    } else {
      [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio
                               completionHandler:^(BOOL granted) {
                                 dispatch_async(mb_mic_queue(), ^{
                                   if (granted) {
                                     mb_mic_begin_engine_on_queue(gen);
                                   } else {
                                     mb_mic_set_state_and_notify(gen, MB_MIC_STATE_DENIED);
                                   }
                                 });
                               }];
    }
#endif
  });
  return 1;
}

void mb_host_mic_stop(void) {
  os_unfair_lock_lock(&g_mic_lock);
  g_mic_gen += 1;
  mb_mic_dsp_set_state(&g_mic_dsp, MB_MIC_STATE_IDLE);
  g_mic_dsp.wake_pending = 0;
  os_unfair_lock_unlock(&g_mic_lock);
  dispatch_async(mb_mic_queue(), ^{
    mb_mic_teardown_engine_on_queue(YES);
  });
}

int32_t mb_host_mic_poll(double *out, int32_t max_len) {
  os_unfair_lock_lock(&g_mic_lock);
  int32_t n = mb_mic_dsp_read(&g_mic_dsp, out, max_len);
  os_unfair_lock_unlock(&g_mic_lock);
  return n;
}

int32_t mb_host_mic_read_pcm(uint8_t *out, int32_t max_len) {
  os_unfair_lock_lock(&g_mic_lock);
  int32_t n = mb_mic_dsp_read_pcm16(&g_mic_dsp, out, max_len);
  os_unfair_lock_unlock(&g_mic_lock);
  return n;
}
