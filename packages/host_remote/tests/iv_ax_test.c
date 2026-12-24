// The reader of set_ax_tree's updates (native/iv_ax.c), as an embedder compiles it: what it reads, what a newer host
// says passed over, an update cut short or out of memory leaving the tree as it was, and updates broken at random.
//   cc -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=all \
//     packages/host_remote/tests/iv_ax_test.c -o target/iv_ax_test && target/iv_ax_test [updates to break]
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static long mallocs_left = -1;  // -1: they never run out
static void *test_malloc(size_t n) {
  if (!mallocs_left) return NULL;
  if (mallocs_left > 0) mallocs_left--;
  return malloc(n);
}
#define IV_AX_MALLOC test_malloc
#include "../native/iv_ax.c"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

// An update as it is written here: `|` for U+001F. In memory of just its size, so a read past it is seen.
static iv_ax_result apply(iv_ax_tree *t, const char *words) {
  size_t n = strlen(words);
  uint8_t *bytes = malloc(n ? n : 1);
  for (size_t i = 0; i < n; i++) bytes[i] = words[i] == '|' ? 0x1f : (uint8_t)words[i];
  iv_ax_result rc = iv_ax_tree_apply(t, bytes, n);
  free(bytes);
  return rc;
}

static int says(iv_ax_str s, const char *words) {
  return s.p && s.n == strlen(words) && !memcmp(s.p, words, s.n) && !s.p[s.n];
}

static int holds(iv_ax_tree *t, int32_t id, const char *want) {
  int32_t kids[16];
  char got[256] = "";
  size_t n = iv_ax_tree_children(t, id, kids, 16);
  for (size_t i = 0; i < n && i < 16; i++) snprintf(got + strlen(got), sizeof(got) - strlen(got), "%d ", kids[i]);
  if (strcmp(got, want)) fprintf(stderr, "node %d holds: %s\n", id, got);
  return !strcmp(got, want);
}

static int lists(const int32_t *ids, size_t n, const char *want) {
  char got[256] = "";
  for (size_t i = 0; i < n; i++) snprintf(got + strlen(got), sizeof(got) - strlen(got), "%d ", ids[i]);
  if (strcmp(got, want)) fprintf(stderr, "ids: %s\n", got);
  return !strcmp(got, want);
}

static int changed(const iv_ax_tree *t, int want_full, const char *want_told, const char *want_gone) {
  int full;
  const int32_t *told, *gone;
  size_t told_count, gone_count;
  iv_ax_tree_changes(t, &full, &told, &told_count, &gone, &gone_count);
  return full == want_full && lists(told, told_count, want_told) && lists(gone, gone_count, want_gone);
}

static const char first[] =
    "T|1|3\n"
    "N|0|Group||0|0|400|300||||||||0|1,2,6\n"
    "N|1|Button|pPd|10|20.5|80|24|Save \\\\ all|on|first\\nsecond\\r\\u001fthird||||af|71|\n"
    "N|2|Group|v|100|0|200|300||||||||0|3,4\n"
    "N|3|Combobox|eE|5|6|50|20|City|Oslo|||||eft|72||4|5\n"
    "N|4|ScrollArea||0|50|200|100||||||||0|5|||0,50,150,60\n"
    "N|5|Slider|s|0|-20|100|40|Volume|||0|0.30000000000000004|1e3|id|-73|||||loud\\nness|page|menu|2,3|lum\n"
    "N|6|Checkbox|cM|0|290|50|20||||||||74|\n";

