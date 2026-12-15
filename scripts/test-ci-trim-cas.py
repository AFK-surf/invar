#!/usr/bin/env python3
"""Exercise upload gates without stopping processes or touching the runner CAS."""

import contextlib
import io
import os
import re
import runpy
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
        step = self.step("macos-cas-seed", "Trim pion CAS")
        self.assertNotIn("PION_CAS_TRIM_USED_SINCE", step)

    def test_linux_partial_cache_still_downloads_cstubs(self):
        step = self.step("linux-x86_64", "Restore pion cstub cache")
        lookup = [line.strip() for line in step.splitlines() if line.strip().startswith("lookup-only:")]
        self.assertEqual(lookup, [
            "lookup-only: ${{ contains(steps.cas-cache.outputs.cache-matched-key, '-full-') }}"
        ])

    def test_only_non_seed_full_cache_skips_cstub_download(self):
        step = self.step("macos-arm64", "Restore pion cstub cache")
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
