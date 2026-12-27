#!/usr/bin/env python3
"""Exercise upload gates without stopping processes or touching the runner CAS."""

import contextlib
import io
import os
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch


def load(script):
    return runpy.run_path(str(Path(__file__).with_name(script)))["main"]


trim = load("ci-trim-cas.py")
partial = load("ci-prepare-partial-cas.py")


class WorkflowCacheTests(unittest.TestCase):
    def step(self, job, name):
        workflow = Path(__file__).resolve().parents[1] / ".github/workflows/ci.yml"
        jobs_of = runpy.run_path(str(Path(__file__).with_name("ci-check-placement.py")))["jobs_of"]
        lines = jobs_of(workflow.read_text())[job]
        steps = re.split(r"^      - ", "\n".join(lines), flags=re.MULTILINE)
        matches = [step for step in steps if step.startswith("name: " + name)]
        self.assertEqual(len(matches), 1, (job, name))
        return matches[0]

    def test_seed_preserves_objects_outside_workspace_tests(self):
        for job in ("macos-cas-seed", "linux-cas-seed", "linux-web-cas-seed"):
            with self.subTest(job=job):
                step = self.step(job, "Trim pion CAS")
                self.assertNotIn("PION_CAS_TRIM_USED_SINCE", step)

    def test_only_non_seed_full_cache_skips_cstub_download(self):
        for job in ("macos-arm64", "linux-x86_64"):
            with self.subTest(job=job):
                step = self.step(job, "Restore pion cstub cache")
                lookup = [line.strip() for line in step.splitlines() if line.strip().startswith("lookup-only:")]
                self.assertEqual(lookup, [
                    "lookup-only: ${{ contains(steps.cas-cache.outputs.cache-matched-key, '-full-') && "
                    "!contains(steps.cas-cache.outputs.cache-matched-key, '-seed-') }}"
                ])


class TrimTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.cas = self.root / "cas"
        (self.cas / "obj").mkdir(parents=True)
        self.obj = self.cas / "obj/a.o"
        self.obj.write_bytes(b"a")
        self.index = self.cas / "index.tsv"
        self.index.write_text("a\t1\t123\n")
        self.output = self.root / "out"
        self.summary = self.root / "summary"
        self.env = dict(PION_CACHE_DIR=str(self.cas), PIONC="compiler",
                        GITHUB_OUTPUT=str(self.output), GITHUB_STEP_SUMMARY=str(self.summary),
                        PION_CAS_TRIM_USED_SINCE="1800000000")
        self.result = subprocess.CompletedProcess([], 0, '{"ok":true,"after_bytes":1}', "")

    def invoke(self, entry=trim, *, ok=True, rc=0, remaining=0, seed=False, error=None):
        self.output.write_text("")
        with patch.dict(os.environ, self.env, clear=True), patch.object(
            sys, "argv", ["prepare", "--prepare-seed"] if seed else ["script"]
        ), patch.dict(partial.__globals__, {"stop_processes": lambda *_: (1, remaining)}), patch(
            "subprocess.run", return_value=self.result, side_effect=error
        ) as run, contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(entry(), rc)
        key = "ok" if entry is trim else "ready" if seed else "has_cas"
        self.assertEqual(self.output.read_text(), f"{key}={str(ok).lower()}\n")
        self.assertLessEqual(run.call_count, 1)
        return run.call_args.args[0] if run.called else []

    def test_full(self):
        (self.cas / "pins").mkdir()
        self.env.update(PION_CAS_TRIM_DROP_SSA="1", PION_CAS_TRIM_DROP_BIN="1",
                        PION_CAS_TRIM_MAX_MB="800", PION_CAS_TRIM_GIT_DIR="isolated",
                        PION_CAS_TRIM_LOCKS=f"{self.obj},{self.index}")
        self.assertEqual(self.invoke(), [
            "compiler", "cache", "pack-ci", "--json", "--drop-ssa", "--drop-bin",
            "--used-since", "1800000000", "--locks", f"{self.obj},{self.index}",
            "--max-mb", "800", "--git-dir", "isolated"])
        self.assertFalse((self.cas / "pins").exists())
        self.assertIn("indexed", self.summary.read_text())

    def test_unused_git_packages(self):
        rev, sparse = "a" * 40, "b" * 40
        checkout = self.cas / "git/checkouts" / rev
        files = {
            "pion.toml": "[workspace]",
            "docs/a.md": "",
            "packages/app/pion.toml": '[link]\nc_sources = ["../glue/a.c"]\n[dependencies]\nbase = { path = "../base" }',
            "packages/app/native/a.c": '#include "../../header/a.h"\n#include "../own.h"',
            "packages/base/pion.toml": '[dev-dependencies]\nleaf = { path = "../leaf" }',
            "packages/base/bench/deep/pion.toml": '[dependencies]\nbenched = { path = "../../../benched" }',
            "packages/loose/README.md": "",
        }
        for name in ("leaf", "glue", "header", "benched", "locked", "unused", "unused2"):
            files[f"packages/{name}/pion.toml"] = ""
        files["packages/unused/src/a.pion"] = ""
        lock = self.root / "pion.lock"

        def packages(*subdirs, **changed):
            for name, text in {**files, **{f"packages/{k}/pion.toml": v for k, v in changed.items()}}.items():
                (checkout / name).parent.mkdir(parents=True, exist_ok=True)
                (checkout / name).write_text(text)
            lock.write_text("version = 1\n" + "".join(
                f'\n[[package]]\nname = "x"\nrev = "{r}"\nsubdir = "{s}"\n' for r, s in subdirs))
            self.env["PION_CAS_TRIM_LOCKS"] = f"{lock},{lock}"
            self.invoke()
            self.assertTrue((checkout / "docs/a.md").is_file())
            return {path.name for path in (checkout / "packages").iterdir()}

        everything = {name.split("/")[1] for name in files if name.startswith("packages/")}
        needed = {"app", "base", "leaf", "glue", "header", "benched"}
        self.assertEqual(packages((rev, "packages/app")), needed | {"loose"})
        self.assertEqual(packages((rev, "packages/app"), (rev, "packages/locked")), needed | {"loose", "locked"})
        # What it cannot follow keeps everything.
        self.assertEqual(packages((sparse, "packages/app")), everything)
        self.assertEqual(packages((rev, "packages/app"), (rev, "")), everything)
        self.assertEqual(packages((rev, "packages/app"), (rev, "packages/gone")), everything)
        self.assertEqual(packages((rev, "packages/app"), leaf="[dependencies]\nx = { workspace = true }"), everything)
        self.assertEqual(packages((rev, "packages/app"), leaf='[dependencies]\nx = { path = "../../tools/x" }'), everything)
        self.result = subprocess.CompletedProcess([], 1, "", "")
        lock.write_text(f'[[package]]\nrev = "{rev}"\nsubdir = "packages/app"\n')
        self.invoke(ok=False)
        self.assertEqual({path.name for path in (checkout / "packages").iterdir()}, everything)

    def test_unused_sparse_packages(self):
        lock = self.root / "pion.lock"
        self.env["PION_CAS_TRIM_LOCKS"] = str(lock)

        def kept(rev, locked, *others):
            checkout = self.cas / "git/sparse" / rev
            shutil.rmtree(checkout, ignore_errors=True)
            for name in (*(f"packages/{name}/pion.toml" for name in {*locked, "fetched"}), "common.h",
                         *(f"packages/{name}/native/a.h" for name in (*others, "unused"))):
                (checkout / name).parent.mkdir(parents=True, exist_ok=True)
                (checkout / name).write_text("")
            (checkout / "packages/common.h").symlink_to("unused/native/a.h")
            lock.write_text("".join(f'[[package]]\nrev = "{rev}"\nsubdir = "packages/{name}"\n' for name in locked))
            self.invoke()
            self.assertTrue((checkout / "common.h").is_file())
            left = {path.name for path in (checkout / "packages").iterdir() if path.is_dir()}
            self.assertEqual("unused" in left, (checkout / "packages/common.h").is_file())
            return left

        known = trim.__globals__["SPARSE_PACKAGES"]
        self.assertTrue(known)
        for rev, (locked, others) in known.items():
            self.assertRegex(rev, r"^[0-9a-f]{40}$")
            everything = {*locked, *others, "fetched", "unused"}
            self.assertEqual(kept(rev, locked, *others), everything - {"unused"})
            # Another revision, or another set of subdirs than the one that was built: everything stays.
            self.assertEqual(kept("c" * 40, locked, *others), everything)
            self.assertEqual(kept(rev, {*locked, "new"}, *others), everything | {"new"})
            self.assertEqual(kept(rev, {*locked, "../tools"}, *others), everything)

    def test_web_and_windows(self):
        self.assertEqual(self.invoke()[4:], ["--used-since", "1800000000"])
        self.env.update(PION_CAS_TRIM_DROP_TESTBIN="1", PION_CAS_TRIM_USED_SINCE="")
        self.assertEqual(self.invoke()[4:], ["--drop-testbin"])

    def test_partial(self):
        self.env.update(PION_CAS_TRIM_DROP_SSA="1", PION_CAS_TRIM_DROP_BIN="1",
                        PION_CAS_TRIM_LOCKS=str(self.index))
        self.assertEqual(self.invoke(partial)[4:], [
            "--drop-ssa", "--drop-bin", "--locks", str(self.index), "--max-mb", "800"])
        self.assertEqual(self.invoke(partial, seed=True), [])
        self.assertEqual(self.invoke(partial, remaining=1, ok=False), [])
        self.obj.unlink()
        self.invoke(partial, ok=False)

    def test_invalid_options(self):
        for key, values in (("USED_SINCE", ["0", "1700000000", "1800000000.1", "+1800000000", "1e10"]),
                            ("MAX_MB", ["0", "-2", "1.2"]), ("LOCKS", [f"{self.index},missing", ","])):
            for value in values:
                with self.subTest(key=key, value=value), patch.dict(self.env, {"PION_CAS_TRIM_" + key: value}):
                    self.assertEqual(self.invoke(ok=False), [])

    def test_missing_inputs(self):
        for key in ("PIONC", "PION_CACHE_DIR"):
            with patch.dict(self.env, {key: ""}):
                for entry in (trim, partial):
                    self.assertEqual(self.invoke(entry, ok=False), [])
        self.index.unlink()
        for entry in (trim, partial):
            self.assertEqual(self.invoke(entry, ok=False), [])

    def test_invalid_reports(self):
        for report in ("bad", "[]", '{"ok":false,"after_bytes":1}', '{"ok":1,"after_bytes":1}',
                       '{"ok":true}', '{"ok":true,"after_bytes":0}', '{"ok":true,"after_bytes":true}',
                       '{"ok":true,"after_bytes":1,"a":[{"b":{"failed_evictions":1}}]}'):
            self.result.stdout = report
            for entry in (trim, partial):
                with self.subTest(report=report, entry=entry):
                    self.invoke(entry, ok=False)

    def test_process_failure(self):
        for entry in (trim, partial):
            self.invoke(entry, ok=False, error=subprocess.TimeoutExpired("compiler", 45))
            self.invoke(entry, ok=False, error=PermissionError())
        self.result.returncode = 2
        self.invoke(ok=False)
        self.invoke(partial, ok=False)
        self.env["PION_CAS_TRIM_REQUIRED"] = "1"
        self.invoke(ok=False, rc=1)


if __name__ == "__main__":
    unittest.main()
