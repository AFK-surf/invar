// A browser's settings (@hostapi.view_open kind 5: what its `arg` holds past its address and a line break, ui's
// browser_settings: `partition`, `leave_zones`, `persistent`, `open_tab`, `hover`, `download`, `media_ask`, `bg`,
// `user_agent_app`),
// read as Linux's and Windows' hosts read them (C; Apple's host reads them with NSJSONSerialization, Android's with
// BrowserSettings.java, the same rules). Read whole or refused: one JSON object and nothing after it, `partition` (if there) a
// string with no control character in it, `leave_zones` (if there) an array of strings, `persistent`, `open_tab`,
// `hover`, `download` and `media_ask` (if there) true or false, `bg` (if there) a whole number from 0 to 0xFFFFFFFF
// written in digits alone (0xRRGGBBAA), `user_agent_app` (if there) printable ASCII (0x20..0x7E) at most 256 bytes;
// anything else refuses the view, never opened with what was not asked (a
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

#define MB_BROWSER_UA_APP_MAX 256

// What a browser asks of its host beyond its partition and zones: its partition kept on the device, its new windows
// told to the app, the link the pointer is over told, its downloads told (each cancelled all the same:
// download_guard.h), site media capture permission prompts delegated to the app (`media_ask`), its background
// (`has_bg`: given; `bg` 0xRRGGBBAA), and an optional application suffix appended to the WebView User-Agent
// (`user_agent_app`, printable ASCII <= 256 bytes).
typedef struct {
  int persistent, open_tab, hover, download, media_ask, has_bg;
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
    const jv *ua = jget(&o, "user_agent_app");
    ok = mb_bs_flag(jget(&o, "persistent"), &opts->persistent) && mb_bs_flag(jget(&o, "open_tab"), &opts->open_tab) &&
         mb_bs_flag(jget(&o, "hover"), &opts->hover) && mb_bs_flag(jget(&o, "download"), &opts->download) &&
         mb_bs_flag(jget(&o, "media_ask"), &opts->media_ask) && (!bg || mb_bs_colour(bg, &opts->bg)) &&
         (!ua || (ua->kind == 's' && mb_bs_ua_app_ok(ua->s)));
    opts->has_bg = ok && bg;
    if (ok && ua && ua->s && *ua->s) memcpy(opts->user_agent_app, ua->s, strlen(ua->s) + 1);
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

static inline int mb_site_settings(const char *json, int *media_ask) {
  return mb_site_settings_opts(json, media_ask, NULL);
}

// `json` read into `partition` and `zones` alone (mb_browser_settings_opts, its other fields checked all the same).
static inline int mb_browser_settings(const char *json, char **partition, char ***zones, size_t *nz) {
  return mb_browser_settings_opts(json, partition, zones, nz, NULL);
}

// ---- SHA-256 (FIPS 180-4), for the name a partition is kept under on the device ----

static inline unsigned mb_sha_rotr(unsigned x, int n) { return (x >> n) | (x << (32 - n)); }

// SHA-256 of `a` (`an` bytes) followed by `b` (`bn` bytes), into `out`: nothing allocated.
static inline void mb_sha256_2(const unsigned char *a, size_t an, const unsigned char *b, size_t bn, unsigned char out[32]) {
  static const unsigned k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
      0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
      0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
      0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
      0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
      0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
      0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
      0xc67178f2};
  unsigned h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  // (its message: the data, a 1 bit, zeros, its length in bits as 64 bits, in whole blocks of 64 bytes)
  size_t len = an + bn, total = (len + 9 + 63) / 64 * 64;
  unsigned long long bits = (unsigned long long)len * 8;
  for (size_t at = 0; at < total; at += 64) {
    unsigned char blk[64];
    for (size_t i = 0; i < 64; i++) {
      size_t q = at + i;
      blk[i] = q < an ? a[q] : q < len ? b[q - an] : q == len ? 0x80 : q >= total - 8 ? (unsigned char)(bits >> (8 * (total - 1 - q))) : 0;
    }
    unsigned w[64];
    for (int i = 0; i < 16; i++)
      w[i] = (unsigned)blk[4 * i] << 24 | (unsigned)blk[4 * i + 1] << 16 | (unsigned)blk[4 * i + 2] << 8 | blk[4 * i + 3];
    for (int i = 16; i < 64; i++) {
      unsigned s0 = mb_sha_rotr(w[i - 15], 7) ^ mb_sha_rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      unsigned s1 = mb_sha_rotr(w[i - 2], 17) ^ mb_sha_rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    unsigned va = h[0], vb = h[1], vc = h[2], vd = h[3], ve = h[4], vf = h[5], vg = h[6], vh = h[7];
    for (int i = 0; i < 64; i++) {
      unsigned t1 = vh + (mb_sha_rotr(ve, 6) ^ mb_sha_rotr(ve, 11) ^ mb_sha_rotr(ve, 25)) + ((ve & vf) ^ (~ve & vg)) + k[i] + w[i];
      unsigned t2 = (mb_sha_rotr(va, 2) ^ mb_sha_rotr(va, 13) ^ mb_sha_rotr(va, 22)) + ((va & vb) ^ (va & vc) ^ (vb & vc));
      vh = vg, vg = vf, vf = ve, ve = vd + t1, vd = vc, vc = vb, vb = va, va = t1 + t2;
    }
    h[0] += va, h[1] += vb, h[2] += vc, h[3] += vd, h[4] += ve, h[5] += vf, h[6] += vg, h[7] += vh;
  }
  for (int i = 0; i < 8; i++)
    for (int j = 0; j < 4; j++) out[4 * i + j] = (unsigned char)(h[i] >> (24 - 8 * j));
}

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