static void test_reads(void) {
  iv_ax_tree *t = iv_ax_tree_new();
  CHECK(iv_ax_tree_size(t) == 0 && !iv_ax_tree_find(t, 0) && iv_ax_tree_effective_focus(t) == 0);
  CHECK(apply(t, first) == IV_AX_OK);
  CHECK(iv_ax_tree_size(t) == 7 && iv_ax_tree_focus(t) == 3 && iv_ax_tree_effective_focus(t) == 5);
  CHECK(changed(t, 1, "0 1 2 3 4 5 6 ", ""));

  const iv_ax_node *n = iv_ax_tree_find(t, 1);
  CHECK(n->id == 1 && n->parent == 0 && n->widget == 71 && n->role == IV_AX_ROLE_BUTTON && says(n->role_name, "Button"));
  CHECK(n->flags == (IV_AX_PRESSABLE | IV_AX_PRESSED | IV_AX_DISABLED) && says(n->flag_letters, "pPd"));
  CHECK(n->actions == (1u << IV_AX_ACTIVATE | 1u << IV_AX_FOCUS) && says(n->action_letters, "af"));
  CHECK(says(n->label, "Save \\ all") && says(n->value, "on") && says(n->description, "first\nsecond\r\x1fthird"));
  CHECK(n->x == 10 && n->y == 20.5 && n->w == 80 && n->h == 24 && !n->has_range && !n->has_clip && !n->kid_count);
  CHECK(!n->has_selection && n->sel_at == -1 && says(n->role_description, "") && says(n->current, ""));

  n = iv_ax_tree_find(t, 3);
  CHECK(n->parent == 2 && n->controls == 4 && n->active_descendant == 5 && n->role == IV_AX_ROLE_COMBOBOX);
  CHECK(n->flags == (IV_AX_EXPANDABLE | IV_AX_EXPANDED));
  CHECK(n->actions == (1u << IV_AX_EXPAND | 1u << IV_AX_FOCUS | 1u << IV_AX_SET_TEXT));

  n = iv_ax_tree_find(t, 5);
  CHECK(n->widget == -73 && n->has_range && n->low == 0 && n->at == 0.30000000000000004 && n->high == 1000);
  CHECK(n->flags == IV_AX_SELECTED && n->actions == (1u << IV_AX_INCREMENT | 1u << IV_AX_DECREMENT));
  CHECK(says(n->role_description, "loud\nness") && says(n->current, "page") && says(n->haspopup, "menu"));
  CHECK(n->has_selection && n->sel_at == 2 && n->sel_len == 3 && says(n->selected, "lum"));
  CHECK(iv_ax_tree_find(t, 6)->flags == (IV_AX_CHECKABLE | IV_AX_MIXED));
  n = iv_ax_tree_find(t, 4);
  CHECK(n->has_clip && n->clip_x == 0 && n->clip_y == 50 && n->clip_w == 150 && n->clip_h == 60);

  // (2 is of no use of its own: what it holds is in its place)
  CHECK(holds(t, 0, "1 3 4 6 ") && holds(t, 4, "5 ") && holds(t, 1, "") && holds(t, 99, ""));
  CHECK(iv_ax_tree_children(t, 0, NULL, 0) == 4);

  double x, y, w, h;
  int off;
  CHECK(iv_ax_tree_bounds(t, 5, &x, &y, &w, &h, &off) && x == 100 && y == 30 && w == 100 && h == 40 && !off);
  CHECK(iv_ax_tree_bounds(t, 1, NULL, NULL, NULL, NULL, &off) && !off);
  CHECK(!iv_ax_tree_bounds(t, 99, &x, &y, &w, &h, &off));
  // scrolled out of the box that shows it
  CHECK(apply(t, "T|0|0\nN|5|Slider||0|-41|100|40||||||||0|\n") == IV_AX_OK);
  CHECK(iv_ax_tree_bounds(t, 5, &x, &y, NULL, NULL, &off) && x == 100 && y == 9 && off);
  // a node held in what scrolls without a box said: cut at the scroller's own
  CHECK(apply(t, "T|0|0\nN|4|ScrollArea||0|50|200|100||||||||0|5\nN|5|Slider||0|99|100|40||||||||0|\n") == IV_AX_OK);
  CHECK(iv_ax_tree_bounds(t, 5, NULL, &y, NULL, NULL, &off) && y == 149 && !off);
  CHECK(apply(t, "T|0|0\nN|5|Slider||0|100|100|40||||||||0|\n") == IV_AX_OK);
  CHECK(iv_ax_tree_bounds(t, 5, NULL, &y, NULL, NULL, &off) && y == 150 && off);
  iv_ax_tree_free(t);
}

