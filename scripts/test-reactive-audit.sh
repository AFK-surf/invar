#!/usr/bin/env bash
set -euo pipefail
unset PYTHONOPTIMIZE

ROOT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/invar_reactive_audit_test.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

# Verify pionc is available and supports `query analyze`
PIONC_BIN="${PIONC:-}"
if [ -z "$PIONC_BIN" ]; then
  PIONC_BIN="$(command -v pionc 2>/dev/null || command -v pionc2 2>/dev/null || true)"
fi
if [ -z "$PIONC_BIN" ] || [ ! -x "$PIONC_BIN" ]; then
  echo "FAIL: pionc not found (set PIONC=/path/to/pionc2)" >&2
  exit 1
fi
export PIONC="$PIONC_BIN"

# Consolidate all reactive fixtures (signals+view pos/neg, glass pos/neg, glass whitebox)
# into ONE temp workspace so pionc query analyze parses & typechecks packages/{glass,ui,view,signals}
# ONCE instead of 4 times while preserving every single per-file positive/negative assertion.
ALL_WS="$TMP_DIR/all_ws"
mkdir -p "$ALL_WS"
cat > "$ALL_WS/pion.toml" <<'EOF'
[workspace]
members = ["packages/glass", "glass_pos_all", "glass_neg_all", "pos_all_errors", "neg_all_clean"]
EOF
[ ! -f "$ROOT_DIR/pion.lock" ] || cp "$ROOT_DIR/pion.lock" "$ALL_WS/pion.lock"

init_multi_pkg() {
  local name="$1"
  local pdir="$ALL_WS/$name"
  mkdir -p "$pdir/src"
  cat > "$pdir/pion.toml" <<EOF
[package]
name = "$name"
version = "0.1.0"

[dependencies]
signals = { path = "$ROOT_DIR/packages/signals" }
view = { path = "$ROOT_DIR/packages/view" }
ui = { path = "$ROOT_DIR/packages/ui" }
EOF
  echo "$pdir"
}

NEG_PKG="$(init_multi_pkg "neg_all_clean")"
POS_PKG="$(init_multi_pkg "pos_all_errors")"
NEG_EXPECT_FILE="$TMP_DIR/neg_expect.nul"
POS_EXPECT_FILE="$TMP_DIR/pos_expect.nul"
: > "$NEG_EXPECT_FILE"
: > "$POS_EXPECT_FILE"

add_clean_case() {
  local label="$1"
  local body="$2"
  printf '%s\n' "$body" > "$NEG_PKG/src/${label}.pion"
  printf '%s\0' "$label" >> "$NEG_EXPECT_FILE"
}

add_error_case() {
  local label="$1"
  local expected="$2"
  local body="$3"
  printf '%s\n' "$body" > "$POS_PKG/src/${label}.pion"
  printf '%s\0%s\0' "$label" "$expected" >> "$POS_EXPECT_FILE"
}

echo "=== Track I2 Typed Reactive Static Audit Test Suite ==="

# 1a. Positive E007: direct signal write inside Live::By
add_error_case "e007_direct" "INVAR_E007_REACTIVE_WRITE:signals::Signal::set" '
import "signals"
import "view"

pub fn bad_direct(root : view::View) -> Unit {
  let s = signals::signal(0)
  let _ = root.words(view::Live::By(fn() -> String {
    s.set(1)
    "bad"
  }), look=view::words_plain)
}
'

# 1b. Positive E007: transitive signal write through helper function
add_error_case "e007_transitive" "INVAR_E007_REACTIVE_WRITE:helper_mutate -> signals::Signal::update" '
import "signals"
import "view"

fn helper_mutate(s : signals::Signal[Int]) -> Int {
  s.update(fn(x : Int) -> Int { x + 1 })
  0
}

pub fn bad_transitive(root : view::View) -> Unit {
  let s = signals::signal(0)
  let _ = root.words(view::Live::By(fn() -> String {
    let _ = helper_mutate(s)
    "bad"
  }), look=view::words_plain)
}
'

# 1c. Positive E007: signal write inside JSX `into Live` prop closure
add_error_case "e007_jsx_into_live" "INVAR_E007_REACTIVE_WRITE:signals::Signal::set" '
import "signals"
import "ui"
import "view"

pub fn bad_jsx_into_live_write(root : view::View) -> Unit {
  let s = signals::signal(0)
  <ui::Box
    in={root}
    border_color=>{
      s.set(1)
      0xFF0000FFL
    }
  />
}
'

# 1d. Positive E007: signal write inside unified JSX `width=>{...}` and `over=>{...}` closures
add_error_case "e007_jsx_width_edge_live" "INVAR_E007_REACTIVE_WRITE:signals::Signal::set" '
import "signals"
import "ui"
import "view"

pub fn bad_jsx_width_edge_write(root : view::View) -> Unit {
  let s = signals::signal(0.5)
  <ui::Box
    in={root}
    width=>{
      s.set(0.25)
      .Share(0.5)
    }
  />
}
'

add_error_case "e007_jsx_over_live" "INVAR_E007_REACTIVE_WRITE:signals::Signal::set" '
import "signals"
import "ui"
import "view"

pub fn bad_jsx_over_write(root : view::View) -> Unit {
  let s = signals::signal(10.0)
  <ui::Box
    in={root}
    over=>{
      s.set(20.0)
      (.Pt(10.0), .Pt(0.0), .Auto, .Auto)
    }
  />
}
'

# 2a. Positive E008: capturing let mut variable
add_error_case "e008_let_mut" "INVAR_E008_REACTIVE_MUT_CAPTURE:let mut count" '
import "signals"

pub fn bad_let_mut() -> signals::Computed[Int] {
  let mut count = 0
  count = count + 1
  signals::computed(fn(_prev : Option[Int]) -> Int {
    count
  })
}
'

# 2a2. Positive E008: capturing let mut inside JSX `into Live` prop closure
add_error_case "e008_jsx_into_live_let_mut" "INVAR_E008_REACTIVE_MUT_CAPTURE:let mut weight_v" '
import "ui"
import "view"

pub fn bad_jsx_into_live_let_mut(root : view::View) -> Unit {
  let mut weight_v = 400
  weight_v = weight_v + 100
  <ui::Text in={root} text="hi" weight=>{ weight_v } />
}
'

# 2a3. Positive E008: capturing let mut inside unified JSX `width=>{...}` and `over=>{...}` closures
add_error_case "e008_jsx_width_edge_let_mut" "INVAR_E008_REACTIVE_MUT_CAPTURE:let mut w_share" '
import "ui"
import "view"

pub fn bad_jsx_width_edge_let_mut(root : view::View) -> Unit {
  let mut w_share = 0.25
  w_share = w_share + 0.25
  <ui::Box in={root} width=>{ .Share(w_share) } />
}
'

add_error_case "e008_jsx_over_let_mut" "INVAR_E008_REACTIVE_MUT_CAPTURE:let mut left_pt" '
import "ui"
import "view"

pub fn bad_jsx_over_let_mut(root : view::View) -> Unit {
  let mut left_pt = 8.0
  left_pt = left_pt + 4.0
  <ui::Box in={root} over=>{ (.Pt(left_pt), .Pt(0.0), .Auto, .Auto) } />
}
'

# 2b. Positive E008: capturing immutable binding to mutable struct
add_error_case "e008_mut_struct" "INVAR_E008_REACTIVE_MUT_CAPTURE:MutBox" '
import "signals"

pub struct MutBox {
  mut n : Int
}

pub fn bad_mut_struct() -> signals::Computed[Int] {
  let st = MutBox::{ n: 0 }
  signals::computed(fn(_prev : Option[Int]) -> Int {
    st.n
  })
}
'

# 2c. Positive E008: capturing mutable Array
add_error_case "e008_array" "INVAR_E008_REACTIVE_MUT_CAPTURE:Array[Int]" '
import "signals"

pub fn bad_array() -> signals::Computed[Int] {
  let xs : Array[Int] = [1, 2]
  signals::computed(fn(_prev : Option[Int]) -> Int {
    xs.length()
  })
}
'

# 2d-2k. E008 on a user struct: only non-`mut` `signals::Signal` / `Computed` / `ReadSignal` fields
#        read as `cap.field.get()` pass; a `Ref` field, a `mut` field, any method call, an escape
#        (passing the struct on, a nested closure), a same-named user `Signal` type, a `Ref` inside a
#        signal (`signals::Signal[signals::Ref[Int]]`) and a `let mut` binding all stay E008. `PosStructModel` is declared once in the first file (same package).
add_error_case "e008_struct_ref_field" "INVAR_E008_REACTIVE_MUT_CAPTURE:PosStructModel" '
import "signals"

pub struct Signal[T] {
  mut v : T
}

pub fn Signal::get[T](self : Signal[T]) -> T {
  self.v
}

pub struct PosStructModel {
  rows : signals::Signal[Array[Int]]
  cache : signals::Ref[Int]
  mut draft : signals::Signal[String]
  fake : Signal[Int]
}

pub fn PosStructModel::peek_cache(self : PosStructModel) -> Int {
  self.cache.v
}

pub fn bad_struct_ref_field(k : PosStructModel) -> signals::Computed[Int] {
  signals::computed(fn(_prev : Option[Int]) -> Int { k.cache.v })
}
'

add_error_case "e008_struct_mut_field" "INVAR_E008_REACTIVE_MUT_CAPTURE:PosStructModel" '
import "signals"

