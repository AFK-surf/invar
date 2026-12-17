// The languages the person prefers (@hostapi.preferred_languages) as each host hands them on: BCP-47 tags, most
// preferred first, each once, one a line ("zh-Hans-CN\nen-US"; "" none known). What the system says is read here
// without the system, so it is the same everywhere it is tested (locale_parse_test.c, on every host's CI):
// - a tag as a system says it (macOS, iOS, Windows, Android, the Web): its case made BCP-47's (`zh-hans-cn` is
//   `zh-Hans-CN`), `_` read as `-`;
// - a POSIX locale (Linux's LANGUAGE, LC_ALL, LC_MESSAGES, LANG): `zh_CN.UTF-8` is `zh-CN`, its codeset dropped; of its
//   modifier a script kept (`sr_RS@latin` is `sr-Latn-RS`), any other dropped (`de_DE@euro` is `de-DE`); `C` and
//   `POSIX` (and `C.UTF-8`) are no language.
// Pure C, no system headers past the standard ones: built in C and in C++ (win_app.c, mac_app.m, linux_app.c,
// android_host.c).
#ifndef MB_LOCALE_PARSE_H
#define MB_LOCALE_PARSE_H

#include <stddef.h>
#include <string.h>

// Deterministic order when native collation is unavailable. Inputs need no terminator.
static inline int mb_locale_bytes(const char *a, size_t al, const char *b, size_t bl) {
  int order = al && bl ? memcmp(a, b, al < bl ? al : bl) : 0;
  return order ? (order > 0 ? 1 : -1) : (al > bl) - (al < bl);
}

// A list's most bytes (tags and their line breaks, its 0): a person's dozen languages fit many times over.
#define MB_LOCALE_LIST_MOST 1024
// A tag's most characters (BCP-47's longest in use are well within it).
#define MB_LOCALE_TAG_MOST 64

static inline int mb_locale_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static inline int mb_locale_digit(char c) { return c >= '0' && c <= '9'; }
static inline char mb_locale_lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c; }
static inline char mb_locale_upper(char c) { return c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c; }

// The script a POSIX modifier names ("latin": "Latn"), NULL for none (`euro` and the like: dropped).
static inline const char *mb_locale_modifier_script(const char *m, size_t n) {
  static const char *const names[][2] = {
      {"latin", "Latn"}, {"cyrillic", "Cyrl"}, {"devanagari", "Deva"}, {"arabic", "Arab"}, {"hebrew", "Hebr"}};
  for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
    size_t k = strlen(names[i][0]);
    if (k != n) continue;
    size_t j = 0;
    while (j < n && mb_locale_lower(m[j]) == names[i][0][j]) j++;
    if (j == n) return names[i][1];
  }
  return NULL;
}

// The `n` characters at `s` as one BCP-47 tag in `out` (`cap` bytes, its 0 at its end): its length, or 0 where it is
// none (empty, C or POSIX, a subtag not of 1 to 8 letters and digits, a first subtag not of 2 to 8 letters, longer than
// MB_LOCALE_TAG_MOST or `cap`). Each subtag's case BCP-47's: the language lower case, a script of 4 letters capitalized
// (`Hans`), a region of 2 letters upper case, any other lower case, and all of them past a singleton (`-u-`, `-x-`).
static inline size_t mb_locale_tag(const char *s, size_t n, char *out, size_t cap) {
  if (!out || !cap) return 0;
  out[0] = 0;
  if (!s) return 0;
  // spaces either side
  while (n && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) s++, n--;
  while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
  // a POSIX locale's modifier (@...) and codeset (.UTF-8), whichever order they come in (sr_RS.UTF-8@latin,
  // sr_RS@latin.UTF-8): the tag ends at the first of them, the modifier at the codeset after it
  const char *script = NULL;
  size_t at = n, dot = n;
  for (size_t i = 0; i < n; i++)
    if (s[i] == '@' && at == n) at = i;
    else if (s[i] == '.' && dot == n) dot = i;
  if (at < n) {
    size_t mend = dot > at ? dot : n;
    script = mb_locale_modifier_script(s + at + 1, mend - at - 1);
  }
  size_t end = at < dot ? at : dot;
  n = end;
  if (!n) return 0;
  if ((n == 1 && s[0] == 'C') || (n == 5 && memcmp(s, "POSIX", 5) == 0)) return 0;
  char buf[MB_LOCALE_TAG_MOST + 8];
  size_t o = 0;
  int sub = 0;  // the subtag's index
  int ext = 0;  // past a singleton (-u-, -x-): extensions and private use, lower case all
  size_t i = 0;
  while (i <= n) {
    size_t j = i;
    while (j < n && s[j] != '-' && s[j] != '_') j++;
    size_t len = j - i;
    if (len < 1 || len > 8) return 0;
    int letters = 1;
    for (size_t k = i; k < j; k++) {
      if (!mb_locale_alpha(s[k]) && !mb_locale_digit(s[k])) return 0;
      if (!mb_locale_alpha(s[k])) letters = 0;
    }
    if (sub == 0 && (!letters || len < 2)) return 0;
    // the modifier's script before the region (sr_RS@latin: sr-Latn-RS), where no script is said already
    if (sub == 1 && script && !(len == 4 && letters)) {
      if (o + 5 > MB_LOCALE_TAG_MOST) return 0;
      buf[o++] = '-';
      memcpy(buf + o, script, 4);
      o += 4;
      script = NULL;
    }
    if (sub == 1 && len == 4 && letters) script = NULL;
    if (sub && len == 1) ext = 1;
    if (o + (sub ? 1 : 0) + len > MB_LOCALE_TAG_MOST) return 0;
    if (sub) buf[o++] = '-';
    for (size_t k = i; k < j; k++) {
      char c = s[k];
      if (sub == 0 || ext) c = mb_locale_lower(c);
      else if (len == 4 && letters) c = k == i ? mb_locale_upper(c) : mb_locale_lower(c);
      else if (len == 2 && letters) c = mb_locale_upper(c);
      else c = mb_locale_lower(c);
      buf[o++] = c;
    }
    sub++;
    i = j + 1;
  }
  // a language alone with a modifier's script (sr@latin: sr-Latn)
  if (script) {
    if (o + 5 > MB_LOCALE_TAG_MOST) return 0;
    buf[o++] = '-';
    memcpy(buf + o, script, 4);
    o += 4;
  }
  if (o + 1 > cap) return 0;
  memcpy(out, buf, o);
  out[o] = 0;
  return o;
}

