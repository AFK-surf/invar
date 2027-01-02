#!/usr/bin/env python3
"""Tests of `invar audit <app_dir>`'s downstream red lines: INVAR_E019..E022, the `.invar-audit-allowlist.json`
ratchet (INVAR_W007 for stale entries, INVAR_E023 for a broken file) and inline `invar-audit-allow:` waivers.

The rules run in process against `_run_downstream_redline_audit` (milliseconds each); three CLI runs, side by side,
cover the wiring: an external app, a copy of the Invar repository, and the repository itself at 0 errors/0 warnings.

Run: python3 scripts/test_audit_downstream.py
"""
import contextlib
import importlib.machinery
import importlib.util
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
INVAR_CLI = os.path.join(HERE, "invar")
# How the tests start it: test-invar-cli.sh hands them a wrapper that runs it from bytecode it keeps.
INVAR_RUN = os.environ.get("INVAR_RUN") or INVAR_CLI
CODES = (
    "INVAR_E019_LEGACY_BRIDGE_OR_PRIVATE_SYMBOL",
    "INVAR_E020_BYPASSED_NATIVE_GLUE",
    "INVAR_E021_DUPLICATE_PACKAGE_NAME",
    "INVAR_E022_WEB_ENV_PSEUDO_RPC",
    "INVAR_E023_INVALID_AUDIT_ALLOWLIST",
    "INVAR_W007_STALE_AUDIT_ALLOWLIST",
    "INVAR_W008_MANUAL_FIRST_LINE_OFFSET",
    "INVAR_W009_CHAR_COUNT_WIDTH_HEURISTIC",
    "INVAR_W010_EMPTY_TRACKS_NOOP",
    "INVAR_W011_FIRST_LINE_OVERRIDE",
)
E019, E020, E021, E022, E023, W007, W008, W009, W010, W011 = CODES


