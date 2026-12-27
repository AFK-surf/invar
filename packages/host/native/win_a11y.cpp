// The app's widgets for Windows' UI Automation (Narrator, NVDA, voice access, whatever reads the screen through it), as
// Android's A11y.java gives them to TalkBack: a provider for each node the app told (packages/ui/src/a11y.pion's updates,
// @hostapi.a11y_tree: what changed, kept by the node's number; one whose node is gone answers that it is no more; those
// of no use of their own, flags v, none: what they hold their holder's), under the window's own (the fragment root, which WM_GETOBJECT hands out: mb_a11y_object). Each says its control
// type by the node's role, its name, its state and its rectangle on the screen, and the patterns its node can take:
// Invoke, Toggle, ExpandCollapse, SelectionItem, Value, RangeValue. What the reader asks (Invoke, Toggle, a slider's
// value, a field's words) goes to the app on @hostapi.a11y_channel for its next frame, as on Android. The app tells its widgets once a
// reader asked for the window, while one listens or pulled from it recently (@hostapi.a11y_on); that first ask (or a
// query after idling out) asks for a frame, so that they are told. UIA event broadcasts are gated solely on
// UiaClientsAreListening(); pull-only clients still read the live tree without subscribing to events. As they change
// while a listener is connected, the readers are told: the window's children anew, the focus moved, a node's name,
// check, expansion, selection or value. All of it on the window's thread (COM's threading: the UI thread is a
// single-threaded apartment), the app's and the readers' calls alike.
//
// And the size of words the person set for reading (Settings, Accessibility, Text size: UISettings' TextScaleFactor,
// 1 to 2.25), the app's words that much bigger (@hostapi.font_scale, as Android's fontScale): read once, then as the
// system says it changed (a frame asked for then).
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ole2.h>
#include <oleauto.h>
#include <uiautomation.h>
#include <roapi.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.ui.viewmanagement.h>
#include <cmath>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <algorithm>
#include "win_a11y_embed.h"
#ifndef MB_WIN_A11Y_TEST
#include "win.h"

#pragma comment(lib, "uiautomationcore.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "runtimeobject.lib")

extern "C" void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);
#endif

#ifndef MB_A11Y_CLIENTS_LISTENING
#define MB_A11Y_CLIENTS_LISTENING() UiaClientsAreListening()
#endif
#ifndef MB_A11Y_NOW_MS
#define MB_A11Y_NOW_MS() ((uint64_t)GetTickCount64())
#endif
#ifndef MB_A11Y_RETURN_RAW_PROVIDER
#define MB_A11Y_RETURN_RAW_PROVIDER(hwnd, wp, lp, root) UiaReturnRawElementProvider((hwnd), (wp), (lp), (root))
#endif
#ifndef MB_A11Y_RAISE_PROP
#define MB_A11Y_RAISE_PROP(prov, prop, was, now) UiaRaiseAutomationPropertyChangedEvent((prov), (prop), (was), (now))
#endif
#ifndef MB_A11Y_RAISE_STRUCT
#define MB_A11Y_RAISE_STRUCT(prov, kind, rid, len) UiaRaiseStructureChangedEvent((prov), (kind), (rid), (len))
#endif
#ifndef MB_A11Y_RAISE_EVENT
#define MB_A11Y_RAISE_EVENT(prov, ev) UiaRaiseAutomationEvent((prov), (ev))
#endif

#ifndef MB_WINS
#define MB_WINS 32
#endif

