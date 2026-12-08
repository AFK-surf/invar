// What the iOS audio session should be, from who uses it (the pure core of apple_audio_session.h).
// In priority order: the microphone (PlayAndRecord), a stream's sound (Playback + MixWithOthers: it ignores the Silent
// switch, and a running engine's session is not changed under it), a media view playing aloud (Playback, which stops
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
    r.deactivate = a->active;
  } else {
    r.set_cat = r.target != a->cat;
    r.activate = !a->active;
  }
  return r;
}

// what the session calls came to: a failed one leaves `a` so that the next decision tries it again
static inline void mb_audio_commit(MBAudioApplied *a, const MBAudioAction *r, unsigned gen, int set_ok, int activate_ok) {
  a->gen = gen;
  if (r->deactivate) a->active = 0;
  if (r->set_cat && set_ok) a->cat = r->target;
  if (r->activate && (!r->set_cat || set_ok) && activate_ok) a->active = 1;
}

// a view may play at once: the session is as the claims want it now (no apply of older claims is in flight or queued)
// and sounds past the Silent switch (or no sound is wanted of it: a muted view)
static inline int mb_audio_ready(const MBAudioClaims *c, const MBAudioApplied *a) {
  int t = mb_audio_target(c);
  if (t == MB_AS_NONE || t == MB_AS_AMBIENT) return 1;
  return a->cat == t && a->active && a->gen == c->gen;
}

// the system interrupted the session (it is no longer ours), or reset the media services (nothing set holds)
static inline void mb_audio_interrupted(MBAudioApplied *a) { a->active = 0; }
static inline void mb_audio_reset(MBAudioApplied *a) { a->active = 0; a->cat = MB_AS_NONE; }
