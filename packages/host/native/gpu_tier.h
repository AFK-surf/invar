#ifndef MB_GPU_TIER_H
#define MB_GPU_TIER_H

#include <ctype.h>
#include <string.h>

// GL_RENDERER can wrap a model in a vendor name or an ANGLE description.
static const char *mb_gpu_skip(const char *s) {
  while (isspace((unsigned char)*s) || *s == '(' || *s == ')' || *s == '-') s++;
  return s;
}

static int mb_gpu_take(const char **s, const char *word) {
  const char *p = *s;
  while (*word) {
    if (tolower((unsigned char)*p) != *word) return 0;
    p++;
    word++;
  }
  *s = mb_gpu_skip(p);
  return 1;
}

// Match the whole model number. No known model here needs more than three digits.
static int mb_gpu_number(const char **s) {
  const char *p = *s;
  int n = 0;
  while (*p >= '0' && *p <= '9') {
    if (p - *s == 3) return -1;
    n = n * 10 + (*p++ - '0');
  }
  if (p == *s) return -1;
  *s = mb_gpu_skip(p);
  return n;
}

static int mb_gles_renderer_is_low_end(const char *renderer) {
  if (!renderer) return 0;
  for (const char *p = renderer; *p; p++) {
    if (p != renderer && isalnum((unsigned char)p[-1])) continue;
    const char *s = p;
    if (mb_gpu_take(&s, "swiftshader") || mb_gpu_take(&s, "llvmpipe") ||
        mb_gpu_take(&s, "softpipe")) return 1;
    if (mb_gpu_take(&s, "mali")) {
      if (mb_gpu_take(&s, "g")) {
        int model = mb_gpu_number(&s);
        if (model != 57) return model == 31 || model == 52;
        // G57 also ships without a core count.
        if (!mb_gpu_take(&s, "mc") && !mb_gpu_take(&s, "mp")) return 1;
        int cores = mb_gpu_number(&s);
        return cores == 1 || cores == 2;
      }
      if (mb_gpu_take(&s, "t")) return isdigit((unsigned char)*s) != 0;
      int model = mb_gpu_number(&s);
      return model == 400 || model == 450;
    }
    if (mb_gpu_take(&s, "adreno")) {
      mb_gpu_take(&s, "tm");
      int model = mb_gpu_number(&s);
      return (model >= 300 && model <= 512) || model == 610 || model == 612 || model == 613;
    }
    if (mb_gpu_take(&s, "powervr")) {
      mb_gpu_take(&s, "rogue");
      return (mb_gpu_take(&s, "ge") || mb_gpu_take(&s, "gm") || mb_gpu_take(&s, "sgx")) &&
             isdigit((unsigned char)*s);
    }
  }
  return 0;
}

static int mb_glass_kept_on_low_end(const char *env_val) {
  return env_val && strcmp(env_val, "liquid") == 0;
}

#endif
