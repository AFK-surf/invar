// The system's idle seconds on Linux (packages/host/native/linux_idle.h): whatever the session has, a number of seconds
// or -1, in about the time one bounded ask takes; and where there is no session bus and no display (a headless runner),
// -1 at once, the bus never autolaunched.

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "linux_idle.h"

static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int main(void) {
  int failed = 0;
  double t0 = now_ms();
  double s = mb_linux_system_idle_seconds();
  double took = now_ms() - t0;
  printf("linux_idle_test: as this session is: %.3f s, read in %.1f ms (bus %s, XDG_SESSION_TYPE=%s, DISPLAY=%s)\n", s,
         took, mb_linux_idle_bus_there() ? "there" : "none", getenv("XDG_SESSION_TYPE") ? getenv("XDG_SESSION_TYPE") : "",
         getenv("DISPLAY") ? getenv("DISPLAY") : "");
  // (each way on its own, so a run says which one read it)
  printf("linux_idle_test: GNOME's idle monitor %.3f s, the X screen saver extension %.3f s\n", mb_linux_idle_mutter(),
         mb_linux_idle_x11());
  if (!(s >= 0.0 || s == -1.0)) {
    fprintf(stderr, "FAIL the reading %.3f: neither seconds nor -1\n", s);
    failed = 1;
  }
  // (two asks at most, each bounded to MB_LINUX_IDLE_ASK_MS, and the bus's connecting)
  if (took > 4.0 * MB_LINUX_IDLE_ASK_MS) {
    fprintf(stderr, "FAIL the reading took %.1f ms\n", took);
    failed = 1;
  }
  // (whether the X server may be asked, each way a session says what it is)
  struct {
    const char *type, *wayland, *display;
    int allowed;
  } cases[] = {
      {"wayland", NULL, ":0", 0},  // a Wayland session with XWayland's DISPLAY
      {NULL, "wayland-0", ":0", 0},  // WAYLAND_DISPLAY alone says Wayland
      {"x11", "wayland-0", ":0", 0},  // either says it
      {"x11", NULL, ":0", 1},  // an X11 session
      {NULL, NULL, ":1", 1},  // no session type said, a display named
      {"x11", "", ":0", 1},  // an empty WAYLAND_DISPLAY says nothing
      {"x11", NULL, "", 0},  // an empty DISPLAY: none
      {NULL, NULL, NULL, 0},  // nothing named
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    int got = mb_linux_idle_x11_allowed(cases[i].type, cases[i].wayland, cases[i].display);
    if (got != cases[i].allowed) {
      fprintf(stderr, "FAIL case %zu: X11 allowed %d, want %d\n", i, got, cases[i].allowed);
      failed = 1;
    }
  }
  // (a Wayland session: its X server, XWayland's, sees only its own clients' input, so the X screen saver extension is
  // never asked there, whatever DISPLAY says)
  const char *had_display = getenv("DISPLAY");
  setenv("DISPLAY", had_display && *had_display ? had_display : ":0", 1);
  setenv("WAYLAND_DISPLAY", "wayland-0", 1);
  if (mb_linux_idle_x11() != -1.0) {
    fprintf(stderr, "FAIL the X screen saver extension asked with WAYLAND_DISPLAY set\n");
    failed = 1;
  }
  unsetenv("WAYLAND_DISPLAY");
  setenv("XDG_SESSION_TYPE", "wayland", 1);
  if (mb_linux_idle_x11() != -1.0) {
    fprintf(stderr, "FAIL the X screen saver extension asked with XDG_SESSION_TYPE=wayland\n");
    failed = 1;
  }
  unsetenv("XDG_SESSION_TYPE");
  printf("linux_idle_test: a Wayland session never asks the X screen saver extension\n");
  unsetenv("DBUS_SESSION_BUS_ADDRESS");
  unsetenv("XDG_RUNTIME_DIR");
  unsetenv("DISPLAY");
  unsetenv("WAYLAND_DISPLAY");
  t0 = now_ms();
  s = mb_linux_system_idle_seconds();
  took = now_ms() - t0;
  printf("linux_idle_test: with no bus and no display: %.3f s, read in %.3f ms\n", s, took);
  if (s != -1.0 || took > 50.0) {
    fprintf(stderr, "FAIL with no bus and no display: %.3f s in %.3f ms, want -1 at once\n", s, took);
    failed = 1;
  }
  if (failed) return 1;
  printf("linux_idle_test: ok\n");
  return 0;
}
