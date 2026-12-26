// The iOS audio session, one owner for all that use it (included once by apple_stream.m, before apple_mic.h).
// The microphone, stream sound and media views each state whether they want it; one serial queue sets the session
// from all the claims as they are when it runs (audio_session_plan.h), so a claim let go never acts on old demand.
// No session call is made on the main thread. A failed call is logged and tried again at the next claim change.
#pragma once

#if TARGET_OS_IPHONE
#include "audio_session_plan.h"

static os_unfair_lock g_as_lock = OS_UNFAIR_LOCK_INIT;
static MBAudioClaims g_as_claims;
static MBAudioApplied g_as_applied;

static BOOL mb_as_apply(void);

// (session queue) the system taking the session away, watched: it is first touched here, never on the thread that
// first asks for the queue
static void mb_as_watch(dispatch_queue_t q) {
  NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
  [nc addObserverForName:AVAudioSessionInterruptionNotification
                  object:[AVAudioSession sharedInstance]
                   queue:nil
              usingBlock:^(NSNotification *note) {
                NSNumber *t = note.userInfo[AVAudioSessionInterruptionTypeKey];
                if (t.unsignedIntegerValue != AVAudioSessionInterruptionTypeBegan) return;
                os_unfair_lock_lock(&g_as_lock);
                mb_audio_interrupted(&g_as_applied);
                os_unfair_lock_unlock(&g_as_lock);
              }];
  [nc addObserverForName:AVAudioSessionMediaServicesWereResetNotification
                  object:[AVAudioSession sharedInstance]
                   queue:nil
              usingBlock:^(NSNotification *note) {
                (void)note;
                os_unfair_lock_lock(&g_as_lock);
                mb_audio_reset(&g_as_applied);
                os_unfair_lock_unlock(&g_as_lock);
                dispatch_async(q, ^{ (void)mb_as_apply(); });
              }];
}

static dispatch_queue_t mb_as_queue(void) {
  static dispatch_queue_t q;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    q = dispatch_queue_create("dev.invar.audio.session", DISPATCH_QUEUE_SERIAL);
    // (the first apply queues behind it)
    dispatch_queue_t queue = q;
    dispatch_async(queue, ^{ mb_as_watch(queue); });
  });
  return q;
}

// (session queue) the session set as the claims want it now; whether it all went through (and was still wanted: not
// undone by an interruption or reset meanwhile)
static BOOL mb_as_apply(void) {
  os_unfair_lock_lock(&g_as_lock);
  MBAudioClaims c = g_as_claims;
  MBAudioApplied a = g_as_applied;
  os_unfair_lock_unlock(&g_as_lock);
  MBAudioAction r = mb_audio_decide(&c, &a);
  AVAudioSession *session = [AVAudioSession sharedInstance];
  NSError *err = nil;
  BOOL set_tried = NO, set_ok = YES, act_tried = NO, act_ok = YES;
  if (r.target != MB_AS_NONE) {
    NSString *cat = AVAudioSessionCategoryPlayback;
    AVAudioSessionCategoryOptions opts = 0;
    if (r.target == MB_AS_PLAYBACK_MIX) {
      opts = AVAudioSessionCategoryOptionMixWithOthers;
    } else if (r.target == MB_AS_AMBIENT) {
      cat = AVAudioSessionCategoryAmbient;
#if INVAR_IOS_MIC
    } else if (r.target == MB_AS_PLAYREC) {
      cat = AVAudioSessionCategoryPlayAndRecord;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"  // (AllowBluetoothHFP's older name)
      opts = AVAudioSessionCategoryOptionDefaultToSpeaker | AVAudioSessionCategoryOptionAllowBluetooth;
#pragma clang diagnostic pop
#endif
    }
    if (r.set_cat || ![session.category isEqualToString:cat] || session.categoryOptions != opts) {
      set_tried = YES;
      set_ok = [session setCategory:cat mode:AVAudioSessionModeDefault options:opts error:&err];
    }
    if (set_ok && r.activate) {
      act_tried = YES;
      act_ok = [session setActive:YES error:&err];
    }
  } else if (r.deactivate) {
    [session setActive:NO withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error:nil];
  }
  os_unfair_lock_lock(&g_as_lock);
  int recorded = mb_audio_commit(&g_as_applied, &r, c.gen, a.lost, set_tried, set_ok, act_tried, act_ok);
  os_unfair_lock_unlock(&g_as_lock);
  BOOL ok = set_ok && act_ok;
  if (!ok) {
    // (while interrupted every packet of a stream tries again: at most one line a second; this queue's alone)
    static CFTimeInterval logged;
    CFTimeInterval now = CACurrentMediaTime();
    if (now - logged >= 1.0) {
      logged = now;
      NSLog(@"invar audio session: not set: %@", err.localizedDescription);
    }
  }
  return ok && recorded;
}

// the microphone's or a stream's claim, from their own queues (never the main thread): taking it returns once the
// session is set, whether it went through; letting it go returns at once
static BOOL mb_as_run(BOOL take) {
  if (!take) {
    dispatch_async(mb_as_queue(), ^{ (void)mb_as_apply(); });
    return YES;
  }
  __block BOOL ok = NO;
  dispatch_sync(mb_as_queue(), ^{ ok = mb_as_apply(); });
  return ok;
}

// the session set now as the claims want it, as they are (a stream whose engine stopped, an interruption having
// ended its activation): whether it went through
static BOOL mb_audio_session_apply(void) { return mb_as_run(YES); }

#if INVAR_IOS_MIC
static BOOL mb_audio_session_mic(BOOL on) {
  os_unfair_lock_lock(&g_as_lock);
  g_as_claims.mic = on ? 1 : 0;
  g_as_claims.gen++;
  os_unfair_lock_unlock(&g_as_lock);
  return mb_as_run(on);
}
#endif

static BOOL mb_audio_session_stream(BOOL on) {
  os_unfair_lock_lock(&g_as_lock);
  g_as_claims.streams += on ? 1 : -1;
  g_as_claims.gen++;
  os_unfair_lock_unlock(&g_as_lock);
  return mb_as_run(on);
}

// Media views (the main thread, apple_views.m): which are playing now. `done`, if given, runs on the main thread
// once the session is ready for sound that is aloud: at once when it is, else after the session queue set it.
void mb_audio_session_media(int audible, int running, void (^done)(void)) {
  os_unfair_lock_lock(&g_as_lock);
  int changed = g_as_claims.media_audible != audible || g_as_claims.media_running != running;
  g_as_claims.media_audible = audible;
  g_as_claims.media_running = running;
  if (changed) g_as_claims.gen++;
  int ready = mb_audio_ready(&g_as_claims, &g_as_applied);
  os_unfair_lock_unlock(&g_as_lock);
  if (changed || (done && !ready)) {
    dispatch_async(mb_as_queue(), ^{
      (void)mb_as_apply();
      if (done && !ready) dispatch_async(dispatch_get_main_queue(), done);
    });
  }
  if (done && ready) done();
}
#endif
