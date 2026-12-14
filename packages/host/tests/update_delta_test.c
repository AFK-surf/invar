// update_delta.h, the desktop hosts' delta applier, held to the delta `invar-updater make-delta` makes
// (packages/updater_cli, through updater_pkg's encoder): the committed fixture is that command's output for the tree
// built below, and packages/updater_cli/src/publish_test.pion pins its SHA-256, so a change on either side fails one of
// the two tests. Refused deltas (cut short, wrong old files, unsafe paths, a size the feed does not say) are checked too.
//   cc -O2 -Ipackages/host/native packages/host/tests/update_delta_test.c -o target/update_delta_test
//   target/update_delta_test
// With arguments it applies any tree delta, as a host would, and checks what it makes:
//   target/update_delta_test <delta> <old-root> <new-file>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "update_delta.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static const char *FIXTURE = "packages/host/tests/fixtures/update_delta_tree.sfdelta";
// make-delta's output for the tree below (publish_test.pion's FIXTURE_DELTA_SHA256).
static const char *FIXTURE_SHA256 = "965912fb289cda8887d17a9a1d1b37f35279a84b44167ded450990c4894c16a3";

typedef struct {
  unsigned char *p;
  size_t n, cap;
} Buf;

static void buf_put(Buf *b, const unsigned char *p, size_t n) {
  if (b->n + n > b->cap) {
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < b->n + n) cap *= 2;
    b->p = (unsigned char *)realloc(b->p, cap);
    if (!b->p) abort();
    b->cap = cap;
  }
  memcpy(b->p + b->n, p, n);
  b->n += n;
}

// publish_test.pion's lcg_bytes: x = x * 1103515245 + 12345 (mod 2^32), each byte (x >> 16) & 0xFF.
static void lcg_put(Buf *b, uint32_t x, size_t n) {
  size_t i;
  for (i = 0; i < n; i++) {
    unsigned char c;
    x = x * 1103515245u + 12345u;
    c = (unsigned char)((x >> 16) & 0xFF);
    buf_put(b, &c, 1);
  }
}

static void alpha_put(Buf *b) {
  int i;
  for (i = 0; i < 40; i++) buf_put(b, (const unsigned char *)"alpha\n", 6);
}

// The old tree, by path: a.txt, lib/b.bin, lib/sub/c.dat.
static unsigned char *tree_read(void *ctx, const char *path, size_t *size) {
  Buf b = {0};
  (void)ctx;
  if (strcmp(path, "a.txt") == 0) {
    alpha_put(&b);
  } else if (strcmp(path, "lib/b.bin") == 0) {
    lcg_put(&b, 1, 3000);
  } else if (strcmp(path, "lib/sub/c.dat") == 0) {
    lcg_put(&b, 2, 1500);
  } else {
    return NULL;
  }
  *size = b.n;
  return b.p;
}

// The same tree with lib/b.bin one byte off.
static unsigned char *tree_read_changed(void *ctx, const char *path, size_t *size) {
  unsigned char *p = tree_read(ctx, path, size);
  if (p && strcmp(path, "lib/b.bin") == 0) p[17] ^= 1;
  return p;
}

static void fixture_new(Buf *b) {
  Buf lib = {0}, c = {0};
  size_t i;
  lcg_put(&lib, 1, 3000);
  for (i = 1000; i < 1016; i++) lib.p[i] ^= 0x5A;
  lcg_put(&c, 2, 1500);
  alpha_put(b);
  buf_put(b, lib.p, lib.n);
  lcg_put(b, 3, 700);
  buf_put(b, c.p, 1200);
  free(lib.p);
  free(c.p);
}

static int buf_write(void *ctx, const unsigned char *p, size_t n) {
  buf_put((Buf *)ctx, p, n);
  return 1;
}

static unsigned char *read_file(const char *path, size_t *size) {
  FILE *f = fopen(path, "rb");
  Buf b = {0};
  unsigned char tmp[65536];
  size_t k;
  if (!f) return NULL;
  while ((k = fread(tmp, 1, sizeof tmp, f)) > 0) buf_put(&b, tmp, k);
  fclose(f);
  if (!b.p) b.p = (unsigned char *)malloc(1);
  *size = b.n;
  return b.p;
}

