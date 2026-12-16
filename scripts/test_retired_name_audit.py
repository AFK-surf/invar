#!/usr/bin/env python3
"""Tests of `invar audit`'s INVAR_E025: the retired framework's name only where scripts/retired-name-allowlist.json
says why, and no entry left that matches nothing.

Run: python3 scripts/test_retired_name_audit.py
"""
import importlib.machinery
import importlib.util
import json
import os
import re
import shutil
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


def _load_cli():
    loader = importlib.machinery.SourceFileLoader("invar_cli_retired_name", os.path.join(HERE, "invar"))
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
    """What `invar shot` hands a shot program of the shell's switches, old names and new."""

    def test_preview_switches_cleared_others_pass(self):
        old = OLD.upper() + "_"
        env = {"INVAR_SHOT_NAME": "a", old + "SHOT_NAME": "b", "INVAR_SHOT_OUT": "c", "ACME_SHOT_NAME": "keep",
               "INVAR_SHOT_DIR": "/d", old + "SHOT_DIR": "/e", "HOME": "/h"}
        CLI._clear_preview_shot_env(env)
        self.assertEqual(env, {"ACME_SHOT_NAME": "keep", "INVAR_SHOT_DIR": "/d", old + "SHOT_DIR": "/e", "HOME": "/h"})

    def test_lg_switches_said_under_both_names(self):
        old = OLD.upper() + "_LG_"
        out = CLI._with_old_lg_names({old + "FONT": "f.ttf", "INVAR_LG_OUT": "/o", old + "W": "1", "INVAR_LG_W": "2"})
        self.assertEqual(out, {old + "FONT": "f.ttf", "INVAR_LG_FONT": "f.ttf", "INVAR_LG_OUT": "/o", old + "OUT": "/o",
                               "INVAR_LG_W": "2", old + "W": "2"})
        env = {"INVAR_LG_ONLY": "x", old + "ONLY": "y", "ACME_LG_ONLY": "z"}
        CLI._pop_lg(env, "ONLY")
        self.assertEqual(env, {"ACME_LG_ONLY": "z"})


if __name__ == "__main__":
    unittest.main()