namespace {

// A node as the app told it (a11y.pion's line: where it is from where its holder is), what holds it
struct Node {
  int id = 0, parent = 0, widget = 0, controls = 0, active_descendant = 0;
  std::wstring role, flags, label, value, description, actions;
  std::wstring role_description, current;  // aria-roledescription ("" its role's), aria-current ("" none)
  std::wstring haspopup;                   // aria-haspopup ("" none)
  double x = 0, y = 0, w = 0, h = 0;
  bool has_clip = false;
  double clip_x = 0, clip_y = 0, clip_w = 0, clip_h = 0;
  bool range = false;
  double low = 0, at = 0, high = 0;
  std::vector<int> kids;
  bool has(wchar_t flag) const { return flags.find(flag) != std::wstring::npos; }
  bool can(wchar_t action) const { return actions.find(action) != std::wstring::npos; }
};

// The localized control type a reader says of a node, as a change tells it: its role description, else its role's own
// (as GetPropertyValue answers it).
static std::wstring localized_type(const Node &x) {
  return !x.role_description.empty() ? x.role_description : x.role == L"Alert" ? L"alert" : L"";
}

// A node's ARIA properties, as GetPropertyValue answers them and a change tells them: `current=<value>` and
// `haspopup=<value>`, `;` between them, or none.
static std::wstring aria_properties(const Node &x) {
  std::wstring out;
  if (!x.current.empty()) out = L"current=" + x.current;
  if (!x.haspopup.empty()) out += (out.empty() ? L"" : L";") + std::wstring(L"haspopup=") + x.haspopup;
  return out;
}


struct PropNote {
  enum Kind { Str, I4, Bool, R8 };
  int id = 0;
  PROPERTYID prop = 0;
  Kind kind = Str;
  std::wstring was_s, now_s;
  long was_i = 0, now_i = 0;
  bool was_b = false, now_b = false;
  double was_d = 0, now_d = 0;
  bool same() const {
    switch (kind) {
      case Str: return was_s == now_s;
      case I4: return was_i == now_i;
      case Bool: return was_b == now_b;
      case R8: return was_d == now_d;
    }
    return true;
  }
};

class Item;
class Root;

struct A11ySlot {
  HWND win = NULL;
  uint64_t generation = 1;
  std::unordered_map<int, Node> nodes;
  int focused = 0;
  bool asked = false;
  bool has_query_ms = false;
  uint64_t last_query_ms = 0;
  bool tree_active = false;
  bool wake_pending = false;
  bool host_enabled = false;
  bool forgetting = false;
  std::unordered_set<int> exported_ids;
  Root *root = NULL;
  std::unordered_map<int, Item *> items;
  std::vector<PropNote> pending_props;
  std::unordered_map<int, std::pair<bool, bool>> pending_offscreen;
  bool pending_shape = false;
  bool pending_focus = false;
  bool pending_offscreen_overflow = false;
  bool flush_posted = false;
  bool flushing = false;
};

A11ySlot g_a11y[MB_WINS];
mb_embed_a11y_tree_fn g_embed_a11y_cb = NULL;
uint64_t g_embed_a11y_cb_gen = 0;

// Keep the tree alive briefly after a pull-only UIA query (WM_GETOBJECT or a
// provider method call) even when UiaClientsAreListening() is false, then let
// tree generation sleep again once the client goes idle.
static constexpr uint64_t kA11yPullIdleMs = 30000ULL;

static bool pull_window_active(const A11ySlot &slot, uint64_t now_ms) {
  return slot.has_query_ms && now_ms >= slot.last_query_ms && (now_ms - slot.last_query_ms) < kA11yPullIdleMs;
}

static void touch_a11y_query(int wid, A11ySlot &slot) {
  uint64_t now_ms = MB_A11Y_NOW_MS();
  bool was_pull_active = pull_window_active(slot, now_ms);
  // Wake when the app last observed a11y_on()==0 (including when a listener
  // connects after pull TTL expiry), or when a pull window expired before the
  // next frame checked a11y_on(). Coalesce repeat queries until that frame runs.
  bool needs_wake =
      !slot.host_enabled && !slot.wake_pending &&
      (!slot.tree_active || (!MB_A11Y_CLIENTS_LISTENING() && !was_pull_active));
  slot.has_query_ms = true;
  slot.last_query_ms = now_ms;
  if (needs_wake) {
    slot.wake_pending = true;
    mb_host_request_frame_win(wid);
    mb_app_wake();
  }
}

static void note_a11y_query(int wid) {
  if (wid < 0 || wid >= MB_WINS) return;
  A11ySlot &slot = g_a11y[wid];
  if (!slot.asked || slot.forgetting) return;
  touch_a11y_query(wid, slot);
}

A11ySlot &slot_of(int wid) {
  if (wid < 0 || wid >= MB_WINS) wid = 0;
  return g_a11y[wid];
}

const Node *node_of(int wid, int id) {
  A11ySlot &s = slot_of(wid);
  auto it = s.nodes.find(id);
  return it == s.nodes.end() ? nullptr : &it->second;
}

int effective_focus_id(int wid) {
  A11ySlot &s = slot_of(wid);
  if (!s.focused) return 0;
  const Node *f = node_of(wid, s.focused);
  if (f && f->active_descendant > 0 && node_of(wid, f->active_descendant)) return f->active_descendant;
  return s.focused;
}

// what node `id` holds as providers: those of no use of their own (flags v: what a column scrolls is held in) left out,
// what they hold in their place
std::vector<int> shown_kids(int wid, int id, size_t depth = 0) {
  A11ySlot &s = slot_of(wid);
  std::vector<int> out;
  if (depth >= s.nodes.size()) return out;
  const Node *n = node_of(wid, id);
  if (!n) return out;
  for (int k : n->kids) {
    const Node *c = node_of(wid, k);
    if (!c) continue;
    if (c->has(L'v')) {
      std::vector<int> in = shown_kids(wid, k, depth + 1);
      out.insert(out.end(), in.begin(), in.end());
    } else {
      out.push_back(k);
    }
  }
  return out;
}

// the provider that holds node `n`: its nearest holder of use of its own (0: the window's)
int shown_holder(int wid, const Node *n) {
  A11ySlot &s = slot_of(wid);
  const Node *p = node_of(wid, n->parent);
  size_t hops = 0;
  while (p && p->id && p->has(L'v') && hops < s.nodes.size()) {
    p = node_of(wid, p->parent);
    hops++;
  }
  return p && !p->has(L'v') ? p->id : 0;
}

// where node `n` is in the window (points): its holders' places and its own
void place_of(int wid, const Node *n, double *x, double *y) {
  A11ySlot &s = slot_of(wid);
  *x = n->x, *y = n->y;
  size_t hops = 0;
  for (const Node *p = node_of(wid, n->parent); p && p->id && hops < s.nodes.size(); p = node_of(wid, p->parent), hops++)
    *x += p->x, *y += p->y;
}

bool intersect_clip(bool &has_clip, double &cx0, double &cy0, double &cx1, double &cy1,
                    double rx0, double ry0, double rx1, double ry1) {
  if (!(rx1 > rx0 && ry1 > ry0)) return false;
  if (has_clip) {
    if (rx0 > cx0) cx0 = rx0;
    if (ry0 > cy0) cy0 = ry0;
    if (rx1 < cx1) cx1 = rx1;
    if (ry1 < cy1) cy1 = ry1;
  } else {
    has_clip = true;
    cx0 = rx0;
    cy0 = ry0;
    cx1 = rx1;
    cy1 = ry1;
  }
  return cx1 > cx0 && cy1 > cy0;
}

// Whether node `n` has zero visible area after intersecting its own bounds with
// the window viewport (node 0) and every clipping ancestor (`has_clip` or
// non-virtual `ScrollArea`). Partial visibility remains onscreen (`false`),
// matching Microsoft UI Automation `UIA_IsOffscreenPropertyId` semantics.
bool is_offscreen(int wid, const Node *n) {
  if (!n || !(n->w > 0.0 && n->h > 0.0)) return true;
  A11ySlot &s = slot_of(wid);
  const Node *stack_chain[64];
  std::vector<const Node *> heap_chain;
  size_t chain_len = 0;
  const Node *cur = n;
  size_t max_nodes = s.nodes.size();
  while (cur && chain_len < max_nodes) {
    bool seen = false;
    if (heap_chain.empty()) {
      for (size_t j = 0; j < chain_len; j++) {
        if (stack_chain[j] == cur) { seen = true; break; }
      }
      if (seen) break;
      if (chain_len < 64) {
        stack_chain[chain_len++] = cur;
      } else {
        heap_chain.assign(stack_chain, stack_chain + 64);
        heap_chain.push_back(cur);
        chain_len = heap_chain.size();
      }
    } else {
      if (std::find(heap_chain.begin(), heap_chain.end(), cur) != heap_chain.end()) break;
      heap_chain.push_back(cur);
      chain_len = heap_chain.size();
    }
    if (cur->id == 0) break;
    cur = node_of(wid, cur->parent);
  }
  const Node *const *chain_ptr = heap_chain.empty() ? stack_chain : heap_chain.data();
  if (node_of(wid, 0) && (chain_len == 0 || chain_ptr[chain_len - 1]->id != 0)) return true;
  double ox = 0.0, oy = 0.0;
  bool has_clip = false;
  double cx0 = 0.0, cy0 = 0.0, cx1 = 0.0, cy1 = 0.0;
  for (size_t i = chain_len; i-- > 0;) {
    const Node *p = chain_ptr[i];
    double px = p->id ? ox + p->x : 0.0;
    double py = p->id ? oy + p->y : 0.0;
    if (p->id == 0) {
      if (!intersect_clip(has_clip, cx0, cy0, cx1, cy1, 0.0, 0.0, p->w, p->h)) return true;
    }
    if (p->has_clip) {
      if (!intersect_clip(has_clip, cx0, cy0, cx1, cy1,
                          p->clip_x, p->clip_y, p->clip_x + p->clip_w, p->clip_y + p->clip_h))
        return true;
    } else if (p->id != 0 && p->role == L"ScrollArea" && !p->has(L'v')) {
      if (!intersect_clip(has_clip, cx0, cy0, cx1, cy1, px, py, px + p->w, py + p->h)) return true;
    }
    ox = px;
    oy = py;
  }
  return !intersect_clip(has_clip, cx0, cy0, cx1, cy1, ox, oy, ox + n->w, oy + n->h);
}

// Reverse paint-order tree hit-test from node `id` at logical point `(x, y)`:
// later children in `kids` are painted in front of earlier siblings, descendants
// are painted in front of their ancestors, and the root viewport plus `ScrollArea`
// / `has_clip` containers clip descendants to their viewport bounds. Virtual (`v`)
// nodes are never returned themselves, only traversed for their children.
int hit_node_at(int wid, int id, double ox, double oy, double x, double y, bool has_clip,
                double cx0, double cy0, double cx1, double cy1, size_t depth) {
  A11ySlot &slot = slot_of(wid);
  if (depth >= slot.nodes.size()) return 0;
  const Node *n = node_of(wid, id);
  if (!n) return 0;
  double nx = n->id ? ox + n->x : 0.0;
  double ny = n->id ? oy + n->y : 0.0;
  double nx1 = nx + n->w;
  double ny1 = ny + n->h;
  bool next_clip = has_clip;
  double ncx0 = cx0, ncy0 = cy0, ncx1 = cx1, ncy1 = cy1;
  bool clipped = false;
  if (n->id == 0) {
    if (!intersect_clip(next_clip, ncx0, ncy0, ncx1, ncy1, 0.0, 0.0, n->w, n->h)) return 0;
    clipped = true;
  }
  if (n->has_clip) {
    if (!intersect_clip(next_clip, ncx0, ncy0, ncx1, ncy1,
                        n->clip_x, n->clip_y, n->clip_x + n->clip_w, n->clip_y + n->clip_h))
      return 0;
    clipped = true;
  } else if (n->id != 0 && n->role == L"ScrollArea" && !n->has(L'v')) {
    if (!intersect_clip(next_clip, ncx0, ncy0, ncx1, ncy1, nx, ny, nx1, ny1)) return 0;
    clipped = true;
  }
  if (clipped && (x < ncx0 || y < ncy0 || x >= ncx1 || y >= ncy1)) return 0;
  for (size_t i = n->kids.size(); i-- > 0;) {
    int hit = hit_node_at(wid, n->kids[i], nx, ny, x, y, next_clip, ncx0, ncy0, ncx1, ncy1, depth + 1);
    if (hit) return hit;
  }
  if (!n->id || n->has(L'v')) return 0;
  if (has_clip && (x < cx0 || y < cy0 || x >= cx1 || y >= cy1)) return 0;
  if (x >= nx && y >= ny && x < nx1 && y < ny1) return n->id;
  return 0;
}

// what is asked of the node's widget, posted to the app (its next frame does it)
void ask(int wid, const Node *n, const char *action) {
  if (!n || !n->widget) return;
  char json[128];
  int len = snprintf(json, sizeof json, "{\"id\":%d,\"wid\":%d,\"action\":\"%s\"}", n->widget, wid, action);
  mb_post("a11y", json, (size_t)len, NULL, 0);
}

// words a reader puts in the node's field, posted to the app (`set_text`, its words as JSON's)
void ask_text_len(int wid, const Node *n, const wchar_t *text, size_t len) {
  if (!n || !n->widget) return;
  std::string j = "{\"id\":" + std::to_string(n->widget) + ",\"wid\":" + std::to_string(wid) +
                  ",\"action\":\"set_text\",\"text\":\"";
  for (size_t i = 0; text && i < len; i++) {
    unsigned c = text[i];
    if (c >= 0xD800 && c <= 0xDBFF) {
      if (i + 1 < len && text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF) {
        c = 0x10000 + ((c - 0xD800) << 10) + (text[i + 1] - 0xDC00);
        i++;
      } else {
        c = 0xFFFD;
      }
    } else if (c >= 0xDC00 && c <= 0xDFFF) {
      c = 0xFFFD;
    }
    if (c == '"' || c == '\\') j += '\\', j += (char)c;
    else if (c < 0x20) {
      char e[8];
      snprintf(e, sizeof e, "\\u%04x", c);
      j += e;
    } else if (c < 0x80) j += (char)c;
    else if (c < 0x800) j += (char)(0xC0 | c >> 6), j += (char)(0x80 | (c & 0x3F));
    else if (c < 0x10000) j += (char)(0xE0 | c >> 12), j += (char)(0x80 | ((c >> 6) & 0x3F)), j += (char)(0x80 | (c & 0x3F));
    else
      j += (char)(0xF0 | c >> 18), j += (char)(0x80 | ((c >> 12) & 0x3F)), j += (char)(0x80 | ((c >> 6) & 0x3F)),
          j += (char)(0x80 | (c & 0x3F));
  }
  j += "\"}";
  mb_post("a11y", j.data(), j.size(), NULL, 0);
}

void ask_text(int wid, const Node *n, LPCWSTR text) {
  ask_text_len(wid, n, text, text ? wcslen(text) : 0);
}

struct EmbedNodeStrings {
  std::wstring role;
  std::wstring label;
  std::wstring value;
  std::wstring description;
  std::wstring flags;
  std::wstring actions;
};

void collect_embed_nodes(int wid,
                         int id,
                         int parent_shown_id,
                         double ox,
                         double oy,
                         std::unordered_set<int> &visited,
                         std::unordered_set<int> &emitted_ids,
                         std::vector<EmbedNodeStrings> &strings,
                         std::vector<MbEmbedA11yNode> &out) {
  const Node *n = node_of(wid, id);
  if (!n || !visited.insert(id).second) return;
  double nx = id ? ox + n->x : 0.0;
  double ny = id ? oy + n->y : 0.0;
  int next_parent = parent_shown_id;
  if (id != 0 && !n->has(L'v')) {
    EmbedNodeStrings s;
    s.role = n->role;
    s.label = n->label;
    s.value = n->value;
    s.description = n->description;
    s.flags = n->flags;
    s.actions = n->actions;
    strings.push_back(std::move(s));

    MbEmbedA11yNode en = {};
    en.id = n->id;
    en.parent_id = parent_shown_id;
    en.x = nx;
    en.y = ny;
    en.w = n->w;
    en.h = n->h;
    en.offscreen = is_offscreen(wid, n) ? 1 : 0;
    en.has_range = n->range ? 1 : 0;
    en.range_min = n->low;
    en.range_val = n->at;
    en.range_max = n->high;
    // Tentatively store raw controls ID; validated against `emitted_ids` after DFS completes.
    en.controls_id = n->controls > 0 ? n->controls : 0;
    out.push_back(en);
    emitted_ids.insert(n->id);
    next_parent = n->id;
  }
  for (int kid : n->kids) {
    collect_embed_nodes(wid, kid, next_parent, nx, ny, visited, emitted_ids, strings, out);
  }
}

void emit_embed_a11y_snapshot(int wid) {
  if (wid < 0 || wid >= MB_WINS) return;
  mb_embed_a11y_tree_fn cb = g_embed_a11y_cb;
  A11ySlot &slot = g_a11y[wid];
  if (!slot.host_enabled || slot.forgetting || !cb) {
    slot.exported_ids.clear();
    return;
  }
  std::unordered_set<int> visited;
  std::unordered_set<int> emitted_ids;
  std::vector<EmbedNodeStrings> strings;
  std::vector<MbEmbedA11yNode> out;
  visited.reserve(slot.nodes.size());
  emitted_ids.reserve(slot.nodes.size());
  strings.reserve(slot.nodes.size());
  out.reserve(slot.nodes.size());
  if (node_of(wid, 0)) {
    collect_embed_nodes(wid, 0, 0, 0.0, 0.0, visited, emitted_ids, strings, out);
  }
  for (size_t i = 0; i < out.size(); i++) {
    out[i].role = strings[i].role.c_str();
    out[i].label = strings[i].label.c_str();
    out[i].label_len = (int32_t)strings[i].label.size();
    out[i].value = strings[i].value.c_str();
    out[i].value_len = (int32_t)strings[i].value.size();
    out[i].description = strings[i].description.c_str();
    out[i].description_len = (int32_t)strings[i].description.size();
    out[i].flags = strings[i].flags.c_str();
    out[i].actions = strings[i].actions.c_str();
    if (out[i].controls_id > 0 && !emitted_ids.count(out[i].controls_id)) {
      out[i].controls_id = 0;
    }
  }
  slot.exported_ids = emitted_ids;
  int focused_id = effective_focus_id(wid);
  if (focused_id > 0 && !emitted_ids.count(focused_id)) focused_id = 0;
  cb((int32_t)wid, (int32_t)focused_id, out.empty() ? NULL : out.data(), (int32_t)out.size());
}

double scale_for(int wid) {
  double s = mb_app_scale_for(wid);
  return s > 0 ? s : 1.0;
}

// a node's rectangle on the screen (pixels)
UiaRect screen_rect(int wid, const Node *n) {
  POINT o = {0, 0};
  HWND w = slot_of(wid).win;
  if (w) ClientToScreen(w, &o);
  o.y += mb_app_top_inset_px(wid);
  double s = scale_for(wid), x, y;
  place_of(wid, n, &x, &y);
  return {o.x + x * s, o.y + y * s, n->w * s, n->h * s};
}

// a role's control type (ARIA's roles as UIA's: a switch a button that toggles, as Windows' own toggle switch is)
long control_type(const std::wstring &r) {
  static const std::unordered_map<std::wstring, long> types = {
      {L"Text", UIA_TextControlTypeId},           {L"Group", UIA_GroupControlTypeId},
      {L"Button", UIA_ButtonControlTypeId},       {L"Link", UIA_HyperlinkControlTypeId},
      {L"Checkbox", UIA_CheckBoxControlTypeId},   {L"Switch", UIA_ButtonControlTypeId},
      {L"Radio", UIA_RadioButtonControlTypeId},   {L"RadioGroup", UIA_GroupControlTypeId},
      {L"Slider", UIA_SliderControlTypeId},       {L"ProgressBar", UIA_ProgressBarControlTypeId},
      {L"Meter", UIA_ProgressBarControlTypeId},
      {L"Tab", UIA_TabItemControlTypeId},         {L"TabList", UIA_TabControlTypeId},
      {L"TabPanel", UIA_PaneControlTypeId},       {L"Dialog", UIA_WindowControlTypeId},
      {L"AlertDialog", UIA_WindowControlTypeId},  {L"Tooltip", UIA_ToolTipControlTypeId},
      {L"Menu", UIA_MenuControlTypeId},           {L"MenuBar", UIA_MenuBarControlTypeId},
      {L"MenuItem", UIA_MenuItemControlTypeId},   {L"MenuItemCheckbox", UIA_MenuItemControlTypeId},
      {L"MenuItemRadio", UIA_MenuItemControlTypeId}, {L"Listbox", UIA_ListControlTypeId},
      {L"Option", UIA_ListItemControlTypeId},     {L"Combobox", UIA_ComboBoxControlTypeId},
      {L"Toolbar", UIA_ToolBarControlTypeId},     {L"Separator", UIA_SeparatorControlTypeId},
      {L"Image", UIA_ImageControlTypeId},         {L"TextField", UIA_EditControlTypeId},
      {L"Status", UIA_TextControlTypeId},         {L"Region", UIA_GroupControlTypeId},
      {L"Navigation", UIA_GroupControlTypeId},    {L"Form", UIA_GroupControlTypeId},
      {L"Heading", UIA_TextControlTypeId},        {L"ScrollArea", UIA_PaneControlTypeId},
      {L"Table", UIA_TableControlTypeId},         {L"Row", UIA_DataItemControlTypeId},
      {L"ColumnHeader", UIA_HeaderItemControlTypeId}, {L"Cell", UIA_DataItemControlTypeId},
      {L"List", UIA_ListControlTypeId},           {L"ListItem", UIA_ListItemControlTypeId},
      {L"Alert", UIA_GroupControlTypeId},         {L"Timer", UIA_TextControlTypeId},
      {L"Tree", UIA_TreeControlTypeId},           {L"TreeItem", UIA_TreeItemControlTypeId},
      {L"Grid", UIA_DataGridControlTypeId},       {L"GridCell", UIA_DataItemControlTypeId},
      {L"RowHeader", UIA_HeaderItemControlTypeId},
  };
  auto it = types.find(r);
  return it == types.end() ? UIA_GroupControlTypeId : it->second;
}

void put_bstr(VARIANT *v, const std::wstring &s) {
  v->vt = VT_BSTR;
  v->bstrVal = SysAllocStringLen(s.data(), (UINT)s.size());
}
void put_bool(VARIANT *v, bool b) {
  v->vt = VT_BOOL;
  v->boolVal = b ? VARIANT_TRUE : VARIANT_FALSE;
}
void put_i4(VARIANT *v, long n) {
  v->vt = VT_I4;
  v->lVal = n;
}

// the provider of the window's node `id` (0: the window's own), made where it is not yet
IRawElementProviderFragment *fragment_of(int id, int wid = -1);

class Item : public IRawElementProviderSimple,
             public IRawElementProviderFragment,
             public IInvokeProvider,
             public IToggleProvider,
             public IExpandCollapseProvider,
             public ISelectionItemProvider,
             public IValueProvider,
             public IRangeValueProvider {
  LONG refs = 1;

 public:
  const int wid;
  const uint64_t gen;
  const int id;
  explicit Item(int wid, uint64_t gen, int id) : wid(wid), gen(gen), id(id) {}
  bool alive() const { return wid >= 0 && wid < MB_WINS && g_a11y[wid].generation == gen; }
  const Node *node() const { return alive() ? node_of(wid, id) : nullptr; }

  // IUnknown
  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
  ULONG STDMETHODCALLTYPE Release() override {
    LONG r = InterlockedDecrement(&refs);
    if (r == 0) delete this;
    return (ULONG)r;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override {
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IRawElementProviderSimple))
      *out = static_cast<IRawElementProviderSimple *>(this);
    else if (riid == __uuidof(IRawElementProviderFragment)) *out = static_cast<IRawElementProviderFragment *>(this);
    else if (riid == __uuidof(IInvokeProvider)) *out = static_cast<IInvokeProvider *>(this);
    else if (riid == __uuidof(IToggleProvider)) *out = static_cast<IToggleProvider *>(this);
    else if (riid == __uuidof(IExpandCollapseProvider)) *out = static_cast<IExpandCollapseProvider *>(this);
    else if (riid == __uuidof(ISelectionItemProvider)) *out = static_cast<ISelectionItemProvider *>(this);
    else if (riid == __uuidof(IValueProvider)) *out = static_cast<IValueProvider *>(this);
    else if (riid == __uuidof(IRangeValueProvider)) *out = static_cast<IRangeValueProvider *>(this);
    else {
      *out = NULL;
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }

  // IRawElementProviderSimple
  HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions *o) override {
    *o = (ProviderOptions)(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
    return S_OK;
  }
  // which patterns its node takes
  bool takes(PATTERNID p, const Node *n) const {
    switch (p) {
      case UIA_InvokePatternId: return n->can(L'a') && !n->has(L'c') && !n->has(L'e');
      case UIA_TogglePatternId: return n->has(L'c');
      case UIA_ExpandCollapsePatternId: return n->has(L'e');
      case UIA_SelectionItemPatternId:
        return n->role == L"Tab" || n->role == L"Option" || n->role == L"Radio" || n->role == L"MenuItemRadio" ||
               n->role == L"TreeItem" || n->role == L"GridCell";
      case UIA_ValuePatternId:
        return n->role == L"TextField" || n->role == L"Combobox" || (n->role == L"Meter" && !n->value.empty());
      case UIA_RangeValuePatternId: return n->range;
      default: return false;
    }
  }
  HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID p, IUnknown **out) override {
    *out = NULL;
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    if (!takes(p, n)) return S_OK;
    switch (p) {
      case UIA_InvokePatternId: *out = static_cast<IInvokeProvider *>(this); break;
      case UIA_TogglePatternId: *out = static_cast<IToggleProvider *>(this); break;
      case UIA_ExpandCollapsePatternId: *out = static_cast<IExpandCollapseProvider *>(this); break;
      case UIA_SelectionItemPatternId: *out = static_cast<ISelectionItemProvider *>(this); break;
      case UIA_ValuePatternId: *out = static_cast<IValueProvider *>(this); break;
      case UIA_RangeValuePatternId: *out = static_cast<IRangeValueProvider *>(this); break;
    }
    AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID p, VARIANT *v) override {
    v->vt = VT_EMPTY;
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    switch (p) {
      case UIA_ControlTypePropertyId: put_i4(v, control_type(n->role)); break;
      case UIA_NamePropertyId:
        if (!n->label.empty()) put_bstr(v, n->label);
        break;
      case UIA_HelpTextPropertyId:
        if (!n->description.empty()) put_bstr(v, n->description);
        break;
      case UIA_AutomationIdPropertyId:
        if (n->widget) put_bstr(v, std::to_wstring(n->widget));
        break;
      case UIA_FrameworkIdPropertyId: put_bstr(v, L"mbui"); break;
      case UIA_IsEnabledPropertyId: put_bool(v, !n->has(L'd')); break;
      case UIA_HasKeyboardFocusPropertyId: put_bool(v, n->id == effective_focus_id(wid)); break;
      case UIA_IsKeyboardFocusablePropertyId: put_bool(v, n->can(L'f') || n->id == slot_of(wid).focused); break;
      case UIA_IsControlElementPropertyId:
      case UIA_IsContentElementPropertyId: put_bool(v, true); break;
      case UIA_IsOffscreenPropertyId: put_bool(v, is_offscreen(wid, n)); break;
      case UIA_IsDialogPropertyId: put_bool(v, n->role == L"Dialog" || n->role == L"AlertDialog"); break;
      case UIA_ControllerForPropertyId:
        if (n->controls > 0 && node_of(wid, n->controls)) {
          IRawElementProviderFragment *frag = fragment_of(n->controls, wid);
          if (frag) {
            IRawElementProviderSimple *simple = NULL;
            if (SUCCEEDED(frag->QueryInterface(IID_PPV_ARGS(&simple))) && simple) {
              SAFEARRAY *arr = SafeArrayCreateVector(VT_UNKNOWN, 0, 1);
              if (arr) {
                LONG idx = 0;
                SafeArrayPutElement(arr, &idx, static_cast<IUnknown *>(simple));
                v->vt = VT_UNKNOWN | VT_ARRAY;
                v->parray = arr;
              }
              simple->Release();
            }
            frag->Release();
          }
        }
        break;
      case UIA_LiveSettingPropertyId:
        if (n->role == L"Status") put_i4(v, Polite);
        else if (n->role == L"Alert") put_i4(v, Assertive);
        break;
      case UIA_LocalizedControlTypePropertyId:
        if (!n->role_description.empty()) put_bstr(v, n->role_description);
        else if (n->role == L"Alert") put_bstr(v, L"alert");
        break;
      case UIA_AriaPropertiesPropertyId:
        // (aria-current, aria-haspopup: UIA has no properties of their own; Narrator reads ARIA's)
        if (!n->current.empty() || !n->haspopup.empty()) put_bstr(v, aria_properties(*n));
        break;
      case UIA_LandmarkTypePropertyId:
        if (n->role == L"Navigation") put_i4(v, UIA_NavigationLandmarkTypeId);
        else if (n->role == L"Form") put_i4(v, UIA_FormLandmarkTypeId);
        break;
      case UIA_HeadingLevelPropertyId:
        if (n->role == L"Heading") put_i4(v, HeadingLevel2);
        break;
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple **out) override {
    *out = NULL;
    return S_OK;
  }

  // IRawElementProviderFragment
  HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection d, IRawElementProviderFragment **out) override;
  HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY **out) override {
    *out = NULL;
    if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    int rid[] = {UiaAppendRuntimeId, wid, (int)(gen & 0x7fffffffULL), id};
    *out = SafeArrayCreateVector(VT_I4, 0, 4);
    if (!*out) return E_OUTOFMEMORY;
    for (LONG i = 0; i < 4; i++) SafeArrayPutElement(*out, &i, &rid[i]);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect *r) override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    *r = screen_rect(wid, n);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY **out) override {
    *out = NULL;
    if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetFocus() override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    if (n->can(L'f')) ask(wid, n, "focus");
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot **out) override;

  // IInvokeProvider
  HRESULT STDMETHODCALLTYPE Invoke() override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    if (n->has(L'd')) return UIA_E_ELEMENTNOTENABLED;
    ask(wid, n, "activate");
    return S_OK;
  }
  // IToggleProvider
  HRESULT STDMETHODCALLTYPE Toggle() override { return Invoke(); }
  HRESULT STDMETHODCALLTYPE get_ToggleState(ToggleState *s) override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    *s = n->has(L'C') ? ToggleState_On : n->has(L'M') ? ToggleState_Indeterminate : ToggleState_Off;
    return S_OK;
  }
  // IExpandCollapseProvider
  HRESULT STDMETHODCALLTYPE Expand() override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    if (!n->has(L'E')) ask(wid, n, n->can(L'e') ? "expand" : "activate");
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Collapse() override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    if (n->has(L'E')) ask(wid, n, n->can(L'c') ? "collapse" : "activate");
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_ExpandCollapseState(ExpandCollapseState *s) override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    *s = n->has(L'E') ? ExpandCollapseState_Expanded : ExpandCollapseState_Collapsed;
    return S_OK;
  }
  // ISelectionItemProvider
  HRESULT STDMETHODCALLTYPE Select() override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    if (!n->has(L's')) ask(wid, n, "activate");
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE AddToSelection() override { return Select(); }
  HRESULT STDMETHODCALLTYPE RemoveFromSelection() override {
    if (!node()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_IsSelected(BOOL *s) override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    *s = n->has(L's');
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_SelectionContainer(IRawElementProviderSimple **out) override {
    *out = NULL;
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    int h = shown_holder(wid, n);
    if (h) {
      IRawElementProviderFragment *p = fragment_of(h, wid);
      if (p) {
        p->QueryInterface(IID_PPV_ARGS(out));
        p->Release();
      }
    }
    return S_OK;
  }
  // IValueProvider (what a field holds; words put in it where it takes them, in place of what it held)
  HRESULT STDMETHODCALLTYPE SetValue(LPCWSTR text) override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    if (!n->can(L't')) return UIA_E_NOTSUPPORTED;
    if (n->has(L'd')) return UIA_E_ELEMENTNOTENABLED;
    ask_text(wid, n, text);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Value(BSTR *out) override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    *out = SysAllocStringLen(n->value.data(), (UINT)n->value.size());
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_IsReadOnly(BOOL *ro) override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    *ro = n->range ? !(n->can(L'i') || n->can(L'd')) : !n->can(L't');
    return S_OK;
  }
  // IRangeValueProvider (a step up or down asked of the app, towards the value asked)
  HRESULT STDMETHODCALLTYPE SetValue(double v) override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    if (n->has(L'd')) return UIA_E_ELEMENTNOTENABLED;
    if (!(n->can(L'i') || n->can(L'd'))) return UIA_E_INVALIDOPERATION;
    if (v < n->low || v > n->high) return E_INVALIDARG;
    if (v > n->at) {
      if (!n->can(L'i')) return UIA_E_INVALIDOPERATION;
      ask(wid, n, "increment");
    } else if (v < n->at) {
      if (!n->can(L'd')) return UIA_E_INVALIDOPERATION;
      ask(wid, n, "decrement");
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Value(double *v) override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    *v = n->at;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Maximum(double *v) override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    *v = n->high;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Minimum(double *v) override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    *v = n->low;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_LargeChange(double *v) override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    *v = (n->high - n->low) / 10;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_SmallChange(double *v) override {
    const Node *n = node();
    if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    *v = (n->high - n->low) / 100;
    return S_OK;
  }
};

class Root : public IRawElementProviderSimple, public IRawElementProviderFragment, public IRawElementProviderFragmentRoot {
  LONG refs = 1;

 public:
  const int wid;
  const uint64_t gen;
  explicit Root(int wid, uint64_t gen) : wid(wid), gen(gen) {}
  bool alive() const { return wid >= 0 && wid < MB_WINS && g_a11y[wid].generation == gen; }
  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
  ULONG STDMETHODCALLTYPE Release() override {
    LONG r = InterlockedDecrement(&refs);
    if (r == 0) delete this;
    return (ULONG)r;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override {
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IRawElementProviderSimple))
      *out = static_cast<IRawElementProviderSimple *>(this);
    else if (riid == __uuidof(IRawElementProviderFragment)) *out = static_cast<IRawElementProviderFragment *>(this);
    else if (riid == __uuidof(IRawElementProviderFragmentRoot))
      *out = static_cast<IRawElementProviderFragmentRoot *>(this);
    else {
      *out = NULL;
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  // IRawElementProviderSimple: the window's own (what the system says of it: its name, its rectangle)
  HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions *o) override {
    *o = (ProviderOptions)(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID, IUnknown **out) override {
    *out = NULL;
    if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID p, VARIANT *v) override {
    v->vt = VT_EMPTY;
    if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    if (p == UIA_FrameworkIdPropertyId) put_bstr(v, L"mbui");
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple **out) override {
    *out = NULL;
    if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    return UiaHostProviderFromHwnd(slot_of(wid).win, out);
  }
  // IRawElementProviderFragment
  HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection d, IRawElementProviderFragment **out) override {
    *out = NULL;
    if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    std::vector<int> tops = shown_kids(wid, 0);
    if (tops.empty()) return S_OK;
    if (d == NavigateDirection_FirstChild) *out = fragment_of(tops.front(), wid);
    else if (d == NavigateDirection_LastChild) *out = fragment_of(tops.back(), wid);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY **out) override {
    *out = NULL;
    if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect *r) override {
    *r = {0, 0, 0, 0};
    if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY **out) override {
    *out = NULL;
    if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetFocus() override {
    if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot **out) override {
    *out = NULL;
    if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    *out = this;
    AddRef();
    return S_OK;
  }
  // IRawElementProviderFragmentRoot: the frontmost visible node under a point (paint order + ScrollArea clip), the one focused
  HRESULT STDMETHODCALLTYPE ElementProviderFromPoint(double sx, double sy, IRawElementProviderFragment **out) override {
    *out = NULL;
    if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    A11ySlot &slot = slot_of(wid);
    POINT o = {0, 0};
    if (slot.win) ClientToScreen(slot.win, &o);
    o.y += mb_app_top_inset_px(wid);
    double s = scale_for(wid), x = (sx - o.x) / s, y = (sy - o.y) / s;
    int at = hit_node_at(wid, 0, 0.0, 0.0, x, y, false, 0.0, 0.0, 0.0, 0.0, 0);
    if (at) *out = fragment_of(at, wid);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetFocus(IRawElementProviderFragment **out) override {
    *out = NULL;
    if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
    note_a11y_query(wid);
    int ef = effective_focus_id(wid);
    *out = ef ? fragment_of(ef, wid) : NULL;
    return S_OK;
  }
};

IRawElementProviderFragment *fragment_of(int id, int wid) {
  if (wid < 0) wid = mb_app_wid();
  A11ySlot &slot = slot_of(wid);
  if (id == 0) {
    if (!slot.root) return NULL;
    slot.root->AddRef();
    return static_cast<IRawElementProviderFragment *>(slot.root);
  }
  if (!node_of(wid, id)) return NULL;
  auto it = slot.items.find(id);
  Item *it2 = it != slot.items.end() ? it->second : (slot.items[id] = new Item(wid, slot.generation, id));
  it2->AddRef();
  return static_cast<IRawElementProviderFragment *>(it2);
}

HRESULT STDMETHODCALLTYPE Item::Navigate(NavigateDirection d, IRawElementProviderFragment **out) {
  *out = NULL;
  const Node *n = node();
  if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
  note_a11y_query(wid);
  if (d == NavigateDirection_Parent) {
    *out = fragment_of(shown_holder(wid, n), wid);
    return S_OK;
  }
  if (d == NavigateDirection_FirstChild || d == NavigateDirection_LastChild) {
    std::vector<int> kids = shown_kids(wid, id);
    if (!kids.empty()) *out = fragment_of(d == NavigateDirection_FirstChild ? kids.front() : kids.back(), wid);
    return S_OK;
  }
  std::vector<int> sibs = shown_kids(wid, shown_holder(wid, n));
  for (size_t i = 0; i < sibs.size(); i++) {
    if (sibs[i] != id) continue;
    if (d == NavigateDirection_NextSibling && i + 1 < sibs.size()) *out = fragment_of(sibs[i + 1], wid);
    if (d == NavigateDirection_PreviousSibling && i > 0) *out = fragment_of(sibs[i - 1], wid);
    break;
  }
  return S_OK;
}

HRESULT STDMETHODCALLTYPE Item::get_FragmentRoot(IRawElementProviderFragmentRoot **out) {
  *out = NULL;
  if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
  note_a11y_query(wid);
  A11ySlot &slot = slot_of(wid);
  if (!slot.root) return UIA_E_ELEMENTNOTAVAILABLE;
  return slot.root->QueryInterface(IID_PPV_ARGS(out));
}

// a line's fields (split by U+001F)
std::vector<std::wstring> fields_of(const wchar_t *s, size_t n) {
  std::vector<std::wstring> out(1);
  for (size_t i = 0; i < n; i++) {
    if (s[i] == 0x1F) out.emplace_back();
    else out.back().push_back(s[i]);
  }
  return out;
}

double number(const std::wstring &s) { return s.empty() ? 0 : _wtof(s.c_str()); }

void queue_prop(int wid, PropNote note) {
  A11ySlot &slot = slot_of(wid);
  for (auto it = slot.pending_props.begin(); it != slot.pending_props.end(); ++it) {
    if (it->id == note.id && it->prop == note.prop && it->kind == note.kind) {
      it->now_s = std::move(note.now_s);
      it->now_i = note.now_i;
      it->now_b = note.now_b;
      it->now_d = note.now_d;
      if (it->same()) slot.pending_props.erase(it);
      return;
    }
  }
  if (slot.pending_props.size() < 4096) slot.pending_props.push_back(std::move(note));
  else slot.pending_shape = true;
}

void queue_offscreen(int wid, int id, bool was_b, bool now_b) {
  static constexpr size_t kMaxPendingOffscreen = 256;
  A11ySlot &slot = slot_of(wid);
  if (slot.pending_offscreen_overflow) return;
  auto it = slot.pending_offscreen.find(id);
  if (it != slot.pending_offscreen.end()) {
    it->second.second = now_b;
    if (it->second.first == now_b) slot.pending_offscreen.erase(it);
    return;
  }
  if (slot.pending_offscreen.size() < kMaxPendingOffscreen) {
    slot.pending_offscreen.emplace(id, std::make_pair(was_b, now_b));
  } else {
    slot.pending_offscreen.clear();
    slot.pending_offscreen_overflow = true;
    slot.pending_shape = true;
  }
}

void reconcile_pending_props(int wid) {
  A11ySlot &slot = slot_of(wid);
  auto toggle = [](const Node &x) {
    return x.has(L'C') ? ToggleState_On : x.has(L'M') ? ToggleState_Indeterminate : ToggleState_Off;
  };
  size_t write = 0;
  for (size_t read = 0; read < slot.pending_props.size(); read++) {
    PropNote &p = slot.pending_props[read];
    const Node *d = node_of(wid, p.id);
    if (!d) continue;
    bool keep = true;
    switch (p.prop) {
      case UIA_NamePropertyId: p.now_s = d->label; break;
      case UIA_ValueValuePropertyId: p.now_s = d->value; break;
      case UIA_ToggleToggleStatePropertyId:
        if (!d->has(L'c')) keep = false;
        else p.now_i = toggle(*d);
        break;
      case UIA_ExpandCollapseExpandCollapseStatePropertyId:
        if (!d->has(L'e')) keep = false;
        else p.now_i = d->has(L'E') ? ExpandCollapseState_Expanded : ExpandCollapseState_Collapsed;
        break;
      case UIA_SelectionItemIsSelectedPropertyId: p.now_b = d->has(L's'); break;
      case UIA_LocalizedControlTypePropertyId: p.now_s = localized_type(*d); break;
      case UIA_AriaPropertiesPropertyId: p.now_s = aria_properties(*d); break;
      case UIA_RangeValueValuePropertyId:
        if (!d->range) keep = false;
        else p.now_d = d->at;
        break;
      default: keep = false; break;
    }
    if (keep && !p.same()) {
      if (write != read) slot.pending_props[write] = std::move(p);
      write++;
    }
  }
  slot.pending_props.resize(write);
  for (auto it = slot.pending_offscreen.begin(); it != slot.pending_offscreen.end();) {
    const Node *d = node_of(wid, it->first);
    if (!d) {
      it = slot.pending_offscreen.erase(it);
      continue;
    }
    bool now_off = is_offscreen(wid, d);
    it->second.second = now_off;
    if (it->second.first == now_off) it = slot.pending_offscreen.erase(it);
    else ++it;
  }
}

void a11y_flush(void *arg) {
  int wid = (int)(intptr_t)arg;
  if (wid < 0 || wid >= MB_WINS) return;
  A11ySlot &slot = g_a11y[wid];
  slot.flush_posted = false;
  if (slot.flushing) return;
  if (!MB_A11Y_CLIENTS_LISTENING() || !slot.root) {
    slot.pending_props.clear();
    slot.pending_offscreen.clear();
    slot.pending_shape = false;
    slot.pending_focus = false;
    slot.pending_offscreen_overflow = false;
    return;
  }
  std::vector<PropNote> batch = std::move(slot.pending_props);
  slot.pending_props.clear();
  std::unordered_map<int, std::pair<bool, bool>> off_batch = std::move(slot.pending_offscreen);
  slot.pending_offscreen.clear();
  bool do_shape = slot.pending_shape;
  slot.pending_shape = false;
  bool do_focus = slot.pending_focus;
  slot.pending_focus = false;
  slot.pending_offscreen_overflow = false;

  slot.flushing = true;
  for (const PropNote &note : batch) {
    auto it = slot.items.find(note.id);
    if (it == slot.items.end()) continue;
    Item *item = it->second;
    item->AddRef();
    VARIANT a, b;
    VariantInit(&a), VariantInit(&b);
    switch (note.kind) {
      case PropNote::Str: put_bstr(&a, note.was_s), put_bstr(&b, note.now_s); break;
      case PropNote::I4: put_i4(&a, note.was_i), put_i4(&b, note.now_i); break;
      case PropNote::Bool: put_bool(&a, note.was_b), put_bool(&b, note.now_b); break;
      case PropNote::R8:
        a.vt = b.vt = VT_R8;
        a.dblVal = note.was_d;
        b.dblVal = note.now_d;
        break;
    }
    MB_A11Y_RAISE_PROP(item, note.prop, a, b);
    VariantClear(&a), VariantClear(&b);
    item->Release();
  }
  for (const auto &okv : off_batch) {
    auto it = slot.items.find(okv.first);
    if (it == slot.items.end()) continue;
    Item *item = it->second;
    item->AddRef();
    VARIANT a, b;
    VariantInit(&a), VariantInit(&b);
    put_bool(&a, okv.second.first), put_bool(&b, okv.second.second);
    MB_A11Y_RAISE_PROP(item, UIA_IsOffscreenPropertyId, a, b);
    VariantClear(&a), VariantClear(&b);
    item->Release();
  }
  if (do_shape && slot.root) {
    Root *r = slot.root;
    r->AddRef();
    MB_A11Y_RAISE_STRUCT(r, StructureChangeType_ChildrenInvalidated, NULL, 0);
    r->Release();
  }
  if (do_focus) {
    int f_id = effective_focus_id(wid);
    IRawElementProviderFragment *f = f_id ? fragment_of(f_id, wid) : NULL;
    if (f) {
      IRawElementProviderSimple *simple = NULL;
      f->QueryInterface(IID_PPV_ARGS(&simple));
      if (simple) MB_A11Y_RAISE_EVENT(simple, UIA_AutomationFocusChangedEventId), simple->Release();
      f->Release();
    }
  }
  slot.flushing = false;

  if ((!slot.pending_props.empty() || !slot.pending_offscreen.empty() || slot.pending_shape || slot.pending_focus) &&
      !slot.flush_posted && MB_A11Y_CLIENTS_LISTENING() && slot.root) {
    slot.flush_posted = true;
    mb_app_call(a11y_flush, (void *)(intptr_t)wid);
  }
}

static std::wstring a11y_unescape(const std::wstring &s) {
  if (s.find(L'\\') == std::wstring::npos) return s;
  std::wstring out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == L'\\' && i + 1 < s.size()) {
      wchar_t nxt = s[i + 1];
      if (nxt == L'\\') { out.push_back(L'\\'); i++; continue; }
      if (nxt == L'n') { out.push_back(L'\n'); i++; continue; }
      if (nxt == L'r') { out.push_back(L'\r'); i++; continue; }
      if (nxt == L'u' && i + 5 < s.size() &&
          s[i + 2] == L'0' && s[i + 3] == L'0' && s[i + 4] == L'1' &&
          (s[i + 5] == L'f' || s[i + 5] == L'F')) {
        out.push_back(L'\x1f');
        i += 5;
        continue;
      }
    }
    out.push_back(s[i]);
  }
  return out;
}

}  // namespace

