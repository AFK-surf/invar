// What the iOS audio session should be, from who uses it (the pure core of apple_audio_session.h).
// In priority order: the microphone (PlayAndRecord), a stream's sound (Playback + MixWithOthers: it ignores the Silent
// switch; a media view's claim alone never changes its category), a media view playing aloud (Playback, which stops
// other apps' music, as the system players do), a media view playing muted (Ambient, kept active: never deactivated
// under running sound), nothing (deactivated, if we had activated it).
#pragma once

enum { MB_AS_NONE = 0, MB_AS_AMBIENT, MB_AS_PLAYBACK_MIX, MB_AS_PLAYBACK, MB_AS_PLAYREC };

typedef struct {
  int mic;            // the microphone engine wants the session
  int streams;        // stream sound engines that want it
  int media_audible;  // a media view plays with a volume above 0
  int media_running;  // a media view plays, muted or not
  unsigned gen;       // bumped at each change of the claims above
} MBAudioClaims;

typedef struct {
  int cat;     // the category last set (MB_AS_NONE: none yet)
  int active;  // we activated the session and it was not deactivated or interrupted since
  unsigned gen;  // the claims' gen the last apply read
  unsigned lost;  // bumped when the system takes the session away (interruption, reset): an apply in flight is stale
  int stray;      // an activation went through while the system took the session: it may hold, so it is deactivated
                  // when no one wants the session
} MBAudioApplied;

typedef struct {
  int target;      // the category wanted (MB_AS_NONE: no one wants the session)
  int set_cat;     // set it
  int activate;    // activate (after the category)
  int deactivate;  // deactivate, others told
} MBAudioAction;

static inline int mb_audio_target(const MBAudioClaims *c) {
  if (c->mic) return MB_AS_PLAYREC;
  if (c->streams > 0) return MB_AS_PLAYBACK_MIX;
  if (c->media_audible) return MB_AS_PLAYBACK;
  if (c->media_running) return MB_AS_AMBIENT;
  return MB_AS_NONE;
}

static inline MBAudioAction mb_audio_decide(const MBAudioClaims *c, const MBAudioApplied *a) {
  MBAudioAction r = {mb_audio_target(c), 0, 0, 0};
  if (r.target == MB_AS_NONE) {
    r.deactivate = a->active || a->stray;
  } else {
    r.set_cat = r.target != a->cat;
    r.activate = !a->active;
  }
  return r;
}

// What the session calls came to, read under the lock `lost0` was (the `lost` the apply began with). Only what really
// happened is recorded: a failed category (planned or corrective) leaves none set, an activation counts only if it was
// made. If the system took the session meanwhile (`lost` moved), `active` and `cat` stay as it left them. Returns
// whether it was recorded.
static inline int mb_audio_commit(MBAudioApplied *a, const MBAudioAction *r, unsigned gen, unsigned lost0, int set_tried,
                                  int set_ok, int act_tried, int act_ok) {
  a->gen = gen;
  if (a->lost != lost0) {
    if (act_tried && act_ok) a->stray = 1;
    return 0;
  }
  if (r->deactivate) a->active = a->stray = 0;
  if (set_tried) a->cat = set_ok ? r->target : MB_AS_NONE;
  if (act_tried && act_ok) a->active = 1;
  return 1;
}

// a view may play at once: the session is as the claims want it now (no apply of older claims is in flight or queued)
// and its category is set (a muted view too: playing it in a category left from sound that is aloud would take the
// session from other apps' music), or no sound is wanted of it at all
static inline int mb_audio_ready(const MBAudioClaims *c, const MBAudioApplied *a) {
  int t = mb_audio_target(c);
  if (t == MB_AS_NONE) return 1;
  return a->cat == t && a->active && a->gen == c->gen;
}

// the system interrupted the session (it is no longer ours), or reset the media services (nothing set holds)
static inline void mb_audio_interrupted(MBAudioApplied *a) { a->active = 0; a->lost++; }
static inline void mb_audio_reset(MBAudioApplied *a) { a->active = 0; a->cat = MB_AS_NONE; a->lost++; }
