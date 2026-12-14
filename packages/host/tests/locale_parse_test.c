// locale_parse.h: the languages a host hands on (@hostapi.preferred_languages) as BCP-47 tags, one a line, each once.
#include "locale_parse.h"

#include <stdio.h>
#include <string.h>

static int failed;

static void expect_tag(const char *in, const char *want) {
  char out[MB_LOCALE_TAG_MOST + 1];
  size_t n = mb_locale_tag(in, in ? strlen(in) : 0, out, sizeof out);
  if (strcmp(out, want) != 0 || n != strlen(want)) {
    fprintf(stderr, "tag %s: got \"%s\" (%u), want \"%s\"\n", in ? in : "(null)", out, (unsigned)n, want);
    failed = 1;
  }
}

static void expect_posix(const char *language, const char *lc_all, const char *lc_messages, const char *lang,
                         const char *want, int want_n) {
  char list[MB_LOCALE_LIST_MOST];
  int n = mb_locale_posix(language, lc_all, lc_messages, lang, list, sizeof list);
  if (strcmp(list, want) != 0 || n != want_n) {
    fprintf(stderr, "posix LANGUAGE=%s LC_ALL=%s LC_MESSAGES=%s LANG=%s: got \"%s\" (%d), want \"%s\" (%d)\n",
            language ? language : "-", lc_all ? lc_all : "-", lc_messages ? lc_messages : "-", lang ? lang : "-", list,
            n, want, want_n);
    failed = 1;
  }
}

static void expect_list(const char *in, const char *seps, const char *want) {
  char list[MB_LOCALE_LIST_MOST] = "";
  mb_locale_list_add_all(list, sizeof list, in, seps);
  if (strcmp(list, want) != 0) {
    fprintf(stderr, "list %s: got \"%s\", want \"%s\"\n", in, list, want);
    failed = 1;
  }
}

int main(void) {
  // tags as the systems say them, their case made BCP-47's
  expect_tag("en-US", "en-US");
  expect_tag("zh-Hans-CN", "zh-Hans-CN");
  expect_tag("ZH-hans-cn", "zh-Hans-CN");
  expect_tag("es-419", "es-419");
  expect_tag("de-DE-u-co-phonebk", "de-DE-u-co-phonebk");
  expect_tag("  fr-CA \r\n", "fr-CA");
  // POSIX locales
  expect_tag("zh_CN", "zh-CN");
  expect_tag("zh_CN.UTF-8", "zh-CN");
  expect_tag("zh_Hans_CN.UTF-8", "zh-Hans-CN");
  expect_tag("de_DE@euro", "de-DE");
  expect_tag("de_DE.ISO-8859-15@euro", "de-DE");
  expect_tag("sr_RS@latin", "sr-Latn-RS");
  expect_tag("sr@latin", "sr-Latn");
  expect_tag("uz_UZ.UTF-8@cyrillic", "uz-Cyrl-UZ");
  expect_tag("sr_RS@latin.UTF-8", "sr-Latn-RS");
  expect_tag("sr_RS.UTF-8@latin", "sr-Latn-RS");
  expect_tag("de_DE@euro.ISO-8859-15", "de-DE");
  expect_tag("C@latin", "");
  expect_tag("en", "en");
  // no language
  expect_tag("C", "");
  expect_tag("C.UTF-8", "");
  expect_tag("POSIX", "");
  expect_tag("", "");
  expect_tag(NULL, "");
  expect_tag("e", "");
  expect_tag("en--US", "");
  expect_tag("en-", "");
  expect_tag("12-US", "");
  expect_tag("en-toolongsubtag", "");
  expect_tag("en US", "");
  expect_tag("../etc", "");
  // longer than a tag may be
  expect_tag("en-aaaaaaaa-bbbbbbbb-cccccccc-dddddddd-eeeeeeee-ffffffff-gggggggg-hhhhhhhh", "");
  // too little room
  {
    char out[4];
    if (mb_locale_tag("en-US", 5, out, sizeof out) != 0 || out[0] != 0) {
      fprintf(stderr, "tag en-US in 4 bytes: should be none\n");
      failed = 1;
    }
  }

  // lists: in order, each once, what is no tag skipped
  expect_list("en-US,zh-CN,en-US", ",", "en-US\nzh-CN");
  expect_list("zh-Hans-CN\nen-US\n\nja-JP\n", "\n", "zh-Hans-CN\nen-US\nja-JP");
  expect_list("en_US,EN-us,C", ",", "en-US");
  expect_list("", ",", "");
  expect_list("en-US", NULL, "");
  if (mb_locale_list_add_all(NULL, 0, NULL, ",") != 0) {
    fprintf(stderr, "list of nothing: should add none\n");
    failed = 1;
  }
  {
    // a list that is full takes no more
    char list[12] = "";
    mb_locale_list_add_all(list, sizeof list, "en-US,zh-CN,ja-JP", ",");
    if (strcmp(list, "en-US\nzh-CN") != 0) {
      fprintf(stderr, "full list: got \"%s\"\n", list);
      failed = 1;
    }
  }

  // POSIX: gettext's order
  expect_posix("zh_CN:en_US", NULL, NULL, "zh_CN.UTF-8", "zh-CN\nen-US", 2);
  expect_posix("zh_CN:en_US", NULL, NULL, "fr_FR.UTF-8", "zh-CN\nen-US\nfr-FR", 3);
  expect_posix(NULL, "de_DE@euro", "fr_FR", "en_US", "de-DE", 1);
  expect_posix(NULL, "", "fr_FR.UTF-8", "en_US", "fr-FR", 1);
  expect_posix("", NULL, NULL, "zh_Hans_CN.UTF-8", "zh-Hans-CN", 1);
  expect_posix(NULL, NULL, NULL, "C.UTF-8", "", 0);
  expect_posix("zh_CN:en_US", NULL, NULL, "C", "", 0);
  expect_posix("zh_CN:en_US", "POSIX", NULL, "en_US.UTF-8", "", 0);
  expect_posix("zh_CN:en_US", NULL, NULL, NULL, "", 0);
  expect_posix("zh_CN::C:en_US", NULL, NULL, "en_US.UTF-8", "zh-CN\nen-US", 2);

  if (failed) return 1;
  printf("locale_parse_test: ok\n");
  return 0;
}