static void test_changes(void) {
  iv_ax_tree *t = iv_ax_tree_new();
  CHECK(apply(t, first) == IV_AX_OK);
  // one told again alone: the rest, its holder and what it holds as they were
  CHECK(apply(t, "T|0|1\nN|4|ScrollArea||0|60|200|100||||||||0|5\n") == IV_AX_OK);
  CHECK(iv_ax_tree_size(t) == 7 && iv_ax_tree_find(t, 4)->parent == 2 && iv_ax_tree_find(t, 5)->parent == 4);
  CHECK(changed(t, 0, "4 ", "") && iv_ax_tree_focus(t) == 1);
  // 5 moves from 4 to 0; 2 goes, with 3 and 4
  CHECK(apply(t, "T|0|3\nN|0|Group||0|0|400|300||||||||0|5,1,6\nN|4|ScrollArea||0|60|200|100||||||||0|\n") == IV_AX_OK);
  CHECK(iv_ax_tree_size(t) == 4 && iv_ax_tree_find(t, 5)->parent == 0 && holds(t, 0, "5 1 6 "));
  CHECK(!iv_ax_tree_find(t, 2) && !iv_ax_tree_find(t, 3) && !iv_ax_tree_find(t, 4));
  int full;
  const int32_t *told, *gone;
  size_t told_count, gone_count;
  iv_ax_tree_changes(t, &full, &told, &told_count, &gone, &gone_count);
  CHECK(!full && lists(told, told_count, "0 ") && gone_count == 3);
  // the focus on a node that is gone is no node's
  CHECK(iv_ax_tree_focus(t) == 3 && iv_ax_tree_effective_focus(t) == 0);
  // held before it is told
  CHECK(apply(t, "T|0|0\nN|1|Group||0|0|9|9||||||||0|8\n") == IV_AX_OK && holds(t, 1, "") && iv_ax_tree_size(t) == 4);
  CHECK(apply(t, "T|0|0\nN|8|Text||0|0|9|9||||||||0|\n") == IV_AX_OK && holds(t, 1, "8 "));
  CHECK(iv_ax_tree_find(t, 8)->parent == 1);
  // the focus alone
  CHECK(apply(t, "T|0|8\n") == IV_AX_OK && iv_ax_tree_effective_focus(t) == 8 && changed(t, 0, "", ""));
  // told twice in one: the last
  CHECK(apply(t, "T|0|8\nN|8|Text||0|0|9|9|a|||||||0|\nN|8|Text||0|0|9|9|b|||||||0|\n") == IV_AX_OK);
  CHECK(says(iv_ax_tree_find(t, 8)->label, "b") && changed(t, 0, "8 ", ""));
  // all of it again: what is not in it gone
  CHECK(apply(t, "T|1|0\nN|0|Group||0|0|400|300||||||||0|1\nN|1|Text||0|0|9|9||||||||0|\n") == IV_AX_OK);
  CHECK(iv_ax_tree_size(t) == 2);
  iv_ax_tree_changes(t, &full, &told, &told_count, &gone, &gone_count);
  CHECK(full && told_count == 2 && gone_count == 3);
  iv_ax_tree_clear(t);
  CHECK(iv_ax_tree_size(t) == 0 && changed(t, 0, "", "") && apply(t, first) == IV_AX_OK && iv_ax_tree_size(t) == 7);
  iv_ax_tree_free(t);
}

// A box told that cannot be read shows nothing under it.
static void test_clips(void) {
  static const char *const bad[] = {"nan,0,50,50", "0,inf,50,50", "0,0,1e999,50", "0,0,50,-1", "0,0,50", "0,,50,50", "0,0,50,50,99", "0,0,50,50,", "x", ","};
  char words[256];
  int off = 0;
  iv_ax_tree *t = iv_ax_tree_new();
  for (size_t i = 0; i <= sizeof(bad) / sizeof(*bad); i++) {
    int fine = i == sizeof(bad) / sizeof(*bad);
    snprintf(words, sizeof(words),
             "T|1|0\nN|0|Group||0|0|400|300||||||||0|1\nN|1|ScrollArea||0|0|90|90||||||||0|2|||%s\n"
             "N|2|Text||0|0|9|9||||||||0|\n", fine ? "0,0,50,50" : bad[i]);
    CHECK(apply(t, words) == IV_AX_OK);
    const iv_ax_node *n = iv_ax_tree_find(t, 1);
    double side = fine ? 50 : 0;
    CHECK(n->has_clip && n->clip_x == 0 && n->clip_y == 0 && n->clip_w == side && n->clip_h == side);
    CHECK(iv_ax_tree_bounds(t, 2, NULL, NULL, NULL, NULL, &off) && off == !fine);
  }
  // past the surface's own size
  CHECK(apply(t, "T|0|0\nN|0|Group||0|0|400|300||||||||0|1,3\nN|3|Text||400|0|9|9||||||||0|\n") == IV_AX_OK);
  CHECK(iv_ax_tree_bounds(t, 3, NULL, NULL, NULL, NULL, &off) && off);
  iv_ax_tree_free(t);
}

