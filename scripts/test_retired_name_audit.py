#!/usr/bin/env python3
"""Tests of `invar audit`'s INVAR_E025: the retired framework's name only where scripts/retired-name-allowlist.json
says why, and no entry left that matches nothing.

Run: python3 scripts/test_retired_name_audit.py
"""
import importlib.machinery
import importlib.util
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
# How the tests start it: test-invar-cli.sh hands them a wrapper that runs it from bytecode it keeps.
INVAR_RUN = os.environ.get("INVAR_RUN") or os.path.join(HERE, "invar")


def _load_cli():
    loader = importlib.machinery.SourceFileLoader("invar_cli_retired_name", INVAR_RUN)
    spec = importlib.util.spec_from_loader(loader.name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


CLI = _load_cli()
OLD = "mb" + "ui"  # (split, so this file is no hit of the rule it tests)


class RetiredName(unittest.TestCase):
    def tree(self, files, entries=None):
        td = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, td, True)
        for rel, text in files.items():
            fp = os.path.join(td, rel)
            os.makedirs(os.path.dirname(fp), exist_ok=True)
            with open(fp, "w", encoding="utf-8") as f:
                f.write(text)
        if entries is not None:
            fp = os.path.join(td, CLI.RETIRED_NAME_ALLOWLIST)
            os.makedirs(os.path.dirname(fp), exist_ok=True)
            with open(fp, "w", encoding="utf-8") as f:
                f.write(entries if isinstance(entries, str) else json.dumps({"entries": entries}))
        return td, sorted(files) + ([CLI.RETIRED_NAME_ALLOWLIST] if entries is not None else [])

    def run_rule(self, files, entries=None):
        td, rels = self.tree(files, entries)
        return [(f, ln) for f, ln, _m, _x in CLI.retired_name_audit(td, rels)]

    def test_any_case_is_a_hit_without_an_entry(self):
        files = {"a.c": "ok\n// " + OLD + "'s\n", "b.md": OLD.upper() + "_X\n", "c.txt": "nothing\n"}
        self.assertEqual(self.run_rule(files), [("a.c", 2), ("b.md", 1)])

    def test_entry_allows_only_lines_with_its_text(self):
        files = {"a.c": '  x = "' + OLD + '-keep";\ny = "' + OLD + '-other";\nx = "' + OLD + '-keep"; // ' + OLD + '_new\n'}
        entries = [{"file": "a.c", "text": 'x = "' + OLD + '-keep";', "why": "kept"}]
        # (the whole line, stripped: one that only contains it, a new use added to it, is a hit)
        self.assertEqual(self.run_rule(files, entries), [("a.c", 2), ("a.c", 3)])

    def test_stale_entries_fail_and_no_entry_allows_a_whole_file(self):
        files = {"a.c": OLD + "\n"}
        entries = [{"file": "a.c", "text": OLD, "why": "kept"}, {"file": "gone.c", "text": "x", "why": "old"}]
        self.assertEqual(self.run_rule(files, entries), [(CLI.RETIRED_NAME_ALLOWLIST, 1)])
        self.assertEqual(self.run_rule(files, [{"file": "a.c", "text": "*", "why": "all"}]),
                         [(CLI.RETIRED_NAME_ALLOWLIST, 1)])

    def test_new_files_naming_it_fail(self):
        # A kept attribution file with exact entries, then a new prose line in it; a new source line; a new doc line; new
        # paths naming it whose contents are clean (a binary one too, whose contents are never read).
        files = {
            "NOTICE": "Ported over " + OLD + " (example/repo@1eec0cd3ce).\nNew: " + OLD + " also does this now.\n",
            "packages/ui/src/new.pion": "fn f() -> Int { 1 }\nlet x = " + OLD + "_thing()\n",
            "docs/guide.md": "# Guide\n\nBuilt on " + OLD.upper() + ".\n",
            "packages/" + OLD + "_extra/src/a.pion": "fn clean() -> Int { 0 }\n",
            "web/" + OLD.upper() + "-logo.png": "\0 binary, not read\n",
        }
        entries = [{"file": "NOTICE", "text": "Ported over " + OLD + " (example/repo@1eec0cd3ce).", "why": "legal"}]
        self.assertEqual(self.run_rule(files, entries), [
            ("NOTICE", 2), ("docs/guide.md", 3), ("packages/" + OLD + "_extra/src/a.pion", 0),
            ("packages/ui/src/new.pion", 2), ("web/" + OLD.upper() + "-logo.png", 0),
        ])

    def test_broken_allowlist_and_binary_files(self):
        self.assertEqual(self.run_rule({"a.c": "x\n"}, "{"), [(CLI.RETIRED_NAME_ALLOWLIST, 1)])
        self.assertEqual(self.run_rule({"a.c": "x\n"}, [{"file": "a.c", "text": "", "why": "w"}]),
                         [(CLI.RETIRED_NAME_ALLOWLIST, 1)])
        self.assertEqual(self.run_rule({"p.png": "\0" + OLD + "\n", "z.bin": "\0" + OLD + "\n"}), [])

    def test_binary_is_decided_by_content_not_by_name(self):
        # Plain text under a binary-looking name is read; a file with a NUL in its first 8000 bytes is not, whatever the
        # bytes after it say.
        files = {"tests/fixtures/review.pdf": "%PDF-1.4\n% " + OLD + "\n", "logo.png": "text " + OLD + "\n",
                 "real.bin": "\x89PNG\r\n\x1a\n\0\0\0\rIHDR" + "x" * 100 + OLD + "\n",
                 "late.dat": "x" * 9000 + "\0" + OLD + "\n"}
        self.assertEqual(self.run_rule(files), [("late.dat", 1), ("logo.png", 1), ("tests/fixtures/review.pdf", 2)])

    def test_repository_is_clean(self):
        rels = [r for r in subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT).decode().split("\0") if r]
        self.assertEqual(CLI.retired_name_audit(ROOT, rels), [])


