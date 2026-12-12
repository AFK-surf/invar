// A browser's settings (@hostapi.view_open kind 5: what its `arg` holds past its address and a line break, ui's
// browser_settings: `partition`, `leave_zones`, `persistent`, `open_tab`, `hover`, `download`, `bg`), read as Linux's
// and Windows' hosts read them (C; Apple's host reads them with NSJSONSerialization, Android's with
// BrowserSettings.java, the same rules). Read whole or refused: one JSON object and nothing after it, `partition` (if
// there) a string with no control character in it, `leave_zones` (if there) an array of strings, `persistent`,
// `open_tab`, `hover` and `download` (if there) true or false, `bg` (if there) a whole number from 0 to 0xFFFFFFFF
// written in digits alone (0xRRGGBBAA); anything else refuses the view, never opened with what was not asked (a
// default partition, no zones). `persistent` is the partition's alone: none for the default (""). Also the SHA-256 a
// partition kept on the device is named by (mb_browser_partition_hash), never the partition itself. Needs mini_json.h
// and url_parts.h included before it.
#ifndef MB_BROWSER_SETTINGS_H
#define MB_BROWSER_SETTINGS_H
#include <stdlib.h>
#include <string.h>

static inline char *mb_bs_copy(const char *s) {
  size_t n = strlen(s);
  char *c = (char *)malloc(n + 1);
  if (c) memcpy(c, s, n + 1);
  return c;
}

static inline void mb_browser_settings_free(char *partition, char **zones, size_t nz) {
  free(partition);
  for (size_t i = 0; zones && i < nz; i++) free(zones[i]);
  free(zones);
}

// What a browser asks of its host beyond its partition and zones: its partition kept on the device, its new windows
// told to the app, the link the pointer is over told, its downloads told (each cancelled all the same:
// download_guard.h), its background (`has_bg`: given; `bg` 0xRRGGBBAA).
typedef struct {
  int persistent, open_tab, hover, download, has_bg;
  unsigned long bg;
} mb_browser_opts;

// `v` a true or false (or not there: `*out` 0): 1, else 0.
static inline int mb_bs_flag(const jv *v, int *out) {
  *out = 0;
  if (!v) return 1;
  if (v->kind != 't' && v->kind != 'f') return 0;
  *out = v->kind == 't';
  return 1;
}

// `v` a whole number from 0 to 0xFFFFFFFF in digits alone (no sign, point or exponent): 1 with it in `out`, else 0.
static inline int mb_bs_colour(const jv *v, unsigned long *out) {
  *out = 0;
  if (!v || v->kind != 'n' || !v->s || !*v->s || strlen(v->s) > 10) return 0;
  unsigned long long n = 0;
  for (const char *c = v->s; *c; c++) {
    if (*c < '0' || *c > '9') return 0;
    n = n * 10 + (unsigned long long)(*c - '0');
  }
  if (n > 0xFFFFFFFFull) return 0;
  *out = (unsigned long)n;
  return 1;
}

// `json` read into `partition` (its own copy, "" the default), `zones` (`nz` of them, each its own copy; empty ones
// left out) and `opts` (NULL: not wanted, its fields read and checked all the same): 1, or 0 where it is refused
// (nothing then to free).
static inline int mb_browser_settings_opts(const char *json, char **partition, char ***zones, size_t *nz,
                                           mb_browser_opts *opts) {
  mb_browser_opts none;
  if (!opts) opts = &none;
  memset(opts, 0, sizeof *opts);
  *partition = NULL, *zones = NULL, *nz = 0;
  // (a control character anywhere, raw or escaped: a partition's would end a C string at its NUL)
  if (!json || mb_text_has_control(json)) return 0;
  const char *p = json;
  jv o;
  int ok = jparse(&p, &o, 0) && o.kind == 'o';
  if (ok) {
    jws(&p);
    ok = *p == 0;
  }
  const jv *pv = ok ? jget(&o, "partition") : NULL;
  const jv *zv = ok ? jget(&o, "leave_zones") : NULL;
  if (ok && pv && pv->kind != 's') ok = 0;
  if (ok && zv && zv->kind != 'a') ok = 0;
  for (int i = 0; ok && zv && i < zv->n; i++)
    if (zv->at[i].kind != 's') ok = 0;
  if (ok) {
    const jv *bg = jget(&o, "bg");
    ok = mb_bs_flag(jget(&o, "persistent"), &opts->persistent) && mb_bs_flag(jget(&o, "open_tab"), &opts->open_tab) &&
         mb_bs_flag(jget(&o, "hover"), &opts->hover) && mb_bs_flag(jget(&o, "download"), &opts->download) &&
         (!bg || mb_bs_colour(bg, &opts->bg));
    opts->has_bg = ok && bg;
    // (the default partition is never kept on the device)
    if (ok && !(pv && *pv->s)) opts->persistent = 0;
    if (!ok) memset(opts, 0, sizeof *opts);
  }
  if (ok) {
    *partition = mb_bs_copy(pv ? pv->s : "");
    *zones = (char **)calloc(zv && zv->n ? (size_t)zv->n : 1, sizeof(char *));
    ok = *partition && *zones;
    for (int i = 0; ok && zv && i < zv->n; i++) {
      if (!*zv->at[i].s) continue;
      if (!((*zones)[*nz] = mb_bs_copy(zv->at[i].s))) ok = 0;
      else (*nz)++;
    }
    if (!ok) mb_browser_settings_free(*partition, *zones, *nz), *partition = NULL, *zones = NULL, *nz = 0;
  }
  jv_free(&o);
  return ok;
}

// `json` read into `partition` and `zones` alone (mb_browser_settings_opts, its other fields checked all the same).
static inline int mb_browser_settings(const char *json, char **partition, char ***zones, size_t *nz) {
  return mb_browser_settings_opts(json, partition, zones, nz, NULL);
}

#include "sha256.h"

// The name a partition (its UTF-8) is kept under on the device: the SHA-256 of "invar-browser-partition\n" and it
// (`digest`, NULL not wanted), in lower-case hex (64 characters and a NUL in `hex`); the same on every host, the
// partition itself never on a path.
static inline void mb_browser_partition_hash(const char *partition, unsigned char digest[32], char hex[65]) {
  static const char tag[] = "invar-browser-partition\n";
  unsigned char d[32];
  mb_sha256_2((const unsigned char *)tag, sizeof tag - 1, (const unsigned char *)(partition ? partition : ""),
              partition ? strlen(partition) : 0, d);
  if (digest) memcpy(digest, d, 32);
  static const char x[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) hex[2 * i] = x[d[i] >> 4], hex[2 * i + 1] = x[d[i] & 15];
  hex[64] = 0;
}

#endif