static unsigned char *root_read(void *ctx, const char *path, size_t *size) {
  char full[8192];
  if (snprintf(full, sizeof full, "%s/%s", (const char *)ctx, path) >= (int)sizeof full) return NULL;
  return read_file(full, size);
}

static void sha_hex(const unsigned char *p, size_t n, char out[65]) {
  ud_sha256 s;
  unsigned char d[32];
  int i;
  ud_sha256_init(&s);
  ud_sha256_update(&s, p, n);
  ud_sha256_final(&s, d);
  for (i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

// <delta> <old-root> <new-file>: applied as a host applies it, what it makes compared to <new-file>.
static int apply_given(const char *delta_path, const char *root, const char *new_path) {
  size_t dn = 0, nn = 0;
  unsigned char *d = read_file(delta_path, &dn), *want = read_file(new_path, &nn);
  Buf made = {0};
  const char *why;
  char got_hex[65], want_hex[65];
  int same;
  if (!d || !want) {
    fprintf(stderr, "cannot read %s\n", !d ? delta_path : new_path);
    free(d);
    free(want);
    return 1;
  }
  why = ud_apply(d, dn, root_read, (void *)root, buf_write, &made, (uint64_t)nn);
  if (why) {
    fprintf(stderr, "refused: %s\n", why);
    free(d);
    free(want);
    free(made.p);
    return 1;
  }
  same = made.n == nn && (nn == 0 || memcmp(made.p, want, nn) == 0);
  sha_hex(made.p ? made.p : (const unsigned char *)"", made.n, got_hex);
  sha_hex(want, nn, want_hex);
  printf("{\"made_size\":%zu,\"made_sha256\":\"%s\",\"new_sha256\":\"%s\",\"same\":%s}\n", made.n, got_hex, want_hex,
         same ? "true" : "false");
  free(d);
  free(want);
  free(made.p);
  return same ? 0 : 1;
}

int main(int argc, char **argv) {
  size_t dn = 0;
  unsigned char *d;
  Buf want = {0}, made = {0};
  char hex[65];
  if (argc == 4) return apply_given(argv[1], argv[2], argv[3]);

  d = read_file(FIXTURE, &dn);
  CHECK(d != NULL);
  if (!d) return 1;
  sha_hex(d, dn, hex);
  CHECK(strcmp(hex, FIXTURE_SHA256) == 0);
  fixture_new(&want);

  // the tree's delta applied: the new package byte for byte
  CHECK(ud_apply(d, dn, tree_read, NULL, buf_write, &made, 0) == NULL);
  CHECK(made.n == want.n && memcmp(made.p, want.p, want.n) == 0);
  made.n = 0;
  CHECK(ud_apply(d, dn, tree_read, NULL, buf_write, &made, (uint64_t)want.n) == NULL);
  CHECK(made.n == want.n);

  // refused: another made size than the feed's, other old files, cut short, unsafe names, no files
  made.n = 0;
  CHECK(ud_apply(d, dn, tree_read, NULL, buf_write, &made, (uint64_t)want.n + 1) != NULL);
  CHECK(ud_apply(d, dn, tree_read_changed, NULL, buf_write, &made, 0) != NULL);
  CHECK(made.n == 0);
  CHECK(ud_apply(d, dn - 1, tree_read, NULL, buf_write, &made, 0) != NULL);
  {
    // the first name, "a.txt" (after magic and n_files, u16 length), made "../xt"
    unsigned char *bad = (unsigned char *)malloc(dn);
    memcpy(bad, d, dn);
    CHECK(bad[12] == 5 && memcmp(bad + 14, "a.txt", 5) == 0);
    memcpy(bad + 14, "../xt", 5);
    CHECK(ud_apply(bad, dn, tree_read, NULL, buf_write, &made, 0) != NULL);
    memcpy(bad + 14, "a\\txt", 5);
    CHECK(ud_apply(bad, dn, tree_read, NULL, buf_write, &made, 0) != NULL);
    memset(bad + 8, 0, 4);
    CHECK(ud_apply(bad, dn, tree_read, NULL, buf_write, &made, 0) != NULL);
    free(bad);
  }

  free(d);
  free(want.p);
  free(made.p);
  if (!failed) printf("update_delta_test: ALL PASS\n");
  return failed;
}