class W005NoticeQuotes(unittest.TestCase):
    """W005 reads the allowlist as JSON: only a notice entry's `text` (a quote of a file W005 skips) is not checked."""

    PAT = re.compile(r"\b" + "mon" + "oid" + r"\b", re.IGNORECASE | re.ASCII)

    def hits(self, content):
        return CLI.w005_allowlist_hits(content, {"NOTICE"}, self.PAT)

    def test_only_the_notice_text_is_exempt_in_any_layout(self):
        q = 'Port of "x" over ' + OLD + " (AFK-surf/mon" + "oid@1)"
        entries = [{"file": "NOTICE", "why": "w", "text": q}, {"file": "a.c", "text": "b", "why": "w"}]
        for content in (json.dumps({"entries": entries}), json.dumps({"entries": entries}, indent=2),
                        json.dumps({"entries": entries}, indent=1, ensure_ascii=True).replace("/", "\\/")):
            self.assertEqual(self.hits(content), [], content)
        # (the same words in another field, or in the text of an entry for another file, are hits)
        copied = [{"file": "NOTICE", "text": q, "why": q}, {"file": "a.c", "text": q, "why": "w"}]
        content = json.dumps({"entries": copied}, indent=2)
        lines = content.splitlines()
        at = [i + 1 for i, line in enumerate(lines) if json.dumps(q) in line]  # NOTICE text, NOTICE why, a.c text
        self.assertEqual(self.hits(content), [(at[1], "mon" + "oid"), (at[2], "mon" + "oid")])

    def test_the_exemption_is_only_for_members_of_entries(self):
        host = "mon" + "oid"
        q = "quoted " + host
        # an object elsewhere shaped like a notice entry, a duplicate key whose first value would be lost, a duplicate
        # `text` before the one that counts, and an escaped name are all checked
        content = ('{"about": "' + host + ' x", "about": "clean", "meta": {"file": "NOTICE", "text": "' + host + ' m"},\n'
                   '"entries": [{"file": "NOTICE", "text": "' + host + ' early", "text": ' + json.dumps(q) + ',\n'
                   '"why": "mon\\u006fid"}]}')
        self.assertEqual(len(self.hits(content)), 4, self.hits(content))
        self.assertEqual(self.hits('{"entries": [{"file": "NOTICE", "text": ' + json.dumps(q) + ', "why": "w"}]}'), [])
        # (only the `entries` that counts, the last, as for E025)
        shadowed = '{"entries": [{"file": "NOTICE", "text": "' + host + ' a", "why": "w"}], "entries": []}'
        self.assertEqual(len(self.hits(shadowed)), 1)

    def test_a_file_that_is_not_json_is_left_to_the_line_scan(self):
        self.assertIsNone(self.hits("{"))