pub fn bad_struct_mut_field(k : PosStructModel) -> signals::Computed[Int] {
  signals::computed(fn(_prev : Option[Int]) -> Int { k.draft.get().length() })
}
'

add_error_case "e008_struct_method" "INVAR_E008_REACTIVE_MUT_CAPTURE:PosStructModel" '
import "signals"

pub fn bad_struct_method(k : PosStructModel) -> signals::Computed[Int] {
  signals::computed(fn(_prev : Option[Int]) -> Int { k.peek_cache() })
}
'

add_error_case "e008_struct_escape_arg" "INVAR_E008_REACTIVE_MUT_CAPTURE:PosStructModel" '
import "signals"

fn struct_forward(k : PosStructModel) -> Int {
  k.cache.v
}

pub fn bad_struct_escape_arg(k : PosStructModel) -> signals::Computed[Int] {
  signals::computed(fn(_prev : Option[Int]) -> Int { struct_forward(k) })
}
'

add_error_case "e008_struct_nested_closure" "INVAR_E008_REACTIVE_MUT_CAPTURE:PosStructModel" '
import "signals"

pub fn bad_struct_nested_closure(k : PosStructModel) -> signals::Computed[Int] {
  signals::computed(fn(_prev : Option[Int]) -> Int {
    let inner = fn() -> Int { k.rows.get().length() }
    inner()
  })
}
'

add_error_case "e008_struct_user_signal_type" "INVAR_E008_REACTIVE_MUT_CAPTURE:PosStructModel" '
import "signals"

pub fn bad_struct_user_signal_type(k : PosStructModel) -> signals::Computed[Int] {
  signals::computed(fn(_prev : Option[Int]) -> Int { k.fake.get() })
}
'

add_error_case "e008_struct_inner_ref" "INVAR_E008_REACTIVE_MUT_CAPTURE:PosStructInnerRef" '
import "signals"

pub struct PosStructInnerRef {
  nested : signals::Signal[signals::Ref[Int]]
}

pub fn bad_struct_inner_ref(k : PosStructInnerRef) -> signals::Computed[Int] {
  signals::computed(fn(_prev : Option[Int]) -> Int { k.nested.get().v })
}
'

add_error_case "e008_struct_let_mut" "INVAR_E008_REACTIVE_MUT_CAPTURE:let mut k" '
import "signals"

pub fn bad_struct_let_mut(k0 : PosStructModel) -> signals::Computed[Int] {
  let mut k = k0
  k = k0
  signals::computed(fn(_prev : Option[Int]) -> Int { k.rows.get().length() })
}
'

# 2m. Negative E008: an unrelated value with a `get` method of its own read beside `k.field.get()` is no concern
add_clean_case "neg_e008_struct_field_beside_other_get" '
import "signals"

pub val struct NegSuffix {
  text : String
}

pub fn NegSuffix::get(self : NegSuffix) -> String {
  self.text
}

pub struct NegSuffixModel {
  title : signals::ReadSignal[String]
}

pub fn good_struct_field_beside_other_get(k : NegSuffixModel, suffix : NegSuffix) -> signals::Computed[String] {
  signals::computed(fn(_prev : Option[String]) -> String { k.title.get() + suffix.get() })
}
'

# 2l. Negative E008: a user struct read only through non-`mut` Signal / Computed / ReadSignal fields
#     (generic payloads, comments with braces, `Ref` and `mut` siblings left unread) passes clean
add_clean_case "neg_e008_struct_signal_fields" '
import "signals"
import "view"

pub struct NegStructRow {
  name : String
}

// Page state: read-only reactive handles { plus } internal bookkeeping.
pub struct NegStructModel {
  pub rows : signals::Signal[Array[NegStructRow]] // the rows { braces in a comment }
  pub total : signals::Computed[Int]
  title : signals::ReadSignal[String]
  picked : Option[signals::Signal[Int]]
  cache : signals::Ref[Int]
  mut draft : signals::Signal[String]
}

pub fn good_struct_signal_fields(root : view::View, k : NegStructModel) -> Unit {
  let _ = root.words(view::Live::By(fn() -> String {
    if k.rows.get().length() == 0 { "empty" } else { "rows" }
  }), look=view::words_plain)
  let _ = root.words(view::Live::By(fn() -> String {
    "\{k.total.get()}:\{k.title.get()}"
  }), look=view::words_plain)
}
'

# 3. Positive E009: signals::effect both reading and writing captured signal
add_error_case "e009_effect_self_write" "INVAR_E009_EFFECT_SELF_WRITE:signals::Signal::set" '
import "signals"

pub fn bad_effect() -> () -> Unit {
  let s = signals::signal(0)
  signals::effect(fn() -> Unit {
    let v = s.get()
    if v < 10 {
      s.set(v + 1)
    }
  })
}
'

# 4. Positive E010: transitive blocking IO / scope inside reactive binding
add_error_case "e010_reactive_io" "INVAR_E010_REACTIVE_IO:helper_io -> builtin::" '
import "signals"

fn helper_io(world : World) -> Int {
  let _ = fs_mmap_ro("/etc/hosts")
  scope(world, fn(_s : Scope) -> Unit { () })
  1
}

pub fn bad_io(world : World) -> signals::Computed[Int] {
  signals::computed(fn(_prev : Option[Int]) -> Int {
    helper_io(world)
  })
}
'

# 5. Negative (clean): valid ReadSignal, Signal, Computed, val struct, scalar, String, untracked, on_press write
add_clean_case "neg_clean" '
import "signals"
import "view"

pub val struct Snap {
  label : String
  n : Int
}

pub fn good_view(root : view::View) -> Unit {
  let count = signals::signal(0)
  let ro = count.read()
  let doubled = signals::computed(fn(_prev : Option[Int]) -> Int {
    ro.get() * 2
  })
  let snap = Snap::{ label: "ok", n: 42 }
  let prefix = "count="
  let _ = root.box(fn(b : view::View) -> Unit {
    let _ = b
      .words(view::Live::By(fn() -> String {
        let cur = signals::untracked(fn() -> Int { count.get() })
        "\{prefix}\{doubled.get()}:\{snap.label}:\{snap.n}:\{cur}"
      }), look=view::words_plain)
      .on_press(fn() -> Unit {
        count.set(count.untracked() + 1)
      })
  })
}
'

# 5b. Negative (clean): valid JSX `into Live` closures on ui::Box and ui::Text
add_clean_case "neg_jsx_into_live_clean" '
import "signals"
import "ui"
import "view"

pub fn good_jsx_into_live(root : view::View) -> Unit {
  let color = signals::signal(0x112233FFL)
  let weight = signals::signal(600)
  let share = signals::signal(0.5)
  let left = signals::signal(12.0)
  <ui::Box
    in={root}
    width=>{ .Share(share.get()) }
    over=>{ (.Pt(left.get()), .Pt(0.0), .Auto, .Auto) }
    border_color=>{ color.get() }
  >
    <ui::Text text="ok" weight=>{ weight.get() } />
  </ui::Box>
}
'

# 6. Inline allow comment test
add_clean_case "neg_inline_allow" '
import "signals"

pub fn allowed_mut() -> signals::Computed[Int] {
  let xs : Array[Int] = [1, 2]
  // invar-audit-allow: E008
  signals::computed(fn(_prev : Option[Int]) -> Int {
    xs.length()
  })
}
'

# 7. Graceful degradation fixture: legacy pionc shim without `query analyze`
FAKE_PIONC="$TMP_DIR/fake_pionc"
cat > "$FAKE_PIONC" <<'SH'
#!/bin/sh
if [ "${1:-}" = "--help" ]; then
  echo "pionc 0.0.1"
  echo "  pionc check [input]"
  echo "  pionc query defs|sig|callers|deps [--json] [input]"
  exit 0
fi
echo "error: unknown query kind \`analyze\`" >&2
exit 1
SH
chmod +x "$FAKE_PIONC"

# 8. Negative E009: effect reading ReadSignal A and writing distinct Signal B must pass clean
add_clean_case "neg_e009_cross_signal" '
import "signals"

pub fn cross_signal_effect(src : signals::ReadSignal[Int]) -> () -> Unit {
  let dst = signals::signal(0)
  signals::effect(fn() -> Unit {
    dst.set(src.get() + 1)
  })
}
'

# 9. Negative E009: effect reading writable Signal A and writing distinct writable Signal B must pass clean
add_clean_case "neg_e009_two_writable" '
import "signals"

pub fn two_writable_signals_effect() -> () -> Unit {
  let a = signals::signal(1)
  let b = signals::signal(0)
  signals::effect(fn() -> Unit {
    b.set(a.get() + 1)
  })
}
'

# 10. Positive E009: effect reading readonly alias `let ro = s.read()` and writing `s` must fail E009
add_error_case "pos_e009_ro_alias" "INVAR_E009_EFFECT_SELF_WRITE:signals::Signal::set" '
import "signals"

pub fn ro_alias_self_write() -> () -> Unit {
  let s = signals::signal(0)
  let ro = s.read()
  signals::effect(fn() -> Unit {
    let v = ro.get()
    if v < 5 {
      s.set(v + 1)
    }
  })
}
'

# 11. Positive E009: effect reading and writing the same writable Signal via Keyed::count/set
add_error_case "pos_e009_same_signal" "INVAR_E009_EFFECT_SELF_WRITE:signals::Signal::set" '
import "signals"

pub fn same_signal_self_write() -> () -> Unit {
  let counter = signals::signal(0)
  signals::effect(fn() -> Unit {
    let cur = counter.get()
    if cur < 3 {
      counter.set(cur + 1)
    }
  })
}
'

