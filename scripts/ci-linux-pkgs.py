#!/usr/bin/env python3
"""The two stages of linux-x86_64's workspace unit tests, and the check that together they ran every package once.

linux-x86_64 runs every testable workspace package. Its cli-e2e (steps 5/5b/11) and mt-stress (debug) wait on
`native_cas.ready` so they reuse ws-test's warm CAS instead of compiling the same objects cold beside it; released only
when all ~58 packages had run, that left them under 25 s before the 180 s cap. So ws-test runs in two stages:

  Stage 1 (`--stage1`): `ui`, `host`, `lg`, `film`, `lg_pages`, whose dependency closure holds every package the
           waiters build (examples/jsx_app, lg_shots, examples/worker_app/mt_stress: the self-test proves it), then
           `native_cas.ready` is released;
  Stage 2 (`--rest`):   every other testable package, beside cli-e2e and mt-stress.

Each stage is one whole-workspace `invar test --json --exclude <the other stage's packages>...` call (one
`pionc test --exclude ...` run: shared objects built once, as in the single-stage run).

Usage:
  python3 scripts/ci-linux-pkgs.py [--all]                 # every testable package (Stage 1 first)
  python3 scripts/ci-linux-pkgs.py --stage1                # Stage 1 packages, one per line
  python3 scripts/ci-linux-pkgs.py --rest                  # Stage 2 packages, one per line
  python3 scripts/ci-linux-pkgs.py --verify-json a.json b.json [--merge-out ws_test.json]
                                                           # every package exactly once, none failed, each > 0 passed;
                                                           # --merge-out writes the stages as one `invar test --json`
  python3 scripts/ci-linux-pkgs.py --self-test
"""

from __future__ import annotations

import argparse
import importlib.machinery
import importlib.util
import json
import os
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

STAGE1_PKGS = ("ui", "host", "lg", "film", "lg_pages")
# What waits on native_cas.ready and builds against ws-test's CAS: cli-e2e step 11 (lg_shots), step 6 / 5b
# (examples/jsx_app, damage, halt) and mt-stress's debug build (examples/worker_app/mt_stress).
CAS_WAITERS = ("examples/jsx_app", "lg_shots", "examples/worker_app/mt_stress", "damage", "halt")


