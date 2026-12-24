#include "iv_ax.h"

#include <float.h>
#include <locale.h>
#include <stdlib.h>
#include <string.h>

// (a test's own, which run out)
#ifndef IV_AX_MALLOC
#define IV_AX_MALLOC malloc
#endif

typedef struct Entry Entry;
// An id some node told or holds. `node` NULL: held, not told yet.
struct Entry {
  int32_t id, parent;
  uint64_t held, told, dropped, seen;  // the serial of the update (or, `seen`, of the walk) that last did
  iv_ax_node *node;                    // one block with its words and what it holds
  Entry *bucket;                       // the next in its bucket
  Entry *link;                         // the walk under way: a list of its own
  size_t at;                           // the walk under way: how far through what it holds
};

typedef struct {
  Entry **buckets;
  size_t bucket_count;  // a power of two, or 0
  size_t entries, nodes;
} Table;

struct iv_ax_tree {
  Table table;
  int32_t focus;
  uint64_t serial, walk;
  int full;
  int32_t *told, *gone;
  size_t told_count, gone_count;
};

typedef struct {
  const char *p;
  size_t n;
} Span;

enum { FIELDS = 25, FIELDS_LEAST = 17 };

static const char *const role_names[] = {
    "", "Text", "Group", "Button", "Link", "Checkbox", "Switch", "Radio", "RadioGroup", "Slider", "ProgressBar",
    "Tab", "TabList", "TabPanel", "Dialog", "AlertDialog", "Tooltip", "Menu", "MenuBar", "MenuItem",
    "MenuItemCheckbox", "MenuItemRadio", "Listbox", "Option", "Combobox", "Toolbar", "Separator", "Image",
    "TextField", "Status", "Region", "Navigation", "Form", "Heading", "ScrollArea", "Table", "Row", "ColumnHeader",
    "Cell", "List", "ListItem", "Alert", "Timer", "Meter", "Tree", "TreeItem", "Grid", "GridCell", "RowHeader",
};

// ---- The ids ----

static size_t bucket_of(const Table *t, int32_t id) {
  uint32_t h = (uint32_t)id * 2654435769u;
  return (h ^ (h >> 15)) & (t->bucket_count - 1);
}

static Entry *find(const Table *t, int32_t id) {
  if (!t->bucket_count) return NULL;
  Entry *e = t->buckets[bucket_of(t, id)];
  while (e && e->id != id) e = e->bucket;
  return e;
}

static int has(const Table *t, int32_t id) {
  const Entry *e = find(t, id);
  return e && e->node;
}

static Entry *find_or_add(Table *t, int32_t id) {
  Entry *e = find(t, id);
  if (e) return e;
  if (t->entries >= t->bucket_count) {
    size_t count = t->bucket_count ? t->bucket_count * 2 : 64;
    Entry **buckets = IV_AX_MALLOC(count * sizeof(*buckets));
    if (buckets) {
      memset(buckets, 0, count * sizeof(*buckets));
      Table grown = {buckets, count, t->entries, t->nodes};
      for (size_t i = 0; i < t->bucket_count; i++) {
        for (Entry *next, *was = t->buckets[i]; was; was = next) {
          next = was->bucket;
          size_t b = bucket_of(&grown, was->id);
          was->bucket = buckets[b];
          buckets[b] = was;
        }
      }
      free(t->buckets);
      *t = grown;
    } else if (!t->bucket_count) {
      return NULL;
    }
  }
  e = IV_AX_MALLOC(sizeof(*e));
  if (!e) return NULL;
  memset(e, 0, sizeof(*e));
  e->id = id;
  size_t b = bucket_of(t, id);
  e->bucket = t->buckets[b];
  t->buckets[b] = e;
  t->entries++;
  return e;
}

static void drop(Table *t, Entry *e) {
  Entry **at = &t->buckets[bucket_of(t, e->id)];
  while (*at != e) at = &(*at)->bucket;
  *at = e->bucket;
  t->entries--;
  if (e->node) t->nodes--;
  free(e->node);
  free(e);
}

static void drop_all(Table *t) {
  for (size_t i = 0; i < t->bucket_count; i++) {
    for (Entry *next, *e = t->buckets[i]; e; e = next) {
      next = e->bucket;
      free(e->node);
      free(e);
    }
  }
  free(t->buckets);
  memset(t, 0, sizeof(*t));
}

// ---- A line ----

