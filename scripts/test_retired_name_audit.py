#!/usr/bin/env python3
"""Tests of `invar audit`'s INVAR_E025: the retired framework's name only where scripts/retired-name-allowlist.json
says why, and no entry left that matches nothing.

Run: python3 scripts/test_retired_name_audit.py
"""
import importlib.machinery
import importlib.util
import json
import os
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

    def test_star_allows_the_whole_file_and_stale_entries_fail(self):
        files = {"a.c": OLD + "\n" + OLD + "\n"}
        entries = [{"file": "a.c", "text": "*", "why": "all"}, {"file": "gone.c", "text": "x", "why": "old"}]
        self.assertEqual(self.run_rule(files, entries), [(CLI.RETIRED_NAME_ALLOWLIST, 1)])

    def test_broken_allowlist_and_binary_files(self):
        self.assertEqual(self.run_rule({"a.c": "x\n"}, "{"), [(CLI.RETIRED_NAME_ALLOWLIST, 1)])
        self.assertEqual(self.run_rule({"a.c": "x\n"}, [{"file": "a.c", "text": "", "why": "w"}]),
                         [(CLI.RETIRED_NAME_ALLOWLIST, 1)])
        self.assertEqual(self.run_rule({"p.png": OLD + "\n", "z.bin": "\0" + OLD + "\n"}), [])

    def test_repository_is_clean(self):
        rels = [r for r in subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT).decode().split("\0")
                if r and not r.startswith("LICENSES/")]
        self.assertEqual(CLI.retired_name_audit(ROOT, rels), [])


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