// What a newer host may tell, read by this one.
static void test_newer(void) {
  iv_ax_tree *t = iv_ax_tree_new();
  CHECK(apply(t,
              "T|1|1|new|newer\n"
              "S|whatever|3\n"
              "\n"
              "N2|1|2\n"
              "N|0|Group||0|0|400|300||||||||0|1\n"
              "N|1|Carousel|sQ|1|2|3|4|Name||||||aZ|7|||||||||||x|y,z|\n") == IV_AX_OK);
  const iv_ax_node *n = iv_ax_tree_find(t, 1);
  CHECK(iv_ax_tree_size(t) == 2 && n->role == IV_AX_ROLE_UNKNOWN && says(n->role_name, "Carousel"));
  CHECK(n->flags == IV_AX_SELECTED && says(n->flag_letters, "sQ") && n->actions == 1u << IV_AX_ACTIVATE);
  CHECK(says(n->action_letters, "aZ") && n->widget == 7 && says(n->label, "Name"));
  // (a field after the selection's makes both be written, empty where there is none)
  CHECK(!n->has_selection && !n->has_clip);
  iv_ax_tree_free(t);
}

static void test_refuses(void) {
  static const char *const bad[] = {
      "", "\n", "T", "T|1", "T|1\n", "T|1|0", "X|1|0\n", "N|0|Group||0|0|400|300||||||||0|1\n", "T|1|x\n",
      "T|1|99999999999\n", "T|0|0\nN|1|Text\n", "T|0|0\nN||Text||0|0|9|9||||||||0|\n",
      "T|0|0\nN|1|Text||0|0|9|9||||||||0|2,\x7f\n", "T|0|0\nN|1|Text||0|0|9|9||||||||0|2,,3\n",
      "T|0|0\nN|1|Text||0|0|9|9||||||||-|\n", "T|0|0\nN|1|Text||0|0|9|9||||||||0|-2147483649\n",
      "T|0|0\nN|5|Text||0|0|9|9||||||||0|\nN|1|Te",
  };
  iv_ax_tree *t = iv_ax_tree_new();
  CHECK(apply(t, first) == IV_AX_OK);
  for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
    if (apply(t, bad[i]) != IV_AX_MALFORMED) {
      fprintf(stderr, "taken: %s\n", bad[i]);
      failed = 1;
    }
    CHECK(iv_ax_tree_size(t) == 7 && iv_ax_tree_focus(t) == 3 && says(iv_ax_tree_find(t, 5)->label, "Volume"));
    CHECK(changed(t, 1, "0 1 2 3 4 5 6 ", ""));
  }
  // every cut of a whole update but at a line's end
  char cut[sizeof(first)];
  for (size_t n = 0; n < sizeof(first) - 1; n++) {
    memcpy(cut, first, n);
    cut[n] = 0;
    CHECK(apply(t, cut) == (n && cut[n - 1] == '\n' ? IV_AX_OK : IV_AX_MALFORMED));
  }
  CHECK(iv_ax_tree_apply(NULL, (const uint8_t *)"T", 1) == IV_AX_MALFORMED);
  CHECK(iv_ax_tree_apply(t, NULL, 0) == IV_AX_MALFORMED);
  iv_ax_tree_free(t);
  iv_ax_tree_free(NULL);
}

static void test_no_memory(void) {
  static const char more[] = "T|0|0\nN|0|Group||0|0|400|300||||||||0|9,1\nN|9|Text||0|0|9|9||||||||0|\n";
  int refused = 0;
  for (int again = 0; again < 2; again++) {
    for (long left = 0;; left++) {
      iv_ax_tree *t = iv_ax_tree_new();
      CHECK(apply(t, first) == IV_AX_OK);
      mallocs_left = left;
      iv_ax_result rc = apply(t, again ? first : more);
      mallocs_left = -1;
      if (rc == IV_AX_NO_MEMORY) {
        refused++;
        CHECK(iv_ax_tree_size(t) == 7 && iv_ax_tree_focus(t) == 3 && !iv_ax_tree_find(t, 9) && holds(t, 0, "1 3 4 6 "));
        CHECK(apply(t, more) == IV_AX_OK);
      }
      if (rc != IV_AX_NO_MEMORY && again) CHECK(iv_ax_tree_size(t) == 7 && apply(t, more) == IV_AX_OK);
      CHECK(iv_ax_tree_size(t) == 3 && holds(t, 0, "9 1 "));
      iv_ax_tree_free(t);
      if (rc == IV_AX_OK) break;
    }
  }
  CHECK(refused > 10);
}