static size_t split(Span line, Span out[FIELDS]) {
  size_t count = 0;
  const char *p = line.p, *end = line.p + line.n;
  while (count < FIELDS) {
    const char *sep = memchr(p, 0x1f, (size_t)(end - p));
    out[count].p = p;
    out[count++].n = (size_t)((sep ? sep : end) - p);
    if (!sep) break;
    p = sep + 1;
  }
  return count;
}

static int is(Span s, const char *word) { return s.n == strlen(word) && !memcmp(s.p, word, s.n); }

static int read_int(Span s, int32_t *out) {
  size_t i = 0;
  int minus = s.n && s.p[0] == '-';
  int64_t v = 0;
  if (minus) i++;
  if (i == s.n) return 0;
  for (; i < s.n; i++) {
    if (s.p[i] < '0' || s.p[i] > '9') return 0;
    v = v * 10 + (s.p[i] - '0');
    if (v > (int64_t)INT32_MAX + minus) return 0;
  }
  *out = (int32_t)(minus ? -v : v);
  return 1;
}

// 0 where it is no number, or none this side of infinity: the app's own range may have one.
static int read_number(Span s, double *out) {
  static const double tens[] = {1, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
  char word[400];
  size_t i = 0, digits = 0, after = 0, n = 0;
  int minus = s.n && s.p[0] == '-', dot = 0;
  int64_t v = 0;
  for (i = (size_t)minus; i < s.n && digits <= 15; i++) {
    if (s.p[i] == '.' && !dot) {
      dot = 1;
    } else if (s.p[i] >= '0' && s.p[i] <= '9') {
      v = v * 10 + (s.p[i] - '0');
      digits++;
      after += (size_t)dot;
    } else {
      break;
    }
  }
  // (both exact, so their quotient is the nearest there is: as strtod reads it)
  if (i == s.n && digits && digits <= 15) {
    double r = (double)v / tens[after];
    *out = minus ? -r : r;
    return 1;
  }
  if (!s.n || s.n >= 300) return 0;
  // (strtod's point is the locale's, the wire's is not)
  const char *point = localeconv()->decimal_point;
  size_t point_length = strlen(point);
  if (point_length > 8) return 0;
  dot = 0;
  for (i = 0; i < s.n; i++) {
    char c = s.p[i];
    if (c == '.' && !dot) {
      memcpy(word + n, point, point_length);
      n += point_length;
      dot = 1;
    } else if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == 'e' || c == 'E') {
      word[n++] = c;
    } else {
      return 0;
    }
  }
  word[n] = 0;
  char *end;
  double r = strtod(word, &end);
  if (*end || !(r >= -DBL_MAX && r <= DBL_MAX)) return 0;
  *out = r;
  return 1;
}

static double read_double(Span s) {
  double r;
  return read_number(s, &r) ? r : 0;
}

// Copied to `*at`, a NUL after it, `*at` moved past it.
static iv_ax_str keep(Span s, char **at) {
  iv_ax_str out = {*at, s.n};
  memcpy(*at, s.p, s.n);
  (*at)[s.n] = 0;
  *at += s.n + 1;
  return out;
}

static iv_ax_str keep_words(Span s, char **at) {
  char *to = *at;
  iv_ax_str out = {to, 0};
  for (size_t i = 0; i < s.n; i++) {
    if (s.p[i] == '\\' && s.n - i >= 2) {
      char next = s.p[i + 1];
      if (next == '\\' || next == 'n' || next == 'r') {
        *to++ = next == 'n' ? '\n' : next == 'r' ? '\r' : '\\';
        i += 1;
        continue;
      }
      if (s.n - i >= 6 && !memcmp(s.p + i + 1, "u001", 4) && (s.p[i + 5] == 'f' || s.p[i + 5] == 'F')) {
        *to++ = 0x1f;
        i += 5;
        continue;
      }
    }
    *to++ = s.p[i];
  }
  *to = 0;
  out.n = (size_t)(to - out.p);
  *at = to + 1;
  return out;
}

static uint32_t bits(Span s, const char *letters) {
  uint32_t out = 0;
  for (size_t i = 0; i < s.n; i++) {
    const char *at = s.p[i] ? strchr(letters, s.p[i]) : NULL;
    if (at) out |= 1u << (at - letters);
  }
  return out;
}

