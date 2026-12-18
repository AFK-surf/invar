#include <stdio.h>
#include "gpu_tier.h"

static int check(const char *renderer, int expected) {
  int actual = mb_gles_renderer_is_low_end(renderer);
  if (actual == expected) return 0;
  fprintf(stderr, "%s: expected low_end=%d, got %d\n", renderer ? renderer : "(null)", expected, actual);
  return 1;
}

int main(void) {
  const char *low[] = {
    "SwiftShader", "ANGLE (Google, Vulkan 1.3 (SwiftShader Device (Subzero)))",
    "llvmpipe (LLVM 15.0.7, 256 bits)", "softpipe",
    "Mali-G57", "Mali-G57 MC1", "Mali-G57 MC2", "Mali-G57 MC2 (r0p0)",
    "Mali-G57 MP2", "ARM Mali-G57MC2", "mALi - G57 ( mc 2 )", "Mali-G52", "Mali-G52 MC1",
    "Mali-G52 MC2", "Mali-G31", "Mali-T720", "Mali-T880", "Mali-400 MP", "Mali-450",
    "Adreno 300", "Adreno (TM) 405", "Adreno 499", "Adreno 500", "Adreno (TM) 506",
    "Adreno (TM) 510", "Adreno 512", "Adreno (TM) 610", "Adreno (TM) 612",
    "Adreno (TM) 613", "ANGLE (Qualcomm, aDrEno(TM)\t 610, OpenGL ES 3.2)",
    "PowerVR Rogue GE8320", "PowerVR GE8100", "PowerVR GM9446", "PowerVR SGX 544MP"
  };
  const char *other[] = {
    NULL, "", "   ", "Unknown", "Mali-G57 MC3", "Mali-G57 MC4", "Mali-G57 MC5",
    "Mali-G57 MC6", "Mali-G57 MC12", "Mali-G57MC20", "Mali-G57 ( MC 4 )",
    "Mali-G57 MP4", "Mali-G57 MC", "Mali-G570", "Mali-G520", "Mali-G68", "Mali-G76", "Mali-G77",
    "Mali-G78", "Mali-G610", "Mali-G710", "Mali-G715", "Immortalis-G715",
    "Immortalis-G720", "Immortalis-G925", "Adreno 299", "Adreno 513", "Adreno 611",
    "Adreno (TM) 618", "Adreno (TM) 619", "Adreno 620", "Adreno 630", "Adreno (TM) 640",
    "Adreno (TM) 650", "Adreno 660", "Adreno (TM) 730", "Adreno (TM) 740",
    "Adreno (TM) 750", "Adreno (TM) 830", "Adreno (TM) 6100", "Adreno (TM)",
    "Mali-Titan", "PowerVR Gen 2", "PowerVR Rogue GX6450", "Xclipse 920", "Xclipse 940", "Apple M5"
  };
  int failures = 0;
  for (size_t i = 0; i < sizeof low / sizeof *low; i++) failures += check(low[i], 1);
  for (size_t i = 0; i < sizeof other / sizeof *other; i++) failures += check(other[i], 0);
  if (!mb_glass_kept_on_low_end("liquid") || mb_glass_kept_on_low_end("solid") ||
      mb_glass_kept_on_low_end("") || mb_glass_kept_on_low_end(NULL) || mb_glass_kept_on_low_end("LIQUID")) {
    fprintf(stderr, "unexpected INVAR_GLASS override\n");
    failures++;
  }
  if (failures) return 1;
  puts("gpu_tier_test: OK");
  return 0;
}