def _load(name: str, path: Path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    if spec is None:
        raise RuntimeError(f"failed to create module spec for {path}")
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


# The macOS selector's package discovery, manifest dependency parser and JSON verifier are shared, not copied.
_MAC = _load("_ci_macos_pkgs_for_linux", ROOT / "scripts" / "ci-macos-pkgs.py")


def workspace_graph(root: Path = ROOT) -> tuple[list[str], dict[str, list[str]]]:
    """(every testable workspace package, local dependency edges incl. dev-dependencies of every workspace package)."""
    invar = _MAC._load_invar_module(root)
    all_specs, _ = invar.discover_workspace_pkgs("check")
    # host and film are tested under llvmpipe on linux-x86_64 (LIBGL_ALWAYS_SOFTWARE): count them wherever this runs.
    testable = _MAC.discover_macos_testable_workspace_pkgs(root)
    specs = sorted(set(all_specs) | set(testable))
    dirs = {s: Path(invar.resolve_pkg_dir(s)).resolve() for s in specs}
    by_dir = {d: s for s, d in dirs.items()}
    edges = {}
    for s, d in dirs.items():
        toml = d / "pion.toml"
        txt = toml.read_text(encoding="utf-8") if toml.is_file() else ""
        edges[s] = [by_dir.get(dep, str(dep)) for dep in _MAC.parse_local_dep_dirs(d, txt)]
    return testable, edges


def closure(starts, edges: dict[str, list[str]]) -> set[str]:
    seen: set[str] = set()
    todo = list(starts)
    while todo:
        cur = todo.pop()
        if cur in seen:
            continue
        seen.add(cur)
        todo.extend(edges.get(cur, ()))
    return seen


def split(testable: list[str], stage1: tuple[str, ...] = STAGE1_PKGS) -> tuple[list[str], list[str]]:
    missing = [p for p in stage1 if p not in testable]
    if missing:
        raise RuntimeError(f"Stage 1 packages not among the testable workspace packages: {missing}")
    return list(stage1), [p for p in sorted(testable) if p not in stage1]


def select(root: Path = ROOT) -> tuple[list[str], list[str]]:
    testable, _ = workspace_graph(root)
    return split(testable)


def verify(paths: list[str], expected: list[str]) -> tuple[list[str], dict]:
    errors, summary = _MAC.verify_json_files(paths, expected)
    return [e.replace("macOS ", "").replace(" macOS", "") for e in errors], summary


def merge(paths: list[str]) -> dict:
    """The stages' `invar test --json` outputs as one (the shape `test-invar-cli.sh --only-ws-test-json` checks)."""
    out = {"ok": True, "elapsed_ms": 0, "total_passed": 0, "total_failed": 0, "packages": []}
    for p in paths:
        d = json.loads(Path(p).read_text(encoding="utf-8"))
        out["ok"] = out["ok"] and d.get("ok") is True
        for k in ("elapsed_ms", "total_passed", "total_failed"):
            v = d.get(k, 0)
            out[k] += v if isinstance(v, int) and not isinstance(v, bool) else 0
        out["packages"].extend(d.get("packages") or [])
    return out


def write_merged(paths: list[str], out: str) -> str:
    """Write merge(paths) to out atomically (a temporary file beside it, then os.replace); returns an error or ""."""
    tmp = None
    try:
        data = json.dumps(merge(paths), indent=2) + "\n"
        fd, tmp = tempfile.mkstemp(prefix=".ws_test_merge.", dir=os.path.dirname(os.path.abspath(out)))
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(data)
        os.replace(tmp, out)
        return ""
    except (OSError, ValueError) as exc:
        if tmp:
            try:
                os.unlink(tmp)
            except OSError:
                pass
        return f"cannot write merged JSON to {out}: {exc}"


def self_test(root: Path = ROOT) -> list[str]:
    problems: list[str] = []
    testable, edges = workspace_graph(root)
    stage1, rest = split(testable)

    # 1. Union == every testable package, no overlap, no duplicates.
    if set(stage1) & set(rest):
        problems.append(f"stages overlap: {sorted(set(stage1) & set(rest))}")
    if sorted([*stage1, *rest]) != sorted(testable) or len(set(testable)) != len(testable):
        problems.append("Stage 1 + Stage 2 is not exactly the testable workspace packages")
    if len(testable) < 50:
        problems.append(f"only {len(testable)} testable packages found (expected ~58): discovery broke")
    for req in ("host", "film", "ui", "lg", "examples/jsx_app", "examples/worker_app", "lg_shots", "damage"):
        if req not in testable:
            problems.append(f"expected testable package {req!r} missing: {testable}")
    for forbidden in ("bench_gpu", "host_web", "lg_web", "damage/parity", "packages/damage/parity"):
        if forbidden in testable:
            problems.append(f"non-testable/non-workspace package {forbidden!r} leaked into selection")

    # 2. Every dependency the native_cas.ready waiters build is warmed by Stage 1's closure.
    warm = closure(stage1, edges)
    for w in CAS_WAITERS:
        if w not in edges:
            problems.append(f"CAS waiter {w!r} is not a workspace package")
            continue
        cold = sorted(closure(edges[w], edges) - warm)
        if cold:
            problems.append(f"{w} builds {cold} outside Stage 1's dependency closure")

    # 3. Synthetic split: an unknown Stage 1 package is refused.
    try:
        split(["a", "b"], stage1=("c",))
        problems.append("split accepted a Stage 1 package that is not testable")
    except RuntimeError:
        pass

    # 4. JSON verifier and merger, against the live split.
    all_pkgs = [*stage1, *rest]
    with tempfile.TemporaryDirectory(prefix="ci_linux_pkgs_test_") as td:
        tdp = Path(td)

        def write(name: str, pkgs: list[str], passed=5, failed=0, ok=True, total_failed=None) -> str:
            out = tdp / name
            out.write_text(json.dumps({
                "ok": ok,
                "elapsed_ms": 100,
                "total_passed": (passed if isinstance(passed, int) else 0) * len(pkgs),
                "total_failed": failed * len(pkgs) if total_failed is None else total_failed,
                "packages": [{"pkg": p, "ok": failed == 0, "passed": passed, "failed": failed} for p in pkgs],
            }), encoding="utf-8")
            return str(out)

        s1 = write("s1.json", stage1, passed=100)
        s2 = write("s2.json", rest)
        errs, summary = verify([s1, s2], all_pkgs)
        if errs:
            problems.append(f"valid 2-stage JSON failed: {errs}")
        elif summary["packages"] != len(all_pkgs) or summary["passed"] != 100 * len(stage1) + 5 * len(rest):
            problems.append(f"unexpected summary: {summary}")
        m = merge([s1, s2])
        if not (m["ok"] is True and m["total_failed"] == 0 and len(m["packages"]) == len(all_pkgs)
                and m["total_passed"] == 100 * len(stage1) + 5 * len(rest) and m["elapsed_ms"] == 200):
            problems.append(f"merge of valid stages wrong: { {k: v for k, v in m.items() if k != 'packages'} }")
        cases = {
            "missing package": [s1, write("miss.json", rest[:-1])],
            "duplicate across stages": [s1, write("dup.json", [stage1[0], *rest])],
            "extra package": [s1, write("extra.json", [*rest, "unexpected_pkg"])],
            "failed package": [write("fail.json", stage1, failed=1, ok=False), s2],
            "zero passed": [write("zero.json", stage1, passed=0), s2],
            "bool passed": [write("boolp.json", stage1, passed=True), s2],
            "bool total_failed": [write("boolf.json", stage1, total_failed=False), s2],
            "only one stage": [s1],
            "missing file": [s1, str(tdp / "nope.json")],
        }
        for name, files in cases.items():
            errs, _ = verify(files, all_pkgs)
            if not errs:
                problems.append(f"verify accepted: {name}")
        bad = tdp / "bad.json"
        bad.write_text("{not json", encoding="utf-8")
        errs, _ = verify([s1, str(bad)], all_pkgs)
        if not errs:
            problems.append("verify accepted malformed JSON")
        if merge([write("f2.json", stage1, failed=1, ok=False), s2])["ok"] is not False:
            problems.append("merge of a failed stage is ok")
        out = tdp / "merged.json"
        if write_merged([s1, s2], str(out)) or json.loads(out.read_text(encoding="utf-8"))["packages"] != \
                merge([s1, s2])["packages"] or [p.name for p in tdp.glob(".ws_test_merge.*")]:
            problems.append("write_merged of valid stages did not write exactly the merge")
        if not write_merged([s1, s2], str(tdp / "no_such_dir" / "merged.json")):
            problems.append("write_merged into a missing directory reported success")
        if not write_merged([s1, str(bad)], str(tdp / "merged2.json")) or (tdp / "merged2.json").exists():
            problems.append("write_merged of malformed JSON reported success or left a file")
    return problems


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Split and verify linux-x86_64's two-stage workspace unit tests.")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--all", action="store_true", help="Print every testable package (Stage 1 first)")
    group.add_argument("--stage1", action="store_true", help="Print Stage 1 packages (one per line)")
    group.add_argument("--rest", action="store_true", help="Print Stage 2 packages (one per line)")
    group.add_argument("--verify-json", nargs="+", metavar="PATH", help="Verify the stages' `invar test --json` files")
    group.add_argument("--self-test", action="store_true", help="Run self-tests")
    parser.add_argument("--merge-out", metavar="PATH", help="With --verify-json: write the stages as one JSON")
    args = parser.parse_args(argv)

    if args.self_test:
        problems = self_test(ROOT)
        for p in problems:
            print(f"FAIL: {p}", file=sys.stderr)
        if problems:
            return 1
        stage1, rest = select(ROOT)
        print(f"OK: ci-linux-pkgs.py self-test (stage1={','.join(stage1)}, rest={len(rest)},"
              f" total={len(stage1) + len(rest)})")
        return 0

    stage1, rest = select(ROOT)
    if args.verify_json:
        errors, summary = verify(args.verify_json, [*stage1, *rest])
        for e in errors:
            print(f"FAIL: {e}", file=sys.stderr)
        if errors:
            return 1
        if args.merge_out:
            err = write_merged(args.verify_json, args.merge_out)
            if err:
                print(f"FAIL: {err}", file=sys.stderr)
                return 1
        print(f"OK: linux-x86_64 workspace tests ({summary['packages']} packages, {summary['passed']} passed,"
              f" {summary['elapsed_ms']} ms across {len(args.verify_json)} stages)")
        return 0
    for p in (stage1 if args.stage1 else rest if args.rest else [*stage1, *rest]):
        print(p)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
