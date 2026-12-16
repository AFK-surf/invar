// Browser dialog answers (view_tell 12). The caller owns *text on success.
#ifndef MB_BROWSER_DIALOG_H
#define MB_BROWSER_DIALOG_H
#include "mini_json.h"
#include "browser_bridge.h"

static inline int mb_browser_dialog_answer_parse(const char *p, int *ask, int *accept, char **text) {
  *ask = *accept = 0;
  *text = NULL;
  if (!p || strlen(p) > 131072) return 0;
  // mini_json stores strings as C strings. Reject embedded NUL before decoding
  // (an escaped backslash followed by literal u0000 is fine).
  for (const char *q = p; *q; ++q) {
    if ((unsigned char)*q < 32) return 0;
    if (*q == '\\') {
      if (!q[1] || !strncmp(q + 1, "u0000", 5)) return 0;
      ++q;
    }
  }
  jv o;
  int ok = jparse(&p, &o, 0);
  jws(&p);
  if (ok && !*p && o.kind == 'o' && o.n == 3) {
    const jv *a = jget(&o, "ask"), *b = jget(&o, "accept"), *t = jget(&o, "text");
    if (a && a->kind == 'n' && a->s[0] != '0' && strlen(a->s) <= 10 &&
        strspn(a->s, "0123456789") == strlen(a->s) && b && (b->kind == 't' || b->kind == 'f') &&
        t && t->kind == 's') {
      double id = jnum(&o, "ask", 0);
      const char *s = jtext(&o, "text");
      size_t len = strlen(s);
      if (id >= 1 && id <= 2147483647 && len <= 65536 && mb_utf8_ok_no_nul((const unsigned char *)s, len)) {
        *ask = (int)id;
        *accept = b->kind == 't';
        *text = t->s;
        o.at[t - o.at].s = NULL;
      }
    }
  }
  jv_free(&o);
  return *ask != 0;
}
#endif