# 12. Positive E009: plain signal alias `let a2 = a`, read `a.get()`, write `a2.set(...)`
add_error_case "pos_e009_plain_alias" "INVAR_E009_EFFECT_SELF_WRITE:signals::Signal::set" '
import "signals"

pub fn plain_alias_self_write() -> () -> Unit {
  let a = signals::signal(0)
  let a2 = a
  signals::effect(fn() -> Unit {
    let v = a.get()
    if v < 5 {
      a2.set(v + 1)
    }
  })
}
'

# 13. Positive E009: distant alias `let ro = s.read()` more than 130 lines before effect
DISTANT_PAD=""
for _i in $(seq 1 135); do
  DISTANT_PAD="${DISTANT_PAD}  let _pad_${_i} = ${_i}
"
done
add_error_case "pos_e009_distant_alias" "INVAR_E009_EFFECT_SELF_WRITE:signals::Signal::set" "
import \"signals\"

pub fn distant_alias_self_write() -> () -> Unit {
  let s = signals::signal(0)
  let ro = s.read()
${DISTANT_PAD}  signals::effect(fn() -> Unit {
    let v = ro.get()
    if v < 5 {
      s.set(v + 1)
    }
  })
}
"

# 14. Negative E009: commented-out fake alias `// let r = b.read()` must NOT cause false positive
add_clean_case "neg_e009_comment_alias" '
import "signals"

pub fn comment_alias_clean() -> () -> Unit {
  let a = signals::signal(1)
  let b = signals::signal(0)
  let r = a.read()
  // let r = b.read()
  // let a = b
  signals::effect(fn() -> Unit {
    b.set(r.get() + 1)
  })
}
'

# 15. Positive E009: inner local alias inside effect closure body `let r = s.read()`
add_error_case "pos_e009_inner_alias" "INVAR_E009_EFFECT_SELF_WRITE:signals::Signal::set" '
import "signals"

pub fn inner_alias_self_write() -> () -> Unit {
  let s = signals::signal(0)
  signals::effect(fn() -> Unit {
    let r = s.read()
    let v = r.get()
    if v < 5 {
      s.set(v + 1)
    }
  })
}
'

# 16. Positive E009: an inner block's `let ro = b.read()` ends with its block; the outer
#     `let ro = a.read()` is what the effect reads, and it writes `a`
add_error_case "pos_e009_block_shadow_alias" "INVAR_E009_EFFECT_SELF_WRITE:signals::Signal::set" '
import "signals"

pub fn block_shadow_alias_self_write() -> () -> Unit {
  let a = signals::signal(0)
  let b = signals::signal(0)
  let ro = a.read()
  if true {
    let ro = b.read()
    let _ = ro
  }
  signals::effect(fn() -> Unit {
    let v = ro.get()
    if v < 5 {
      a.set(v + 1)
    }
  })
}
'

# 17. Positive E009: a char literal `'"'` before the alias must not read as a string opening
add_error_case "pos_e009_char_quote_literal" "INVAR_E009_EFFECT_SELF_WRITE:signals::Signal::set" '
import "signals"

pub fn char_quote_alias_self_write() -> () -> Unit {
  let q = '\''"'\''
  let _ = q
  let s = signals::signal(0)
  let ro = s.read()
  signals::effect(fn() -> Unit {
    let v = ro.get()
    if v < 5 {
      s.set(v + 1)
    }
  })
}
'

# 18. Positive E009: inside the effect too, an inner block's `let ro = b.read()` ends with its
#     block; after it `ro` is the outer `a.read()` again, and the effect writes `a`
add_error_case "pos_e009_inner_block_shadow_alias" "INVAR_E009_EFFECT_SELF_WRITE:signals::Signal::set" '
import "signals"

pub fn inner_block_shadow_alias_self_write() -> () -> Unit {
  let a = signals::signal(0)
  let b = signals::signal(0)
  let ro = a.read()
  signals::effect(fn() -> Unit {
    if true {
      let ro = b.read()
      let _ = ro
    }
    let v = ro.get()
    if v < 5 {
      a.set(v + 1)
    }
  })
}
'

# 19. Positive E009: `ro` is bound to the outer `a` as it is declared; an inner block's `let a = b`
#     read through `ro` does not make `ro` the inner `b`, so writing the outer `a` after the block
#     is still a self-write
add_error_case "pos_e009_decl_identity" "INVAR_E009_EFFECT_SELF_WRITE:signals::Signal::set" '
import "signals"

pub fn decl_identity_self_write() -> () -> Unit {
  let a = signals::signal(0)
  let b = signals::signal(0)
  let ro = a.read()
  signals::effect(fn() -> Unit {
    {
      let a = b
      let _ = a
      let _ = ro.get()
    }
    a.set(1)
  })
}
'

# 20. Negative E009: the same effect writing `b` instead reads `a` (through `ro`) and writes `b`:
#     two signals, no self-write, though the inner block named `b` `a` while `ro` was read
add_clean_case "neg_e009_decl_identity" '
import "signals"

pub fn decl_identity_cross_write() -> () -> Unit {
  let a = signals::signal(0)
  let b = signals::signal(0)
  let ro = a.read()
  signals::effect(fn() -> Unit {
    {
      let a = b
      let _ = a
      let _ = ro.get()
    }
    b.set(1)
  })
}
'

# 21. Positive E009: `let a = a.get()` reads the outer `a` in its initializer before the shadowed
#     `a` enters scope, so writing `a` afterwards is still a self-write
add_error_case "pos_e009_self_shadow_rhs" "INVAR_E009_EFFECT_SELF_WRITE:signals::Signal::set" '
import "signals"

pub fn self_shadow_rhs_write() -> () -> Unit {
  let a = signals::signal(0)
  signals::effect(fn() -> Unit {
    {
      let a = a.get()
      let _ = a
    }
    a.set(1)
  })
}
'

# ── Batched `packages/glass` partial-handle E008 fixtures (inside shared ALL_WS) ──
init_glass_multi_pkg() {
  local name="$1"
  local pdir="$ALL_WS/$name"
  mkdir -p "$pdir/src"
  cat > "$pdir/pion.toml" <<EOF
[package]
name = "$name"
version = "0.1.0"

[dependencies]
signals = { path = "$ROOT_DIR/packages/signals" }
view = { path = "$ROOT_DIR/packages/view" }
ui = { path = "$ROOT_DIR/packages/ui" }
glass = { path = "../packages/glass" }
EOF
  echo "$pdir"
}

GLASS_POS_PKG="$(init_glass_multi_pkg "glass_pos_all")"
GLASS_NEG_PKG="$(init_glass_multi_pkg "glass_neg_all")"
GLASS_POS_EXPECT_FILE="$TMP_DIR/glass_pos_expect.nul"
GLASS_NEG_EXPECT_FILE="$TMP_DIR/glass_neg_expect.nul"
: > "$GLASS_POS_EXPECT_FILE"
: > "$GLASS_NEG_EXPECT_FILE"

add_glass_error_case() {
  local label="$1"
  local expected="$2"
  local body="$3"
  printf '%s\n' "$body" > "$GLASS_POS_PKG/src/${label}.pion"
  printf '%s\0%s\0' "$label" "$expected" >> "$GLASS_POS_EXPECT_FILE"
}

add_glass_clean_case() {
  local label="$1"
  local body="$2"
  printf '%s\n' "$body" > "$GLASS_NEG_PKG/src/${label}.pion"
  printf '%s\0' "$label" >> "$GLASS_NEG_EXPECT_FILE"
}

# 22. Positive E008: partial handle `glass::DampedDrag` calling non-reactive `host_node()` must fail E008
add_glass_error_case "pos_e008_dd_host_node" "INVAR_E008_REACTIVE_MUT_CAPTURE:glass::DampedDrag" '
import "glass"
import "signals"

pub fn bad_dd_host_node(dd : glass::DampedDrag) -> signals::Computed[Bool] {
  signals::computed(fn(_) -> Bool {
    dd.host_node() is Some(_)
  })
}
'

# 23. Positive E008: partial handle `glass::LiquidMerge` calling non-reactive `is_bonded()` must fail E008
add_glass_error_case "pos_e008_lm_is_bonded" "INVAR_E008_REACTIVE_MUT_CAPTURE:glass::LiquidMerge" '
import "glass"
import "signals"

pub fn bad_lm_is_bonded(lm : glass::LiquidMerge) -> signals::Computed[Bool] {
  signals::computed(fn(_) -> Bool {
    lm.is_bonded()
  })
}
'

# 24. Negative E008: partial handle `glass::DampedDrag` calling audited reactive `value(v)` must pass
add_glass_clean_case "neg_e008_dd_value" '
import "glass"
import "signals"
import "view"

pub fn ok_dd_value(dd : glass::DampedDrag, v : view::View) -> signals::Computed[Double] {
  signals::computed(fn(_) -> Double {
    dd.value(v)
  })
}
'

# 25. Negative E008: partial handle `glass::LiquidMerge` calling audited reactive `is_separated()` must pass
add_glass_clean_case "neg_e008_lm_is_separated" '
import "glass"
import "signals"

pub fn ok_lm_is_separated(lm : glass::LiquidMerge) -> signals::Computed[Bool] {
  signals::computed(fn(_) -> Bool {
    lm.is_separated()
  })
}
'

# 26. Positive E008: forwarding partial handle `dd` to helper function must fail E008 (fail-closed)
add_glass_error_case "pos_e008_dd_helper_forward" "INVAR_E008_REACTIVE_MUT_CAPTURE:glass::DampedDrag" '
import "glass"
import "signals"

