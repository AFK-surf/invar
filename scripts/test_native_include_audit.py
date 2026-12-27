#!/usr/bin/env python3
"""Tests of `invar audit`'s INVAR_E027: a package's native code includes no header outside its package.

Run: python3 scripts/test_native_include_audit.py
"""
import importlib.machinery
import importlib.util
import ntpath
import os
import subprocess
import tempfile
import types
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
# How the tests start it: test-invar-cli.sh hands them a wrapper that runs it from bytecode it keeps.
INVAR_RUN = os.environ.get("INVAR_RUN") or os.path.join(HERE, "invar")


def _load_cli():
    loader = importlib.machinery.SourceFileLoader("invar_cli_native_include", INVAR_RUN)
    spec = importlib.util.spec_from_loader(loader.name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


CLI = _load_cli()


class NativeInclude(unittest.TestCase):
    def hits(self, files):
        with tempfile.TemporaryDirectory() as td:
            for rel, text in files.items():
                fp = os.path.join(td, rel)
                os.makedirs(os.path.dirname(fp), exist_ok=True)
                with open(fp, "w", encoding="utf-8") as f:
                    f.write(text)
            return [(f, ln) for f, ln, _m, _x in CLI.native_include_audit(td, files)]

    def test_another_packages_header_is_a_hit(self):
        self.assertEqual(self.hits({
            "packages/a/native/a.c": '#include <stdio.h>\n#include "../../b/native/b.h"\n',
            "packages/a/native/sub/a.h": '  # import "../../../b/b.h"\n',
        }), [("packages/a/native/a.c", 2), ("packages/a/native/sub/a.h", 1)])

    def test_every_spelling_of_the_way_out_is_a_hit(self):
        self.assertEqual(self.hits({
            "packages/a/native/a.c": '#include "sub/../../../b/native/b.h"\n#include "./../../b/native/b.h"\n'
                                     '#include <../../b/native/b.h>\n#include "..\\..\\b\\native\\b.h"\n',
        }), [("packages/a/native/a.c", n) for n in (1, 2, 3, 4)])

    def test_windows_paths_give_the_same_answer(self):
        windows = types.SimpleNamespace(sep="\\", path=types.SimpleNamespace(
            join=os.path.join, dirname=ntpath.dirname, normpath=ntpath.normpath))
        with mock.patch.object(CLI, "os", windows):
            self.assertEqual(self.hits({
                "packages/a/native/a.c": '#include "../compat/c.h"\n#include "../../b/native/b.h"\n',
            }), [("packages/a/native/a.c", 2)])

    def test_own_headers_and_other_files_are_none(self):
        self.assertEqual(self.hits({
            "packages/a/native/a.c": '#include "a.h"\n#include "../compat/c.h"\n#include "sub/../a.h"\n#include "../../a/native/a.h"\n#include <a..b.h>\n// #include "../../b/b.h"\n',
            "packages/a/tests/a_test.c": '#include "../../b/native/b.h"\n',
            "packages/a/native/a.md": '#include "../../b/native/b.h"\n',
            "packages/host_remote/native/r.c": '#include "../../host/native/b.h"\n',
        }), [])

    def test_the_repository_is_clean_and_each_exemption_needed(self):
        tracked = subprocess.run(["git", "ls-files", "-z"], cwd=ROOT, capture_output=True, text=True, check=True).stdout.split("\0")
        self.assertEqual(CLI.native_include_audit(ROOT, tracked), [])
        kept, CLI.NATIVE_INCLUDE_EXEMPT = CLI.NATIVE_INCLUDE_EXEMPT, set()
        self.addCleanup(setattr, CLI, "NATIVE_INCLUDE_EXEMPT", kept)
        self.assertEqual({"/".join(f.split("/")[:2]) for f, _l, _m, _x in CLI.native_include_audit(ROOT, tracked)}, kept)


if __name__ == "__main__":
    unittest.main()
