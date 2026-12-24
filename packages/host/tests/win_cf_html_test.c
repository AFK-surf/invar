// Where the fragment is in Windows' HTML clipboard format (win_cf_html.h), and what of another program's block is refused.
//   cc -std=c99 -Wall -Wextra -Werror -fsanitize=address,undefined -Ipackages/host/native \
//     packages/host/tests/win_cf_html_test.c -o target/win_cf_html_test && target/win_cf_html_test
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win_cf_html.h"

static int failed = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

// The fragment of `s` (`n` bytes, in a block of just that size: a byte read past it is the sanitizer's to see), "" none.
static const char *fragment_n(const char *s, size_t n) {
  static char out[4096];
  char *block = (char *)malloc(n ? n : 1);
  size_t from = 7, to = 7;
  out[0] = 0;
  if (!block) return "no memory";
  memcpy(block, s, n);
  if (mb_cf_html_fragment(block, n, &from, &to)) {
    if (from >= to || to > n) {
      free(block);
      return "past the block";
    }
    memcpy(out, block + from, to - from);
    out[to - from] = 0;
  } else {
    CHECK(from == 7 && to == 7);
  }
  free(block);
  return out;
}

static char page[4096];
static size_t body_at;
// A block whose header says `start` and `end` as they are written, then `body`; both offsets as wide as they come.
static size_t block_of(const char *start, const char *end, const char *body) {
  snprintf(page, sizeof page, "Version:0.9\r\nStartHTML:00000000\r\nEndHTML:00000000\r\n%s%s%s%s%s%sSourceURL:https://example.com/a?b=c:d\r\n",
           start ? "StartFragment:" : "", start ? start : "", start ? "\r\n" : "", end ? "EndFragment:" : "", end ? end : "",
           end ? "\r\n" : "");
  body_at = strlen(page);
  strcat(page, body);
  return strlen(page);
}
// The same, the offsets counted from the body's start.
static const char *read_at(long from, long to, const char *body) {
  char a[32], b[32];
  snprintf(a, sizeof a, "%010d", 0);
  block_of(a, a, body);
  long base = (long)body_at;
  snprintf(a, sizeof a, "%010ld", base + from);
  snprintf(b, sizeof b, "%010ld", base + to);
  size_t n = block_of(a, b, body);
  CHECK((long)body_at == base);
  return fragment_n(page, n + 1);  // (its NUL with it, as the clipboard has it)
}

int main(void) {
  const char *html = "<html><body><!--StartFragment--><b>caf\xC3\xA9 \xE4\xBD\xA0\xF0\x9F\x98\x80</b><!--EndFragment--></body></html>";
  long from = (long)(strstr(html, "<b>") - html), to = (long)(strstr(html, "<!--End") - html), all = (long)strlen(html);
  // the fragment alone, its offsets bytes and not characters
  CHECK(!strcmp(read_at(from, to, html), "<b>caf\xC3\xA9 \xE4\xBD\xA0\xF0\x9F\x98\x80</b>"));
  CHECK(!strcmp(read_at(0, all, html), html));
  // the wrong way round, nothing between
  CHECK(!strcmp(read_at(to, from, html), ""));
  CHECK(!strcmp(read_at(from, from, html), ""));
  // past the end, by one and by much
  CHECK(!strcmp(read_at(from, all + 1, html), ""));
  CHECK(!strcmp(read_at(from, all + 100000, html), ""));
  CHECK(!strcmp(read_at(all + 1, all + 2, html), ""));
  // in the header
  CHECK(!strcmp(read_at(-1, to, html), ""));
  // within a character, at either end
  long accent = (long)(strstr(html, "\xC3\xA9") - html);
  CHECK(!strcmp(read_at(accent + 1, to, html), ""));
  CHECK(!strcmp(read_at(from, accent + 1, html), ""));
  CHECK(!strcmp(read_at(from, accent + 2, html), "<b>caf\xC3\xA9"));

  // an offset missing, negative, no number, too large for any
  static const char *const bad[] = {NULL, "", " ", "-1", "-0000000200", "+200", "0x0000c8", "200abc", "2 00", "200.0",
                                    "4294967296", "18446744073709551616", "18446744073709551816", "99999999999999999999999999"};
  for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
    size_t n = block_of(bad[i], "0000000240", html);
    CHECK(!strcmp(fragment_n(page, n), ""));
    n = block_of("0000000200", bad[i], html);
    CHECK(!strcmp(fragment_n(page, n), ""));
  }

  // too large by just what makes it a good one again in 64 bits
  for (int which = 0; which < 3; which++) {
    char a[32], b[32];
    long at[2] = {0, 0};
    for (int pass = 0; pass < 2; pass++) {
      snprintf(a, sizeof a, which == 0 ? "1844674407370955%04ld" : "%020ld", at[0] + (which == 0 ? 1616 : 0));
      snprintf(b, sizeof b, which == 1 ? "1844674407370955%04ld" : "%020ld", at[1] + (which == 1 ? 1616 : 0));
      block_of(a, b, html);
      at[0] = (long)body_at + from, at[1] = (long)body_at + to;
    }
    CHECK((strlen(fragment_n(page, strlen(page))) > 0) == (which == 2));
  }

  // cut short anywhere: never what was not there
  read_at(from, to, html);
  size_t whole = strlen(page), need = body_at + (size_t)to;
  char kept[4096];
  memcpy(kept, page, whole + 1);
  for (size_t n = 0; n <= whole; n++) CHECK((strlen(fragment_n(kept, n)) > 0) == (n >= need));
  // a block larger than its words (they end at the NUL): nothing past it
  memset(kept + need - 2, 0, 200);
  CHECK(!strcmp(fragment_n(kept, need + 150), ""));

  // lines ended by LF or CR alone, spaces round a number, the names in another order
  CHECK(!strcmp(fragment_n("EndFragment: 38 \nStartFragment:0037\n<b>x", 40), "b"));
  CHECK(!strcmp(fragment_n("StartFragment:33\rEndFragment:34\r<b>x", 37), "b"));
  // the same said twice, a name in the page and not its header, another name's
  CHECK(!strcmp(fragment_n("StartFragment:51\nStartFragment:51\nEndFragment:52\n<b>x", 54), ""));
  CHECK(!strcmp(fragment_n("Version:1.0\n<b>\nStartFragment:12\nEndFragment:14\n", 48), ""));
  CHECK(!strcmp(fragment_n("StartSelection:33\nEndSelection:34\n<b>x", 38), ""));
  CHECK(!strcmp(fragment_n("", 0), ""));
  CHECK(!strcmp(fragment_n("no header", 9), ""));
  if (!failed) printf("win_cf_html_test: ok\n");
  return failed;
}
