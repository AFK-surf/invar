// The system's idle seconds on macOS (hostapi::system_idle_seconds): the seconds since the last input event of any
// kind in the login session, as the window server counts them (every app's, not only this one's). Any thread; nothing
// of the window's. Included by mac_app.m and its test (packages/host/tests/apple_idle_test.m).

#ifndef MB_MAC_IDLE_H
#define MB_MAC_IDLE_H

#include <ApplicationServices/ApplicationServices.h>
#include <math.h>

static double mb_mac_system_idle_seconds(void) {
  double s = CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateCombinedSessionState, kCGAnyInputEventType);
  return (isfinite(s) && s >= 0.0) ? s : -1.0;
}

#endif