// The tag at `s` (`n` characters, as mb_locale_tag reads it) added to the end of `list` (`cap` bytes, a 0 at its end:
// "" to begin), on a line of its own, where it is a tag and not there already and fits. Whether it was added.
static inline int mb_locale_list_add(char *list, size_t cap, const char *s, size_t n) {
  if (!list || !cap) return 0;
  char tag[MB_LOCALE_TAG_MOST + 1];
  size_t tn = mb_locale_tag(s, n, tag, sizeof tag);
  if (!tn) return 0;
  size_t ln = strlen(list);
  // there already (a whole line the same)
  for (size_t i = 0; i < ln;) {
    size_t j = i;
    while (j < ln && list[j] != '\n') j++;
    if (j - i == tn && memcmp(list + i, tag, tn) == 0) return 0;
    i = j + 1;
  }
  size_t need = ln + (ln ? 1 : 0) + tn + 1;
  if (need > cap) return 0;
  if (ln) list[ln++] = '\n';
  memcpy(list + ln, tag, tn);
  list[ln + tn] = 0;
  return 1;
}

// Each of the tags in `s` (0 at its end), split at any of the characters of `seps` (",", ":", "\n"), added in order.
// How many were added.
static inline int mb_locale_list_add_all(char *list, size_t cap, const char *s, const char *seps) {
  if (!s || !seps) return 0;
  int added = 0;
  size_t n = strlen(s);
  size_t i = 0;
  while (i <= n) {
    size_t j = i;
    while (j < n && !strchr(seps, s[j])) j++;
    if (j > i) added += mb_locale_list_add(list, cap, s + i, j - i);
    i = j + 1;
  }
  return added;
}

// A POSIX program's languages, as gettext reads them, in `list` (`cap` bytes): the locale of its messages, LC_ALL's,
// else LC_MESSAGES's, else LANG's (the first said, not empty); none of them, or C or POSIX: none (LANGUAGE too is not
// read then, as gettext has it). Else LANGUAGE's list ("zh_CN:en_US") first, then that locale. How many tags.
static inline int mb_locale_posix(const char *language, const char *lc_all, const char *lc_messages, const char *lang,
                                  char *list, size_t cap) {
  if (!list || !cap) return 0;
  list[0] = 0;
  const char *messages = lc_all && *lc_all ? lc_all : lc_messages && *lc_messages ? lc_messages : lang;
  if (!messages || !*messages) return 0;
  char tag[MB_LOCALE_TAG_MOST + 1];
  if (!mb_locale_tag(messages, strlen(messages), tag, sizeof tag)) return 0;
  int n = 0;
  if (language && *language) n += mb_locale_list_add_all(list, cap, language, ":");
  n += mb_locale_list_add(list, cap, messages, strlen(messages));
  return n;
}

#endif