extern "C" {

// Whether something reads the widgets out through UI Automation (@hostapi.a11y_on):
// - embed host requested the tree (`host_enabled`),
// - an event listener is connected after this window was queried (`asked && UiaClientsAreListening()`), or
// - a pull-only UIA client queried this window within `kA11yPullIdleMs` (`asked && now - last_query_ms < kA11yPullIdleMs`).
// `UiaClientsAreListening()` only gates UIA event broadcasts, never tree generation for active pull-only clients.
int32_t mb_host_a11y_on(void) {
  int wid = mb_app_wid();
  if (wid < 0 || wid >= MB_WINS) return 0;
  A11ySlot &slot = g_a11y[wid];
  bool active = false;
  if (slot.host_enabled) {
    active = true;
  } else if (slot.asked) {
    active = MB_A11Y_CLIENTS_LISTENING() || pull_window_active(slot, MB_A11Y_NOW_MS());
  }
  slot.tree_active = active;
  slot.wake_pending = false;
  return active ? 1 : 0;
}

// What the widgets are now (@hostapi.a11y_tree: an update of them, a11y.pion's head: the nodes that changed, each whole,
// and the focus): kept per-window, one in nothing that holds it gone with what it holds, the readers told what changed
void mb_host_a11y_tree(moonbit_string_t s) {
  int wid = mb_app_wid();
  if (wid < 0 || wid >= MB_WINS) return;
  A11ySlot &slot = g_a11y[wid];
  if (slot.forgetting) return;
  const wchar_t *t = (const wchar_t *)s;
  size_t n = (size_t)Moonbit_array_length(s);
  bool full = false, head = false;
  int focus = 0;
  std::vector<Node> told;
  for (size_t i = 0; i < n;) {
    size_t e = i;
    while (e < n && t[e] != L'\n') e++;
    std::vector<std::wstring> f = fields_of(t + i, e - i);
    i = e + 1;
    if (!head) {
      if (f.size() < 3 || f[0] != L"T") return;
      head = true, full = f[1] == L"1", focus = (int)number(f[2]);
      continue;
    }
    if (f.size() < 17 || f[0] != L"N") continue;
    Node d;
    d.id = (int)number(f[1]), d.role = f[2], d.flags = f[3];
    d.x = number(f[4]), d.y = number(f[5]), d.w = number(f[6]), d.h = number(f[7]);
    d.label = a11y_unescape(f[8]), d.value = a11y_unescape(f[9]), d.description = a11y_unescape(f[10]);
    d.range = !f[12].empty();
    d.low = number(f[11]), d.at = number(f[12]), d.high = number(f[13]);
    d.actions = f[14], d.widget = (int)number(f[15]);
    for (size_t k = 0; k < f[16].size();) {
      size_t c = f[16].find(L',', k);
      if (c == std::wstring::npos) c = f[16].size();
      d.kids.push_back((int)number(f[16].substr(k, c - k)));
      k = c + 1;
    }
    if (f.size() > 17 && !f[17].empty()) d.controls = (int)number(f[17]);
    if (f.size() > 18 && !f[18].empty()) d.active_descendant = (int)number(f[18]);
    if (f.size() > 20) d.role_description = a11y_unescape(f[20]);
    if (f.size() > 21) d.current = f[21];
    if (f.size() > 22) d.haspopup = f[22];
    if (f.size() > 19 && !f[19].empty()) {
      double vals[4] = {0.0, 0.0, 0.0, 0.0};
      int vi = 0;
      for (size_t k = 0; k < f[19].size() && vi < 4;) {
        size_t c = f[19].find(L',', k);
        if (c == std::wstring::npos) c = f[19].size();
        vals[vi++] = number(f[19].substr(k, c - k));
        k = c + 1;
      }
      d.has_clip = true;
      if (vi == 4 && std::isfinite(vals[0]) && std::isfinite(vals[1]) &&
          std::isfinite(vals[2]) && std::isfinite(vals[3]) &&
          vals[2] >= 0.0 && vals[3] >= 0.0) {
        d.clip_x = vals[0];
        d.clip_y = vals[1];
        d.clip_w = vals[2];
        d.clip_h = vals[3];
      } else {
        d.clip_x = d.clip_y = d.clip_w = d.clip_h = 0.0;
      }
    }
    told.push_back(d);
  }
  int prev_eff_focus = effective_focus_id(wid);
  if (!head) return;
  bool may_affect_visibility = false;
  if (!full && !slot.pending_offscreen_overflow && !told.empty() && MB_A11Y_CLIENTS_LISTENING() && slot.root &&
      !slot.items.empty()) {
    for (const Node &d : told) {
      auto w = slot.nodes.find(d.id);
      if (w == slot.nodes.end()) {
        may_affect_visibility = true;
        break;
      }
      const Node &o = w->second;
      if (o.x != d.x || o.y != d.y || o.w != d.w || o.h != d.h || o.has_clip != d.has_clip ||
          (d.has_clip &&
           (o.clip_x != d.clip_x || o.clip_y != d.clip_y || o.clip_w != d.clip_w || o.clip_h != d.clip_h)) ||
          o.role != d.role || o.has(L'v') != d.has(L'v') || o.kids != d.kids) {
        may_affect_visibility = true;
        break;
      }
    }
  }
  std::unordered_map<int, bool> old_offscreen;
  if (may_affect_visibility) {
    old_offscreen.reserve(slot.items.size());
    for (const auto &kv : slot.items) {
      if (const Node *on = node_of(wid, kv.first)) old_offscreen[kv.first] = is_offscreen(wid, on);
    }
  }
  if (full) {
    slot.nodes.clear();
    slot.pending_offscreen_overflow = false;
  }
  bool shape = full;
  std::unordered_map<int, Node> old;
  std::unordered_map<int, bool> held;
  std::vector<int> let_go;
  for (Node &d : told) {
    for (int k : d.kids) held[k] = true;
    auto w = slot.nodes.find(d.id);
    if (w != slot.nodes.end()) {
      d.parent = w->second.parent;
      // (all it held: those something told still holds are in `held`, passed over below; never looked for in its list,
      // which is as long)
      let_go.insert(let_go.end(), w->second.kids.begin(), w->second.kids.end());
      if (w->second.kids != d.kids) shape = true;
      old[d.id] = w->second;
    } else {
      shape = true;
    }
    slot.nodes[d.id] = d;
  }
  for (const Node &d : told)
    for (int k : d.kids) {
      auto c = slot.nodes.find(k);
      if (c != slot.nodes.end()) c->second.parent = d.id;
    }
  while (!let_go.empty()) {
    int k = let_go.back();
    let_go.pop_back();
    if (held.count(k)) continue;
    auto w = slot.nodes.find(k);
    if (w == slot.nodes.end()) continue;
    let_go.insert(let_go.end(), w->second.kids.begin(), w->second.kids.end());
    slot.nodes.erase(w);
  }
  bool erased = false;
  for (auto it = slot.items.begin(); it != slot.items.end();) {
    if (!slot.nodes.count(it->first)) {
      it->second->Release();
      it = slot.items.erase(it);
      erased = true;
    } else {
      ++it;
    }
  }
  if (erased && !slot.pending_props.empty()) {
    slot.pending_props.erase(
        std::remove_if(slot.pending_props.begin(), slot.pending_props.end(),
                       [&slot](const PropNote &p) { return !slot.items.count(p.id); }),
        slot.pending_props.end());
  }
  if (erased && !slot.pending_offscreen.empty()) {
    for (auto it = slot.pending_offscreen.begin(); it != slot.pending_offscreen.end();) {
      if (!slot.items.count(it->first)) it = slot.pending_offscreen.erase(it);
      else ++it;
    }
  }
  if (!MB_A11Y_CLIENTS_LISTENING() || !slot.root) {
    slot.focused = focus;
    slot.pending_props.clear();
    slot.pending_offscreen.clear();
    slot.pending_shape = false;
    slot.pending_focus = false;
    slot.pending_offscreen_overflow = false;
    if (slot.host_enabled) emit_embed_a11y_snapshot(wid);
    return;
  }
  if (full && (!slot.pending_props.empty() || !slot.pending_offscreen.empty())) {
    reconcile_pending_props(wid);
  }
  if (!old.empty() || !old_offscreen.empty()) {
    for (auto &kv : slot.items) {
      if (!slot.pending_offscreen_overflow && !old_offscreen.empty()) {
        auto off_it = old_offscreen.find(kv.first);
        if (off_it != old_offscreen.end()) {
          const Node &d = slot.nodes[kv.first];
          bool now_off = is_offscreen(wid, &d);
          if (off_it->second != now_off) queue_offscreen(wid, d.id, off_it->second, now_off);
        }
      }
      auto w = old.find(kv.first);
      if (w == old.end()) continue;
      const Node &d = slot.nodes[kv.first];
      const Node &o = w->second;
      if (o.label != d.label) {
        PropNote p;
        p.id = d.id, p.prop = UIA_NamePropertyId, p.kind = PropNote::Str, p.was_s = o.label, p.now_s = d.label;
        queue_prop(wid, std::move(p));
      }
      if (o.value != d.value) {
        PropNote p;
        p.id = d.id, p.prop = UIA_ValueValuePropertyId, p.kind = PropNote::Str, p.was_s = o.value, p.now_s = d.value;
        queue_prop(wid, std::move(p));
      }
      auto toggle = [](const Node &x) { return x.has(L'C') ? ToggleState_On : x.has(L'M') ? ToggleState_Indeterminate : ToggleState_Off; };
      if (d.has(L'c') && toggle(o) != toggle(d)) {
        PropNote p;
        p.id = d.id, p.prop = UIA_ToggleToggleStatePropertyId, p.kind = PropNote::I4;
        p.was_i = toggle(o), p.now_i = toggle(d);
        queue_prop(wid, std::move(p));
      }
      if (d.has(L'e') && o.has(L'E') != d.has(L'E')) {
        PropNote p;
        p.id = d.id, p.prop = UIA_ExpandCollapseExpandCollapseStatePropertyId, p.kind = PropNote::I4;
        p.was_i = o.has(L'E') ? ExpandCollapseState_Expanded : ExpandCollapseState_Collapsed;
        p.now_i = d.has(L'E') ? ExpandCollapseState_Expanded : ExpandCollapseState_Collapsed;
        queue_prop(wid, std::move(p));
      }
      if (o.has(L's') != d.has(L's')) {
        PropNote p;
        p.id = d.id, p.prop = UIA_SelectionItemIsSelectedPropertyId, p.kind = PropNote::Bool;
        p.was_b = o.has(L's'), p.now_b = d.has(L's');
        queue_prop(wid, std::move(p));
      }
      if (o.role_description != d.role_description) {
        PropNote p;
        p.id = d.id, p.prop = UIA_LocalizedControlTypePropertyId, p.kind = PropNote::Str;
        p.was_s = localized_type(o), p.now_s = localized_type(d);
        queue_prop(wid, std::move(p));
      }
      if (o.current != d.current || o.haspopup != d.haspopup) {
        PropNote p;
        p.id = d.id, p.prop = UIA_AriaPropertiesPropertyId, p.kind = PropNote::Str;
        p.was_s = aria_properties(o), p.now_s = aria_properties(d);
        queue_prop(wid, std::move(p));
      }
      if (d.range && o.at != d.at) {
        PropNote p;
        p.id = d.id, p.prop = UIA_RangeValueValuePropertyId, p.kind = PropNote::R8;
        p.was_d = o.at, p.now_d = d.at;
        queue_prop(wid, std::move(p));
      }
    }
  }
  if (shape) slot.pending_shape = true;
  slot.focused = focus;
  if (effective_focus_id(wid) != prev_eff_focus) {
    slot.pending_focus = true;
  }
  if ((!slot.pending_props.empty() || !slot.pending_offscreen.empty() || slot.pending_shape || slot.pending_focus) &&
      !slot.flush_posted && !slot.flushing) {
    slot.flush_posted = true;
    mb_app_call(a11y_flush, (void *)(intptr_t)wid);
  }
  if (slot.host_enabled) emit_embed_a11y_snapshot(wid);
}

// ---- the size of words ----

static double text_scale = 1.0;
static int text_scale_asked;
static Microsoft::WRL::ComPtr<ABI::Windows::UI::ViewManagement::IUISettings2> ui_settings;
static EventRegistrationToken text_scale_told;

static void text_scale_read(void) {
  double f = 1.0;
  if (ui_settings && SUCCEEDED(ui_settings->get_TextScaleFactor(&f)) && f >= 1.0) text_scale = f;
}

// Words as the app sizes them (@hostapi.font_scale): the system's Text size (1 as it is)
double mb_host_font_scale(void) {
  if (!text_scale_asked) {
    text_scale_asked = 1;
    using namespace Microsoft::WRL;
    using namespace Microsoft::WRL::Wrappers;
    using namespace ABI::Windows::UI::ViewManagement;
    using ABI::Windows::Foundation::ITypedEventHandler;
    ComPtr<IInspectable> made;
    if (SUCCEEDED(RoActivateInstance(HStringReference(RuntimeClass_Windows_UI_ViewManagement_UISettings).Get(), &made)) &&
        SUCCEEDED(made.As(&ui_settings))) {
      text_scale_read();
      // (said on a thread of the system's: kept, and a frame asked for, which reads it)
      ui_settings->add_TextScaleFactorChanged(
          Callback<ITypedEventHandler<UISettings *, IInspectable *>>([](IUISettings *, IInspectable *) -> HRESULT {
            text_scale_read();
            mb_app_wake();
            return S_OK;
          }).Get(),
          &text_scale_told);
    }
  }
  return text_scale;
}

// WM_GETOBJECT (win_app.c): the window's fragment root for UI Automation's ask; 1 answered (its answer in *r).
// Marks the slot queried, refreshes its pull-idle timestamp, and wakes the app when transitioning from inactive to active.
int mb_a11y_object(void *hwnd, uintptr_t wp, intptr_t lp, intptr_t *r) {
  if ((long)lp != UiaRootObjectId) return 0;
  int wid = mb_app_wid();
  if (wid < 0 || wid >= MB_WINS) return 0;
  A11ySlot &slot = g_a11y[wid];
  if (slot.forgetting) return 0;
  slot.win = (HWND)hwnd;
  if (!slot.root) slot.root = new Root(wid, slot.generation);
  slot.asked = true;
  touch_a11y_query(wid, slot);
  *r = (intptr_t)MB_A11Y_RETURN_RAW_PROVIDER(slot.win, (WPARAM)wp, (LPARAM)lp, slot.root);
  return 1;
}

void mb_embed_set_a11y_callback(mb_embed_a11y_tree_fn fn) {
  uint64_t my_gen = ++g_embed_a11y_cb_gen;
  g_embed_a11y_cb = fn;
  if (!fn) {
    for (int k = 0; k < MB_WINS; k++) g_a11y[k].exported_ids.clear();
    return;
  }
  bool woke = false;
  for (int k = 0; k < MB_WINS; k++) {
    if (g_embed_a11y_cb_gen != my_gen) break;
    if (!g_a11y[k].host_enabled || g_a11y[k].forgetting) continue;
    if (!woke) {
      mb_app_wake();
      woke = true;
    }
    if (!g_a11y[k].nodes.empty()) {
      emit_embed_a11y_snapshot(k);
    }
  }
}

void mb_embed_set_a11y_enabled(int32_t wid, int32_t enabled) {
  if (wid < 0 || wid >= MB_WINS) return;
  A11ySlot &slot = g_a11y[wid];
  if (slot.forgetting) return;
  bool next = enabled != 0;
  if (slot.host_enabled == next) return;
  slot.host_enabled = next;
  if (next) {
    mb_app_wake();
    if (!slot.nodes.empty()) emit_embed_a11y_snapshot(wid);
  } else {
    slot.exported_ids.clear();
  }
}

int32_t mb_embed_a11y_action(int32_t wid, int32_t node_id, const char *action) {
  if (wid < 0 || wid >= MB_WINS || node_id <= 0 || !action) return 0;
  A11ySlot &slot = g_a11y[wid];
  if (!slot.host_enabled || slot.forgetting || !slot.exported_ids.count(node_id)) return 0;
  const Node *n = node_of(wid, node_id);
  if (!n || !n->widget || n->has(L'v') || n->has(L'd')) return 0;
  if (!strcmp(action, "activate")) {
    bool activatable = n->can(L'a') || n->has(L'c') ||
                       n->role == L"Tab" || n->role == L"Option" ||
                       n->role == L"Radio" || n->role == L"MenuItemRadio";
    if (!activatable) return 0;
    ask(wid, n, "activate");
    return 1;
  }
  if (!strcmp(action, "focus")) {
    if (!n->can(L'f')) return 0;
    ask(wid, n, "focus");
    return 1;
  }
  if (!strcmp(action, "expand")) {
    if (!n->has(L'e')) return 0;
    if (n->has(L'E')) return 1;
    if (n->can(L'e')) {
      ask(wid, n, "expand");
      return 1;
    }
    if (n->can(L'a')) {
      ask(wid, n, "activate");
      return 1;
    }
    return 0;
  }
  if (!strcmp(action, "collapse")) {
    if (!n->has(L'e')) return 0;
    if (!n->has(L'E')) return 1;
    if (n->can(L'c')) {
      ask(wid, n, "collapse");
      return 1;
    }
    if (n->can(L'a')) {
      ask(wid, n, "activate");
      return 1;
    }
    return 0;
  }
  if (!strcmp(action, "increment")) {
    if (!n->can(L'i')) return 0;
    ask(wid, n, "increment");
    return 1;
  }
  if (!strcmp(action, "decrement")) {
    if (!n->can(L'd')) return 0;
    ask(wid, n, "decrement");
    return 1;
  }
  return 0;
}

int32_t mb_embed_a11y_set_text(int32_t wid, int32_t node_id, const uint16_t *utf16, int32_t len) {
  if (wid < 0 || wid >= MB_WINS || node_id <= 0 || len < 0 || (len > 0 && !utf16)) return 0;
  A11ySlot &slot = g_a11y[wid];
  if (!slot.host_enabled || slot.forgetting || !slot.exported_ids.count(node_id)) return 0;
  const Node *n = node_of(wid, node_id);
  if (!n || !n->widget || n->has(L'v') || !n->can(L't') || n->has(L'd')) return 0;
  ask_text_len(wid, n, reinterpret_cast<const wchar_t *>(utf16), (size_t)len);
  return 1;
}

void mb_a11y_forget(int wid) {
  if (wid < 0 || wid >= MB_WINS) return;
  A11ySlot &slot = g_a11y[wid];
  if (slot.forgetting) return;
  bool notify_embed = slot.host_enabled && g_embed_a11y_cb != NULL;
  slot.forgetting = true;
  // Bump the surface-instance generation first so any COM client still holding
  // an old Root or Item reference for this slot immediately observes
  // UIA_E_ELEMENTNOTAVAILABLE even if a new surface later reuses `wid` and node IDs.
  slot.generation++;
  for (auto &kv : slot.items) kv.second->Release();
  slot.items.clear();
  slot.nodes.clear();
  slot.exported_ids.clear();
  slot.pending_props.clear();
  slot.pending_offscreen.clear();
  slot.pending_shape = false;
  slot.pending_focus = false;
  slot.pending_offscreen_overflow = false;
  slot.flush_posted = false;
  slot.focused = 0;
  slot.asked = false;
  slot.has_query_ms = false;
  slot.last_query_ms = 0;
  slot.tree_active = false;
  slot.wake_pending = false;
  slot.host_enabled = false;
  if (slot.root) {
    slot.root->Release();
    slot.root = NULL;
  }
  slot.win = NULL;
  if (notify_embed) {
    mb_embed_a11y_tree_fn cb = g_embed_a11y_cb;
    if (cb) cb((int32_t)wid, 0, NULL, 0);
  }
  slot.nodes.clear();
  slot.exported_ids.clear();
  slot.host_enabled = false;
  slot.forgetting = false;
}

}  // extern "C"
