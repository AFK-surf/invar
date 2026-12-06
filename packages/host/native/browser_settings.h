// A browser's settings (@hostapi.view_open kind 5: what its `arg` holds past its address and a line break, ui's
// browser_settings: `partition`, `leave_zones`), read as Linux's and Windows' hosts read them (C; Apple's host reads
// them with NSJSONSerialization, Android's with org.json, the same rules). Read whole or refused: one JSON object and
// nothing after it, `partition` (if there) a string with no control character in it, `leave_zones` (if there) an array
// of strings; anything else refuses the view, never opened with what was not asked (a default partition, no zones).
// Needs mini_json.h and url_parts.h included before it.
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

// `json` read into `partition` (its own copy, "" the default) and `zones` (`nz` of them, each its own copy; empty ones
// left out): 1, or 0 where it is refused (nothing then to free).
static inline int mb_browser_settings(const char *json, char **partition, char ***zones, size_t *nz) {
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

#endif