class ShotEnv(unittest.TestCase):
    """What `invar shot` hands a shot program of the shell's switches."""

    def test_preview_switches_cleared_others_pass(self):
        env = {"INVAR_SHOT_NAME": "a", "INVAR_SHOT_OUT": "c", "ACME_SHOT_NAME": "keep", "INVAR_SHOT_DIR": "/d", "HOME": "/h"}
        CLI._clear_preview_shot_env(env)
        self.assertEqual(env, {"ACME_SHOT_NAME": "keep", "INVAR_SHOT_DIR": "/d", "HOME": "/h"})

    def test_lg_switch_dropped(self):
        env = {"INVAR_LG_ONLY": "x", "INVAR_LG_OUT": "/o", "ACME_LG_ONLY": "z"}
        CLI._pop_lg(env, "ONLY")
        self.assertEqual(env, {"INVAR_LG_OUT": "/o", "ACME_LG_ONLY": "z"})


class RetiredAppKeys(unittest.TestCase):
    """Tests of `invar audit <app_dir>`'s INVAR_E026_RETIRED_APP_KEY."""

    CODE = "INVAR_E026_RETIRED_APP_KEY"
    OLD_UP = OLD.upper()
    PLIST_HEADER = (
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
        '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
        '<plist version="1.0">\n'
    )

    def write(self, root, rel, text, encoding="utf-8"):
        fp = os.path.join(root, *rel.split("/"))
        os.makedirs(os.path.dirname(fp), exist_ok=True)
        with open(fp, "w", encoding=encoding) as f:
            f.write(text)

    def write_bytes(self, root, rel, data):
        fp = os.path.join(root, *rel.split("/"))
        os.makedirs(os.path.dirname(fp), exist_ok=True)
        with open(fp, "wb") as f:
            f.write(data)

    def run_cli_audit(self, target):
        r = subprocess.run(
            [sys.executable, INVAR_RUN, "audit", "--no-reactive", "--json", target],
            capture_output=True,
            text=True,
        )
        data = json.loads(r.stdout)
        hits = [d for d in data["diagnostics"] if d["code"] == self.CODE]
        return r.returncode, data, hits

    def test_plist_rc_env_and_manifest_reported_with_lines_and_fixit(self):
        td = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, td, True)
        app = os.path.join(td, "app")
        self.write(app, "pion.toml", '[package]\nname = "app"\nversion = "0.1.0"\n')
        self.write(
            app,
            "ios/Info.plist",
            self.PLIST_HEADER
            + "<dict>\n"
            + "  <!-- <key>" + self.OLD_UP + "Ground</key><string>#000,#fff</string> -->\n"
            + "  <key>" + self.OLD_UP + "Edge</key><true/>\n"
            + "  <key>" + self.OLD_UP + "CustomKey</key><true/>\n"
            + "  <key>Nested</key><dict><key>" + self.OLD_UP + "AppGroup</key><string>g</string></dict>\n"
            + "  <key>InvarGround</key><string>#fff,#000</string>\n"
            + "</dict>\n</plist>\n",
        )
        self.write_bytes(
            app,
            "ios/Share.plist",
            plistlib.dumps({self.OLD_UP + "ShareTaking": "Loading"}, fmt=plistlib.FMT_BINARY),
        )
        self.write(
            app,
            "win/app.rc",
            "// " + self.OLD_UP + '_ENV RCDATA "ignored.env"\n'
            'OTHER_RES RCDATA "notes.txt"\n'
            + self.OLD_UP + "_ENV\n"
            "  RCDATA\n"
            "  DISCARDABLE\n"
            '  "env\\\\APP.ENV"\n'
            "INVAR_ENV RCDATA\n"
            "BEGIN\n"
            '  "' + self.OLD_UP + '_INLINE_BEGIN=1\\r\\n"\n'
            "END\n"
            "INVAR_ENV RCDATA\n"
            "{\n"
            '  "' + self.OLD_UP + '_INLINE_BRACE=1\\n"\n'
            "}\n",
        )
        self.write(
            app,
            "win/env/app.env",
            "# " + self.OLD_UP + "_COMMENTED=1\n"
            "INVAR_SHADERS=C:\\shaders\n"
            + self.OLD_UP + "_APP_ID=dev.example.App\n"
            "OTHER=value\n",
        )
        self.write(app, "win/notes.txt", self.OLD_UP + "_UNREFERENCED=1\n")
        self.write(
            app,
            "android/app/src/main/AndroidManifest.xml",
            '<manifest xmlns:android="http://schemas.android.com/apk/res/android"\n'
            '          xmlns:a="http://schemas.android.com/apk/res/android">\n'
            "  <application>\n"
            '    <!-- <meta-data android:name="dev.invar.env" android:value="' + self.OLD_UP + '_COMMENT=1"/> -->\n'
            '    <meta-data android:name="com.example.other" android:value="' + self.OLD_UP + '_OTHER=1"/>\n'
            '    <meta-data android:name="dev.invar.env" android:value="URL=a&amp;' + self.OLD_UP + '_A11Y=1"/>\n'
            '    <meta-data android:name="dev.invar.env" android:value="' + self.OLD_UP + '_A11Y&#61;1"/>\n'
            '    <meta-data a:name="dev.invar.env" a:value=" ' + self.OLD_UP + '_TRIMMED=1;' + self.OLD_UP + '_PREFIX=1"/>\n'
            "    <activity>\n"
            '      <meta-data android:name="dev.invar.env" android:value="' + self.OLD_UP + '_NESTED=1"/>\n'
            "    </activity>\n"
            "  </application>\n"
            "</manifest>\n",
        )
        # Application code, comments, and docs mentioning the old name must not trigger E026.
        self.write(app, "src/compat.pion", "// " + OLD + " compat note\nlet name = \"" + self.OLD_UP + "_FOO\"\n")
        self.write(app, "README.md", "Migrated from " + self.OLD_UP + " keys.\n")

        rc, _data, hits = self.run_cli_audit(app)
        self.assertNotEqual(rc, 0)
        got = sorted((h["file"], h["line"], h["severity"]) for h in hits)
        self.assertEqual(got, [
            ("android/app/src/main/AndroidManifest.xml", 7, "error"),
            ("android/app/src/main/AndroidManifest.xml", 8, "error"),
            ("ios/Info.plist", 6, "error"),
            ("ios/Share.plist", 1, "error"),
            ("win/app.rc", 3, "error"),
            ("win/app.rc", 9, "error"),
            ("win/app.rc", 13, "error"),
            ("win/env/app.env", 3, "error"),
        ])
        by_loc = {(h["file"], h["line"]): h for h in hits}
        self.assertIn(self.OLD_UP + "Edge", by_loc[("ios/Info.plist", 6)]["message"])
        self.assertIn("InvarEdge", by_loc[("ios/Info.plist", 6)]["message"])
        self.assertIn(self.OLD_UP + "ShareTaking", by_loc[("ios/Share.plist", 1)]["message"])
        self.assertIn("InvarShareTaking", by_loc[("ios/Share.plist", 1)]["message"])
        self.assertIn(self.OLD_UP + "_ENV", by_loc[("win/app.rc", 3)]["message"])
        self.assertIn("INVAR_ENV", by_loc[("win/app.rc", 3)]["message"])
        self.assertIn(self.OLD_UP + "_INLINE_BEGIN", by_loc[("win/app.rc", 9)]["message"])
        self.assertIn(self.OLD_UP + "_INLINE_BRACE", by_loc[("win/app.rc", 13)]["message"])
        self.assertIn(self.OLD_UP + "_APP_ID", by_loc[("win/env/app.env", 3)]["message"])
        self.assertIn("INVAR_APP_ID", by_loc[("win/env/app.env", 3)]["message"])
        self.assertIn(self.OLD_UP + "_A11Y", by_loc[("android/app/src/main/AndroidManifest.xml", 7)]["message"])
        self.assertIn("INVAR_A11Y", by_loc[("android/app/src/main/AndroidManifest.xml", 7)]["message"])
        self.assertIn(self.OLD_UP + "_PREFIX", by_loc[("android/app/src/main/AndroidManifest.xml", 8)]["message"])
        self.assertIn("INVAR_PREFIX", by_loc[("android/app/src/main/AndroidManifest.xml", 8)]["message"])
        for h in hits:
            self.assertIn("2026-12-16", h["fixit"])
            self.assertIn("same PR", h["fixit"])

    def test_parse_errors_emit_warnings(self):
        td = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, td, True)
        app = os.path.join(td, "bad_app")
        self.write(app, "pion.toml", '[package]\nname = "bad_app"\nversion = "0.1.0"\n')
        self.write(app, "ios/Broken.plist", "<plist><dict><key>x</key></plist>\n")
        self.write(app, "android/AndroidManifest.xml", "<manifest><application></manifest>\n")

        rc, _data, hits = self.run_cli_audit(app)
        self.assertEqual(rc, 0)
        got = sorted((h["file"], h["severity"]) for h in hits)
        self.assertEqual(got, [
            ("android/AndroidManifest.xml", "warning"),
            ("ios/Broken.plist", "warning"),
        ])

    def test_clean_new_names_and_app_code_zero_diagnostics(self):
        td = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, td, True)
        app = os.path.join(td, "clean_app")
        self.write(app, "pion.toml", '[package]\nname = "clean_app"\nversion = "0.1.0"\n')
        self.write(
            app,
            "ios/Info.plist",
            self.PLIST_HEADER + "<dict><key>InvarEdge</key><true/><key>InvarGround</key><string>#fff,#000</string></dict></plist>\n",
        )
        self.write(app, "win/app.rc", 'INVAR_ENV RCDATA "app.env"\n')
        self.write(app, "win/app.env", "INVAR_APP_ID=dev.example.App\nINVAR_APP_NAME=Example\n")
        self.write(
            app,
            "android/app/src/main/AndroidManifest.xml",
            '<manifest xmlns:android="http://schemas.android.com/apk/res/android">'
            '<application><meta-data android:name="dev.invar.env" android:value="INVAR_TRACE=1"/></application>'
            "</manifest>\n",
        )
        self.write(app, "src/main.pion", "// legacy " + OLD + " note\nfn id() -> String { \"" + self.OLD_UP + "_COMPAT\" }\n")
        self.write(app, "src/bridge.c", "/* " + self.OLD_UP + "Edge */\nconst char *k = \"" + self.OLD_UP + "_ENV\";\n")
        self.write(app, "docs/history.md", "# History\n\nPreviously used " + self.OLD_UP + "Edge and " + self.OLD_UP + "_ENV.\n")

        rc, _data, hits = self.run_cli_audit(app)
        self.assertEqual(rc, 0)
        self.assertEqual(hits, [])

    def test_subpackage_scans_git_root_and_skips_vendor_nested_and_untracked(self):
        td = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, td, True)
        repo = os.path.join(td, "repo")
        outside = os.path.join(td, "outside")
        os.makedirs(outside, exist_ok=True)
        self.write(outside, "Out.plist", self.PLIST_HEADER + "<dict><key>" + self.OLD_UP + "Edge</key><true/></dict></plist>\n")
        self.write(repo, "apps/my_app/pion.toml", '[package]\nname = "my_app"\nversion = "0.1.0"\n')
        self.write(
            repo,
            "packaging/ios/App-Info.plist",
            self.PLIST_HEADER + "<dict>\n  <key>" + self.OLD_UP + "AppGroup</key><string>group.ex</string>\n</dict>\n</plist>\n",
        )
        # Already migrated resource name, but referenced env text file still carries an old key.
        self.write(repo, "packaging/win/app.rc", 'INVAR_ENV 10 "APP.ENV"\n', encoding="utf-16")
        self.write(repo, "packaging/win/app.env", "INVAR_OK=1\n" + self.OLD_UP + "_DATA_DIR=%LOCALAPPDATA%\\Ex\n")
        # Nested Invar checkout must be skipped even when its files are tracked.
        self.write(repo, "deps/invar/scripts/invar", "#!/usr/bin/env python3\n")
        os.makedirs(os.path.join(repo, "deps", "invar", "packages", "host"), exist_ok=True)
        self.write(repo, "deps/invar/ios/Info.plist", self.PLIST_HEADER + "<dict><key>" + self.OLD_UP + "Edge</key><true/></dict></plist>\n")
        for skipped in ("third_party", "vendor", "node_modules", "build"):
            self.write(repo, f"{skipped}/Info.plist", self.PLIST_HEADER + "<dict><key>" + self.OLD_UP + "Edge</key><true/></dict></plist>\n")
        os.symlink(outside, os.path.join(repo, "linked_out"))
        os.symlink(os.path.join(outside, "Out.plist"), os.path.join(repo, "linked_file.plist"))
        subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
        subprocess.run(["git", "add", "."], cwd=repo, check=True)
        # Untracked file in git mode must not be scanned (only `git ls-files`).
        self.write(repo, "ios/Untracked.plist", self.PLIST_HEADER + "<dict><key>" + self.OLD_UP + "Edge</key><true/></dict></plist>\n")

        rc, _data, hits = self.run_cli_audit(os.path.join(repo, "apps", "my_app"))
        self.assertNotEqual(rc, 0)
        got = sorted((h["file"], h["line"]) for h in hits)
        self.assertEqual(got, [
            ("packaging/ios/App-Info.plist", 5),
            ("packaging/win/app.env", 2),
        ])

    def test_non_git_skips_vendor_nested_fifo_and_escaping_dir_link(self):
        td = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, td, True)
        app = os.path.join(td, "nogit")
        outside = os.path.join(td, "outside")
        os.makedirs(outside, exist_ok=True)
        self.write(outside, "Out.plist", self.PLIST_HEADER + "<dict><key>" + self.OLD_UP + "Edge</key><true/></dict></plist>\n")
        self.write(app, "pion.toml", '[package]\nname = "nogit"\nversion = "0.1.0"\n')
        self.write(app, "Info.plist", self.PLIST_HEADER + "<dict><key>" + self.OLD_UP + "Edge</key><true/></dict></plist>\n")
        self.write(app, "deps/invar/scripts/invar", "#!/usr/bin/env python3\n")
        os.makedirs(os.path.join(app, "deps", "invar", "packages", "host"), exist_ok=True)
        self.write(app, "deps/invar/ios/Info.plist", self.PLIST_HEADER + "<dict><key>" + self.OLD_UP + "Edge</key><true/></dict></plist>\n")
        os.symlink(outside, os.path.join(app, "linked_out"))
        os.mkfifo(os.path.join(app, "Pipe.plist"))
        for skipped in ("third_party", "vendor", "node_modules", "build"):
            self.write(app, f"{skipped}/Info.plist", self.PLIST_HEADER + "<dict><key>" + self.OLD_UP + "Edge</key><true/></dict></plist>\n")

        rc, _data, hits = self.run_cli_audit(app)
        self.assertNotEqual(rc, 0)
        self.assertEqual([(h["file"], h["line"]) for h in hits], [("Info.plist", 4)])

    def test_git_ls_files_handles_non_utf8_names(self):
        td = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, td, True)
        app = os.path.join(td, "nonutf8")
        self.write(app, "pion.toml", '[package]\nname = "nonutf8"\nversion = "0.1.0"\n')
        self.write(app, "ios/Info.plist", self.PLIST_HEADER + "<dict><key>" + self.OLD_UP + "Edge</key><true/></dict></plist>\n")

        def fake_git(args, cwd):
            if args[:2] == ["rev-parse", "--show-toplevel"]:
                return 0, os.fsencode(app) + b"\n"
            if args[:2] == ["ls-files", "-z"]:
                return 0, b"apps/bad-\xff.txt\0ios/Info.plist\0"
            return 1, b""

        with mock.patch.object(CLI, "_git_bytes", side_effect=fake_git):
            scan_root, files = CLI._retired_app_key_files(app)
        self.assertEqual(os.path.realpath(scan_root), os.path.realpath(app))
        self.assertEqual([rel for _fp, rel in files], ["ios/Info.plist"])


if __name__ == "__main__":
    unittest.main()