def _load_cli():
    loader = importlib.machinery.SourceFileLoader("invar_cli_under_test", INVAR_RUN)
    spec = importlib.util.spec_from_loader(loader.name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


CLI = _load_cli()


def redlines(diags):
    return sorted((x["code"], x["file"], x["line"], x["severity"]) for x in diags if x["code"] in CODES)


class App:
    """A throwaway downstream app: a root pion.toml and whatever files a test writes."""

    def __init__(self, td):
        self.root = os.path.join(td, "sample_app")
        self.write("pion.toml", '[package]\nname = "sample_app"\nversion = "0.1.0"\n')

    def path(self, rel):
        return os.path.join(self.root, *rel.split("/"))

    def write(self, rel, text):
        fp = self.path(rel)
        os.makedirs(os.path.dirname(fp), exist_ok=True)
        with open(fp, "w", encoding="utf-8") as f:
            f.write(text)

    def allow(self, entries, version=1):
        self.write(".invar-audit-allowlist.json", json.dumps({"version": version, "entries": entries}, indent=2))

    def audit(self, layout_only=False):
        diags = []

        def add(code, severity, file_path, line, message, fixit):
            diags.append({"code": code, "severity": severity, "file": file_path, "line": line,
                          "message": message, "fixit": fixit})

        CLI._run_downstream_redline_audit(self.root, add, layout_only=layout_only)
        return diags


class DownstreamRedlines(unittest.TestCase):
    def setUp(self):
        self._td = tempfile.TemporaryDirectory()
        self.app = App(self._td.name)

    def tearDown(self):
        self._td.cleanup()

    def only(self, code):
        d = self.app.audit()
        return sorted((f, ln) for c, f, ln, _ in redlines(d) if c == code), d

    def test_literal_filter(self):
        self.app.write("native/public.h", "void WinHttpOpen();\n")
        self.app.write("native/safe.c", "winhttpopen(); MOONBIT_INCREF(); MB_POST();\n")
        self.app.write("src/safe.pion", 'let value = ui::ENV("__key")\n')
        with mock.patch.object(CLI, "_blank_source", side_effect=AssertionError("no candidate")):
            self.assertEqual(self.app.audit(), [])

        # One candidate per file. A second rule must not hide a missing literal.
        hits = []

        def case(path, text, code):
            self.app.write(path, text)
            hits.append((code, path, 1, "error"))

        case("native/import.h", '#import /* gap */ "sub/moonbit.h"', E019)
        for name in (*CLI._E019_PRIVATE, "moonbit_incref", "moonbit_decref", "pion_mb_bytes_len", "pion_mb_string_x"):
            case(f"src/{name}.pion", f'extern "C" fn f() -> Unit = "{name}"', E019)
        for name in CLI._E020_FIX:
            case(f"native/{name}.m", f"/* prefix */{name}();", E020)
        case("src/lookup.pion", 'ui::env(/* a /* b */ c */\n"__q")', E022)
        case("web/value.ts", 'hostapi::env( /* comment */ "__q")', E022)
        self.assertEqual(redlines(self.app.audit()), sorted(hits))

    def test_layout_and_native_filters_are_independent(self):
        # A file can be a candidate for neither family, either one, or both.
        row = "<Row align={.FirstLine}><Box lined_up={Some(.Start)} /></Row>"
        self.app.write("src/layout.pion", row)
        with mock.patch.object(CLI, "_blank_source", side_effect=AssertionError("no native candidate")):
            self.assertEqual(self.only(W011)[0], [("src/layout.pion", 1)])
        self.app.write("src/layout.pion", row + '\nui::env("__key")')
        self.assertEqual(redlines(self.app.audit()), sorted([
            (W011, "src/layout.pion", 1, "warning"), (E022, "src/layout.pion", 2, "error")]))
        self.assertEqual(redlines(self.app.audit(layout_only=True)), [(W011, "src/layout.pion", 1, "warning")])

    def test_first_line_builder(self):
        self.app.write("src/a.pion", """fn make(r : view::View) {
  r.row(true).gap(6.0)
   .lines_up_first_line(view::Live::Is(true))
  r.show(fn() { ready() }, fn(slot : view::View) -> Unit {
    slot.lined_up(Some(view::Along::Start))
  })
  headless::button(r, label, fn(_) { act() }, fn(b : view::View, state : headless::Button) {
    b.width(28.0)
     .lined_up(/* deliberate */ Some(.End))
    b.lines_up(Some(Along::End))
  })
  r.box(fn(c) { c.lined_up(.Is(Some(.Start))) })
  let c = r.box(fn(_) {})
  c.lined_up(Some(.End))
  r.box(fn(_) {}).lined_up(Some(.Start))
  r.lines_up(Some(.Start))
  r.box(fn(c) { c.lined_up(Some(.End)) })
}""")
        expected = [("src/a.pion", i) for i in (5, 9, 10, 12, 14, 15, 16)]
        hits, diags = self.only(W011)
        self.assertEqual(hits, expected)
        self.assertTrue(all(d["severity"] == "warning" for d in diags))
        for d in diags:
            self.assertIn("<ui::Row align={.FirstLine}>", d["message"])
            self.assertIn(".lines_up_first_line(true)", d["message"])
            self.assertIn("Start/End", d["fixit"])
        self.assertIn("lined_up", diags[0]["fixit"])
        self.assertIn("inner .lines_up", diags[2]["fixit"])
        self.assertIn("later .lines_up", diags[-1]["fixit"])

    def test_first_line_control_content_and_siblings(self):
        self.app.write("src/press.pion", """fn make(row : view::View) {
  row.lines_up_first_line(true)
  row.box(fn(b) {
    b.row(true).lines_up(Some(view::Along::Start)).on_press(fn() { act() })
  })
  row.box(fn(b) {
    b.row(true).on_press(fn() { act() })
    b.lines_up(Some(.End))
  })
  row.box(fn(col) {
    col.lines_up(Some(.End))
    col.box(fn(col) { col.on_press(fn() { act() }) })
  })
  let btn = headless::button(row, label, action, fn(v, state) { make(v) })
  btn.lined_up(Some(.Start))
  <Box in={row} lined_up={Some(.End)} />
}
#|<Row align={.FirstLine}><Box lined_up={Some(.Start)} /></Row>
""")
        self.assertEqual(self.only(W011)[0], [("src/press.pion", i) for i in (4, 8, 15, 16)])

    def test_first_line_jsx(self):
        self.app.write("src/list.pion", """<ui::Row align={.FirstLine}>
  <ui::Box lined_up={Some(.Start)} />
  <Box ref_view={fn(b) { if a() { f(b) } }} />
  if ready() {
    <><Box lined_up={view::Live::Is(Some(view::Along::End))} /></>
  }
  <ui::Box row align={view::RowAlign::FirstLine}>
    <Box
      lined_up={Some(Along::Start)}
    />
  </ui::Box>
  <Other><Box lined_up={Some(.End)} /></Other>
  <Box in={another} lined_up={Some(.Start)} />
</ui::Row>
<Box row align={.FirstLine}><Button lined_up={Some(.End)} /></Box>
""")
        self.assertEqual(self.only(W011)[0], [("src/list.pion", i) for i in (2, 5, 9, 15)])

    def test_first_line_static_builder(self):
        self.app.write("src/rows.pion", """r.align_items(.FirstLine)
r.box(fn(c) { c.lined_up(Some(.Start)) })
r.align_items(view::RowAlign::BlockMiddle(2))
r.box(fn(c) { c.lined_up(Some(.End)) })
r.align_items(view::RowAlign::FirstLine).align_items(.End)
r.align_items(.FirstLine).align_items(view::RowAlign::Place(.Start))
r.align_items(.FirstLine).align_items(.Place(.End))
r.align_items(.FirstLine).align_items(.Place(.Middle))
""")
        self.assertEqual(self.only(W011)[0], [("src/rows.pion", i) for i in (2, 5, 6, 7)])

    def test_first_line_scope(self):
        self.app.write("src/ok.pion", """fn a(r : view::View) {
  let text = "r.lines_up_first_line(true)"
  /* nested /* comment */ r.lines_up_first_line(true) */
  r.box(fn(c) { c.lined_up(Some(.End)) })
  r.lines_up_first_line(false)
  r.box(fn(c) { c.lined_up(Some(.End)) })
  r.lines_up_first_line(true).lined_up(Some(.Start))
  other.box(fn(c) { c.lined_up(Some(.Start)) })
  r.box(fn(c) {
    c.lines_up(Some(.End))
    c.box(fn(g) { g.lined_up(Some(.Start)) })
    c.lined_up(Some(.Middle))
    if x { let c = other() ; c.lined_up(Some(.Start)) }
  })
  r.lines_up_baseline(true)
  r.box(fn(c) { c.lined_up(Some(.End)) })
}
fn b(r : view::View) { r.box(fn(c) { c.lined_up(Some(.Start)) }) }
<Row align={.Middle}><Box lined_up={Some(.Start)} /></Row>
<Row align={.Baseline}><Box lined_up={Some(.End)} /></Row>
<Box align={.Start}><Box lined_up={Some(.Start)} /></Box>
<ui::Row align={.FirstLine}><Box lined_up={None} /><Box lined_up={Some(.Middle)} /></ui::Row>
<ui::Row align={.FirstLine} />
<ui::Box lined_up={Some(.End)} />
""")
        self.app.write("src/bad_test.pion", "<Row align={.FirstLine}><Box lined_up={Some(.End)} /></Row>")
        self.assertEqual(self.only(W011)[0], [])

    def test_first_line_checkout_and_allowlist(self):
        self.app.write("src/a.pion", """<Row align={.FirstLine}>
  <Box lined_up={Some(.Start)} />
  <Box lined_up={Some(.End)} /> // invar-audit-allow: INVAR_W011_FIRST_LINE_OVERRIDE
</Row>""")
        hits = []
        CLI._run_downstream_redline_audit(self.app.root, lambda *d: hits.append(d[:4]), layout_only=True)
        self.assertEqual(hits, [(W011, "warning", "src/a.pion", 2)])
        self.app.allow([{"code": W011, "path": "src/a.pion", "symbol": "lined_up", "reason": "intentional"}])
        self.assertEqual(self.app.audit(), [])

    def test_first_line_builder_return_and_alias(self):
        self.app.write("src/row.pion", """fn make(r : view::View) {
  r.lines_up_first_line(true)
  headless::button(r, label, action, fn(v, state) {}).lined_up(Some(.End))
  let child = r.box(fn(_) {})
  child.row(true).on_press(do_it)
  child.lines_up(Some(.Start))
  r.align_items(.End)
  r.box(fn(c) { c.lined_up(Some(.Start)) })
}""")
        self.assertEqual(self.only(W011)[0], [("src/row.pion", i) for i in (3, 6, 7)])

    def test_first_line_slot_result_is_not_the_parent(self):
        for method in ("show", "pick", "each", "each_of", "boundary"):
            with self.subTest(method=method):
                self.app.write("src/slot.pion", """fn row(r : view::View) {
  r.lines_up_first_line(true)
  r.%s(make, fn(slot) { make(slot) }).lines_up(Some(.Start))
  r.box(fn(c) { c.lined_up(Some(.End)) })
}""" % method)
                self.assertEqual(self.only(W011)[0], [("src/slot.pion", 4)])

    def test_first_line_clickable_columns_align_horizontally(self):
        self.app.write("src/card.pion", """r.lines_up_first_line(true)
r.box(fn(c) { c.lines_up(Some(.Start)).on_press(open) })
r.box(fn(c) { c.on_press(open).row(false).lines_up(Some(.End)) })
r.box(fn(c) { c.row(true).on_press(open).lines_up(Some(.End)) })
r.box(fn(c) { c.on_press(open).lined_up(Some(.Start)) })
r.box(fn(c) { c.row(true).lines_up(Some(.Start)) })
headless::button(r, label, open, fn(c, state) { c.lines_up(Some(.Start)) })
""")
        self.assertEqual(self.only(W011)[0], [("src/card.pion", n) for n in (4, 5, 7)])

    def test_first_line_show_contents_passes_through(self):
        self.app.write("src/show.pion", """<ui::Row align={.FirstLine}>
  <Show contents><Box lined_up={Some(.Start)} /></Show>
  <ui::Show when={ready} contents={true}>
    <Show contents><Button lined_up={Some(.End)} /></Show>
    <Box in={another} lined_up={Some(.End)} />
  </ui::Show>
  <Show contents={false}><Box lined_up={Some(.End)} /></Show>
  <Show><Box lined_up={Some(.End)} /></Show>
  <ui::Show in={other} contents><Box lined_up={Some(.Start)} /></ui::Show>
</ui::Row>
""")
        self.assertEqual(self.only(W011)[0], [("src/show.pion", 2), ("src/show.pion", 4)])

    def test_first_line_on_returned_row_and_replaced_alignment(self):
        self.app.write("src/chain.pion", """let row : view::View = root.box(make).row(true).lines_up_first_line(true)
row.box(fn(c) { c.lined_up(Some(.Start)) })
row.align_items(.BlockMiddle(2))
row.box(fn(c) { c.lined_up(Some(.End)) })
row.lines_up_first_line(true)
row.center()
row.box(fn(c) { c.lined_up(Some(.Start)) })
root.box(fn(c) { c.lined_up(Some(.Start)) })
""")
        self.assertEqual(self.only(W011)[0], [("src/chain.pion", 2)])

    def test_first_line_typed_child(self):
        self.app.write("src/typed.pion", """r.lines_up_first_line(true)
let c : view::View = r.box(make)
c.lined_up(Some(.End))
let mut d : View = r.show(ready, make)
d.lined_up(Some(.Start))
let e : view::View = other.box(make)
e.lined_up(Some(.End))
""")
        self.assertEqual(self.only(W011)[0], [("src/typed.pion", 3), ("src/typed.pion", 5)])

    def test_first_line_in_jsx_attribute_closure(self):
        self.app.write("src/attrs.pion", """<Card body={fn(r) {
  r.row(true).lines_up_first_line(true)
  r.box(fn(c) { c.lined_up(Some(.Start)) })
  <Row align={.FirstLine}><Box lined_up={Some(.End)} /></Row>
}} />
r.box(fn(c) { c.lined_up(Some(.End)) })
""")
        self.assertEqual(self.only(W011)[0], [("src/attrs.pion", 3), ("src/attrs.pion", 4)])

    def test_first_line_let_press_after_alignment(self):
        self.app.write("src/order.pion", """r.lines_up_first_line(true)
let c = r.box(make)
c.row(true).lines_up(Some(.End))
c.on_press(open)
let d = r.box(make)
d.row(true).lines_up(Some(.Start))
if active { let d = other.box(make) ; d.on_press(open) }
let col = r.box(make)
col.lines_up(Some(.End))
col.on_press(open)
""")
        self.assertEqual(self.only(W011)[0], [("src/order.pion", 3)])

    def test_e019_legacy_bridge_and_private_symbols(self):
        self.app.write("native/glue.c", "\n".join([
            '#include "moonbit.h"',                               # 1 hit
            "#include <moonbit.h>",                               # 2 hit
            "// #include \"moonbit.h\"",                          # 3 comment
            "extern const char *mb_win_data_root(void);",         # 4 hit
            "void f(void *p) { moonbit_decref(p); }",             # 5 hit
            'static const char *s = "mb_post moonbit_incref";',   # 6 string
            "/* mb_app_call(1); */",                              # 7 comment
            "int g(void *b) { return pion_mb_bytes_len(b); }",    # 8 hit
            "void h(void *s) { pion_mb_string_to_utf8(s); }",     # 9 hit
            "void mb_postal(void);",                              # 10 other word
            '#include "compat/moonbit.h"',                        # 11 hit
            '/* x */ #include "moonbit.h"',                       # 12 hit
            '#include /* x */ "moonbit.h"',                       # 13 hit
            '#  import <legacy\\moonbit.h>',                      # 14 hit
            '#include "notmoonbit.h"',                            # 15 other header
            "",
        ]))
        self.app.write("native/bridge.h", "void mb_host_request_frame(void);\n")
        self.app.write("Sources/Host.swift", "let r = mb_render_device() // mb_post\n")
        self.app.write("src/ffi.pion", '// mb_post\nextern "C" fn mb_post(x : Int) -> Unit\n')
        got, d = self.only(E019)
        g = "native/glue.c"
        self.assertEqual(got, sorted([
            (g, 1), (g, 2), (g, 4), (g, 5), (g, 8), (g, 9), (g, 11), (g, 12), (g, 13), (g, 14),
            ("native/bridge.h", 1), ("Sources/Host.swift", 1), ("src/ffi.pion", 2),
        ]))
        # the exact word is both what the message says and what the allowlist names
        self.app.allow([{"code": E019, "path": g, "symbol": "pion_mb_string_to_utf8", "reason": "r"}])
        got, d = self.only(E019)
        self.assertNotIn((g, 9), got)
        self.assertEqual([x for x in redlines(d) if x[0] == W007], [])

    def test_lexers_per_language(self):
        self.app.write("native/sep.cpp", "int x = 1'000'000; char c = 'a';\nvoid f() { mb_post(); }\n")
        self.app.write("native/hex.c", "int y = 0xFF'FF; mb_app_call();\n")
        self.app.write("native/Host.cs", "\n".join([
            'var s = @"C:\\dir\\ "" mb_post "" end";',   # 1 verbatim: `\` no escape, `""` a quote
            'var t = @"line',                          # 2 verbatim over lines
            'mb_post',                                 # 3 still the string
            '";',                                      # 4
            'var r = """',                             # 5 raw string
            'mb_post "quoted"',                        # 6
            '""";',                                    # 7
            "mb_app_call();",                          # 8 hit
            "",
        ]))
        self.app.write("Sources/Host.swift", "\n".join([
            "/* outer /* inner */ mb_post() still a comment */",   # 1
            'let s = """',                                         # 2
            "mb_post() in a string",                              # 3
            '"""',                                                 # 4
            "let n = 1_000; let q = \"it's\"; mb_render_context()",  # 5 hit
            "",
        ]))
        got, _ = self.only(E019)
        self.assertEqual(got, sorted([
            ("native/sep.cpp", 2), ("native/hex.c", 1), ("native/Host.cs", 8), ("Sources/Host.swift", 5),
        ]))

    def test_e020_bypassed_native_glue(self):
        self.app.write("native/net.c", "\n".join([
            'HINTERNET s = WinHttpOpen(L"x", 0, 0, 0, 0);',          # 1 HTTP
            "HANDLE p = CreateNamedPipeW(name, 0, 0, 1, 0, 0, 0, 0);",  # 2 IPC
            "sqlite3_open_v2(path, &db, 0, 0);",                       # 3 SQLite
            "CryptProtectData(&in, 0, 0, 0, 0, 0, &out);",             # 4 keyring
            "// WinHttpOpen(...) and SSL_new(ctx) in a comment",       # 5 comment
            'const char *m = "sqlite3_open SecItemAdd";',              # 6 string
            "/* CreateNamedPipeA */ int sqlite3_open_count = 0;",      # 7 comment, other word
            "",
        ]))
        self.app.write("native/keys.m", "OSStatus st = SecItemAdd((CFDictionaryRef)q, NULL);\n")
        self.app.write("Sources/Net.swift", "let session = NSURLSession.shared\n")
        self.app.write("native/only_decl.h", "int sqlite3_open(const char *, void **);\n")  # headers are E019 only
        got, d = self.only(E020)
        self.assertEqual(got, sorted([
            ("native/net.c", 1), ("native/net.c", 2), ("native/net.c", 3), ("native/net.c", 4),
            ("native/keys.m", 1), ("Sources/Net.swift", 1),
        ]))
        fixits = {x["line"]: x["fixit"] for x in d if x["code"] == E020 and x["file"] == "native/net.c"}
        self.assertIn("std/http", fixits[1])
        self.assertIn("std/dial", fixits[2])
        self.assertIn("pion-native/sqlite", fixits[3])
        self.assertIn("pion-native/keyring", fixits[4])

    def test_e021_duplicate_package_name(self):
        self.app.write("pion.toml", "\n".join([
            "[workspace]",
            'members = ["packages/a", "packages/b", "packages/c"]',
            "",
            "[workspace.dependencies]",
            'acme_json = { git = "https://github.com/acme/pkgs.git", subdir = "json" }',  # 5
            "",
        ]))
        self.app.write("packages/a/pion.toml", "\n".join([
            '[package]\nname = "a"\nversion = "0.1.0"',
            "[dependencies]",
            "acme_json = { git = 'git@github.com:acme/pkgs', subdir = \"json/\" }  # same source",  # 5
            'shared = { path = "../shared" }',                                                       # 6
            "",
        ]))
        self.app.write("packages/b/pion.toml", "\n".join([
            '[package]\nname = "b"\nversion = "0.1.0"',
            "[dev-dependencies]",
            'json = { git = "https://github.com/acme/other", subdir = "json", package = "acme_json" }',  # 5
            "[dependencies.shared]",                                                                     # 6
            'path = "../../packages/shared"',
            "",
        ]))
        self.app.write("packages/c/pion.toml", "\n".join([
            '[package]\nname = "c"\nversion = "0.1.0"',
            "[dependencies]",
            "acme_json = { workspace = true }",
            "acme_json.workspace = true",
            "",
        ]))
        got, d = self.only(E021)
        self.assertEqual(got, sorted([("pion.toml", 5), ("packages/a/pion.toml", 5), ("packages/b/pion.toml", 5)]))
        msg = [x["message"] for x in d if x["code"] == E021][0]
        self.assertIn("https://github.com/acme/other", msg)
        self.assertIn("https://github.com/acme/pkgs subdir json", msg)

    def test_e021_every_pion_toml_and_toml_forms(self):
        # a workspace naming one member: the apps outside it are the app's too
        self.app.write("pion.toml", '[workspace]\nmembers = ["packages/core"]\n')
        self.app.write("packages/core/pion.toml", "\n".join([
            '[package]\nname = "core"',
            "[dependencies]",
            'acme_http.git = "https://github.com/acme/net"',   # 4 dotted keys
            "acme_http.subdir = 'http'",
            'acme_tls = { git = "https://github.com/acme/net", tag = "v{1", subdir = "tls" }',  # 6 `{` in a string
            'acme_dial = { git = "https://github.com/acme/d\\u0069al" }',   # 7 an escape: .../dial
            "",
        ]))
        self.app.write("apps/desktop/pion.toml", "\n".join([
            '[package]\nname = "desktop"',
            "[dependencies]",
            'acme_http = { git = "https://github.com/acme/fork", subdir = "http" }',  # 4
            'acme_tls = { git = "https://github.com/acme/net", subdir = "tls" }',     # 5 same source
            "",
        ]))
        self.app.write("apps/web/pion.toml", "\n".join([
            '[package]\nname = "web"',
            "[dependencies]",
            'acme_dial = { git = "https://github.com/acme/dial" }',  # same source
            "",
        ]))
        # a link that leads out of the app is not the app's
        outside = os.path.join(self._td.name, "elsewhere")
        os.makedirs(outside)
        with open(os.path.join(outside, "pion.toml"), "w") as f:
            f.write('[dependencies]\nacme_tls = { git = "https://github.com/acme/other" }\n')
        os.makedirs(self.app.path("apps/linked"))
        os.symlink(os.path.join(outside, "pion.toml"), self.app.path("apps/linked/pion.toml"))
        got, _ = self.only(E021)
        self.assertEqual(got, sorted([("packages/core/pion.toml", 4), ("apps/desktop/pion.toml", 4)]))

    def test_e021_same_source_is_fine(self):
        self.app.write("pion.toml", '[workspace]\nmembers = ["packages/a", "packages/b"]\n')
        for p in ("a", "b"):
            self.app.write(f"packages/{p}/pion.toml", "\n".join([
                f'[package]\nname = "{p}"\nversion = "0.1.0"',
                "[dependencies]",
                'acme_json = { git = "https://github.com/acme/pkgs", subdir = "json", rev = "%s" }' % p,
                "",
            ]))
        got, _ = self.only(E021)
        self.assertEqual(got, [])

    def test_e022_web_env_pseudo_rpc(self):
        self.app.write("src/page.pion", "\n".join([
            'let path = ui::env("__pathname")',      # 1 hit
            'let home = ui::env("HOME")',            # 2 fine
            '// hostapi::env("__title")',            # 3 comment
            'let t = hostapi::env( "__title")',      # 4 hit
            "let u = ui::env(",                      # 5 hit, over lines
            '  "__search"',
            ")",
            "",
        ]))
        self.app.write("web/glue.js", "\n".join([
            'const q = `ui::env("__search")`;',     # 1 hit
            '// ui::env("__a")',                    # 2 comment
            '/* hostapi::env("__b") */',            # 3 comment
            'const s = "// keep"; ui::env("__q");',  # 4 hit: `//` in a string starts no comment
            "",
        ]))
        self.app.write("web/index.html", '<!-- ui::env("__a") -->\n<script>ui::env("__hash")</script>\n')
        got, _ = self.only(E022)
        self.assertEqual(got, sorted([
            ("src/page.pion", 1), ("src/page.pion", 4), ("src/page.pion", 5), ("web/glue.js", 1), ("web/glue.js", 4),
            ("web/index.html", 2),
        ]))

    def test_build_output_and_nested_checkouts_are_not_the_apps(self):
        for d in ("build", "target", "node_modules", "dist", "_build", ".pion"):
            self.app.write(f"{d}/x.c", "void f(void) { mb_post(); }\n")
        self.app.write("third_party/vendored/.git", "gitdir: ../../.git/modules/vendored\n")
        self.app.write("third_party/vendored/net.c", "void f(void) { WinHttpOpen(0, 0, 0, 0, 0); }\n")
        self.app.write("third_party/vendored/pion.toml", '[dependencies]\nx = { path = "a" }\n')
        self.app.write("pion.toml", '[package]\nname = "sample_app"\n[dependencies]\nx = { path = "b" }\n')
        self.app.write("invar/scripts/invar", "")
        self.app.write("invar/packages/host/native/apple_net.m", "NSURLSession *s;\n")
        self.assertEqual(redlines(self.app.audit()), [])

    def test_layout_warnings_and_waivers(self):
        path = "src/row.pion"
        cases = [
            (W008, "margin", "v.margin(fn() { (0.0, (line - d) / 2.0, gap, 0.0) })"),
            (W008, "offset", "v.offset((0.0, (theme::style_line_of(v, style) - icon) / 2))"),
            (W009, "text", "let w = text.length().to_double() * st.size() * k * 0.62"),
            (W010, "tracks", "v.tracks(fn() { [] }, room, share)"),
        ]
        self.app.write(path, "\n".join(expr for _, _, expr in cases))
        self.assertEqual(redlines(self.app.audit()), sorted(
            (code, path, i, "warning") for i, (code, _, _) in enumerate(cases, 1)))
        self.app.allow([dict(code=c, path=path, symbol=s, reason="test") for c, s, _ in cases])
        self.assertEqual(self.app.audit(), [])
        self.app.allow([])
        self.app.write(path, "\n".join(f"{expr} // invar-audit-allow: {c}" for c, _, expr in cases))
        self.assertEqual(self.app.audit(), [])

    def test_layout_only_stale_entries(self):
        self.app.allow([dict(code=c, path="src/page.pion", symbol="unused", reason="test")
                        for c in (E019, E020, E021, E022, W008, W009, W010)])
        stale = self.app.audit(layout_only=True)
        self.assertEqual([d["code"] for d in stale], [W007] * 3)
        for d, code in zip(stale, (W008, W009, W010)):
            self.assertIn(code, d["message"])
        self.assertEqual([d["code"] for d in self.app.audit()], [W007] * 7)

    def test_layout_boundaries(self):
        self.app.write("src/page.pion", "\n".join([
            "v.margin(fn() {", "  let top = (line() - d) / 2.0", "  (0, top, 0, 0) })",
            "x.length() * px * 0.5", "y.length() * px * 0.650",
            "v.offset((0, (height - icon) / 2))", "let outside = (line - d) / 2",
            "x.length() * px * 0.651", "n.length() * px * 0.49",
            "v.tracks(fn() { rows }, room, share)", "// v.tracks(fn() { [] })",
            'let sample = "v.margin((line - h) / 2)"',
            "let measure = table.tracks(fn() { [] }, room, share)", "(measure.of)([cells])",
        ]))
        self.assertEqual(redlines(self.app.audit()), [
            (W008, "src/page.pion", 2, "warning"),
            (W009, "src/page.pion", 4, "warning"),
            (W009, "src/page.pion", 5, "warning"),
        ])

    def test_inline_allow(self):
        self.app.write("native/net.c", "\n".join([
            "sqlite3_open(p, &db); // invar-audit-allow: INVAR_E020_BYPASSED_NATIVE_GLUE",
            "sqlite3_open(p, &db); // invar-audit-allow: INVAR_E019_LEGACY_BRIDGE_OR_PRIVATE_SYMBOL",
            "sqlite3_open(p, &db); // invar-audit-allow: INVAR_E019, INVAR_E020",
            "sqlite3_open(p, &db); // invar-audit-allow: INVAR_E02",
            "",
        ]))
        got, _ = self.only(E020)
        self.assertEqual(got, [("native/net.c", 2), ("native/net.c", 4)])

    def test_allowlist_ratchet(self):
        self.app.write("native/legacy.c", 'void f(void) { WinHttpOpen(0, 0, 0, 0, 0); }\n')
        self.app.write("native/new.c", 'void g(void) { WinHttpOpen(0, 0, 0, 0, 0); }\n')
        self.app.write("src/page.pion", 'let p = ui::env("__pathname")\n')
        keep = [
            {"code": E020, "path": "./native\\legacy.c", "symbol": "WinHttpOpen", "reason": "migrating to std/http"},
            {"code": E022, "path": "src/page.pion", "symbol": "__pathname", "reason": "until webpage lands"},
        ]
        self.app.allow(keep + [{"code": E020, "path": "native/gone.c", "symbol": "SSL_new", "reason": "removed"}])
        self.assertEqual(redlines(self.app.audit()), sorted([
            (E020, "native/new.c", 1, "error"),
            (W007, ".invar-audit-allowlist.json", 1, "warning"),
        ]))
        # with the new hit gone and the stale entry deleted the app passes
        os.remove(self.app.path("native/new.c"))
        self.app.allow(keep)
        self.assertEqual(redlines(self.app.audit()), [])

    def test_broken_allowlist_fails_closed(self):
        self.app.write("native/legacy.c", 'void f(void) { WinHttpOpen(0, 0, 0, 0, 0); }\n')
        good = {"code": E020, "path": "native/legacy.c", "symbol": "WinHttpOpen", "reason": "migrating"}
        want = sorted([(E020, "native/legacy.c", 1, "error"), (E023, ".invar-audit-allowlist.json", 1, "error")])
        broken = [
            '{"version": 1, "entries": [',                                    # not JSON
            json.dumps({"version": 2, "entries": [good]}),                     # wrong version
            json.dumps({"version": True, "entries": [good]}),                  # not an integer
            json.dumps({"version": 1.0, "entries": [good]}),
            json.dumps({"version": 1, "entries": {}}),                         # entries not a list
            json.dumps({"version": 1, "entries": [dict(good, reason="")]}),    # empty reason
            json.dumps({"version": 1, "entries": [dict(good, code="INVAR_E001_HAND_ROLLED_GLASS")]}),
            json.dumps({"version": 1, "entries": [good, dict(good, path="./native/legacy.c")]}),  # repeated
            json.dumps({"version": 1, "entries": [dict(good, extra=1)]}),      # unknown key
            json.dumps({"version": 1, "entries": [dict(good, path="/abs/native/legacy.c")]}),
            json.dumps({"version": 1, "entries": [dict(good, path="../sample_app/native/legacy.c")]}),
            json.dumps({"version": 1, "entries": [dict(good, path=".")]}),
            json.dumps({"version": 1, "entries": [dict(good, symbol=" WinHttpOpen")]}),
        ]
        fp = self.app.path(".invar-audit-allowlist.json")
        for text in broken:
            with self.subTest(text=text):
                self.app.write(".invar-audit-allowlist.json", text)
                self.assertEqual(redlines(self.app.audit()), want)
        os.remove(fp)
        for make in (lambda: os.mkdir(fp), lambda: os.symlink(fp + ".missing", fp)):
            with self.subTest(make=make):
                make()
                self.assertEqual(redlines(self.app.audit()), want)
                (os.rmdir if os.path.isdir(fp) and not os.path.islink(fp) else os.remove)(fp)


class GlassGate(unittest.TestCase):
    """INVAR_W006: the `lg::assert_no_nested_glass` gate is asked of apps that may render Liquid Glass only,
    judged fail-closed from every pion.toml and non-test source under the app."""

    def setUp(self):
        self._td = tempfile.TemporaryDirectory()
        self.app = App(self._td.name)

    def tearDown(self):
        self._td.cleanup()

    def uses(self):
        return CLI._app_uses_glass(self.app.root)

    def write_pkg(self, name, deps=""):
        """A package beside the app (outside its own files), reached only through a `path` dependency."""
        d = os.path.join(self._td.name, name)
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "pion.toml"), "w") as f:
            f.write(f'[package]\nname = "{name}"\nversion = "0.1.0"\n\n[dependencies]\n{deps}')

    def test_transitive_path_dependencies(self):
        # desk -> wrapped -> lg, wrapped beside the app: followed through its manifest
        self.app.write("pion.toml", '[package]\nname = "desk"\n\n[dependencies]\nwrapped = { path = "../wrapped" }\n')
        self.write_pkg("wrapped", 'lg = { path = "../lg_somewhere" }\n')
        self.assertTrue(self.uses())
        # a cycle without glass ends, and is clean
        self.write_pkg("wrapped", 'cyc = { path = "../cyc" }\n')
        self.write_pkg("cyc", 'wrapped = { path = "../wrapped" }\n')
        self.assertFalse(self.uses())
        # a path that leads nowhere, or a dependency that cannot be followed, counts as glass
        self.write_pkg("cyc", 'gone = { path = "../nowhere" }\n')
        self.assertTrue(self.uses())
        self.write_pkg("cyc", 'ext = { git = "https://example.com/other.git", rev = "abc" }\n')
        self.assertTrue(self.uses())
        # without pionc no git dependency can be followed, whatever the repository is called
        self.write_pkg("cyc", 'ui = { git = "https://example.com/invar.git", rev = "abc", subdir = "packages/ui" }\n')
        self.assertTrue(self.uses())
        # a package of this Invar checkout by path is decided by its own graph
        self.write_pkg("cyc", f'view = {{ path = "{os.path.join(CLI.INVAR_ROOT, "packages", "view")}" }}\n')
        self.assertFalse(self.uses())
        self.write_pkg("cyc", f'pages = {{ path = "{os.path.join(CLI.INVAR_ROOT, "packages", "lg_pages")}" }}\n')
        self.assertTrue(self.uses())

    def test_workspace_inherited_dependency(self):
        # a member audited alone: desk -> { workspace = true } -> wrapped (by the root's path) -> lg
        root = os.path.join(self._td.name, "ws")
        os.makedirs(os.path.join(root, "desk"))
        os.makedirs(os.path.join(root, "wrapped"))
        with open(os.path.join(root, "pion.toml"), "w") as f:
            f.write('[workspace]\nmembers = ["desk", "wrapped"]\n\n[workspace.dependencies]\nwrapped = { path = "wrapped" }\n')
        with open(os.path.join(root, "desk", "pion.toml"), "w") as f:
            f.write('[package]\nname = "desk"\n\n[dependencies]\nwrapped = { workspace = true }\n')
        with open(os.path.join(root, "wrapped", "pion.toml"), "w") as f:
            f.write('[package]\nname = "wrapped"\n\n[dependencies]\nlg = { path = "../lg" }\n')
        member = os.path.join(root, "desk")
        self.assertTrue(CLI._app_uses_glass(member))
        # an inherited entry resolves against the root, the member's own `path` entries against the member,
        # in either order: desk/local (beside desk's manifest) reaches lg, ws/local does not exist
        with open(os.path.join(root, "wrapped", "pion.toml"), "w") as f:
            f.write('[package]\nname = "wrapped"\n')
        os.makedirs(os.path.join(member, "local"))
        with open(os.path.join(member, "local", "pion.toml"), "w") as f:
            f.write('[package]\nname = "local"\n\n[dependencies]\nlg = { path = "../lg" }\n')
        for order in ('wrapped = { workspace = true }\nlocal = { path = "local" }\n',
                      'local = { path = "local" }\nwrapped = { workspace = true }\n'):
            with open(os.path.join(member, "pion.toml"), "w") as f:
                f.write('[package]\nname = "desk"\n\n[dependencies]\n' + order)
            self.assertTrue(CLI._app_uses_glass(member), order)
        with open(os.path.join(member, "local", "pion.toml"), "w") as f:
            f.write('[package]\nname = "local"\n')
        for order in ('wrapped = { workspace = true }\nlocal = { path = "local" }\n',
                      'local = { path = "local" }\nwrapped = { workspace = true }\n'):
            with open(os.path.join(member, "pion.toml"), "w") as f:
                f.write('[package]\nname = "desk"\n\n[dependencies]\n' + order)
            self.assertFalse(CLI._app_uses_glass(member), order)
        shutil.rmtree(os.path.join(member, "local"))
        with open(os.path.join(member, "pion.toml"), "w") as f:
            f.write('[package]\nname = "desk"\n\n[dependencies]\nwrapped = { workspace = true }\n')
        with open(os.path.join(root, "wrapped", "pion.toml"), "w") as f:
            f.write('[package]\nname = "wrapped"\n\n[dependencies]\nlg = { path = "../lg" }\n')
        self.assertTrue(CLI._app_uses_glass(member))
        with open(os.path.join(root, "wrapped", "pion.toml"), "w") as f:
            f.write('[package]\nname = "wrapped"\n')
        self.assertFalse(CLI._app_uses_glass(member))
        # no root entry, a git entry, or no workspace root at all: glass (fail-closed)
        with open(os.path.join(root, "pion.toml"), "w") as f:
            f.write('[workspace]\nmembers = ["desk"]\n\n[workspace.dependencies]\nother = { path = "wrapped" }\n')
        self.assertTrue(CLI._app_uses_glass(member))
        with open(os.path.join(root, "pion.toml"), "w") as f:
            f.write('[workspace]\nmembers = ["desk"]\n\n[workspace.dependencies]\n'
                    'wrapped = { git = "https://example.com/w.git", rev = "abc" }\n')
        self.assertTrue(CLI._app_uses_glass(member))
        os.remove(os.path.join(root, "pion.toml"))
        self.assertTrue(CLI._app_uses_glass(member))

    def test_self_root_workspace_dependency(self):
        # the app's own pion.toml is both its [package] and the [workspace] root: its own
        # `{ workspace = true }` entries inherit its own [workspace.dependencies], paths against itself
        def root_toml(ws_deps, deps="wrapped = { workspace = true }\n"):
            self.app.write("pion.toml", '[package]\nname = "desk"\nversion = "0.1.0"\n\n[workspace]\nmembers = []\n\n'
                           f'[workspace.dependencies]\n{ws_deps}\n[dependencies]\n{deps}')

        root_toml('wrapped = { path = "../wrapped" }\n')
        self.write_pkg("wrapped")
        self.assertFalse(self.uses())
        self.write_pkg("wrapped", 'lg = { path = "../lg_somewhere" }\n')
        self.assertTrue(self.uses())
        # a cycle back into the app itself (and through itself again) ends, clean or glass
        self.write_pkg("wrapped", 'desk = { path = "../sample_app" }\n')
        self.assertFalse(self.uses())
        root_toml('wrapped = { path = "../wrapped" }\nmore = { path = "../more" }\n',
                  'wrapped = { workspace = true }\nmore = { workspace = true }\n')
        self.write_pkg("more", 'lg = { path = "../lg_somewhere" }\n')
        self.assertTrue(self.uses())
        self.write_pkg("more", 'wrapped = { path = "../wrapped" }\n')
        self.assertFalse(self.uses())
        # the nearest [workspace] decides: an entry it lacks is not looked up in an outer workspace
        with open(os.path.join(self._td.name, "pion.toml"), "w") as f:
            f.write('[workspace]\nmembers = ["sample_app"]\n\n[workspace.dependencies]\n'
                    'wrapped = { path = "wrapped" }\nmore = { path = "more" }\n')
        root_toml('other = { path = "../wrapped" }\n', 'wrapped = { workspace = true }\n')
        self.assertTrue(self.uses())
        self.assertIsNone(CLI._workspace_dep_fields(self.app.path("pion.toml"), "wrapped"))
        root_toml('wrapped = { path = "../wrapped" }\n', 'wrapped = { workspace = true }\n')
        self.assertEqual(CLI._workspace_dep_fields(self.app.path("pion.toml"), "wrapped"),
                         (os.path.realpath(self.app.root), {"path": "../wrapped"}))

    def test_duplicate_keys_fail_closed(self):
        self.app.write("pion.toml", '[package]\nname = "sample_app"\n\n[dependencies]\n'
                       'x = { path = "../a" }\nx = { path = "../b" }\n')
        self.assertTrue(self.uses())
        self.app.write("pion.toml", '[package]\nname = "sample_app"\n\n[dependencies]\n'
                       'x = { path = "../a", path = "../b" }\n')
        self.assertTrue(self.uses())
        with self.assertRaises(CLI._TomlError):
            CLI._toml_assignments('x = { a.b = 1, a = 2 }\n')
        # an explicit inline sub-table is sealed against dotted extension; dotted keys side by side are fine
        with self.assertRaises(CLI._TomlError):
            CLI._toml_assignments('x = { a = { b = 1 }, a.c = 2 }\n')
        self.assertEqual(CLI._toml_assignments('x = { a.b = 1, a.c = 2 }\n'), [(("x",), {"a": {"b": "1", "c": "2"}}, 1)])
        with self.assertRaises(CLI._TomlError):
            CLI._toml_assignments('[dependencies]\n[dependencies]\n')
        with self.assertRaises(CLI._TomlError):
            CLI._toml_assignments('[dependencies]\nx = { path = "a" }\n[dependencies.x]\npath = "b"\n')
        CLI._toml_assignments('[dependencies.x]\npath = "a"\n[dependencies]\ny = "1"\n[[bin]]\nn = 1\n[[bin]]\nn = 2\n')

    def test_plain_ui_app_is_not_asked(self):
        pk = os.path.join(CLI.INVAR_ROOT, "packages")
        self.app.write("pion.toml", '[package]\nname = "sample_app"\nversion = "0.1.0"\n\n[dependencies]\n'
                       f'ui = {{ path = "{os.path.join(pk, "ui")}" }}\nview = {{ path = "{os.path.join(pk, "view")}" }}\n')
        self.app.write("src/main.pion", 'import "ui"\nimport "view"\npub fn glassy_name() -> Int { 1 }\n')
        # test files are not the app: glass used there alone does not ask for the gate
        self.app.write("src/main_test.pion", 'import "lg"\ntest "t" { lg::surface() }\n')
        self.assertFalse(self.uses())
        # comments are not stripped: a mention of `lg::` keeps the gate (fail-closed)
        self.app.write("src/main.pion", '// lg::surface()\npub fn glassy_name() -> Int { 1 }\n')
        self.assertTrue(self.uses())

    def test_dependency_forms_ask(self):
        for deps in (
            'lg = { path = "../invar/packages/lg" }\n',
            'glass = { git = "https://example.com/invar.git", rev = "abc", subdir = "packages/glass" }\n',
            'pages = { git = "https://example.com/invar.git", rev = "abc", subdir = "packages/lg_pages" }\n',
            'lg_pages.path = "../invar/packages/lg_pages"\n',
        ):
            self.app.write("pion.toml", '[package]\nname = "sample_app"\nversion = "0.1.0"\n\n[dependencies]\n' + deps)
            self.assertTrue(self.uses(), deps)
        self.app.write("pion.toml", '[package]\nname = "sample_app"\n\n[dependencies.lg]\npath = "../invar/packages/lg"\n')
        self.assertTrue(self.uses())

    def test_workspace_member_dependency_asks(self):
        self.app.write("pion.toml", '[workspace]\nmembers = ["apps/*"]\n')
        self.app.write("apps/desk/pion.toml", '[package]\nname = "desk"\n\n[dependencies]\nbase = { path = "../../../base" }\n')
        self.write_pkg("base")
        self.assertFalse(self.uses())
        self.app.write("apps/desk/pion.toml", '[package]\nname = "desk"\n\n[dependencies]\nlg = { path = "../../../lg" }\n')
        self.assertTrue(self.uses())

    def test_source_usage_asks(self):
        for src in ('import "lg"\n', 'pub fn f(v : view::View) -> Unit { v.glass(1.0) }\n',
                    'pub fn f(v : view::View) -> Unit { v.liquid_glass() }\n', 'let g = paint::Glass::liquid()\n',
                    'let s = glass::thing()\n', 'import "lg_pages"\n'):
            self.app.write("src/view.pion", src)
            self.assertTrue(self.uses(), src)

    def test_unreadable_manifest_fails_closed(self):
        self.app.write("pion.toml", '[package]\nname = "sample_app\n')
        self.assertTrue(self.uses())

    def test_cli(self):
        with tempfile.TemporaryDirectory() as td:
            plain = App(os.path.join(td, "plain"))
            plain.write("src/main.pion", 'pub fn n() -> Int { 1 }\n')
            glassy = App(os.path.join(td, "glassy"))
            glassy.write("pion.toml", '[package]\nname = "glassy"\n\n[dependencies]\nlg = { path = "../lg" }\n')
            glassy.write("src/main.pion", 'pub fn n() -> Int { 1 }\n')
            # desk -> wrapped (a sibling package) -> lg: only the transitive graph shows the glass
            desk = App(os.path.join(td, "desk"))
            desk.write("pion.toml", '[package]\nname = "desk"\nversion = "0.1.0"\n\n[dependencies]\n'
                       'wrapped = { path = "../wrapped" }\n')
            desk.write("src/d.pion", 'import "wrapped"\npub fn d() -> Int { wrapped::w() }\n')
            os.makedirs(os.path.join(td, "wrapped", "src"))
            with open(os.path.join(td, "wrapped", "pion.toml"), "w") as f:
                lg_dir = os.path.join(CLI.INVAR_ROOT, "packages", "lg")
                f.write(f'[package]\nname = "wrapped"\nversion = "0.1.0"\n\n[dependencies]\nlg = {{ path = "{lg_dir}" }}\n')
            with open(os.path.join(td, "wrapped", "src", "w.pion"), "w") as f:
                f.write('import "lg"\npub fn w() -> Int { 1 }\n')
            ws = os.path.join(td, "ws")
            for rel, text in (
                ("pion.toml", '[workspace]\nmembers = ["desk", "wrapped"]\n\n[workspace.dependencies]\n'
                              'wrapped = { path = "wrapped" }\n'),
                ("desk/pion.toml", '[package]\nname = "desk"\nversion = "0.1.0"\n\n[dependencies]\n'
                                   'wrapped = { workspace = true }\n'),
                ("desk/src/d.pion", 'pub fn d() -> Int { 1 }\n'),
                ("wrapped/pion.toml", f'[package]\nname = "wrapped"\nversion = "0.1.0"\n\n[dependencies]\n'
                                      f'lg = {{ path = "{os.path.join(CLI.INVAR_ROOT, "packages", "lg")}" }}\n'),
            ):
                os.makedirs(os.path.dirname(os.path.join(ws, rel)), exist_ok=True)
                with open(os.path.join(ws, rel), "w") as f:
                    f.write(text)
            ws_member = App.__new__(App)
            ws_member.root = os.path.join(ws, "desk")
            # the app's own pion.toml is also the workspace root its `{ workspace = true }` entries inherit from
            lg_dir = os.path.join(CLI.INVAR_ROOT, "packages", "lg")
            for name, wrapped_deps in (("self_root_clean", ""), ("self_root_glass", f'lg = {{ path = "{lg_dir}" }}\n')):
                a = App(os.path.join(td, name))
                a.write("pion.toml", f'[package]\nname = "{name}"\nversion = "0.1.0"\n\n[workspace]\nmembers = []\n\n'
                        '[workspace.dependencies]\nwrapped = { path = "../wrapped" }\n\n'
                        '[dependencies]\nwrapped = { workspace = true }\n')
                a.write("src/main.pion", 'pub fn n() -> Int { 1 }\n')
                a.write("../wrapped/pion.toml", f'[package]\nname = "wrapped"\nversion = "0.1.0"\n\n[dependencies]\n{wrapped_deps}')
                if name == "self_root_clean":
                    self_root_clean = a
                else:
                    self_root_glass = a
            dup = App(os.path.join(td, "dup"))
            dup.write("pion.toml", '[package]\nname = "dup"\n\n[dependencies]\nx = { path = "../a" }\nx = { path = "../b" }\n')
            thirdparty = App(os.path.join(td, "thirdparty"))
            thirdparty.write("pion.toml", '[package]\nname = "thirdparty"\n\n[dependencies]\n'
                             'ui = { git = "https://example.com/someone/invar.git", rev = "abc", subdir = "packages/ui" }\n')
            inline_dup = App(os.path.join(td, "inline_dup"))
            inline_dup.write("pion.toml", '[package]\nname = "inline_dup"\n\n[dependencies]\n'
                             'x = { path = "../a", path = "../b" }\n')
            locked = App(os.path.join(td, "locked"))
            os.chmod(locked.path("pion.toml"), 0)
            locked_unreadable = not os.access(locked.path("pion.toml"), os.R_OK)  # root reads anything
            # Keep desk_pionc as a real CLI subprocess (exercises pionc reactive wiring end to end).
            # Run the 10 --no-reactive cases in-process via CLI.cmd_audit to avoid spawning 10 redundant
            # Python + node process trees. Memoize only immutable `node --check <INVAR_ROOT>/web/*`
            # calls during the loop so each runtime JS file is still checked once for real.
            inproc_runs = [
                ("plain", plain), ("glassy", glassy), ("desk", desk), ("dup", dup),
                ("locked", locked), ("thirdparty", thirdparty), ("inline_dup", inline_dup),
                ("ws_member", ws_member), ("self_root_clean", self_root_clean),
                ("self_root_glass", self_root_glass),
            ]
            parser = CLI.build_parser()
            web_dir = os.path.realpath(os.path.join(CLI.INVAR_ROOT, "web")) + os.sep
            orig_run_cmd = CLI.run_cmd
            js_check_cache = {}

            def _cached_web_js_run_cmd(cmd, *a, **kw):
                if (
                    len(cmd) == 3
                    and cmd[1] == "--check"
                    and os.path.basename(cmd[0]) in ("node", "node.exe")
                    and os.path.realpath(cmd[2]).startswith(web_dir)
                ):
                    key = os.path.realpath(cmd[2])
                    if key not in js_check_cache:
                        js_check_cache[key] = orig_run_cmd(cmd, *a, **kw)
                    return js_check_cache[key]
                return orig_run_cmd(cmd, *a, **kw)

            raw = {}
            desk_done = False
            desk_proc = subprocess.Popen(
                [sys.executable, INVAR_RUN, "audit", "--json", desk.root],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            try:
                with mock.patch.object(CLI, "run_cmd", side_effect=_cached_web_js_run_cmd):
                    for k, a in inproc_runs:
                        ns = parser.parse_args(["audit", "--no-reactive", "--json", a.root])
                        buf = io.StringIO()
                        err = io.StringIO()
                        with contextlib.redirect_stdout(buf), contextlib.redirect_stderr(err):
                            CLI.cmd_audit(ns)
                        raw[k] = (buf.getvalue(), err.getvalue())
                raw["desk_pionc"] = desk_proc.communicate()
                desk_done = True
            finally:
                if not desk_done:
                    try:
                        desk_proc.communicate(timeout=5)
                    except subprocess.TimeoutExpired:
                        try:
                            desk_proc.kill()
                        except ProcessLookupError:
                            pass
                        desk_proc.communicate()
            os.chmod(locked.path("pion.toml"), 0o644)
        out = {}
        for k, (so, se) in raw.items():
            try:
                out[k] = json.loads(so)
            except ValueError:
                self.fail(f"{k}: invalid JSON ({se[-400:]})")

        def w006(d):
            return sorted(x["message"] for x in d["diagnostics"] if x["code"] == "INVAR_W006_APP_GATES")

        scroll = "App tests missing `scroll_faults` / `assert_scrollable` audit gate"
        nested = "App tests missing `lg::assert_no_nested_glass` audit gate"
        self.assertEqual(w006(out["plain"]), [scroll])
        self.assertEqual(w006(out["self_root_clean"]), [scroll])
        for k in ("glassy", "desk", "desk_pionc", "dup", "locked", "thirdparty", "inline_dup", "ws_member",
                  "self_root_glass"):
            self.assertEqual(w006(out[k]), sorted([nested, scroll]), k)
        if locked_unreadable:
            self.assertFalse(out["locked"]["ok"])
            self.assertIn("INVAR_E013_UNUSED_DEPENDENCY", [x["code"] for x in out["locked"]["diagnostics"]])


class ReactiveCallChains(unittest.TestCase):
    def test_shared_calls_keep_first_shortest_path(self):
        graph = {"left": ["right"], "right": ["left", "write"], "quiet": ["quiet", "leaf"],
                 "other": ["write"], "leaf": []}
        find = CLI._call_chain_finder(graph, lambda name: name == "write")

        def calls(*names):
            return [{"target": n} for n in names]

        self.assertIsNone(find(calls("quiet")))
        self.assertIsNone(find(calls("leaf", "quiet")))
        self.assertEqual(find(calls("left", "other")), ["other", "write"])
        # The previous search stopped before following right. Both cycle
        # entries must remain reachable, including a tie in direct-call order.
        self.assertEqual(find(calls("left")), ["left", "right", "write"])
        self.assertEqual(find(calls("right", "other")), ["right", "write"])
        self.assertEqual(find(calls("other", "right")), ["other", "write"])
        self.assertEqual(find(calls("right", "write")), ["write"])
        hidden = CLI._call_chain_finder(graph, lambda name: name == "write", {"right"})
        self.assertIsNone(hidden(calls("left")))
        self.assertEqual(find(calls("left")), ["left", "right", "write"])
        self.assertEqual(CLI._call_chain_finder(graph, lambda name: name == "leaf")(calls("quiet")),
                         ["quiet", "leaf"])


class StructSignalsDep(unittest.TestCase):
    """E008's user-struct pass: `signals::` in the declaring package must be a package named `signals`."""

    def check(self, files):
        with tempfile.TemporaryDirectory() as td:
            for rel, text in files.items():
                fp = os.path.join(td, *rel.split("/"))
                os.makedirs(os.path.dirname(fp), exist_ok=True)
                with open(fp, "w") as f:
                    f.write(text)
            return CLI._pkg_signals_dep_is_signals(os.path.join(td, "ws", "app", "src", "m.pion"), {})

    def test_forms(self):
        src = {"ws/app/src/m.pion": "pub struct M {}\n"}
        dep = '[package]\nname = "app"\n\n[dependencies]\n'
        self.assertTrue(self.check(dict(src, **{"ws/app/pion.toml": dep + 'signals = { path = "../s" }\n'})))
        self.assertFalse(self.check(dict(src, **{"ws/app/pion.toml": dep + 'signals = { path = "../s", package = "mysig" }\n'})))
        self.assertFalse(self.check(dict(src, **{"ws/app/pion.toml": dep + 'view = { path = "../v" }\n'})))
        self.assertFalse(self.check(dict(src, **{"ws/app/pion.toml": dep + 'signals = { path = "a", path = "b" }\n'})))
        ws_dep = dep + "signals = { workspace = true }\n"
        self.assertTrue(self.check(dict(src, **{"ws/app/pion.toml": ws_dep, "ws/pion.toml":
                                                '[workspace]\nmembers = ["app"]\n\n[workspace.dependencies]\nsignals = { path = "s" }\n'})))
        self.assertFalse(self.check(dict(src, **{"ws/app/pion.toml": ws_dep, "ws/pion.toml":
                                                 '[workspace]\nmembers = ["app"]\n\n[workspace.dependencies]\n'
                                                 'signals = { path = "s", package = "mysig" }\n'})))
        self.assertFalse(self.check(dict(src, **{"ws/app/pion.toml": ws_dep})))
        # the package's own pion.toml is the workspace root: its own entry decides, renamed or missing
        self_root = '[package]\nname = "app"\n\n[workspace]\nmembers = []\n\n[workspace.dependencies]\n{}\n[dependencies]\n'
        outer = {"ws/pion.toml": '[workspace]\nmembers = ["app"]\n\n[workspace.dependencies]\nsignals = { path = "s" }\n'}
        for ws_entry, ok in (('signals = { path = "s" }\n', True),
                             ('signals = { path = "s", package = "mysig" }\n', False),
                             ('signals.path = "s"\nsignals.package = "mysig"\n', False),
                             ('other = { path = "s" }\n', False)):
            toml = self_root.format(ws_entry) + "signals = { workspace = true }\n"
            self.assertEqual(self.check(dict(src, **{"ws/app/pion.toml": toml})), ok, ws_entry)
            self.assertEqual(self.check(dict(src, **outer, **{"ws/app/pion.toml": toml})), ok, ws_entry)


class Cli(unittest.TestCase):
    """The wiring, end to end: three CLI runs side by side."""

    def test_cli(self):
        with tempfile.TemporaryDirectory() as td:
            app = App(td)
            app.write("native/net.c", "void f(void) { WinHttpOpen(0, 0, 0, 0, 0); mb_post(); }\n")
            app.allow([{"code": E020, "path": "native/net.c", "symbol": "WinHttpOpen", "reason": "migrating"}])
            app.write("src/row.pion", "<ui::Row align={.FirstLine}><ui::Box lined_up={Some(.Start)} /></ui::Row>")
            # a copy of the Invar repository is never held to the app red lines, wherever it is
            copy = os.path.join(td, "invar_copy")
            os.makedirs(os.path.join(copy, "scripts"))
            os.makedirs(os.path.join(copy, "packages", "host", "native"))
            shutil.copyfile(INVAR_CLI, os.path.join(copy, "scripts", "invar"))
            with open(os.path.join(copy, "pion.toml"), "w") as f:
                f.write('[package]\nname = "invar_copy"\nversion = "0.1.0"\n')
            with open(os.path.join(copy, "packages", "host", "native", "net.m"), "w") as f:
                f.write("NSURLSession *s; void mb_post(void);\n")
            base = [sys.executable, INVAR_RUN, "audit", "--no-reactive", "--json"]
            precomputed_audit = os.environ.get("INVAR_CLI_TEST_AUDIT_JSON", "")
            use_precomputed = bool(precomputed_audit and os.path.isfile(precomputed_audit))
            cli_targets = [("app", [app.root]), ("copy", [copy])]
            if not use_precomputed:
                cli_targets.insert(0, ("self", []))
            procs = {k: subprocess.Popen(base + t, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                     for k, t in cli_targets}
            out = {k: (p.communicate()[0], p.returncode) for k, p in procs.items()}
        if use_precomputed:
            with open(precomputed_audit, encoding="utf-8") as f:
                d = json.load(f)
            rc = 0 if d.get("ok") else 1
        else:
            d, rc = json.loads(out["self"][0]), out["self"][1]
        # Share this implicit-root invocation with the explicit-root E017 checks in step 3f.
        self.assertEqual([x for x in d["diagnostics"] if x["code"] == "INVAR_E017_RAW_GLES_INVALIDATE"], [])
        self.assertEqual((rc, d["error_count"], d["warning_count"]), (0, 0, 0), d["diagnostics"])
        d, rc = json.loads(out["app"][0]), out["app"][1]
        self.assertNotEqual(rc, 0)
        self.assertEqual(redlines(d["diagnostics"]), [(E019, "native/net.c", 1, "error"), (W011, "src/row.pion", 1, "warning")])
        self.assertEqual(redlines(json.loads(out["copy"][0])["diagnostics"]), [])


class CheckoutAuditScope(unittest.TestCase):
    """E025/W005 checkout checks run for the framework root and packages/, not standalone apps."""

    def test_checkout_scope(self):
        with tempfile.TemporaryDirectory() as td:
            fake_root = os.path.realpath(os.path.join(td, "invar"))
            pkg_dir = os.path.join(fake_root, "packages", "ui")
            example_app = os.path.join(fake_root, "examples", "app")
            ext_plain = os.path.join(td, "ext_plain")
            for d in (pkg_dir, example_app, ext_plain):
                os.makedirs(d)
            for p in (
                os.path.join(fake_root, "pion.toml"),
                os.path.join(pkg_dir, "pion.toml"),
                os.path.join(example_app, "pion.toml"),
            ):
                with open(p, "w", encoding="utf-8") as f:
                    f.write('[package]\nname = "x"\n')
            parser = CLI.build_parser()
            cases = [
                ([], True),
                ([fake_root], True),
                ([pkg_dir], True),
                ([example_app], False),
                ([ext_plain], False),
            ]
            for extra, want in cases:
                called = []
                ns = parser.parse_args(["audit", "--no-reactive", "--json"] + extra)
                with (
                    mock.patch.object(CLI, "INVAR_ROOT", fake_root),
                    mock.patch.object(CLI, "retired_name_audit", side_effect=lambda *a, **kw: called.append(a) or []),
                    mock.patch.object(CLI, "run_cmd", return_value=(0, "pion.toml\0", "", "")),
                    contextlib.redirect_stdout(io.StringIO()),
                    contextlib.redirect_stderr(io.StringIO()),
                ):
                    CLI.cmd_audit(ns)
                self.assertEqual(bool(called), want, f"target={extra!r} called={bool(called)} want={want}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