fn check_host(d : glass::DampedDrag) -> Bool {
  d.host_node() is Some(_)
}

pub fn bad_dd_helper_forward(dd : glass::DampedDrag) -> signals::Computed[Bool] {
  signals::computed(fn(_) -> Bool {
    check_host(dd)
  })
}
'

# 27. Positive E008: forwarding partial handle `dd` via function value `f(dd)` must fail E008 (fail-closed)
add_glass_error_case "pos_e008_dd_fnval_forward" "INVAR_E008_REACTIVE_MUT_CAPTURE:glass::DampedDrag" '
import "glass"
import "signals"

pub fn bad_dd_fnval_forward(dd : glass::DampedDrag) -> signals::Computed[Bool] {
  signals::computed(fn(_) -> Bool {
    let f = fn(x : glass::DampedDrag) -> Bool { x.host_node() is Some(_) }
    f(dd)
  })
}
'

# 28. Positive E008: Option-wrapped partial handle `Option[glass::DampedDrag]` must fail E008 (no Option stripping)
add_glass_error_case "pos_e008_opt_dd_unwrap" "INVAR_E008_REACTIVE_MUT_CAPTURE:Option[glass::DampedDrag]" '
import "glass"
import "signals"

fn check_host_opt(d : glass::DampedDrag) -> Bool {
  d.host_node() is Some(_)
}

pub fn bad_opt_dd_unwrap(opt_dd : Option[glass::DampedDrag]) -> signals::Computed[Bool] {
  signals::computed(fn(_) -> Bool {
    match opt_dd {
      Some(x) => check_host_opt(x)
      None => false
    }
  })
}
'

# 29. Negative E008: reactive `dd.progress(v)` (tracked via `bounds_seq` + `value.shown`) must pass
add_glass_clean_case "neg_e008_dd_progress" '
import "glass"
import "signals"
import "view"

pub fn ok_dd_progress(dd : glass::DampedDrag, v : view::View) -> signals::Computed[Double] {
  signals::computed(fn(_) -> Double {
    dd.progress(v)
  })
}
'

# 30. Positive E008: non-reactive `lm.pos_at(1000.0)` must fail E008
add_glass_error_case "pos_e008_lm_pos_at" "INVAR_E008_REACTIVE_MUT_CAPTURE:glass::LiquidMerge" '
import "glass"
import "signals"

pub fn bad_lm_pos_at(lm : glass::LiquidMerge) -> signals::Computed[Double] {
  signals::computed(fn(_) -> Double {
    lm.pos_at(1000.0).0
  })
}
'

# 31. Negative E008: inner block shadowing `let dd = [1, 2]; dd.length()` after safe `dd.value(v)` must pass
add_glass_clean_case "neg_e008_dd_inner_shadow" '
import "glass"
import "signals"
import "view"

pub fn ok_dd_inner_shadow(dd : glass::DampedDrag, v : view::View) -> signals::Computed[Double] {
  signals::computed(fn(_) -> Double {
    let x = dd.value(v)
    {
      let dd = [1, 2]
      let _ = dd.length()
    }
    x
  })
}
'

# 32. Positive E008: struct field escape `Holder::{ drag: dd }` must fail E008
add_glass_error_case "pos_e008_dd_struct_escape" "INVAR_E008_REACTIVE_MUT_CAPTURE:glass::DampedDrag" '
import "glass"
import "signals"

struct Holder {
  drag : glass::DampedDrag
}

pub fn bad_dd_struct_escape(dd : glass::DampedDrag) -> signals::Computed[Bool] {
  signals::computed(fn(_) -> Bool {
    let h = Holder::{ drag: dd }
    h.drag.host_node() is Some(_)
  })
}
'

# 33. Positive E008: string interpolation calling unsafe method `dd.host_node()` must fail E008
add_glass_error_case "pos_e008_dd_interp_unsafe" "INVAR_E008_REACTIVE_MUT_CAPTURE:glass::DampedDrag" '
import "glass"
import "signals"

pub fn bad_dd_interp_unsafe(dd : glass::DampedDrag) -> signals::Computed[String] {
  signals::computed(fn(_) -> String {
    "node=\{dd.host_node() is Some(_)}"
  })
}
'

# 34. Positive E008: multiline self-shadowing initializer `let dd =\n  check_host_ml(dd)` must fail E008
add_glass_error_case "pos_e008_dd_multiline_shadow" "INVAR_E008_REACTIVE_MUT_CAPTURE:glass::DampedDrag" '
import "glass"
import "signals"

fn check_host_ml(d : glass::DampedDrag) -> Bool {
  d.host_node() is Some(_)
}

pub fn bad_dd_multiline_shadow(dd : glass::DampedDrag) -> signals::Computed[Bool] {
  signals::computed(fn(_) -> Bool {
    let dd =
      check_host_ml(dd)
    dd
  })
}
'

# 35. Negative E008: match arm binding shadows `dd` while outer `dd` only calls `dd.value(v)` -> clean
add_glass_clean_case "neg_e008_dd_match_shadow" '
import "glass"
import "signals"
import "view"

pub fn ok_dd_match_shadow(dd : glass::DampedDrag, v : view::View) -> signals::Computed[Double] {
  signals::computed(fn(_) -> Double {
    let x = dd.value(v)
    let opt : Option[glass::DampedDrag] = None
    let _ = match opt {
      Some(dd) => dd.host_node() is Some(_)
      None => false
    }
    x
  })
}
'

# 36. Negative E008: inner local `DampedDrag` calling `local_dd.host_node()` while outer `dd` only calls `dd.value(v)` -> clean
add_glass_clean_case "neg_e008_dd_local_new" '
import "glass"
import "signals"
import "view"

pub fn ok_dd_local_new(dd : glass::DampedDrag, v : view::View) -> signals::Computed[Double] {
  signals::computed(fn(_) -> Double {
    let local_dd = glass::DampedDrag::new(0.0, lo=0.0, hi=1.0, held_scale=1.1)
    let _ = local_dd.host_node() is Some(_)
    dd.value(v)
  })
}
'

# 37. Positive E008: nested closure capturing `dd` marks outer `escaped: true` -> fail E008
add_glass_error_case "pos_e008_dd_nested_closure" "INVAR_E008_REACTIVE_MUT_CAPTURE:glass::DampedDrag" '
import "glass"
import "signals"
import "view"

pub fn bad_dd_nested_closure(dd : glass::DampedDrag, v : view::View) -> signals::Computed[Double] {
  signals::computed(fn(_) -> Double {
    let inner = fn() -> Double { dd.value(v) }
    inner()
  })
}
'

# 38-39. Whitebox probes inside `ALL_WS/packages/glass` testing `.dragging_sig.get()` (clean) and `dd.lo` (E008)
# ── WindowSlot[T] reactive audit fixtures (E007 / E008 / E009) ──
add_glass_clean_case "neg_window_slot_clean" '
import "signals"
import "ui"
import "view"

pub fn ok_window_slot(root : view::View) -> Unit {
  let slot : ui::WindowSlot[Int] = ui::WindowSlot::new(fn() { 0 })
  let _ = root.box(fn(b : view::View) -> Unit {
    let _ = b
      .words(view::Live::By(fn() -> String { slot.get().to_string() }))
      .on_press(fn() -> Unit { slot.set(slot.untracked() + 1) })
  })
}
'

add_glass_error_case "pos_e007_window_slot_set" "INVAR_E007_REACTIVE_WRITE:ui::WindowSlot::set" '
import "signals"
import "ui"

pub fn bad_window_slot_write() -> signals::Computed[Int] {
  let slot : ui::WindowSlot[Int] = ui::WindowSlot::new(fn() { 0 })
  signals::computed(fn(_) -> Int {
    slot.set(1)
    1
  })
}
'

add_glass_error_case "pos_e007_window_slot_dispose" "INVAR_E007_REACTIVE_WRITE:ui::WindowSlot::dispose" '
import "signals"
import "ui"

pub fn bad_window_slot_dispose(slot : ui::WindowSlot[Int]) -> signals::Computed[Int] {
  signals::computed(fn(_) -> Int {
    slot.dispose()
    slot.get()
  })
}
'

add_glass_error_case "pos_e009_window_slot_effect_self_write" "INVAR_E009_EFFECT_SELF_WRITE:ui::WindowSlot::set" '
import "signals"
import "ui"

pub fn bad_window_slot_effect() -> () -> Unit {
  let slot : ui::WindowSlot[Int] = ui::WindowSlot::new(fn() { 0 })
  signals::effect(fn() -> Unit {
    let v = slot.get()
    if v < 3 {
      slot.set(v + 1)
    }
  })
}
'

add_glass_error_case "pos_e009_module_window_slot_self_write" "INVAR_E009_EFFECT_SELF_WRITE:ui::WindowSlot::set" '
import "signals"
import "ui"

let mod_slot : ui::WindowSlot[Int] = ui::WindowSlot::new(fn() { 0 })

pub fn bad_module_window_slot_effect() -> () -> Unit {
  signals::effect(fn() -> Unit {
    let v = mod_slot.get()
    if v < 3 {
      mod_slot.set(v + 1)
    }
  })
}
'

add_glass_error_case "pos_e009_module_window_slot_aliased" "INVAR_E009_EFFECT_SELF_WRITE:ui::WindowSlot::set" '
import "signals"
import "ui"

