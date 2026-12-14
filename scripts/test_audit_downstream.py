#!/usr/bin/env python3
"""Tests of `invar audit <app_dir>`'s downstream red lines: INVAR_E019..E022, the `.invar-audit-allowlist.json`
ratchet (INVAR_W007 for stale entries, INVAR_E023 for a broken file) and inline `invar-audit-allow:` waivers.

The rules run in process against `_run_downstream_redline_audit` (milliseconds each); three CLI runs, side by side,
cover the wiring: an external app, a copy of the Invar repository, and the repository itself at 0 errors/0 warnings.

Run: python3 scripts/test_audit_downstream.py
"""
import importlib.machinery
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
INVAR_CLI = os.path.join(HERE, "invar")
CODES = (
    "INVAR_E019_LEGACY_BRIDGE_OR_PRIVATE_SYMBOL",
    "INVAR_E020_BYPASSED_NATIVE_GLUE",
    "INVAR_E021_DUPLICATE_PACKAGE_NAME",
    "INVAR_E022_WEB_ENV_PSEUDO_RPC",
    "INVAR_E023_INVALID_AUDIT_ALLOWLIST",
    "INVAR_W007_STALE_AUDIT_ALLOWLIST",
)
E019, E020, E021, E022, E023, W007 = CODES


def _load_cli():
    loader = importlib.machinery.SourceFileLoader("invar_cli_under_test", INVAR_CLI)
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

    def audit(self):
        diags = []

        def add(code, severity, file_path, line, message, fixit):
            diags.append({"code": code, "severity": severity, "file": file_path, "line": line,
                          "message": message, "fixit": fixit})

        CLI._run_downstream_redline_audit(self.root, add)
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


class Cli(unittest.TestCase):
    """The wiring, end to end: three CLI runs side by side."""

    def test_cli(self):
        with tempfile.TemporaryDirectory() as td:
            app = App(td)
            app.write("native/net.c", "void f(void) { WinHttpOpen(0, 0, 0, 0, 0); mb_post(); }\n")
            app.allow([{"code": E020, "path": "native/net.c", "symbol": "WinHttpOpen", "reason": "migrating"}])
            # a copy of the Invar repository is never held to the app red lines, wherever it is
            copy = os.path.join(td, "invar_copy")
            os.makedirs(os.path.join(copy, "scripts"))
            os.makedirs(os.path.join(copy, "packages", "host", "native"))
            shutil.copyfile(INVAR_CLI, os.path.join(copy, "scripts", "invar"))
            with open(os.path.join(copy, "pion.toml"), "w") as f:
                f.write('[package]\nname = "invar_copy"\nversion = "0.1.0"\n')
            with open(os.path.join(copy, "packages", "host", "native", "net.m"), "w") as f:
                f.write("NSURLSession *s; void mb_post(void);\n")
            base = [sys.executable, INVAR_CLI, "audit", "--no-reactive", "--json"]
            procs = {k: subprocess.Popen(base + t, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                     for k, t in (("self", []), ("app", [app.root]), ("copy", [copy]))}
            out = {k: (p.communicate()[0], p.returncode) for k, p in procs.items()}
        d, rc = json.loads(out["self"][0]), out["self"][1]
        self.assertEqual((rc, d["error_count"], d["warning_count"]), (0, 0, 0), d["diagnostics"])
        d, rc = json.loads(out["app"][0]), out["app"][1]
        self.assertNotEqual(rc, 0)
        self.assertEqual(redlines(d["diagnostics"]), [(E019, "native/net.c", 1, "error")])
        self.assertEqual(redlines(json.loads(out["copy"][0])["diagnostics"]), [])


if __name__ == "__main__":
    unittest.main(verbosity=2)
