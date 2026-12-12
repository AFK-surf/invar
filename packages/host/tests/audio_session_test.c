// audio_session_plan.h on its own: what the session is set to as the microphone, stream sound and media views come
// and go (the session queue applies the claims as they are when it runs, so only the last state of a run of changes
// is ever set), and that nothing is deactivated under sound that plays.
//   cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/audio_session_test.c -o audio_session_test && ./audio_session_test
#include <stdio.h>
#include <stdlib.h>
#include "audio_session_plan.h"

static int checks;
#define CHECK(c)                                              \
  do {                                                        \
    checks++;                                                 \
    if (!(c)) {                                               \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); \
      exit(1);                                                \
    }                                                         \
  } while (0)

static MBAudioClaims c;
static MBAudioApplied a;
static MBAudioAction last;
static int fail_set, fail_act, deactivations, live_off, mid_lost, last_ok;

// the session queue's block, as mb_as_apply is: snapshot, decide, "call" the session (a category set when planned or when
// the live one is not it: `live_off`; an activation only after a category that went through), commit. `mid_lost`: 1
// an interruption, 2 a reset, lands between the calls and the commit.
static void apply(void) {
  unsigned gen = c.gen, lost0 = a.lost;
  last = mb_audio_decide(&c, &a);
  int set_tried = 0, set_ok = 1, act_tried = 0, act_ok = 1;
  if (last.target != MB_AS_NONE) {
    if (last.set_cat || live_off) {
      set_tried = 1;
      set_ok = !fail_set;
    }
    if (set_ok && last.activate) {
      act_tried = 1;
      act_ok = !fail_act;
    }
  }
  if (last.deactivate) deactivations++;
  if (mid_lost == 1) mb_audio_interrupted(&a);
  if (mid_lost == 2) mb_audio_reset(&a);
  mid_lost = 0;
  last_ok = mb_audio_commit(&a, &last, gen, lost0, set_tried, set_ok, act_tried, act_ok) && set_ok && act_ok;
}
static void reset(void) {
  MBAudioClaims z = {0, 0, 0, 0, 0};
  MBAudioApplied za = {MB_AS_NONE, 0, 0, 0, 0};
  c = z;
  a = za;
  fail_set = fail_act = deactivations = live_off = mid_lost = 0;
  apply();
}
static void media(int audible, int running) { c.media_audible = audible; c.media_running = running; c.gen++; apply(); }
static void mic(int on) { c.mic = on; c.gen++; apply(); }
static void streams(int n) { c.streams = n; c.gen++; apply(); }

