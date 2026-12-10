// EXPERIMENT (cdp probe, never for main): every step the probe app tells (its CDPSTEP lines, CDPPROBE_DUMP=1) is read
// by the host as the order it is: the key after its tag names it. Reads the lines from the file named, or a few of its
// own; 0 where every one is read right.
#include <stdio.h>
#include <string.h>
#include "../native/cdp_probe_ops.h"

static int want_of(const jv *o) {
  for (int i = 0; i < o->n; i++) {
    const char *k = o->keys[i];
    if (!strcmp(k, "tag") || !strcmp(k, "params") || !strcmp(k, "seek") || !strcmp(k, "session")) continue;
    if (!strcmp(k, "call")) return CDP_OP_CALL;
    if (!strcmp(k, "listen")) return CDP_OP_LISTEN;
    if (!strcmp(k, "info")) return CDP_OP_INFO;
    if (!strcmp(k, "devtools")) return CDP_OP_DEVTOOLS;
    if (!strcmp(k, "state")) return CDP_OP_STATE;
    if (!strcmp(k, "offthread")) return CDP_OP_OFFTHREAD;
    if (!strcmp(k, "attach_other")) return CDP_OP_ATTACH;
    if (!strcmp(k, "create_close")) return CDP_OP_CREATE;
    if (!strcmp(k, "latency")) return CDP_OP_LATENCY;
    if (!strcmp(k, "where")) return CDP_OP_WHERE;
    if (!strcmp(k, "storage_ctx")) return CDP_OP_STORAGE_CTX;
    if (!strcmp(k, "preview")) return CDP_OP_PREVIEW;
    if (!strcmp(k, "load_retry")) return CDP_OP_LOAD_RETRY;
    if (!strcmp(k, "xctx")) return CDP_OP_XCTX;
    return -1;
  }
  return -1;
}

static int check(const char *json, int *ops_seen) {
  const char *p = json;
  jv o;
  memset(&o, 0, sizeof o);
  if (!jparse(&p, &o, 0)) {
    printf("FAIL unparsed: %s\n", json);
    return 1;
  }
  int got = cdp_op_of(&o), want = want_of(&o);
  const char *tag = cdp_str(&o, "tag");
  int bad = got == CDP_OP_UNKNOWN || got != want || !tag;
  if (bad) printf("FAIL %s: read as %s, is %s: %s\n", tag ? tag : "(no tag)", cdp_op_name(got), cdp_op_name(want), json);
  else ops_seen[got]++;
  jv_free(&o);
  return bad;
}

int main(int argc, char **argv) {
  int fails = 0, n = 0, ops_seen[32] = {0};
  if (argc > 1) {
    FILE *f = fopen(argv[1], "r");
    if (!f) return 2;
    static char line[65536];
    while (fgets(line, sizeof line, f)) {
      if (strncmp(line, "CDPSTEP ", 8)) continue;
      char *j = strchr(line + 8, ' ');
      j = j ? strchr(j + 1, ' ') : NULL;
      if (!j) continue;
      j[strcspn(j, "\r\n")] = 0;
      fails += check(j + 1, ops_seen);
      n++;
    }
    fclose(f);
  } else {
    const char *own[] = {
        "{\"tag\":\"a\",\"call\":\"Runtime.evaluate\",\"params\":\"{}\"}",
        "{\"tag\":\"b\",\"listen\":\"Page.loadEventFired\"}",
        "{\"tag\":\"c\",\"info\":1}",
        "{\"tag\":\"d\",\"devtools\":0}",
        "{\"tag\":\"e\",\"state\":\"a0\"}",
        "{\"tag\":\"f\",\"offthread\":\"Runtime.evaluate\"}",
        "{\"tag\":\"g\",\"attach_other\":1}",
        "{\"tag\":\"h\",\"create_close\":1}",
        "{\"tag\":\"i\",\"latency\":20}",
        "{\"tag\":\"j\",\"where\":1}",
        "{\"tag\":\"k\",\"storage_ctx\":1}",
        "{\"tag\":\"l\",\"preview\":1}",
        "{\"tag\":\"m\",\"load_retry\":3}",
        "{\"tag\":\"n\",\"xctx\":3}",
    };
    for (size_t i = 0; i < sizeof own / sizeof *own; i++, n++) fails += check(own[i], ops_seen);
  }
  printf("cdp_probe_ops_test: %d steps, %d read wrong;", n, fails);
  for (int op = 1; op <= CDP_OP_XCTX; op++) printf(" %s=%d", cdp_op_name(op), ops_seen[op]);
  printf("\n");
  return fails || n == 0;
}