static void test_numbers(void) {
  static const char *const as_strtod[] = {"0",      "-0.5",   "617.001", "123456789.125", "999999999999999", "0.1",
                                          "1e21",   "-3e-7",  "0.30000000000000004", "1234567890123456789", ".5", "5.",
                                          "1.7976931348623157e308"};
  for (size_t i = 0; i < sizeof(as_strtod) / sizeof(*as_strtod); i++)
    CHECK(read_double((Span){as_strtod[i], strlen(as_strtod[i])}) == strtod(as_strtod[i], NULL));
  static const char *const none[] = {"", "-", ".", "nan", "inf", "-inf", "1e999", "0x10", " 1", "1 ", "1.2.3", "--1", "e5"};
  for (size_t i = 0; i < sizeof(none) / sizeof(*none); i++)
    CHECK(read_double((Span){none[i], strlen(none[i])}) == 0);
  // a locale whose point is a comma reads them alike
  if (setlocale(LC_NUMERIC, "de_DE.UTF-8") || setlocale(LC_NUMERIC, "de-DE")) {
    CHECK(read_double((Span){"0.30000000000000004", 19}) == 0.30000000000000004);
    CHECK(read_double((Span){"-1.5", 4}) == -1.5);
    setlocale(LC_NUMERIC, "C");
  }
}

static void test_actions(void) {
  char out[128];
  size_t n = iv_ax_action_json(out, sizeof(out), 3, 72, IV_AX_ACTIVATE, "not said", 8);
  CHECK(!strcmp(out, "{\"id\":72,\"action\":\"activate\",\"wid\":3}") && n == strlen(out));
  static const char words[] = "a\"\\\b\f\n\r\t\x01\x1f/\xc3\xa9";
  n = iv_ax_action_json(out, sizeof(out), 0, -5, IV_AX_SET_TEXT, words, sizeof(words) - 1);
  CHECK(!strcmp(out, "{\"id\":-5,\"action\":\"set_text\",\"text\":\"a\\\"\\\\\\b\\f\\n\\r\\t\\u0001\\u001f/\xc3\xa9\"}"));
  CHECK(n == strlen(out));
  char small[8];
  memset(small, 'z', sizeof(small));
  CHECK(iv_ax_action_json(small, 6, 0, -5, IV_AX_SET_TEXT, words, sizeof(words) - 1) == n);
  CHECK(!strcmp(small, "{\"id\"") && small[6] == 'z');
  CHECK(iv_ax_action_json(NULL, 0, 0, -5, IV_AX_SET_TEXT, words, sizeof(words) - 1) == n);
  CHECK(iv_ax_action_json(out, sizeof(out), 1, 0, IV_AX_FOCUS, NULL, 0) == 0 && !out[0]);
  CHECK(iv_ax_action_json(out, sizeof(out), 1, 1, (iv_ax_action)8, NULL, 0) == 0);
  iv_ax_action_json(out, sizeof(out), 0, 1, IV_AX_SET_TEXT, NULL, 0);
  CHECK(!strcmp(out, "{\"id\":1,\"action\":\"set_text\",\"text\":\"\"}"));
  iv_ax_action_json(out, sizeof(out), -1, -1999999992, IV_AX_FOCUS, NULL, 0);
  CHECK(!strcmp(out, "{\"id\":-1999999992,\"action\":\"focus\"}"));
  iv_ax_resend_json(out, sizeof(out), 4);
  CHECK(!strcmp(out, "{\"action\":\"resend\",\"wid\":4}"));
  static const char *const names[] = {"activate", "focus",     "set_text",  "expand",
                                      "collapse", "increment", "decrement", "dismiss"};
  for (int i = 0; i < 8; i++) {
    iv_ax_action_json(out, sizeof(out), 0, 1, (iv_ax_action)i, NULL, 0);
    CHECK(strstr(out, names[i]));
  }
}

static uint32_t rolled = 2463534242u;
static uint32_t roll(uint32_t n) {
  rolled ^= rolled << 13;
  rolled ^= rolled >> 17;
  rolled ^= rolled << 5;
  return rolled % n;
}

