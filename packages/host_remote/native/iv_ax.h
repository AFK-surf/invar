#ifndef IV_AX_H
#define IV_AX_H

// Reads what iv_remote_input_v1.set_ax_tree is given (the update lines at the head of packages/ui/src/a11y.pion)
// into a tree an embedder answers its platform's accessibility from, and writes what iv_remote_input_ax_action
// takes. C11 and libc alone: compile iv_ax.c into the embedder; the host does not export it. A tree is used from
// one thread at a time, its readers too.

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct iv_ax_tree iv_ax_tree;

typedef struct {
  const char *p;  // UTF-8 as the app has it, its escapes undone, a NUL after it; never NULL
  size_t n;
} iv_ax_str;

typedef enum {
  IV_AX_OK = 0,
  IV_AX_MALFORMED = 1,  // cut short, or no update at all
  IV_AX_NO_MEMORY = 2,
} iv_ax_result;

// A number never changes; a new role goes at the end.
typedef enum {
  IV_AX_ROLE_UNKNOWN = 0,  // one newer than this parser: iv_ax_node.role_name has it
  IV_AX_ROLE_TEXT, IV_AX_ROLE_GROUP, IV_AX_ROLE_BUTTON, IV_AX_ROLE_LINK, IV_AX_ROLE_CHECKBOX, IV_AX_ROLE_SWITCH,
  IV_AX_ROLE_RADIO, IV_AX_ROLE_RADIO_GROUP, IV_AX_ROLE_SLIDER, IV_AX_ROLE_PROGRESS_BAR, IV_AX_ROLE_TAB,
  IV_AX_ROLE_TAB_LIST, IV_AX_ROLE_TAB_PANEL, IV_AX_ROLE_DIALOG, IV_AX_ROLE_ALERT_DIALOG, IV_AX_ROLE_TOOLTIP,
  IV_AX_ROLE_MENU, IV_AX_ROLE_MENU_BAR, IV_AX_ROLE_MENU_ITEM, IV_AX_ROLE_MENU_ITEM_CHECKBOX,
  IV_AX_ROLE_MENU_ITEM_RADIO, IV_AX_ROLE_LISTBOX, IV_AX_ROLE_OPTION, IV_AX_ROLE_COMBOBOX, IV_AX_ROLE_TOOLBAR,
  IV_AX_ROLE_SEPARATOR, IV_AX_ROLE_IMAGE, IV_AX_ROLE_TEXT_FIELD, IV_AX_ROLE_STATUS, IV_AX_ROLE_REGION,
  IV_AX_ROLE_NAVIGATION, IV_AX_ROLE_FORM, IV_AX_ROLE_HEADING, IV_AX_ROLE_SCROLL_AREA, IV_AX_ROLE_TABLE,
  IV_AX_ROLE_ROW, IV_AX_ROLE_COLUMN_HEADER, IV_AX_ROLE_CELL, IV_AX_ROLE_LIST, IV_AX_ROLE_LIST_ITEM,
  IV_AX_ROLE_ALERT, IV_AX_ROLE_TIMER, IV_AX_ROLE_METER, IV_AX_ROLE_TREE, IV_AX_ROLE_TREE_ITEM, IV_AX_ROLE_GRID,
  IV_AX_ROLE_GRID_CELL, IV_AX_ROLE_ROW_HEADER,
} iv_ax_role;

// iv_ax_node.flags, each with its letter on the wire. A bit never changes; a new one goes at the end.
enum {
  IV_AX_CHECKABLE = 1 << 0,     // c
  IV_AX_CHECKED = 1 << 1,       // C
  IV_AX_MIXED = 1 << 2,         // M
  IV_AX_EXPANDABLE = 1 << 3,    // e
  IV_AX_EXPANDED = 1 << 4,      // E
  IV_AX_SELECTED = 1 << 5,      // s
  IV_AX_PRESSABLE = 1 << 6,     // p
  IV_AX_PRESSED = 1 << 7,       // P
  IV_AX_DISABLED = 1 << 8,      // d
  IV_AX_MODAL = 1 << 9,         // m
  IV_AX_TRANSPARENT = 1 << 10,  // v: no element of its own: what it holds is its holder's (iv_ax_tree_children)
};