let mod_slot_alias : ui::WindowSlot[Int] = ui::WindowSlot::new(fn() { 0 })

pub fn bad_module_window_slot_aliased() -> () -> Unit {
  signals::effect(fn() -> Unit {
    let state = mod_slot_alias
    let x = state.get()
    state.set(x + 1)
  })
}
'

add_glass_error_case "pos_e009_module_window_slot_nested_shadow" "INVAR_E009_EFFECT_SELF_WRITE:ui::WindowSlot::set" '
import "signals"
import "ui"

let mod_slot_shadow : ui::WindowSlot[Int] = ui::WindowSlot::new(fn() { 0 })

pub fn bad_module_window_slot_nested_shadow() -> () -> Unit {
  signals::effect(fn() -> Unit {
    let x = mod_slot_shadow.get()
    {
      let mod_slot_shadow = 123
      let _ = mod_slot_shadow
    }
    mod_slot_shadow.set(x + 1)
  })
}
'

add_glass_error_case "pos_e009_module_window_slot_utf8_prefix" "INVAR_E009_EFFECT_SELF_WRITE:ui::WindowSlot::set" '
import "signals"
import "ui"

let mod_slot_utf8 : ui::WindowSlot[Int] = ui::WindowSlot::new(fn() { 0 })

pub fn bad_module_window_slot_utf8() -> () -> Unit {
  signals::effect(fn() -> Unit { let _ = "窗口"; mod_slot_utf8.set(mod_slot_utf8.get() + 1) })
}
'

add_glass_error_case "pos_e009_window_slot_helper_read" "INVAR_E009_EFFECT_SELF_WRITE:ui::WindowSlot::set" '
import "signals"
import "ui"

fn read_slot_helper(slot : ui::WindowSlot[Int]) -> Int {
  slot.get()
}

pub fn bad_window_slot_helper_effect(slot : ui::WindowSlot[Int]) -> () -> Unit {
  signals::effect(fn() -> Unit {
    slot.set(read_slot_helper(slot) + 1)
  })
}
'

add_glass_clean_case "neg_module_two_window_slots_clean" '
import "signals"
import "ui"

let mod_src_slot : ui::WindowSlot[Int] = ui::WindowSlot::new(fn() { 0 })
let mod_dst_slot : ui::WindowSlot[Int] = ui::WindowSlot::new(fn() { 0 })
let mod_counts_map : Map[Int, Int] = Map::new()
struct SlotModel { slot : ui::WindowSlot[Int] }
let mod_left_model : SlotModel = SlotModel::{ slot: mod_src_slot }
let mod_right_model : SlotModel = SlotModel::{ slot: mod_dst_slot }

pub fn ok_two_module_slots() -> () -> Unit {
  signals::effect(fn() -> Unit {
    let n = mod_src_slot.get()
    let last = match mod_counts_map.get(1) { Some(v) => v; None => -1 }
    if n != last {
      mod_counts_map.set(1, n)
      mod_dst_slot.set(n + 1)
    }
  })
}

pub fn ok_mixed_same_line() -> () -> Unit {
  signals::effect(fn() -> Unit {
    { let x = mod_src_slot; let _ = x.get() }; { let x = mod_dst_slot; x.set(10) }; { let x = mod_counts_map; let _ = x.get(0); x.set(0, 10) }
  })
}

pub fn ok_peer_fields() -> () -> Unit {
  signals::effect(fn() -> Unit {
    mod_right_model.slot.set(mod_left_model.slot.get())
  })
}
'

GLASS_WB_PKG="$ALL_WS/packages/glass"
mkdir -p "$GLASS_WB_PKG/src"
sed "s|\.\./|$ROOT_DIR/packages/|g" "$ROOT_DIR/packages/glass/pion.toml" > "$GLASS_WB_PKG/pion.toml"
for f in "$ROOT_DIR/packages/glass/src/"*.pion; do
  case "$(basename "$f")" in
    *_test.pion) continue ;;
  esac
  ln -s "$f" "$GLASS_WB_PKG/src/$(basename "$f")"
done
cat > "$GLASS_WB_PKG/src/zz_probe_neg_dragging_sig.pion" <<'EOF'
pub fn ok_lm_dragging_sig(lm : LiquidMerge) -> signals::Computed[Bool] {
  signals::computed(fn(_) -> Bool {
    lm.dragging_sig.get()
  })
}
EOF
cat > "$GLASS_WB_PKG/src/zz_probe_pos_field_lo.pion" <<'EOF'
pub fn bad_dd_field_lo(dd : DampedDrag) -> signals::Computed[Double] {
  signals::computed(fn(_) -> Double {
    dd.lo
  })
}
EOF

python3 - "$ROOT_DIR" "$TMP_DIR" "$ALL_WS" "$POS_PKG" "$NEG_EXPECT_FILE" "$POS_EXPECT_FILE" "$PIONC" "$FAKE_PIONC" \
  "$GLASS_POS_EXPECT_FILE" "$GLASS_NEG_EXPECT_FILE" <<'PY'
import concurrent.futures
import contextlib
import io
import runpy
from pathlib import Path
from unittest.mock import patch
import json
import os
import shutil
import stat
import subprocess
import sys

(
    root_dir,
    tmp_dir,
    all_ws,
    pos_pkg,
    neg_expect_file,
    pos_expect_file,
    pionc_bin,
    fake_pionc,
    glass_pos_expect_file,
    glass_neg_expect_file,
) = sys.argv[1:11]
invar_cli = os.path.join(root_dir, "scripts", "invar")

cli = runpy.run_path(invar_cli)


def check_pion_src():
    root = Path(tmp_dir, "compiler").resolve()
    compiler = root / "out" / "pionc2"
    compiler.parent.mkdir(parents=True)
    compiler.touch()
    link = Path(tmp_dir, "compiler-link")
    link.symlink_to(compiler)
    info = {"path": str(link)}
    build_env = cli["build_pion_env"]
    with patch.dict(os.environ):
        os.environ.pop("PION_SRC", None)
        assert "PION_SRC" not in build_env(info)
        (root / "std").mkdir()
        (root / "std/pion.toml").touch()
        assert build_env(info)["PION_SRC"] == str(root)
        os.environ["PION_SRC"] = "explicit"
        assert build_env(info)["PION_SRC"] == "explicit"
        os.environ["PION_SRC"] = ""
        (root / "std").rename(root / "old")
        std = root / "pkg/share/pion/std/json"
        std.mkdir(parents=True)
        (std / "pion.toml").touch()
        assert build_env(info)["PION_SRC"] == str(std.parent.parent)


check_pion_src()
# The capture wrapper lives outside the compiler installation.
src = cli["_pion_src"](pionc_bin)
if src:
    os.environ["PION_SRC"] = src


def load_clean_cases(path):
    with open(path, "r", encoding="utf-8", newline="") as f:
        raw = f.read()
    return [{"label": item} for item in raw.split("\0") if item]

def load_error_cases(path):
    with open(path, "r", encoding="utf-8", newline="") as f:
        raw = f.read()
    parts = raw.split("\0")
    if parts and parts[-1] == "":
        parts.pop()
    assert len(parts) % 2 == 0, f"malformed NUL expectation file {path}: odd field count {len(parts)}"
    return [{"label": parts[i], "expected": parts[i + 1]} for i in range(0, len(parts), 2)]

neg_cases = load_clean_cases(neg_expect_file)
pos_cases = load_error_cases(pos_expect_file)
glass_pos_cases = load_error_cases(glass_pos_expect_file)
glass_neg_cases = load_clean_cases(glass_neg_expect_file)

