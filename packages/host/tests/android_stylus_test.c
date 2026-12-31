// The real JNI entry points with an app callback, including nested dispatch.
#include <assert.h>
#include <sys/resource.h>
#ifndef RUSAGE_THREAD
#define RUSAGE_THREAD 1
#endif
#include "android_host.c"

static int samples;
static void sample(int32_t wid, int32_t kind, double x, double y, int32_t id) {
  double buf[7] = {-1};
  int slots = mb_host_event_stylus(buf, 7);
  samples++;
  if (id == 4 && kind == 14) {
    assert(x == 10 && y == 12 && mb_host_event_time() == 100.5);
    assert(slots == 7 && buf[0] == 2 && buf[1] == 1.5 && buf[2] == 0);
    assert(buf[3] == .5 && buf[4] == 1 && buf[5] == 0 && buf[6] == 7);
    assert(!mb_host_event_stylus(NULL, 7) && !mb_host_event_stylus(buf, 6));
    Java_dev_invar_Native_touch(NULL, NULL, 11, 3, 1, 1, 101);
    assert(mb_host_event_time() == 100.5 && mb_host_event_stylus(buf, 7) == 7 && buf[1] == 1.5);
  } else {
    assert(slots == 0 && buf[0] == -1);
  }
}

int main(void) {
  cb.pointer = sample;
  Java_dev_invar_Native_stylus(NULL, NULL, 14, 4, 10, 12, 100.5, 2, 1.5, 0, .5, 1, 7);
  Java_dev_invar_Native_touch(NULL, NULL, 13, 4, 10, 12, 102);
  Java_dev_invar_Native_touch(NULL, NULL, 10, 4, 10, 12, 103);
  Java_dev_invar_Native_pointer(NULL, NULL, 0, 1, 2, 104);
  double buf[7];
  assert(samples == 5 && mb_host_event_time() == -1 && mb_host_event_stylus(buf, 7) == 0);
  puts("android_stylus_test: ok");
  return 0;
}
