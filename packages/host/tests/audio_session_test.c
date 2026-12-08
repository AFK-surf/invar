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
static int fail_set, fail_act, deactivations;

// the session queue's block: decide, "call" the session, commit
static void apply(void) {
  unsigned gen = c.gen;
  last = mb_audio_decide(&c, &a);
  int set_ok = !(last.set_cat && fail_set), act_ok = !(last.activate && fail_act);
  if (last.deactivate) deactivations++;
  mb_audio_commit(&a, &last, gen, set_ok, act_ok);
}
static void reset(void) {
  MBAudioClaims z = {0, 0, 0, 0, 0};
  MBAudioApplied za = {MB_AS_NONE, 0, 0};
  c = z;
  a = za;
  fail_set = fail_act = deactivations = 0;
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

  // a view may play at once only when the session sounds past the switch (a muted one always may)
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
  c.media_running = 1;
  c.gen++;
  CHECK(mb_audio_ready(&c, &a));
  reset();
  c.media_running = 1;
  CHECK(mb_audio_ready(&c, &a));

  printf("audio_session_test: %d checks passed\n", checks);
  return 0;
}