// All that can be asked of a tree, whatever is in it.
static void ask_all(iv_ax_tree *t) {
  int32_t kids[4];
  double x, y, w, h;
  int off;
  size_t nodes = 0, size = iv_ax_tree_size(t);
  volatile size_t sum = 0;
  for (size_t b = 0; b < t->table.bucket_count; b++) {
    for (const Entry *e = t->table.buckets[b]; e; e = e->bucket) {
      const iv_ax_node *n = iv_ax_tree_find(t, e->id);
      if (!n) continue;
      nodes++;
      CHECK(iv_ax_tree_children(t, e->id, kids, 4) <= size);
      CHECK(iv_ax_tree_bounds(t, e->id, &x, &y, &w, &h, &off));
      const iv_ax_str all[] = {n->role_name, n->flag_letters, n->action_letters, n->label,    n->value,
                               n->description, n->role_description, n->current,  n->haspopup, n->selected};
      for (size_t i = 0; i < sizeof(all) / sizeof(*all); i++) sum += strlen(all[i].p) + (size_t)!all[i].p[all[i].n];
    }
  }
  CHECK(nodes == size);
  int32_t focus = iv_ax_tree_effective_focus(t);
  CHECK(!focus || iv_ax_tree_find(t, focus));
}

// Updates broken at random: bytes changed, cut out, put in, lines told again and their ids swapped.
static void test_broken(long rounds) {
  static const char bits_of_it[] = "|||\n\n0123456789,,-.\\NTvn";
  char words[2048];
  iv_ax_tree *t = iv_ax_tree_new();
  long taken = 0;
  for (long r = 0; r < rounds; r++) {
    size_t n = sizeof(first) - 1;
    memcpy(words, first, n);
    if (roll(2)) words[2] = '0';
    for (uint32_t edits = 1 + roll(6); edits; edits--) {
      size_t at = roll((uint32_t)n), run = 1 + roll(roll(4) ? 3 : 60);
      if (at + run > n) run = n - at;
      switch (roll(4)) {
        case 0: words[at] = (char)(roll(4) ? bits_of_it[roll(sizeof(bits_of_it) - 1)] : (char)(1 + roll(255))); break;
        case 1:
          memmove(words + at, words + at + run, n - at - run);
          n -= run;
          break;
        default:
          if (n + run >= sizeof(words)) break;
          memmove(words + at + run, words + at, n - at);
          for (size_t i = 0; i < run; i++) words[at + i] = words[roll((uint32_t)n)];
          n += run;
      }
      if (!n) break;
    }
    if (n && roll(8)) words[n - 1] = '\n';
    words[n] = 0;
    size_t before = iv_ax_tree_size(t);
    int32_t focus = iv_ax_tree_focus(t);
    if (!roll(16)) mallocs_left = roll(30);
    iv_ax_result rc = apply(t, words);
    mallocs_left = -1;
    if (rc == IV_AX_OK) taken++;
    else CHECK(iv_ax_tree_size(t) == before && iv_ax_tree_focus(t) == focus);
    ask_all(t);
    if (failed) {
      fprintf(stderr, "round %ld: %s\n", r, words);
      break;
    }
    if (!roll(500)) iv_ax_tree_clear(t);
  }
  iv_ax_tree_free(t);
  CHECK(taken > rounds / 20 && taken < rounds);
  printf("iv_ax_test: %ld broken updates, %ld taken\n", rounds, taken);
}

// Nodes each of which holds the next two, twice, and one before it, all of no use of their own: walked once each.
static void test_wide(void) {
  iv_ax_tree *t = iv_ax_tree_new();
  static char words[40000];
  size_t n = (size_t)snprintf(words, sizeof(words), "T|1|0\n");
  for (int i = 0; i < 400; i++)
    n += (size_t)snprintf(words + n, sizeof(words) - n, "N|%d|Group|v|1|1|9|9||||||||0|%d,%d,%d,%d\n", i, i + 1, i + 2,
                          i + 1, (i * 7) % 400);
  n += (size_t)snprintf(words + n, sizeof(words) - n, "N|400|Text||1|1|9|9||||||||0|400\n");
  CHECK(apply(t, words) == IV_AX_OK && iv_ax_tree_size(t) == 401 && holds(t, 0, "400 "));
  CHECK(iv_ax_tree_bounds(t, 400, NULL, NULL, NULL, NULL, NULL));
  CHECK(apply(t, "T|0|0\nN|0|Group||0|0|9|9||||||||0|\n") == IV_AX_OK);
  ask_all(t);
  iv_ax_tree_free(t);
}

int main(int argc, char **argv) {
  test_reads();
  test_changes();
  test_clips();
  test_newer();
  test_refuses();
  test_no_memory();
  test_numbers();
  test_actions();
  test_wide();
  test_broken(argc > 1 ? atol(argv[1]) : 20000);
  if (!failed) puts("iv_ax_test: ok");
  return failed;
}