// The next of a list split by commas, taken off its front.
static Span next_of(Span *list) {
  const char *comma = list->n ? memchr(list->p, ',', list->n) : NULL;
  Span out = {list->p, comma ? (size_t)(comma - list->p) : list->n};
  size_t taken = out.n + (comma != NULL);
  list->p += taken;
  list->n -= taken;
  return out;
}

static iv_ax_result read_node(Span line, iv_ax_node **out) {
  Span f[FIELDS];
  size_t count = split(line, f);
  iv_ax_node n;
  memset(&n, 0, sizeof(n));
  if (count < FIELDS_LEAST || !read_int(f[1], &n.id)) return IV_AX_MALFORMED;
  for (size_t i = count; i < FIELDS; i++) f[i] = (Span){"", 0};
  if ((f[15].n && !read_int(f[15], &n.widget)) || (f[17].n && !read_int(f[17], &n.controls)) ||
      (f[18].n && !read_int(f[18], &n.active_descendant)))
    return IV_AX_MALFORMED;

  size_t kids = f[16].n ? 1 : 0;
  for (size_t i = 0; i < f[16].n; i++) kids += f[16].p[i] == ',';
  if (line.n > SIZE_MAX / 16) return IV_AX_NO_MEMORY;
  // (its words are no longer than its line, with a NUL each)
  iv_ax_node *node = IV_AX_MALLOC(sizeof(n) + kids * sizeof(int32_t) + line.n + FIELDS);
  if (!node) return IV_AX_NO_MEMORY;
  int32_t *held = (int32_t *)(node + 1);
  for (size_t i = 0; i < kids; i++) {
    if (!read_int(next_of(&f[16]), &held[i])) {
      free(node);
      return IV_AX_MALFORMED;
    }
  }
  n.kids = held;
  n.kid_count = kids;
  char *at = (char *)(held + kids);

  n.role_name = keep(f[2], &at);
  for (size_t i = 1; i < sizeof(role_names) / sizeof(*role_names); i++)
    if (is(f[2], role_names[i])) n.role = (iv_ax_role)i;
  n.flag_letters = keep(f[3], &at);
  n.flags = bits(f[3], "cCMeEspPdmv");
  n.x = read_double(f[4]);
  n.y = read_double(f[5]);
  n.w = read_double(f[6]);
  n.h = read_double(f[7]);
  n.label = keep_words(f[8], &at);
  n.value = keep_words(f[9], &at);
  n.description = keep_words(f[10], &at);
  n.has_range = f[12].n > 0;
  n.low = read_double(f[11]);
  n.at = read_double(f[12]);
  n.high = read_double(f[13]);
  n.action_letters = keep(f[14], &at);
  n.actions = bits(f[14], "aftecidx");
  if (f[19].n) {
    double box[4] = {0, 0, 0, 0};
    int i = 0, commas = 0;
    for (size_t c = 0; c < f[19].n; c++) commas += f[19].p[c] == ',';
    while (i < 4 && f[19].n && read_number(next_of(&f[19]), &box[i])) i++;
    // (a box that cannot be read shows nothing)
    n.has_clip = 1;
    if (i == 4 && commas == 3 && box[2] >= 0 && box[3] >= 0) {
      n.clip_x = box[0];
      n.clip_y = box[1];
      n.clip_w = box[2];
      n.clip_h = box[3];
    }
  }
  n.role_description = keep_words(f[20], &at);
  n.current = keep(f[21], &at);
  n.haspopup = keep(f[22], &at);
  n.has_selection = f[23].n || f[24].n;
  n.sel_at = -1;
  if (f[23].n) {
    Span where = next_of(&f[23]);
    if (!read_int(where, &n.sel_at) || !read_int(f[23], &n.sel_len) || n.sel_at < 0 || n.sel_len < 0) {
      n.sel_at = -1;
      n.sel_len = 0;
    }
  }
  n.selected = keep_words(f[24], &at);
  *node = n;
  *out = node;
  return IV_AX_OK;
}

// ---- The tree ----

iv_ax_tree *iv_ax_tree_new(void) {
  iv_ax_tree *t = IV_AX_MALLOC(sizeof(*t));
  if (t) memset(t, 0, sizeof(*t));
  return t;
}

void iv_ax_tree_clear(iv_ax_tree *t) {
  if (!t) return;
  drop_all(&t->table);
  free(t->told);
  free(t->gone);
  memset(t, 0, sizeof(*t));
}

void iv_ax_tree_free(iv_ax_tree *t) {
  iv_ax_tree_clear(t);
  free(t);
}

