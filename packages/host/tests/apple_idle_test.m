// The system's idle seconds on macOS (packages/host/native/mac_idle.h): the window server's reading, a number of
// seconds or -1.

#import <Foundation/Foundation.h>

#include <stdio.h>

#include "mac_idle.h"

int main(void) {
  double s = mb_mac_system_idle_seconds();
  printf("apple_idle_test: the system's reading %.3f s\n", s);
  if (!(s >= 0.0 || s == -1.0)) {
    fprintf(stderr, "FAIL the reading %.3f: neither seconds nor -1\n", s);
    return 1;
  }
  printf("apple_idle_test: ok\n");
  return 0;
}
