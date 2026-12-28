// A browser's settings (@hostapi.view_open kind 5: what its `arg` holds past its address and a line break, ui's
// browser_settings: `partition`, `leave_zones`, `persistent`, `open_tab`, `hover`, `download`, `download_ask`, `media_ask`, `dialog_ask`, `background_playback`, `muted`, `scroll`, `bg`,
// `user_agent_app`, `bridge`, `preload_b64`, `isolated_bridge`, `isolated_preload_b64`, `window_open`),
// read as Linux's and Windows' hosts read them (C; Apple's host reads them with NSJSONSerialization, Android's with
// BrowserSettings.java, the same rules). Read whole or refused: one JSON object and nothing after it, `partition` (if there) a
// string with no control character in it, `leave_zones` (if there) an array of strings, `persistent`, `open_tab`,
// `hover`, `download`, `media_ask`, `scroll` and `window_open` (if there) true or false, `bg` (if there) a whole number from 0 to 0xFFFFFFFF
// written in digits alone (0xRRGGBBAA), `user_agent_app` (if there) printable ASCII (0x20..0x7E) at most 256 bytes,
// `bridge` (if there) true or false, `preload_b64` (if there) a string browser_bridge.h decodes (standard padded base64
// of at most 256 KiB of UTF-8 with no NUL in it); anything else refuses the view, never opened with what was not asked (a
// default partition, no zones). `persistent` is the partition's alone: none for the default (""). Also the SHA-256 a
// partition kept on the device is named by (mb_browser_partition_hash), never the partition itself. Needs mini_json.h
// and url_parts.h included before it.
#ifndef MB_BROWSER_SETTINGS_H
#define MB_BROWSER_SETTINGS_H
#include <stdlib.h>
#include <string.h>
#include "browser_bridge.h"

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

#define MB_BROWSER_UA_APP_MAX 256

// What a browser asks of its host beyond its partition and zones: its partition kept on the device, its new windows
// told to the app, the link the pointer is over told, its downloads told (each cancelled all the same:
// download_guard.h), site media capture permission prompts delegated to the app (`media_ask`), its background
// (`has_bg`: given; `bg` 0xRRGGBBAA), and an optional application suffix appended to the WebView User-Agent
// (`user_agent_app`, printable ASCII <= 256 bytes); whether its page may speak to the app (`bridge`: `window.invarHost`
// and the `invar` message handler, each message told with the origin its web view gives the frame) and whether a
// preload script runs at each document's start (`preload`: the script itself is mb_browser_settings_ex's, kept apart
// so that this struct holds nothing to free and is copied freely). Neither asked: nothing of the app's in its page.
typedef struct {
  int persistent, open_tab, hover, download, download_ask, media_ask, dialog_ask, background_playback, muted, scroll, has_bg, bridge, preload,
      isolated_bridge, isolated_preload, window_open;
  unsigned long bg;
  char user_agent_app[MB_BROWSER_UA_APP_MAX + 1];
} mb_browser_opts;