def make_query_capture_wrapper(tag):
    capture_file = os.path.join(tmp_dir, f"{tag}_query_analyze.json")
    rc_file = os.path.join(tmp_dir, f"{tag}_query_analyze.rc")
    wrap_bin = os.path.join(tmp_dir, f"{tag}_pionc_wrap.py")
    with open(wrap_bin, "w", encoding="utf-8") as wf:
        wf.write(
            "#!/usr/bin/env python3\n"
            "import os, subprocess, sys\n"
            f"pionc = {pionc_bin!r}\n"
            "if sys.argv[1:3] == ['query', 'analyze']:\n"
            "    p = subprocess.run([pionc, *sys.argv[1:]], stdout=subprocess.PIPE)\n"
            f"    with open({capture_file!r}, 'wb') as f:\n"
            "        f.write(p.stdout)\n"
            f"    with open({rc_file!r}, 'w', encoding='utf-8') as f:\n"
            "        f.write(str(p.returncode))\n"
            "    sys.stdout.buffer.write(p.stdout)\n"
            "    sys.stdout.buffer.flush()\n"
            "    sys.exit(p.returncode)\n"
            "os.execv(pionc, [pionc, *sys.argv[1:]])\n"
        )
    os.chmod(wrap_bin, os.stat(wrap_bin).st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    return capture_file, rc_file, wrap_bin

def load_verified_query_analyze(label, capture_file, rc_file, require_typecheck=True):
    assert os.path.isfile(capture_file) and os.path.isfile(rc_file), (
        f"{label}: invar audit did not invoke pionc query analyze"
    )
    qrc = int(open(rc_file, "r", encoding="utf-8").read().strip())
    qraw = open(capture_file, "r", encoding="utf-8").read()
    assert qraw.strip(), f"{label}: captured pionc query analyze stdout was empty"
    qdata = json.loads(qraw)
    if require_typecheck:
        assert qrc == 0 and qdata.get("ok") is True and not qdata.get("diagnostics"), (
            f"{label}: pionc query analyze typecheck failed (rc={qrc}): {qdata.get('diagnostics')}"
        )
    closures = qdata.get("closures", [])
    assert isinstance(closures, list) and len(closures) > 0, (
        f"{label}: captured query analyze returned no closures: {qdata}"
    )
    return qdata, closures

_node_check_cache = {}
_orig_run_cmd = cli["run_cmd"]
def _cached_run_cmd(cmd, cwd=None, env=None, capture=True):
    if (
        capture
        and len(cmd) == 3
        and cmd[1] == "--check"
        and os.path.basename(str(cmd[0])).startswith("node")
    ):
        fp = os.path.join(cwd, str(cmd[2])) if (cwd and not os.path.isabs(str(cmd[2]))) else str(cmd[2])
        try:
            st = os.stat(fp)
            key = (os.path.realpath(fp), st.st_size, st.st_mtime_ns)
        except OSError:
            key = None
        if key is not None:
            if key in _node_check_cache:
                rc, out, err = _node_check_cache[key]
                return rc, out, err, 0
            res = _orig_run_cmd(cmd, cwd=cwd, env=env, capture=capture)
            _node_check_cache[key] = res[:3]
            return res
    return _orig_run_cmd(cmd, cwd=cwd, env=env, capture=capture)


def run_audit(pkg_dir, extra_args, pionc_override=None, inproc=False):
    env = os.environ.copy()
    env["PIONC"] = pionc_override or pionc_bin
    argv = ["audit", "--json", *extra_args, pkg_dir]
    if inproc:
        out_buf = io.StringIO()
        err_buf = io.StringIO()
        with patch.dict(os.environ, env, clear=True), \
                patch.dict(cli["main"].__globals__, run_cmd=_cached_run_cmd), \
                contextlib.redirect_stdout(out_buf), contextlib.redirect_stderr(err_buf):
            try:
                rc = cli["main"](argv)
            except SystemExit as e:
                rc = e.code if isinstance(e.code, int) else (0 if e.code is None else 1)
        stdout, stderr = out_buf.getvalue(), err_buf.getvalue()
    else:
        proc = subprocess.run([sys.executable, invar_cli, *argv], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        rc, stdout, stderr = proc.returncode, proc.stdout, proc.stderr
    try:
        data = json.loads(stdout)
    except Exception as e:
        raise AssertionError(f"invalid JSON ({e}):\n{stdout}\n{stderr}")
    return rc, data

def check_all_ws():
    capture_file, rc_file, wrap_bin = make_query_capture_wrapper("all_ws")
    rc, data = run_audit(all_ws, ["--require-reactive"], pionc_override=wrap_bin)
    # Count ALL error diagnostics (reactive AND non-reactive such as E001..E005, E011..E013).
    # Only exempt INVAR_E001_HAND_ROLLED_GLASS inside the whitebox copy ALL_WS/packages/glass/
    # (outside INVAR_ROOT/packages/glass, the built-in glass-package exemption does not apply).
    all_ws_glass_prefix = os.path.realpath(os.path.join(all_ws, "packages", "glass")).replace("\\", "/") + "/"
    err_diags = []
    for d in data.get("diagnostics", []):
        if d.get("severity") != "error":
            continue
        f_raw = str(d.get("file", ""))
        f_norm = os.path.realpath(f_raw).replace("\\", "/") if f_raw else ""
        if d.get("code") == "INVAR_E001_HAND_ROLLED_GLASS" and (
            f_norm.startswith(all_ws_glass_prefix) or "/packages/glass/" in f_raw.replace("\\", "/")
        ):
            continue
        err_diags.append(d)
    ra = data.get("reactive_audit", {})
    assert rc != 0, "all_ws: expected non-zero rc, got 0"
    assert data.get("ok") is False, "all_ws: expected ok=False"
    assert ra.get("ran") is True, f"all_ws: expected reactive_audit.ran=True, got {ra}"
    # Require clean pionc query analyze typecheck (rc=0, ok=True, 0 diagnostics) across all 5 members.
    qdata, closures = load_verified_query_analyze("all_ws", capture_file, rc_file, require_typecheck=True)

    lines = []
    matched_indices = set()

    # 1. Core signals+view positive cases (pos_all_errors/src/*.pion)
    for case in pos_cases:
        label = case["label"]
        exp_code, _, exp_substr = case["expected"].partition(":")
        suffix = f"pos_all_errors/src/{label}.pion"
        file_diags = [
            (idx, d) for idx, d in enumerate(err_diags)
            if str(d.get("file", "")).replace("\\", "/").endswith(suffix)
        ]
        matching = [
            (idx, d) for idx, d in file_diags
            if d.get("code") == exp_code and (not exp_substr or exp_substr in d.get("message", ""))
        ]
        assert len(matching) >= 1 and len(matching) == len(file_diags), (
            f"{label}: expected only {exp_code} ({exp_substr!r}) in {suffix}, got {[d for _, d in file_diags]}"
        )
        for idx, _ in file_diags:
            matched_indices.add(idx)
        lines.append(f"[PASS] {label}: code={exp_code}")

    # 2. Core signals+view negative cases (neg_all_clean/ — zero errors of ANY kind)
    neg_pkg_diags = [
        d for d in err_diags
        if "/neg_all_clean/" in str(d.get("file", "")).replace("\\", "/")
        or str(d.get("file", "")).replace("\\", "/").startswith("neg_all_clean/")
    ]
    assert len(neg_pkg_diags) == 0, f"neg_all_clean: expected 0 errors, got {neg_pkg_diags}"
    neg_per_file = {}
    for case in neg_cases:
        label = case["label"]
        suffix = f"neg_all_clean/src/{label}.pion"
        cnt = sum(1 for c in closures if str(c.get("file", "")).replace("\\", "/").endswith(suffix))
        assert cnt >= 1, f"neg_all_clean: {suffix} had 0 analyzed closures (silently skipped?)"
        neg_diags = [d for d in err_diags if str(d.get("file", "")).replace("\\", "/").endswith(suffix)]
        assert len(neg_diags) == 0, f"neg_all_clean: {suffix} had unexpected errors: {neg_diags}"
        neg_per_file[label] = cnt
    assert sum(neg_per_file.values()) >= 10, f"neg_all_clean: expected >=10 closures, got {neg_per_file}"
    lines.append(f"[PASS] neg_all_clean ({len(neg_cases)} files): errors=0 per_file={neg_per_file}")

    # 3. packages/glass partial-handle positive cases (glass_pos_all/src/*.pion)
    for case in glass_pos_cases:
        label = case["label"]
        exp_code, _, exp_substr = case["expected"].partition(":")
        suffix = f"glass_pos_all/src/{label}.pion"
        file_diags = [
            (idx, d) for idx, d in enumerate(err_diags)
            if str(d.get("file", "")).replace("\\", "/").endswith(suffix)
        ]
        matching = [
            (idx, d) for idx, d in file_diags
            if d.get("code") == exp_code and (not exp_substr or exp_substr in d.get("message", ""))
        ]
        assert len(matching) == 1 and len(file_diags) == 1, (
            f"{label}: expected 1 {exp_code} ({exp_substr!r}) in {suffix}, got {[d for _, d in file_diags]}"
        )
        for idx, _ in file_diags:
            matched_indices.add(idx)
        lines.append(f"[PASS] {label}: code={exp_code}")

    # 4. packages/glass partial-handle negative cases (glass_neg_all/ — zero errors of ANY kind)
    glass_neg_pkg_diags = [
        d for d in err_diags
        if "/glass_neg_all/" in str(d.get("file", "")).replace("\\", "/")
        or str(d.get("file", "")).replace("\\", "/").startswith("glass_neg_all/")
    ]
    assert len(glass_neg_pkg_diags) == 0, f"glass_neg_all: expected 0 errors, got {glass_neg_pkg_diags}"
    glass_neg_counts = {}
    for case in glass_neg_cases:
        label = case["label"]
        suffix = f"glass_neg_all/src/{label}.pion"
        cnt = sum(1 for c in closures if str(c.get("file", "")).replace("\\", "/").endswith(suffix))
        assert cnt >= 1, f"glass_neg_all: {suffix} had 0 analyzed closures (silently skipped?)"
        neg_diags = [d for d in err_diags if str(d.get("file", "")).replace("\\", "/").endswith(suffix)]
        assert len(neg_diags) == 0, f"glass_neg_all: {suffix} had unexpected errors: {neg_diags}"
        glass_neg_counts[label] = cnt
    lines.append(f"[PASS] glass_neg_all ({len(glass_neg_cases)} files): errors=0 per_file={glass_neg_counts}")

    # 5. packages/glass whitebox probes (packages/glass/src/zz_probe_*.pion)
    wb_neg_suffix = "packages/glass/src/zz_probe_neg_dragging_sig.pion"
    wb_pos_suffix = "packages/glass/src/zz_probe_pos_field_lo.pion"
    wb_neg_cnt = sum(1 for c in closures if str(c.get("file", "")).replace("\\", "/").endswith(wb_neg_suffix))
    assert wb_neg_cnt >= 1, f"glass_whitebox_all: {wb_neg_suffix} had 0 analyzed closures"
    wb_neg_diags = [d for d in err_diags if str(d.get("file", "")).replace("\\", "/").endswith(wb_neg_suffix)]
    assert len(wb_neg_diags) == 0, f"glass_whitebox_all: {wb_neg_suffix} had unexpected errors: {wb_neg_diags}"
    wb_pos_matches = [
        (idx, d) for idx, d in enumerate(err_diags)
        if str(d.get("file", "")).replace("\\", "/").endswith(wb_pos_suffix)
        and d.get("code") == "INVAR_E008_REACTIVE_MUT_CAPTURE"
        and "glass::DampedDrag" in d.get("message", "")
    ]
    assert len(wb_pos_matches) == 1, f"glass_whitebox_all: expected 1 E008 on {wb_pos_suffix}, got {err_diags}"
    for idx, _ in wb_pos_matches:
        matched_indices.add(idx)
    lines.append(f"[PASS] neg_e008_lm_dragging_sig: closures={wb_neg_cnt} errors=0")
    lines.append("[PASS] pos_e008_dd_field_lo: code=INVAR_E008_REACTIVE_MUT_CAPTURE")

    # 6. Exact total error count across the entire consolidated workspace (catches any stray
    #    reactive or non-reactive error such as E001..E005, E011..E013 in any package/manifest).
    expected_total = len(pos_cases) + len(glass_pos_cases) + 1
    assert len(err_diags) == expected_total, (
        f"all_ws: expected exactly {expected_total} errors (excluding glass-copy E001), got {len(err_diags)}: {err_diags}"
    )
    assert len(matched_indices) == len(err_diags), (
        f"all_ws: unmatched errors: {[d for i, d in enumerate(err_diags) if i not in matched_indices]}"
    )
    lines.append(f"[PASS] all_ws consolidated audit: closures_checked={ra.get('closures_checked')} errors={len(err_diags)}/{expected_total} typecheck=OK")
    return lines

def check_degraded(label, extra_args, mode, pionc_override=None, inproc=False):
    rc, data = run_audit(pos_pkg, extra_args, pionc_override=pionc_override, inproc=inproc)
    diags = data.get("diagnostics", [])
    codes = [d["code"] for d in diags if d.get("severity") == "error"]
    ra = data.get("reactive_audit", {})
    if mode == "degraded":
        assert rc == 0, f"{label}: expected rc=0, got {rc}: {diags}"
        assert data.get("ok") is True, f"{label}: expected ok=True"
        assert data.get("error_count") == 0, f"{label}: expected 0 errors, got {codes}"
        assert ra.get("ran") is False, f"{label}: expected reactive_audit.ran=False, got {ra}"
        assert isinstance(ra.get("reason"), str) and len(ra["reason"]) > 0, f"{label}: missing reason in {ra}"
    else:
        assert rc != 0, f"{label}: expected non-zero rc"
        assert data.get("ok") is False, f"{label}: expected ok=False"
        assert ra.get("ran") is False, f"{label}: expected reactive_audit.ran=False, got {ra}"
        assert mode in codes, f"{label}: expected {mode}, got {codes}"
    return [f"[PASS] {label}: ok={data.get('ok')} errors={data.get('error_count')} codes={codes} reactive={ra}"]

def check_analysis_failures():
    compiler = Path(tmp_dir, "analyze_stub")
    target = Path(tmp_dir, "multiple")
    target.mkdir()
    for name in ("a", "b"):
        (target / name).mkdir()
        (target / name / "pion.toml").touch()

    def run_stub(rc, output, args=()):
        compiler.write_text(
            "#!/bin/sh\n"
            'if [ "$1" = --help ]; then echo "query analyze"; exit 0; fi\n'
            f"echo '{output}'\nexit {rc}\n"
        )
        compiler.chmod(0o755)
        return run_audit(str(target), args, str(compiler), inproc=True)

    for rc, output, expected in (
        (2, "", "exit code 2"),
        (1, '{"code":"E_STD_NOT_FOUND"}', "E_STD_NOT_FOUND"),
        (2, '{"closures":[],"fns":[]}', "empty call graph"),
        (0, "bad json", "JSON object"),
        (0, '{"closures":[]}', "closures and fns"),
        (0, '{"fns":[]}', "closures and fns"),
        (0, '{"closures":null,"fns":[]}', "closures and fns"),
        (0, '{"ok":false,"closures":[],"fns":[]}', "empty call graph"),
    ):
        args = ["--require-reactive"] if output == "bad json" else []
        status, data = run_stub(rc, output, args)
        report = data["reactive_audit"]
        errors = [d for d in data["diagnostics"] if d["severity"] == "error"]
        assert status == 1 and not data["ok"] and data["error_count"] == 1, data
        assert [d["code"] for d in errors] == ["INVAR_E024_REACTIVE_AUDIT_FAILED"], data
        assert not report["ran"] and report["failed"] and expected in report["reason"], data
        assert errors[0]["file"] == str((target / "a").resolve()), data

    for output in ("unknown query kind: analyze", "usage: pionc query"):
        status, data = run_stub(1, output)
        report = data["reactive_audit"]
        assert status == 0 and not report["ran"] and not report.get("failed"), data

    status, data = run_stub(1, '{"ok":false,"diagnostics":[{}],"closures":[],"fns":[{"name":"f"}]}')
    report = data["reactive_audit"]
    assert status == 0 and report["ran"] and report["fns_checked"] == 1, data
    assert not report["analyze_ok"] and report["analyze_diagnostics"] == 2, data
    return ["[PASS] analysis failures, legacy queries and usable graphs with diagnostics"]


def copy_workspace_lock(pkg_dir):
    lock = os.path.join(root_dir, "pion.lock")
    if os.path.isfile(lock):
        shutil.copy2(lock, pkg_dir)


def check_worker_non_send_spawn_rejected():
    pkg_dir = os.path.join(tmp_dir, "worker_send_neg")
    os.makedirs(os.path.join(pkg_dir, "src"), exist_ok=True)
    with open(os.path.join(pkg_dir, "pion.toml"), "w", encoding="utf-8") as f:
        f.write(
            '[package]\nname = "worker_send_neg"\nversion = "0.1.0"\n\n'
            '[dependencies]\n'
            f'ui = {{ path = "{os.path.join(root_dir, "packages", "ui")}" }}\n'
        )
    copy_workspace_lock(pkg_dir)
    with open(os.path.join(pkg_dir, "src", "main.pion"), "w", encoding="utf-8") as f:
        f.write(
            'import "ui"\n\n'
            'pub fn bad_spawn(w : World) -> Unit {\n'
            '  let (_worker, ctx) : (ui::Worker[Array[Int], Int], ui::WorkerCtx[Array[Int], Int]) = ui::Worker::pair()\n'
            '  scope(w, fn(s : Scope) -> Unit {\n'
            '    spawn(s, fn() -> Unit { ignore(ctx.recv()) })\n'
            '  })\n'
            '}\n'
        )
    p = subprocess.run([os.environ["PIONC"], "check", "--json"], cwd=pkg_dir, capture_output=True, text=True)
    assert p.returncode != 0, f"worker_non_send_spawn_rejected: expected check failure, got rc=0: {p.stdout}"
    data = json.loads(p.stdout)
    codes = [d.get("code") for d in data.get("diagnostics", [])]
    assert "E_NOT_SEND" in codes, f"worker_non_send_spawn_rejected: expected E_NOT_SEND, got {codes}: {p.stdout}"
    return [f"[PASS] worker_non_send_spawn_rejected: codes={codes}"]

def check_e008_lookalike_signals_pkg():
    # A struct field spelled `signals::Signal[Int]` in an app whose `signals` dependency is a package of its
    # own (a mutable look-alike), next to the framework `view`: pionc names the two `signals__<hash>`, and the
    # closure's `.get()` resolves to the look-alike, so the capture must stay E008.
    ws = os.path.join(tmp_dir, "lookalike_signals")
    fake = os.path.join(ws, "fake_signals")
    app = os.path.join(ws, "app")
    os.makedirs(os.path.join(fake, "src"))
    os.makedirs(os.path.join(app, "src"))
    with open(os.path.join(fake, "pion.toml"), "w") as f:
        f.write('[package]\nname = "signals"\nversion = "0.1.0"\n')
    with open(os.path.join(fake, "src", "s.pion"), "w") as f:
        f.write("pub struct Signal[T] {\n  mut v : T\n}\n\npub fn Signal::get[T](self : Signal[T]) -> T {\n  self.v\n}\n")
    with open(os.path.join(app, "pion.toml"), "w") as f:
        f.write('[package]\nname = "app"\nversion = "0.1.0"\n\n[dependencies]\n'
                f'signals = {{ path = "../fake_signals" }}\nview = {{ path = "{os.path.join(root_dir, "packages", "view")}" }}\n')
    copy_workspace_lock(app)
    with open(os.path.join(app, "src", "m.pion"), "w") as f:
        f.write('import "signals"\nimport "view"\n\npub struct LookalikeModel {\n  s : signals::Signal[Int]\n}\n\n'
                'pub fn lookalike(root : view::View, k : LookalikeModel) -> Unit {\n'
                '  let _ = root.words(view::Live::By(fn() -> String { k.s.get().to_string() }), look=view::words_plain)\n}\n')
    # the same struct in a package that takes only the framework `signals` (no `view`) is clean
    pure = os.path.join(ws, "pure")
    os.makedirs(os.path.join(pure, "src"))
    with open(os.path.join(pure, "pion.toml"), "w") as f:
        f.write('[package]\nname = "pure"\nversion = "0.1.0"\n\n[dependencies]\n'
                f'signals = {{ path = "{os.path.join(root_dir, "packages", "signals")}" }}\n')
    copy_workspace_lock(pure)
    with open(os.path.join(pure, "src", "m.pion"), "w") as f:
        f.write('import "signals"\n\npub struct PureModel {\n  s : signals::Signal[Int]\n}\n\n'
                'pub fn pure_read(k : PureModel) -> signals::Computed[Int] {\n'
                '  signals::computed(fn(_prev : Option[Int]) -> Int { k.s.get() + 1 })\n}\n')
    prc, pdata = run_audit(pure, ["--require-reactive"])
    perr = [d for d in pdata.get("diagnostics", []) if d.get("severity") == "error"]
    assert pdata.get("reactive_audit", {}).get("ran") is True and pdata.get("reactive_audit", {}).get("closures_checked", 0) >= 1, (
        f"pure_signals: reactive audit did not check the closure: {pdata.get('reactive_audit')}"
    )
    assert prc == 0 and perr == [], f"pure_signals: expected 0 errors, got {perr}"
    rc, data = run_audit(app, ["--require-reactive"])
    ra = data.get("reactive_audit", {})
    assert ra.get("ran") is True, f"lookalike_signals: reactive audit did not run: {ra}"
    e008 = [d for d in data.get("diagnostics", []) if d.get("code") == "INVAR_E008_REACTIVE_MUT_CAPTURE"]
    assert rc != 0 and len(e008) == 1 and e008[0].get("line") == 9 and "LookalikeModel" in e008[0].get("message", ""), (
        f"lookalike_signals: expected 1 E008 at m.pion:9, got {data.get('diagnostics')}"
    )
    return ["[PASS] e008_pure_signals_pkg: errors=0", "[PASS] e008_lookalike_signals_pkg: code=INVAR_E008_REACTIVE_MUT_CAPTURE"]

def check_e008_self_root_workspace_signals():
    # The usual one-repository layout: the root pion.toml is both the app's [package] and the [workspace]
    # root, and its own `signals = { workspace = true }` inherits its own [workspace.dependencies] entry.
    # A struct read only through its `signals::Signal` field is clean; the same entry renaming `signals`
    # (`package = "mysig"`, a mutable look-alike) stays E008.
    signals_dir = os.path.join(root_dir, "packages", "signals")
    view_dir = os.path.join(root_dir, "packages", "view")

    def write_app(name, ws_signals):
        app = os.path.join(tmp_dir, name)
        os.makedirs(os.path.join(app, "src"))
        with open(os.path.join(app, "pion.toml"), "w") as f:
            f.write(f'[package]\nname = "{name}"\nversion = "0.1.0"\n\n[workspace]\nmembers = []\n\n'
                    f'[workspace.dependencies]\nsignals = {ws_signals}\n\n[dependencies]\n'
                    f'signals = {{ workspace = true }}\nview = {{ path = "{view_dir}" }}\n')
        copy_workspace_lock(app)
        with open(os.path.join(app, "src", "m.pion"), "w") as f:
            f.write('import "signals"\nimport "view"\n\npub struct RootWsModel {\n  s : signals::Signal[Int]\n}\n\n'
                    'pub fn root_ws(root : view::View, k : RootWsModel) -> Unit {\n'
                    '  let _ = root.words(view::Live::By(fn() -> String { k.s.get().to_string() }), look=view::words_plain)\n}\n')
        return app

    clean = write_app("self_root_ws", f'{{ path = "{signals_dir}" }}')
    renamed = write_app("self_root_ws_renamed", '{ path = "mysig", package = "mysig" }')
    os.makedirs(os.path.join(renamed, "mysig", "src"))
    with open(os.path.join(renamed, "mysig", "pion.toml"), "w") as f:
        f.write('[package]\nname = "mysig"\nversion = "0.1.0"\n')
    with open(os.path.join(renamed, "mysig", "src", "s.pion"), "w") as f:
        f.write("pub struct Signal[T] {\n  mut v : T\n}\n\npub fn Signal::get[T](self : Signal[T]) -> T {\n  self.v\n}\n")
    crc, cdata = run_audit(clean, ["--require-reactive"])
    cra = cdata.get("reactive_audit", {})
    cerr = [d for d in cdata.get("diagnostics", []) if d.get("severity") == "error"]
    assert cra.get("ran") is True and cra.get("closures_checked", 0) >= 1, (
        f"self_root_ws: reactive audit did not check the closure: {cra}"
    )
    assert crc == 0 and cerr == [], f"self_root_ws: expected 0 errors, got {cerr}"
    rc, data = run_audit(renamed, ["--require-reactive"])
    assert data.get("reactive_audit", {}).get("ran") is True, f"self_root_ws_renamed: reactive audit did not run: {data}"
    e008 = [d for d in data.get("diagnostics", []) if d.get("code") == "INVAR_E008_REACTIVE_MUT_CAPTURE"]
    assert rc != 0 and len(e008) == 1 and "RootWsModel" in e008[0].get("message", ""), (
        f"self_root_ws_renamed: expected 1 E008 on RootWsModel, got {data.get('diagnostics')}"
    )
    return ["[PASS] e008_self_root_workspace_signals: errors=0",
            "[PASS] e008_self_root_workspace_signals_renamed: code=INVAR_E008_REACTIVE_MUT_CAPTURE"]

def check_linux_vmhwm_header_parity():
    p1 = os.path.join(root_dir, "packages", "bench", "compat", "linux_vmhwm.h")
    p2 = os.path.join(root_dir, "packages", "bench_gpu", "compat", "linux_vmhwm.h")
    with open(p1, "rb") as f1, open(p2, "rb") as f2:
        b1, b2 = f1.read(), f2.read()
    assert b1 == b2, f"linux_vmhwm_header_parity: {p1} and {p2} diverged ({len(b1)} vs {len(b2)} bytes)"
    return [f"[PASS] linux_vmhwm_header_parity: identical ({len(b1)} bytes)"]

# Run the fast in-process audit matrix (analysis_failures + 4 degradation checks) on the main thread
# BEFORE spawning worker threads so os.environ / stdout / stderr redirection is 100% race-free.
# Keep all_ws (and the concurrent e008 subprocess checks) as real CLI subprocesses for entrypoint coverage.
def check_pionc_help_retry():
    responses = iter([(1, "", "transient failure", 1), (0, "  pionc query analyze\n", "", 1)])
    calls = []
    def fake_run(cmd, cwd=None, env=None, capture=True):
        calls.append(cmd)
        return next(responses)
    with patch.dict(os.environ, {"PIONC": pionc_bin}, clear=False), \
            patch.dict(cli["resolve_pionc"].__globals__, run_cmd=fake_run):
        info = cli["resolve_pionc"]()
        assert "supports_query_analyze" not in info, f"transient --help failure was cached: {info}"
        assert cli["_pionc_supports_query_analyze"](info) is True, "expected fallback --help probe to succeed"
    assert len(calls) == 2, f"expected 2 --help probes, got {len(calls)}"
    # Successful --help probe is memoized on info and skips a second subprocess call.
    calls.clear()
    def ok_legacy(cmd, cwd=None, env=None, capture=True):
        calls.append(cmd)
        return (0, "  pionc check\n", "", 1)
    with patch.dict(os.environ, {"PIONC": pionc_bin}, clear=False), \
            patch.dict(cli["resolve_pionc"].__globals__, run_cmd=ok_legacy):
        info = cli["resolve_pionc"]()
        assert info.get("supports_query_analyze") is False, info
        assert cli["_pionc_supports_query_analyze"](info) is False
    assert len(calls) == 1, f"expected memoized --help probe (1 call), got {len(calls)}"
    return ["[PASS] pionc_help_retry: transient failure not cached; rc=0 memoized"]

serial_tasks = [
    ("pionc_help_retry", check_pionc_help_retry),
    ("analysis_failures", check_analysis_failures),
    ("degrade_no_reactive_flag", lambda: check_degraded("degrade_no_reactive_flag", ["--no-reactive"], "degraded", inproc=True)),
    ("degrade_legacy_pionc", lambda: check_degraded("degrade_legacy_pionc", [], "degraded", pionc_override=fake_pionc, inproc=True)),
    ("require_reactive_no_reactive", lambda: check_degraded("require_reactive_no_reactive", ["--no-reactive", "--require-reactive"], "INVAR_E007_REACTIVE_AUDIT_SKIPPED", inproc=True)),
    ("require_reactive_legacy_pionc", lambda: check_degraded("require_reactive_legacy_pionc", ["--require-reactive"], "INVAR_E007_REACTIVE_AUDIT_SKIPPED", pionc_override=fake_pionc, inproc=True)),
]
failed = 0
for name, fn in serial_tasks:
    try:
        for line in fn():
            print(line)
    except Exception as e:
        print(f"[FAIL] {name}: {e}", file=sys.stderr)
        failed += 1

tasks = [
    ("all_ws", check_all_ws),
    ("linux_vmhwm_header_parity", check_linux_vmhwm_header_parity),
    ("worker_non_send_spawn_rejected", check_worker_non_send_spawn_rejected),
    ("e008_lookalike_signals_pkg", check_e008_lookalike_signals_pkg),
    ("e008_self_root_workspace_signals", check_e008_self_root_workspace_signals),
]

max_workers = max(1, min(4, os.cpu_count() or 4))
with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as ex:
    futs = [(name, ex.submit(fn)) for name, fn in tasks]
    for name, fut in futs:
        try:
            for line in fut.result():
                print(line)
        except Exception as e:
            print(f"[FAIL] {name}: {e}", file=sys.stderr)
            failed += 1
if failed:
    sys.exit(1)
PY

echo "=== ALL REACTIVE AUDIT TESTS PASSED ==="