int main(void) {
  // play, pause: taken for sound that is aloud, then given back (others told)
  reset();
  media(1, 1);
  CHECK(a.cat == MB_AS_PLAYBACK && a.active);
  media(0, 0);
  CHECK(!a.active && deactivations == 1 && last.deactivate);

  // play, pause, play with the queue behind: one run of changes, the last wins (nothing deactivated, nothing set twice)
  reset();
  c.media_audible = c.media_running = 1;
  c.media_audible = c.media_running = 0;
  c.media_audible = c.media_running = 1;
  c.gen += 3;
  apply();
  CHECK(a.cat == MB_AS_PLAYBACK && a.active && deactivations == 0);
  apply();
  CHECK(!last.set_cat && !last.activate && !last.deactivate);

  // play, mic on, pause, mic off, play: Playback, exclusive, active again
  reset();
  media(1, 1);
  mic(1);
  CHECK(a.cat == MB_AS_PLAYREC && a.active);
  media(0, 0);
  CHECK(a.active && a.cat == MB_AS_PLAYREC && deactivations == 0);  // the mic holds it
  mic(0);
  CHECK(!a.active && deactivations == 1);
  media(1, 1);
  CHECK(a.cat == MB_AS_PLAYBACK && a.active && last.target == MB_AS_PLAYBACK);

  // mic on, play, mic off: Playback while the media plays, never deactivated
  reset();
  mic(1);
  media(1, 1);
  CHECK(a.cat == MB_AS_PLAYREC);  // the mic's category already ignores the switch
  mic(0);
  CHECK(a.cat == MB_AS_PLAYBACK && a.active && deactivations == 0);

  // play, stream on, pause, stream off: deactivated only at the end
  reset();
  media(1, 1);
  streams(1);
  CHECK(a.cat == MB_AS_PLAYBACK_MIX && a.active && deactivations == 0);  // the stream's category, set once
  media(0, 0);
  CHECK(a.cat == MB_AS_PLAYBACK_MIX && a.active && deactivations == 0);
  streams(0);
  CHECK(!a.active && deactivations == 1);

  // stream on, play, stream off, pause: media plays exclusive after the stream goes; then deactivated
  reset();
  streams(1);
  CHECK(a.cat == MB_AS_PLAYBACK_MIX && a.active);
  media(1, 1);
  CHECK(a.cat == MB_AS_PLAYBACK_MIX && !last.set_cat && !last.deactivate);  // not changed under the stream's engine
  streams(0);
  CHECK(a.cat == MB_AS_PLAYBACK && a.active && deactivations == 0);
  media(0, 0);
  CHECK(!a.active && deactivations == 1);

  // play, mute while playing: Ambient, still active (no deactivation under running sound); then pause: deactivated
  reset();
  media(1, 1);
  media(0, 1);
  CHECK(a.cat == MB_AS_AMBIENT && a.active && deactivations == 0);
  media(0, 0);
  CHECK(!a.active && deactivations == 1);
  // and unmuted again
  media(1, 1);
  CHECK(a.cat == MB_AS_PLAYBACK && a.active);

  // two views: one pauses while the other plays: still Playback, active, nothing changed
  reset();
  media(1, 1);
  media(1, 1);  // (the claims are of all views: the first pausing leaves them as they were)
  CHECK(a.cat == MB_AS_PLAYBACK && a.active && deactivations == 0 && !last.set_cat && !last.activate);

  // interrupted: no longer active; the next play activates again (the category stays set)
  reset();
  media(1, 1);
  mb_audio_interrupted(&a);
  CHECK(!a.active && !mb_audio_ready(&c, &a));
  apply();
  CHECK(a.active && !last.set_cat && last.activate);
  // media services reset: all of it again
  mb_audio_reset(&a);
  apply();
  CHECK(a.active && a.cat == MB_AS_PLAYBACK && last.set_cat && last.activate);

  // a failed activation (or category) leaves it for the next change to try again
  reset();
  fail_act = 1;
  media(1, 1);
  CHECK(!a.active && a.cat == MB_AS_PLAYBACK);
  fail_act = 0;
  apply();
  CHECK(a.active && last.activate && !last.set_cat);
  reset();
  fail_set = 1;
  media(1, 1);
  CHECK(a.cat == MB_AS_NONE && !a.active);
  fail_set = 0;
  apply();
  CHECK(a.cat == MB_AS_PLAYBACK && a.active);

  // a view may play at once only when the session sounds past the switch (a muted one too: in Ambient)
  reset();
  c.media_audible = c.media_running = 1;
  c.gen++;
  CHECK(!mb_audio_ready(&c, &a));
  apply();
  CHECK(mb_audio_ready(&c, &a));
  // not while a claim has changed since the apply that set it (it may be undoing it): the apply queued is waited for
  c.media_audible = c.media_running = 0;
  c.gen++;
  c.media_audible = c.media_running = 1;
  c.gen++;
  CHECK(!mb_audio_ready(&c, &a));
  apply();
  CHECK(mb_audio_ready(&c, &a));
  // a stream's engine running: the session is its own, a view plays once the apply has read the claims
  streams(1);
  media(1, 1);
  CHECK(a.cat == MB_AS_PLAYBACK_MIX && mb_audio_ready(&c, &a));
  c.media_running = c.media_audible = 0;
  c.gen++;
  CHECK(!mb_audio_ready(&c, &a));  // (any change of the claims waits for the apply that reads it)
  apply();
  CHECK(mb_audio_ready(&c, &a));
  // no sound wanted at all: nothing to wait for
  reset();
  CHECK(mb_audio_ready(&c, &a));
  c.gen++;
  CHECK(mb_audio_ready(&c, &a));

  // a muted play waits for Ambient too: after an audible play was paused (Playback stays set, deactivated) it must
  // not start in that category (AVPlayer would activate it, stopping other apps' music)
  reset();
  media(1, 1);
  media(0, 0);
  CHECK(a.cat == MB_AS_PLAYBACK && !a.active);
  c.media_running = 1;
  c.gen++;
  CHECK(!mb_audio_ready(&c, &a));
  apply();
  CHECK(a.cat == MB_AS_AMBIENT && a.active && mb_audio_ready(&c, &a));

  // unmuted directly while it plays: no deactivation, Ambient to Playback
  reset();
  media(0, 1);
  CHECK(a.cat == MB_AS_AMBIENT && a.active);
  media(1, 1);
  CHECK(a.cat == MB_AS_PLAYBACK && a.active && deactivations == 0 && last.set_cat && !last.activate && !last.deactivate);

  // interrupted, then all claims let go: nothing to deactivate
  reset();
  media(1, 1);
  mb_audio_interrupted(&a);
  media(0, 0);
  CHECK(!a.active && deactivations == 0 && !last.deactivate);

  // a corrective set (the live category was changed by another) that fails: not active, no category recorded, and the
  // next decision sets and activates again
  reset();
  c.media_audible = c.media_running = 1;
  c.gen++;
  a.cat = MB_AS_PLAYBACK;
  a.active = 0;
  live_off = 1;
  fail_set = 1;
  apply();
  CHECK(!a.active && a.cat == MB_AS_NONE && !mb_audio_ready(&c, &a) && !last_ok);
  fail_set = live_off = 0;
  last = mb_audio_decide(&c, &a);
  CHECK(last.set_cat && last.activate);
  apply();
  CHECK(a.active && a.cat == MB_AS_PLAYBACK && last_ok);

  // an interruption landing between the session calls and the commit is not overwritten (and the apply says so)
  reset();
  c.media_audible = c.media_running = 1;
  c.gen++;
  mid_lost = 1;
  apply();
  CHECK(!a.active && !last_ok && a.gen == c.gen && !mb_audio_ready(&c, &a));
  last = mb_audio_decide(&c, &a);
  CHECK(last.activate);
  apply();
  CHECK(a.active && last_ok);
  // a media services reset likewise
  reset();
  c.media_audible = c.media_running = 1;
  c.gen++;
  mid_lost = 2;
  apply();
  CHECK(!a.active && a.cat == MB_AS_NONE && !last_ok);
  last = mb_audio_decide(&c, &a);
  CHECK(last.set_cat && last.activate);

  // the claims change while an apply is in flight (between its snapshot and its commit): what it set is recorded, the
  // view is not ready, and the next apply sets what is wanted now
  reset();
  c.media_audible = c.media_running = 1;
  c.gen++;
  {
    unsigned g = c.gen, l = a.lost;
    MBAudioAction ra = mb_audio_decide(&c, &a);
    CHECK(ra.set_cat && ra.activate);
    c.media_audible = 0;  // muted meanwhile
    c.gen++;
    CHECK(mb_audio_commit(&a, &ra, g, l, 1, 1, 1, 1));
    CHECK(a.cat == MB_AS_PLAYBACK && a.active && !mb_audio_ready(&c, &a));
    apply();
    CHECK(a.cat == MB_AS_AMBIENT && a.active && mb_audio_ready(&c, &a) && last.set_cat && !last.activate &&
          deactivations == 0);
  }

  // an activation that went through while the system reset the session: not recorded as ours, yet deactivated once
  // no one wants the session (it may hold)
  reset();
  c.media_audible = c.media_running = 1;
  c.gen++;
  mid_lost = 2;
  apply();
  CHECK(!a.active && a.stray && !last_ok);
  media(0, 0);
  CHECK(last.deactivate && deactivations == 1 && !a.active && !a.stray);
  media(0, 0);
  CHECK(!last.deactivate && deactivations == 1);

  printf("audio_session_test: %d checks passed\n", checks);
  return 0;
}