// `s` printable ASCII (0x20..0x7E) and at most MB_BROWSER_UA_APP_MAX bytes (empty allowed): 1, else 0.
static inline int mb_bs_ua_app_ok(const char *s) {
  if (!s) return 0;
  size_t n = 0;
  for (const unsigned char *p = (const unsigned char *)s; *p; p++, n++) {
    if (*p < 0x20 || *p >= 0x7f || n >= MB_BROWSER_UA_APP_MAX) return 0;
  }
  return 1;
}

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
// left out), `opts` (NULL: not wanted, its fields read and checked all the same) and `preload` (NULL: not wanted, read
// and checked all the same; else its own copy of the decoded script, NUL-terminated, `*preload_len` bytes, NULL where
// none was asked; the caller frees it with free()): 1, or 0 where it is refused (nothing then to free).
// isolated_preload has the same ownership and validation, independent of the page script.
static inline int mb_browser_settings_ex(const char *json, char **partition, char ***zones, size_t *nz,
                                         mb_browser_opts *opts, char **preload, size_t *preload_len, char **isolated_preload) {
  mb_browser_opts none;
  if (!opts) opts = &none;
  memset(opts, 0, sizeof *opts);
  char *pre = NULL, *iso = NULL;
  size_t pre_len = 0, iso_len = 0;
  if (isolated_preload) *isolated_preload = NULL;
  if (preload) *preload = NULL;
  if (preload_len) *preload_len = 0;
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
    const jv *ua = jget(&o, "user_agent_app");
    const jv *pb = jget(&o, "preload_b64");
    const jv *ib = jget(&o, "isolated_preload_b64");
    ok = mb_bs_flag(jget(&o, "persistent"), &opts->persistent) && mb_bs_flag(jget(&o, "open_tab"), &opts->open_tab) &&
         mb_bs_flag(jget(&o, "hover"), &opts->hover) && mb_bs_flag(jget(&o, "download"), &opts->download) &&
         mb_bs_flag(jget(&o, "download_ask"), &opts->download_ask) &&
         mb_bs_flag(jget(&o, "media_ask"), &opts->media_ask) && mb_bs_flag(jget(&o, "dialog_ask"), &opts->dialog_ask) &&
         mb_bs_flag(jget(&o, "background_playback"), &opts->background_playback) &&
         mb_bs_flag(jget(&o, "muted"), &opts->muted) &&
         mb_bs_flag(jget(&o, "scroll"), &opts->scroll) &&
         mb_bs_flag(jget(&o, "bridge"), &opts->bridge) &&
         mb_bs_flag(jget(&o, "isolated_bridge"), &opts->isolated_bridge) &&
         mb_bs_flag(jget(&o, "window_open"), &opts->window_open) &&
         (!bg || mb_bs_colour(bg, &opts->bg)) && (!ua || (ua->kind == 's' && mb_bs_ua_app_ok(ua->s))) &&
         (!pb || (pb->kind == 's' && mb_browser_preload_decode(pb->s, &pre, &pre_len))) &&
         (!ib || (ib->kind == 's' && mb_browser_preload_decode(ib->s, &iso, &iso_len)));
    opts->has_bg = ok && bg;
    if (ok && ua && ua->s && *ua->s) memcpy(opts->user_agent_app, ua->s, strlen(ua->s) + 1);
    // (an empty preload is none)
    opts->preload = ok && pre_len > 0;
    opts->isolated_preload = ok && iso_len > 0;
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
  if (ok && preload && opts->preload) {
    *preload = pre;
    if (preload_len) *preload_len = pre_len;
  } else {
    free(pre);
  }
  if (ok && isolated_preload && opts->isolated_preload)
    *isolated_preload = iso;
  else
    free(iso);
  if (!ok) memset(opts, 0, sizeof *opts);
  return ok;
}

// `json` read into `partition`, `zones` and `opts` alone (mb_browser_settings_ex, its preload checked all the same).
static inline int mb_browser_settings_opts(const char *json, char **partition, char ***zones, size_t *nz,
                                           mb_browser_opts *opts) {
  return mb_browser_settings_ex(json, partition, zones, nz, opts, NULL, NULL, NULL);
}

// A site's settings (@hostapi.view_open kind 3: what its `arg` holds past its start and a line break, ui's
// NativeView::site: `{"media_ask":true,"bridged":false}`), read as every host reads them: one JSON object and nothing
// after it, no control character in it, `media_ask` (default 0) and `bridged` (default 1) true or false if there and
// no other field. 1 with them in `media_ask`/`bridged`, or 0 where refused (the view never opened).
static inline int mb_site_settings_opts(const char *json, int *media_ask, int *bridged) {
  if (media_ask) *media_ask = 0;
  if (bridged) *bridged = 1;
  if (!json || mb_text_has_control(json)) return 0;
  const char *p = json;
  jv o;
  int ok = jparse(&p, &o, 0) && o.kind == 'o';
  if (ok) {
    jws(&p);
    ok = *p == 0;
  }
  for (int i = 0; ok && i < o.n; i++)
    if (strcmp(o.keys[i], "media_ask") != 0 && strcmp(o.keys[i], "bridged") != 0) ok = 0;
  int ma = 0, br = 1;
  if (ok) ok = mb_bs_flag(jget(&o, "media_ask"), &ma);
  if (ok) {
    const jv *bv = jget(&o, "bridged");
    if (bv) ok = mb_bs_flag(bv, &br);
  }
  if (!ok) ma = 0, br = 1;
  if (media_ask) *media_ask = ma;
  if (bridged) *bridged = br;
  jv_free(&o);
  return ok;
}

// A page's settings (@hostapi.view_open kind 7: the line its `arg` begins with, ui's NativeView::page:
// `{"media_needs_tap":true}`), read as a site's are: `media_needs_tap` (default 0) true or false if there and no other
// field. 1 with it in `needs_tap`, or 0 where refused (the view never opened).
static inline int mb_page_settings_opts(const char *json, int *needs_tap) {
  *needs_tap = 0;
  if (!json || mb_text_has_control(json)) return 0;
  const char *p = json;
  jv o;
  int ok = jparse(&p, &o, 0) && o.kind == 'o';
  if (ok) {
    jws(&p);
    ok = *p == 0;
  }
  for (int i = 0; ok && i < o.n; i++)
    if (strcmp(o.keys[i], "media_needs_tap") != 0) ok = 0;
  if (ok) ok = mb_bs_flag(jget(&o, "media_needs_tap"), needs_tap);
  if (!ok) *needs_tap = 0;
  jv_free(&o);
  return ok;
}

static inline int mb_site_settings(const char *json, int *media_ask) {
  return mb_site_settings_opts(json, media_ask, NULL);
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