static iv_ax_result read_update(Span text, int *full, int32_t *focus, iv_ax_node ***out, size_t *out_count) {
  Span f[FIELDS];
  size_t lines = 0, count = 0;
  // (each line ends with a line's end, the last too: one without is cut short)
  if (!text.n || text.p[text.n - 1] != '\n') return IV_AX_MALFORMED;
  for (size_t i = 0; i < text.n; i++) lines += text.p[i] == '\n';
  Span line = {text.p, (size_t)((const char *)memchr(text.p, '\n', text.n) - text.p)};
  if (split(line, f) < 3 || !is(f[0], "T") || !read_int(f[2], focus)) return IV_AX_MALFORMED;
  *full = is(f[1], "1");
  if (lines > SIZE_MAX / sizeof(**out)) return IV_AX_NO_MEMORY;
  iv_ax_node **nodes = IV_AX_MALLOC(lines * sizeof(*nodes));
  if (!nodes) return IV_AX_NO_MEMORY;
  iv_ax_result rc = IV_AX_OK;
  for (const char *p = line.p + line.n + 1, *end = text.p + text.n; p < end && rc == IV_AX_OK; p += line.n + 1) {
    line.p = p;
    line.n = (size_t)((const char *)memchr(p, '\n', (size_t)(end - p)) - p);
    if (line.n < 2 || p[0] != 'N' || p[1] != 0x1f) continue;
    rc = read_node(line, &nodes[count]);
    if (rc == IV_AX_OK) count++;
  }
  if (rc != IV_AX_OK) {
    while (count) free(nodes[--count]);
    free(nodes);
    return rc;
  }
  *out = nodes;
  *out_count = count;
  return IV_AX_OK;
}

iv_ax_result iv_ax_tree_apply(iv_ax_tree *t, const uint8_t *bytes, size_t length) {
  if (!t || !bytes) return IV_AX_MALFORMED;
  int full = 0;
  int32_t focus = 0;
  iv_ax_node **nodes = NULL;
  size_t count = 0;
  iv_ax_result rc = read_update((Span){(const char *)bytes, length}, &full, &focus, &nodes, &count);
  if (rc != IV_AX_OK) return rc;

  // All that can fail comes first: an entry for each id in it, and the lists of what it does.
  Table fresh = {NULL, 0, 0, 0};
  Table *to = full ? &fresh : &t->table;
  size_t before = t->table.entries;
  int32_t *told = IV_AX_MALLOC((count + 1) * sizeof(*told));
  int32_t *gone = NULL;
  int ok = told != NULL;
  for (size_t i = 0; ok && i < count; i++) {
    ok = find_or_add(to, nodes[i]->id) != NULL;
    for (size_t k = 0; ok && k < nodes[i]->kid_count; k++) ok = find_or_add(to, nodes[i]->kids[k]) != NULL;
  }
  if (ok) {
    size_t most = full ? before : to->entries;
    ok = most < SIZE_MAX / sizeof(*gone) && (gone = IV_AX_MALLOC((most + 1) * sizeof(*gone))) != NULL;
  }
  if (!ok) {
    // (entries added with no node are found by nobody, and are there for the next)
    if (full) drop_all(&fresh);
    while (count) free(nodes[--count]);
    free(nodes);
    free(told);
    return IV_AX_NO_MEMORY;
  }

  uint64_t serial = ++t->serial;
  size_t told_most = 0, told_count = 0, gone_count = 0;
  Entry *let_go = NULL;
  for (size_t i = 0; i < count; i++)
    for (size_t k = 0; k < nodes[i]->kid_count; k++) find(to, nodes[i]->kids[k])->held = serial;
  for (size_t i = 0; i < count; i++) {
    Entry *e = find(to, nodes[i]->id);
    iv_ax_node *was = e->node;
    for (size_t k = 0; was && k < was->kid_count; k++) {
      Entry *kid = find(to, was->kids[k]);
      if (!kid || kid->held == serial || kid->dropped == serial) continue;
      kid->dropped = serial;
      kid->link = let_go;
      let_go = kid;
    }
    if (!was) to->nodes++;
    // (one told twice keeps the last)
    if (e->told != serial) told[told_most++] = e->id;
    e->told = serial;
    free(was);
    e->node = nodes[i];
    nodes[i]->parent = e->parent;
    for (size_t k = 0; k < nodes[i]->kid_count; k++) {
      Entry *kid = find(to, nodes[i]->kids[k]);
      kid->parent = e->id;
      if (kid->node) kid->node->parent = e->id;
    }
  }
  // What nothing holds any more goes, with all it holds.
  while (let_go) {
    Entry *e = let_go;
    let_go = e->link;
    for (size_t k = 0; e->node && k < e->node->kid_count; k++) {
      Entry *kid = find(to, e->node->kids[k]);
      if (!kid || kid->held == serial || kid->dropped == serial) continue;
      kid->dropped = serial;
      kid->link = let_go;
      let_go = kid;
    }
    if (e->node) gone[gone_count++] = e->id;
    drop(to, e);
  }
  for (size_t i = 0; i < told_most; i++)
    if (has(to, told[i])) told[told_count++] = told[i];
  free(nodes);
  if (full) {
    for (size_t i = 0; i < t->table.bucket_count; i++)
      for (Entry *e = t->table.buckets[i]; e; e = e->bucket)
        if (e->node && !has(&fresh, e->id)) gone[gone_count++] = e->id;
    drop_all(&t->table);
    t->table = fresh;
  }
  free(t->told);
  free(t->gone);
  t->told = told;
  t->told_count = told_count;
  t->gone = gone;
  t->gone_count = gone_count;
  t->full = full;
  t->focus = focus;
  return IV_AX_OK;
}

