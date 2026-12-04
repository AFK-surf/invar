// macOS and iOS device orientation / tilt stream capture.
// iOS uses CoreMotion (`CMMotionManager` deviceMotion at 60 Hz, zero Info.plist permissions required);
// macOS reports `Unavailable` (4) cleanly without linking CoreMotion.
// Included from apple_stream.m (which already imports Foundation, os/lock.h, stdatomic.h).
#pragma once

#if TARGET_OS_IPHONE
#import <CoreMotion/CoreMotion.h>
#endif

enum {
  MB_TILT_STATE_IDLE = 0,
  MB_TILT_STATE_STARTING = 1,
  MB_TILT_STATE_ACTIVE = 2,
  MB_TILT_STATE_DENIED = 3,
  MB_TILT_STATE_UNAVAILABLE = 4,
  MB_TILT_STATE_ERROR = 5,
};

static os_unfair_lock g_tilt_lock = OS_UNFAIR_LOCK_INIT;
static uint64_t g_tilt_gen = 0;
static int32_t g_tilt_state = MB_TILT_STATE_IDLE;
static int32_t g_tilt_seq = 0;
static double g_tilt_pitch = 0.0;
static double g_tilt_roll = 0.0;
static double g_tilt_yaw = 0.0;
static int g_tilt_notify_dirty = 0;
static atomic_int g_tilt_notify_pending = 0;

#if TARGET_OS_IPHONE
static CMMotionManager *g_tilt_mgr = nil;
static NSOperationQueue *g_tilt_queue = nil;

static void mb_tilt_schedule_notify(void) {
  if (atomic_exchange(&g_tilt_notify_pending, 1) != 0) return;
  dispatch_async(dispatch_get_main_queue(), ^{
    atomic_store(&g_tilt_notify_pending, 0);
    int32_t st = 0, seq = 0;
    int has = 0;
    os_unfair_lock_lock(&g_tilt_lock);
    if (g_tilt_notify_dirty) {
      g_tilt_notify_dirty = 0;
      st = g_tilt_state;
      seq = g_tilt_seq;
      has = 1;
    }
    os_unfair_lock_unlock(&g_tilt_lock);
    if (has) {
      mb_host_outside(MB_OUTSIDE_TILT, st, seq);
      mb_host_request_frame();
    }
  });
}
#endif

int32_t mb_host_tilt_start(void) {
#if TARGET_OS_IPHONE
  @autoreleasepool {
    if (!g_tilt_mgr) g_tilt_mgr = [[CMMotionManager alloc] init];
    if (!g_tilt_queue) {
      g_tilt_queue = [[NSOperationQueue alloc] init];
      g_tilt_queue.maxConcurrentOperationCount = 1;
      g_tilt_queue.name = @"dev.invar.tilt";
    }
    if (!g_tilt_mgr || !g_tilt_mgr.deviceMotionAvailable) {
      os_unfair_lock_lock(&g_tilt_lock);
      g_tilt_gen += 1;
      g_tilt_state = MB_TILT_STATE_UNAVAILABLE;
      g_tilt_seq += 1;
      g_tilt_pitch = g_tilt_roll = g_tilt_yaw = 0.0;
      g_tilt_notify_dirty = 0;
      os_unfair_lock_unlock(&g_tilt_lock);
      return 0;
    }
    [g_tilt_mgr stopDeviceMotionUpdates];
    uint64_t gen = 0;
    os_unfair_lock_lock(&g_tilt_lock);
    g_tilt_gen += 1;
    gen = g_tilt_gen;
    g_tilt_state = MB_TILT_STATE_ACTIVE;
    g_tilt_seq += 1;
    g_tilt_pitch = g_tilt_roll = g_tilt_yaw = 0.0;
    g_tilt_notify_dirty = 1;
    os_unfair_lock_unlock(&g_tilt_lock);

    g_tilt_mgr.deviceMotionUpdateInterval = 1.0 / 60.0;
    [g_tilt_mgr startDeviceMotionUpdatesToQueue:g_tilt_queue
                                    withHandler:^(CMDeviceMotion *motion, NSError *error) {
                                      int wake = 0;
                                      os_unfair_lock_lock(&g_tilt_lock);
                                      if (gen == g_tilt_gen) {
                                        if (error != nil) {
                                          g_tilt_state = MB_TILT_STATE_ERROR;
                                          g_tilt_pitch = g_tilt_roll = g_tilt_yaw = 0.0;
                                          g_tilt_seq += 1;
                                          g_tilt_notify_dirty = 1;
                                          wake = 1;
                                        } else if (motion != nil) {
                                          CMAttitude *att = motion.attitude;
                                          g_tilt_state = MB_TILT_STATE_ACTIVE;
                                          g_tilt_pitch = att.pitch;
                                          g_tilt_roll = att.roll;
                                          g_tilt_yaw = att.yaw;
                                          g_tilt_seq += 1;
                                          g_tilt_notify_dirty = 1;
                                          wake = 1;
                                        }
                                      }
                                      os_unfair_lock_unlock(&g_tilt_lock);
                                      if (wake) mb_tilt_schedule_notify();
                                    }];
    mb_tilt_schedule_notify();
    return 1;
  }
#else
  os_unfair_lock_lock(&g_tilt_lock);
  g_tilt_gen += 1;
  g_tilt_state = MB_TILT_STATE_UNAVAILABLE;
  g_tilt_seq += 1;
  g_tilt_pitch = g_tilt_roll = g_tilt_yaw = 0.0;
  g_tilt_notify_dirty = 0;
  os_unfair_lock_unlock(&g_tilt_lock);
  return 0;
#endif
}

void mb_host_tilt_stop(void) {
  os_unfair_lock_lock(&g_tilt_lock);
  g_tilt_gen += 1;
  g_tilt_state = MB_TILT_STATE_IDLE;
  g_tilt_seq += 1;
  g_tilt_pitch = g_tilt_roll = g_tilt_yaw = 0.0;
  g_tilt_notify_dirty = 0;
  os_unfair_lock_unlock(&g_tilt_lock);
#if TARGET_OS_IPHONE
  if (g_tilt_mgr) [g_tilt_mgr stopDeviceMotionUpdates];
#endif
}

int32_t mb_host_tilt_poll(double *out, int32_t max_len) {
  if (!out || max_len < 5) return 0;
  os_unfair_lock_lock(&g_tilt_lock);
  out[0] = (double)g_tilt_state;
  out[1] = (double)g_tilt_seq;
  out[2] = g_tilt_pitch;
  out[3] = g_tilt_roll;
  out[4] = g_tilt_yaw;
  os_unfair_lock_unlock(&g_tilt_lock);
  return 5;
}