// What a node can be asked: iv_ax_node.actions has bit `1 << action`. A number never changes; a new one goes at
// the end.
typedef enum {
  IV_AX_ACTIVATE = 0,   // a
  IV_AX_FOCUS = 1,      // f
  IV_AX_SET_TEXT = 2,   // t
  IV_AX_EXPAND = 3,     // e
  IV_AX_COLLAPSE = 4,   // c
  IV_AX_INCREMENT = 5,  // i
  IV_AX_DECREMENT = 6,  // d
  IV_AX_DISMISS = 7,    // x
} iv_ax_action;

typedef struct {
  int32_t id;                           // 0: the surface itself, which holds the rest
  int32_t parent;                       // what holds it
  int32_t widget;                       // what its actions are asked of (0: nothing)
  int32_t controls, active_descendant;  // the ids of other nodes (0: none)
  iv_ax_role role;
  uint32_t flags, actions;
  iv_ax_str role_name, flag_letters, action_letters;  // as told, what this parser does not know included
  iv_ax_str label, value, description;
  iv_ax_str role_description, current, haspopup;  // ARIA's; empty: none
  double x, y, w, h;                              // points, from its parent's corner
  // The box what it scrolls shows, in the surface's points. One told that cannot be read (not four numbers, one not
  // finite, a size below 0) is there and 0 by 0: nothing under it shows.
  int has_clip;
  double clip_x, clip_y, clip_w, clip_h;
  int has_range;
  double low, at, high;
  int has_selection;       // one node at a time
  int32_t sel_at, sel_len;  // in its value, else its label, in UTF-16 units; `sel_at` -1: where is not known
  iv_ax_str selected;       // empty for a caret, and in a secret field
  const int32_t *kids;      // as told, transparent ones included
  size_t kid_count;
} iv_ax_node;

iv_ax_tree *iv_ax_tree_new(void);  // NULL: no memory
void iv_ax_tree_free(iv_ax_tree *tree);
void iv_ax_tree_clear(iv_ax_tree *tree);

// Takes one call of set_ax_tree, all of it or nothing: where the result is not IV_AX_OK the tree is as it was, and
// iv_ax_resend_json asks for all of it again. Lines, fields, roles and letters this parser does not know are passed
// over, so what a newer host tells is read as far as it is known. IV_AX_MALFORMED: no `T` line first, no line's end last,
// or a node's line (`N`) with fewer than 17 fields, or a whole number in it that is none or past 32 bits. Any other
// number that cannot be read, or is not finite, is 0.
iv_ax_result iv_ax_tree_apply(iv_ax_tree *tree, const uint8_t *bytes, size_t length);

// What is returned by pointer holds until the next apply, clear or free.
size_t iv_ax_tree_size(const iv_ax_tree *tree);
const iv_ax_node *iv_ax_tree_find(const iv_ax_tree *tree, int32_t id);  // NULL: there is none
int32_t iv_ax_tree_focus(const iv_ax_tree *tree);                       // as told (0: none)
int32_t iv_ax_tree_effective_focus(const iv_ax_tree *tree);             // the node focus stands for, where it is there
// What the last apply did, each id once: the nodes told (new, or anything of them changed) and those gone. `full`:
// told from the start. Any out pointer may be NULL.
void iv_ax_tree_changes(const iv_ax_tree *tree, int *full, const int32_t **told, size_t *told_count,
                        const int32_t **gone, size_t *gone_count);
// (These two mark the tree as they walk it: not for two threads at once, nor under a lock readers share.)
// The elements in `id`, in order, a transparent node's in its place. Returns how many; writes the first `cap`.
size_t iv_ax_tree_children(iv_ax_tree *tree, int32_t id, int32_t *out, size_t cap);
// Where a node is, in the surface's points, and whether nothing of it shows: empty, held by nothing, or outside what
// cuts it, which is the surface's own size (node 0) and, of each node that holds it and of itself, its clip, or, where
// a scroll area that is not transparent has none, its own box. 0: there is no such node.
int iv_ax_tree_bounds(iv_ax_tree *tree, int32_t id, double *x, double *y, double *w, double *h, int *offscreen);

// The words for iv_remote_input_ax_action, as snprintf writes: the length they need without their NUL, as much of
// them as `cap` takes written. `text` with IV_AX_SET_TEXT alone. A `surface` of 0 or less is left out, and
// the host asks the surface it is called for. `widget` may be negative. 0: it is 0, or there is no such action.
size_t iv_ax_action_json(char *out, size_t cap, int surface, int32_t widget, iv_ax_action action, const char *text,
                         size_t text_length);
size_t iv_ax_resend_json(char *out, size_t cap, int surface);

#ifdef __cplusplus
}
#endif
#endif