size_t iv_ax_tree_size(const iv_ax_tree *t) { return t ? t->table.nodes : 0; }

const iv_ax_node *iv_ax_tree_find(const iv_ax_tree *t, int32_t id) {
  const Entry *e = t ? find(&t->table, id) : NULL;
  return e ? e->node : NULL;
}

int32_t iv_ax_tree_focus(const iv_ax_tree *t) { return t ? t->focus : 0; }

int32_t iv_ax_tree_effective_focus(const iv_ax_tree *t) {
  const iv_ax_node *n = t && t->focus ? iv_ax_tree_find(t, t->focus) : NULL;
  if (!n) return 0;
  return n->active_descendant > 0 && iv_ax_tree_find(t, n->active_descendant) ? n->active_descendant : n->id;
}

void iv_ax_tree_changes(const iv_ax_tree *t, int *full, const int32_t **told, size_t *told_count,
                        const int32_t **gone, size_t *gone_count) {
  if (full) *full = t ? t->full : 0;
  if (told) *told = t ? t->told : NULL;
  if (told_count) *told_count = t ? t->told_count : 0;
  if (gone) *gone = t ? t->gone : NULL;
  if (gone_count) *gone_count = t ? t->gone_count : 0;
}

size_t iv_ax_tree_children(iv_ax_tree *t, int32_t id, int32_t *out, size_t cap) {
  Entry *e = t ? find(&t->table, id) : NULL;
  size_t count = 0;
  if (!e || !e->node) return 0;
  uint64_t walk = ++t->walk;
  e->seen = walk;
  e->link = NULL;
  e->at = 0;
  while (e) {
    if (e->at == e->node->kid_count) {
      e = e->link;
      continue;
    }
    Entry *kid = find(&t->table, e->node->kids[e->at++]);
    // (each once, whatever is told: no node is held twice, nor in itself)
    if (!kid || !kid->node || kid->seen == walk) continue;
    kid->seen = walk;
    if (kid->node->flags & IV_AX_TRANSPARENT) {
      kid->link = e;
      kid->at = 0;
      e = kid;
    } else {
      if (count < cap) out[count] = kid->id;
      count++;
    }
  }
  return count;
}

typedef struct {
  double x0, y0, x1, y1;
  int set;
} Box;

static int clip(Box *b, double x0, double y0, double x1, double y1) {
  if (!(x1 > x0 && y1 > y0)) return 0;
  if (b->set) {
    b->x0 = b->x0 > x0 ? b->x0 : x0;
    b->y0 = b->y0 > y0 ? b->y0 : y0;
    b->x1 = b->x1 < x1 ? b->x1 : x1;
    b->y1 = b->y1 < y1 ? b->y1 : y1;
  } else {
    *b = (Box){x0, y0, x1, y1, 1};
  }
  return b->x1 > b->x0 && b->y1 > b->y0;
}

int iv_ax_tree_bounds(iv_ax_tree *t, int32_t id, double *x, double *y, double *w, double *h, int *offscreen) {
  Entry *e = t ? find(&t->table, id) : NULL;
  if (!e || !e->node) return 0;
  const iv_ax_node *n = e->node;
  // From it up to the surface, each linked to the one it holds; then down again.
  uint64_t walk = ++t->walk;
  Entry *top = NULL;
  for (Entry *up = e; up && up->node && up->seen != walk; up = up->id ? find(&t->table, up->parent) : NULL) {
    up->seen = walk;
    up->link = top;
    top = up;
  }
  Box box = {0, 0, 0, 0, 0};
  double ox = 0, oy = 0;
  int shown = (top->id == 0 || !iv_ax_tree_find(t, 0)) && n->w > 0 && n->h > 0;
  for (Entry *at = top; at; at = at->link) {
    const iv_ax_node *p = at->node;
    double px = p->id ? ox + p->x : 0, py = p->id ? oy + p->y : 0;
    if (shown && !p->id) shown = clip(&box, 0, 0, p->w, p->h);
    if (shown && p->has_clip)
      shown = clip(&box, p->clip_x, p->clip_y, p->clip_x + p->clip_w, p->clip_y + p->clip_h);
    else if (shown && p->id && p->role == IV_AX_ROLE_SCROLL_AREA && !(p->flags & IV_AX_TRANSPARENT))
      shown = clip(&box, px, py, px + p->w, py + p->h);
    ox = px;
    oy = py;
  }
  if (shown) shown = clip(&box, ox, oy, ox + n->w, oy + n->h);
  if (x) *x = ox;
  if (y) *y = oy;
  if (w) *w = n->w;
  if (h) *h = n->h;
  if (offscreen) *offscreen = !shown;
  return 1;
}

// ---- What is asked of it ----

typedef struct {
  char *p;
  size_t cap, n;
} Out;

static void put(Out *o, const char *p, size_t n) {
  for (size_t i = 0; i < n; i++, o->n++)
    if (o->n + 1 < o->cap) o->p[o->n] = p[i];
}

static void put_word(Out *o, const char *word) { put(o, word, strlen(word)); }

static void put_int(Out *o, int64_t v) {
  char digits[24];
  size_t at = sizeof(digits);
  uint64_t u = v < 0 ? (uint64_t)-v : (uint64_t)v;
  do digits[--at] = (char)('0' + u % 10);
  while (u /= 10);
  if (v < 0) digits[--at] = '-';
  put(o, digits + at, sizeof(digits) - at);
}

static size_t put_end(Out *o) {
  if (o->cap) o->p[o->n < o->cap ? o->n : o->cap - 1] = 0;
  return o->n;
}

static void put_surface(Out *o, int surface) {
  if (surface <= 0) return;
  put_word(o, ",\"wid\":");
  put_int(o, surface);
}

size_t iv_ax_action_json(char *out, size_t cap, int surface, int32_t widget, iv_ax_action action, const char *text,
                         size_t text_length) {
  static const char *const names[] = {"activate", "focus",     "set_text",  "expand",
                                      "collapse", "increment", "decrement", "dismiss"};
  Out o = {out, out ? cap : 0, 0};
  if (!widget || (unsigned)action >= sizeof(names) / sizeof(*names)) return put_end(&o);
  put_word(&o, "{\"id\":");
  put_int(&o, widget);
  put_word(&o, ",\"action\":\"");
  put_word(&o, names[action]);
  put_word(&o, "\"");
  put_surface(&o, surface);
  if (action == IV_AX_SET_TEXT) {
    put_word(&o, ",\"text\":\"");
    for (size_t i = 0; text && i < text_length; i++) {
      unsigned char c = (unsigned char)text[i];
      const char *at = c ? strchr("\"\"\\\\\bb\ff\nn\rr\tt", c) : NULL;
      if (c == '"' || c == '\\' || (at && c < 0x20)) {
        char two[2] = {'\\', c == '"' || c == '\\' ? (char)c : at[1]};
        put(&o, two, 2);
      } else if (c < 0x20) {
        static const char hex[] = "0123456789abcdef";
        char six[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
        put(&o, six, 6);
      } else {
        put(&o, text + i, 1);
      }
    }
    put_word(&o, "\"");
  }
  put_word(&o, "}");
  return put_end(&o);
}

size_t iv_ax_resend_json(char *out, size_t cap, int surface) {
  Out o = {out, out ? cap : 0, 0};
  put_word(&o, "{\"action\":\"resend\"");
  put_surface(&o, surface);
  put_word(&o, "}");
  return put_end(&o);
}
