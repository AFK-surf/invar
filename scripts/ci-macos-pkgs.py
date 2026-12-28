#!/usr/bin/env python3
"""Dynamic package selector and JSON verifier for macos-arm64 targeted workspace tests.

linux-x86_64 runs the full workspace test suite (`invar test --json` + `--only-ws-test-json`).
On 3-core macos-arm64 (180s hard timeout), running all 60 workspace packages duplicates Linux
coverage and delays `native_cas.ready` for downstream Apple/Metal gates (`embed-host`,
`cli-macos-native`, `jsx-build`, `mt-stress`).

This script computes the exact macOS-targeted testable package set dynamically:
  1. Discover all workspace packages via `scripts/invar` (normalized for macOS so Linux runners
     running `--self-test` see the identical set) and parse `[dependencies]` / `[dev-dependencies]`
     local `path` edges to build the transitive dependency graph.
  2. Include every testable workspace package that:
       - directly declares an Apple or target-agnostic `[link]` section (`[link]`, `[link.test]`,
         `[link.(test.)?(macos|darwin|ios|arm64_apple|amd64_apple)]` or inline `link.*`), OR
       - transitively depends on any workspace package with macOS-exclusive native config
         (`.m`/`.mm` sources, `frameworks`, or `objc` flags inside those link sections), OR
       - belongs to `CORE_PKGS` (`flex`, `view`, `ui`, `player`, `lg`, `halt`, and `updater_cli`: its Mac code is a git
         dependency's, which no `path` edge leads to).
  3. Split into two stages:
       - Stage 1 (`--stage1`): warm `ui` and the native `host` stubs before releasing
         `native_cas.ready`.
       - Stage 2: run `film` separately alongside the remaining suites (`--rest`).
       - `updater_cli` runs separately from the start: it needs nothing of `ui` or `host`.
  4. For each workspace invocation, exclude every testable package outside its slice.
     The separate `--pkg film` and `--pkg updater_cli` invocations can overlap the workspace's serial test execution.

Usage:
  python3 scripts/ci-macos-pkgs.py [--all]                 # print all selected packages (Stage 1 first)
  python3 scripts/ci-macos-pkgs.py --stage1                # print Stage 1 warm-core packages (`ui`, `host`)
  python3 scripts/ci-macos-pkgs.py --rest                  # print Stage 2 packages except film and updater_cli (one per line)
  python3 scripts/ci-macos-pkgs.py --exclude-for-stage1    # testable packages outside Stage 1
  python3 scripts/ci-macos-pkgs.py --exclude-for-rest      # testable packages outside the Stage 2 workspace run
  python3 scripts/ci-macos-pkgs.py --verify-json stage1.json film.json rest.json updater.json
  python3 scripts/ci-macos-pkgs.py --self-test
"""

from __future__ import annotations

import argparse
import importlib.machinery
import importlib.util
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

STAGE1_PKGS = ("ui", "host")
# Suites with an invocation of their own: film (two workers), and updater_cli, which needs nothing of ui or host.
STAGE2_PARALLEL_PKGS = ("film", "updater_cli")
STAGE2_PRIORITY = ("lg", "view", "examples/atlas_pages_check", "lg_shots", "player")
CORE_PKGS = ("flex", "view", "ui", "player", "lg", "halt", "updater_cli")

# Matches all Apple-relevant and target-agnostic link sections supported by pionc manifest parser:
# [link], [link.test], [link.macos], [link.darwin], [link.ios], [link.test.macos], [link.test.darwin],
# [link.test.ios], [link.arm64_apple], [link.amd64_apple], [link.test.arm64_apple], [link.test.amd64_apple].
_APPLE_LINK_TARGETS = r"(?:macos|darwin|ios|arm64_apple|amd64_apple)"
_LINK_SECTION_NAME_RE = re.compile(
    rf"^link(?:\.(?:test(?:\.{_APPLE_LINK_TARGETS})?|{_APPLE_LINK_TARGETS}))?$",
    re.I,
)
_LINK_INLINE_RE = re.compile(
    rf"^\s*link(?:\.(?:test(?:\.{_APPLE_LINK_TARGETS})?|{_APPLE_LINK_TARGETS}))?(?:\s*=|\.[A-Za-z0-9_-]+\s*=)",
    re.I,
)
_SECTION_HEADER_RE = re.compile(r"^\s*\[([^\]]+)\]\s*$")
_MAC_NATIVE_MARKER_RE = re.compile(r"\.mm?\b|\bframeworks\s*=|\bobjc\b|-fobjc-|-lobjc", re.I)
_DEP_PATH_RE = re.compile(r'\bpath\s*=\s*"([^"]+)"')


def _load_invar_module(root: Path = ROOT):
    invar_path = root / "scripts" / "invar"
    loader = importlib.machinery.SourceFileLoader("_invar_cli_for_macos_pkgs", str(invar_path))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    if spec is None:
        raise RuntimeError(f"failed to create module spec for {invar_path}")
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


def _strip_toml_comment(line: str) -> str:
    return re.sub(r'#(?=(?:[^"]*"[^"]*")*[^"]*$).*', "", line)


def _extract_apple_link_lines(toml_text: str) -> tuple[bool, list[str]]:
    """Return `(has_matching_link, relevant_lines)` for Apple/target-agnostic link configs."""
    has_link = False
    relevant_lines: list[str] = []
    in_matching_section = False

    for raw in toml_text.splitlines():
        line = _strip_toml_comment(raw).strip()
        if not line:
            continue
        m = _SECTION_HEADER_RE.match(line)
        if m:
            sec_name = m.group(1).strip()
            in_matching_section = bool(_LINK_SECTION_NAME_RE.match(sec_name))
            if in_matching_section:
                has_link = True
            continue
        if in_matching_section:
            relevant_lines.append(line)
            continue
        # Inline link.* outside a [link.*] section: ensure it is not a non-Apple target like link.linux.
        if _LINK_INLINE_RE.match(line):
            key = line.split("=", 1)[0].strip().lower()
            parts = key.split(".")
            # Reject non-Apple platform keys such as link.linux.libs or link.test.windows.libs.
            if len(parts) >= 2 and parts[1] in ("linux", "windows", "android", "amd64_win", "arm64_win", "wasm32"):
                continue
            if len(parts) >= 3 and parts[1] == "test" and parts[2] in (
                "linux", "windows", "android", "amd64_win", "arm64_win", "wasm32"
            ):
                continue
            has_link = True
            relevant_lines.append(line)

    return has_link, relevant_lines


def has_macos_link_config(toml_text: str) -> bool:
    """Return True if a pion.toml declares an Apple or target-agnostic link configuration."""
    has_link, _ = _extract_apple_link_lines(toml_text)
    return has_link


def has_macos_exclusive_native(toml_text: str) -> bool:
    """Return True if an Apple/generic link section references macOS-exclusive native artifacts (.m/.mm/frameworks/objc)."""
    has_link, lines = _extract_apple_link_lines(toml_text)
    if not has_link:
        return False
    return bool(_MAC_NATIVE_MARKER_RE.search("\n".join(lines)))


def parse_local_dep_dirs(pkg_dir: Path, toml_text: str) -> list[Path]:
    """Extract resolved local dependency directories from [dependencies] and [dev-dependencies]."""
    deps: list[Path] = []
    in_dep_section = False
    for raw in toml_text.splitlines():
        line = _strip_toml_comment(raw).strip()
        if not line:
            continue
        m = _SECTION_HEADER_RE.match(line)
        if m:
            sec = m.group(1).strip().lower()
            in_dep_section = sec in ("dependencies", "dev-dependencies")
            continue
        if in_dep_section:
            for pm in _DEP_PATH_RE.finditer(line):
                rel = pm.group(1)
                deps.append((pkg_dir / rel).resolve())
    return deps


def discover_macos_testable_workspace_pkgs(root: Path = ROOT) -> list[str]:
    """Return all workspace packages testable on macOS, aligned with `scripts/invar`."""
    invar = _load_invar_module(root)
    pkgs, skipped = invar.discover_workspace_pkgs("test")
    selected = set(pkgs)
    # When invoked on Linux without DISPLAY/LIBGL_ALWAYS_SOFTWARE (e.g. ci-check-placement.py
    # in linux-web-android), `discover_workspace_pkgs("test")` skips GPU_DISPLAY_TEST_PKGS
    # (`host`, `film`). Re-include them here because macos-arm64 always runs them.
    gpu_pkgs = getattr(invar, "GPU_DISPLAY_TEST_PKGS", set())
    wasm_only = getattr(invar, "WASM32_ONLY_PKGS", set())
    for sk in skipped:
        spec = sk.get("pkg", "")
        if not spec or spec in wasm_only:
            continue
        base_name = spec.split("/")[-1]
        if spec in gpu_pkgs or base_name in gpu_pkgs:
            pdir = invar.resolve_pkg_dir(spec)
            if os.path.isdir(pdir) and invar._pkg_has_tests(pdir):
                selected.add(spec)
    return sorted(selected)


def select_from_graph(
    all_pkg_dirs: dict[str, Path],
    testable_pkgs: list[str],
    core_pkgs: tuple[str, ...] = CORE_PKGS,
    stage1_pkgs: tuple[str, ...] = STAGE1_PKGS,
) -> tuple[list[str], list[str]]:
    """Compute `(stage1_pkgs, rest_pkgs)` from a package-name -> directory map and testable list."""
    testable_set = set(testable_pkgs)
    missing_core = [p for p in core_pkgs if p not in testable_set]
    if missing_core:
        raise RuntimeError(f"core macOS packages not found in testable workspace packages: {missing_core}")

    dir_to_spec: dict[Path, str] = {}
    toml_cache: dict[str, str] = {}
    direct_link_pkgs: set[str] = set()
    mac_exclusive_pkgs: set[str] = set()

    for spec, pdir in all_pkg_dirs.items():
        resolved = pdir.resolve()
        dir_to_spec[resolved] = spec
        toml_path = resolved / "pion.toml"
        if not toml_path.is_file():
            continue
        txt = toml_path.read_text(encoding="utf-8")
        toml_cache[spec] = txt
        if has_macos_link_config(txt):
            direct_link_pkgs.add(spec)
        if has_macos_exclusive_native(txt):
            mac_exclusive_pkgs.add(spec)

    dep_edges: dict[str, list[str]] = {}
    for spec, txt in toml_cache.items():
        pdir = all_pkg_dirs[spec].resolve()
        edges: list[str] = []
        for dep_dir in parse_local_dep_dirs(pdir, txt):
            dep_spec = dir_to_spec.get(dep_dir)
            if dep_spec:
                edges.append(dep_spec)
        dep_edges[spec] = edges

    def _transitively_uses_mac_exclusive(start: str) -> bool:
        seen: set[str] = set()
        stack = [start]
        while stack:
            cur = stack.pop()
            if cur in seen:
                continue
            seen.add(cur)
            if cur in mac_exclusive_pkgs:
                return True
            for nxt in dep_edges.get(cur, ()):
                if nxt not in seen:
                    stack.append(nxt)
        return False

    selected: set[str] = set(core_pkgs)
    for spec in testable_pkgs:
        if spec in direct_link_pkgs or _transitively_uses_mac_exclusive(spec):
            selected.add(spec)

    missing_stage1 = [p for p in stage1_pkgs if p not in selected]
    if missing_stage1:
        raise RuntimeError(f"stage1 packages {missing_stage1!r} missing from selected macOS packages")

    remaining = selected.difference(stage1_pkgs)
    rest = [p for p in STAGE2_PRIORITY if p in remaining]
    rest.extend(sorted(remaining.difference(rest)))
    return list(stage1_pkgs), rest


def select_macos_pkgs(root: Path = ROOT) -> tuple[list[str], list[str], list[str]]:
    """Return `(stage1, parallel, rest)` for macos-arm64 targeted tests."""
    invar = _load_invar_module(root)
    all_check_pkgs, _ = invar.discover_workspace_pkgs("check")
    testable = discover_macos_testable_workspace_pkgs(root)
    all_specs = sorted(set(all_check_pkgs) | set(testable))
    all_pkg_dirs = {spec: Path(invar.resolve_pkg_dir(spec)) for spec in all_specs}
    stage1, remaining = select_from_graph(all_pkg_dirs, testable)
    if not set(STAGE2_PARALLEL_PKGS) <= set(remaining):
        raise RuntimeError("parallel packages must be selected for macOS Stage 2")
    return stage1, list(STAGE2_PARALLEL_PKGS), [p for p in remaining if p not in STAGE2_PARALLEL_PKGS]


def _strict_int(value) -> int | None:
    """Return int only if value is a true int (rejecting bool, float, str, None)."""
    if isinstance(value, bool) or not isinstance(value, int):
        return None
    return value


def verify_json_files(paths: list[str], expected_pkgs: list[str]) -> tuple[list[str], dict[str, int]]:
    """Validate one or more `invar test --json` outputs against `expected_pkgs`."""
    errors: list[str] = []
    expected_set = set(expected_pkgs)
    seen: dict[str, int] = {}
    total_passed = 0
    total_elapsed_ms = 0

    if not paths:
        return ["no JSON files provided to --verify-json"], {"packages": 0, "passed": 0, "elapsed_ms": 0}

    for raw_path in paths:
        p = Path(raw_path)
        if not p.is_file():
            errors.append(f"JSON file not found: {raw_path}")
            continue
        try:
            data = json.loads(p.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            errors.append(f"{raw_path}: invalid JSON ({exc})")
            continue
        if not isinstance(data, dict):
            errors.append(f"{raw_path}: top-level JSON must be an object")
            continue
        if data.get("ok") is not True:
            errors.append(f"{raw_path}: ok is not True ({data.get('ok')!r})")
        tf = _strict_int(data.get("total_failed"))
        if tf is None or tf != 0:
            errors.append(f"{raw_path}: total_failed={data.get('total_failed')!r} (expected int 0)")
        pkgs = data.get("packages")
        if not isinstance(pkgs, list) or not pkgs:
            errors.append(f"{raw_path}: packages must be a non-empty list")
            continue
        elapsed = _strict_int(data.get("elapsed_ms", 0))
        if elapsed is not None:
            total_elapsed_ms += elapsed

        for entry in pkgs:
            if not isinstance(entry, dict):
                errors.append(f"{raw_path}: non-object package entry {entry!r}")
                continue
            name = entry.get("pkg")
            if not isinstance(name, str) or not name:
                errors.append(f"{raw_path}: package entry missing pkg name: {entry!r}")
                continue
            if name in seen:
                errors.append(f"{raw_path}: duplicate package result for {name!r}")
                continue
            if entry.get("ok") is not True:
                errors.append(f"{raw_path}: package {name!r} failed (ok={entry.get('ok')!r})")
            failed = _strict_int(entry.get("failed"))
            if failed is None or failed != 0:
                errors.append(f"{raw_path}: package {name!r} has failed={entry.get('failed')!r} (expected int 0)")
            passed = _strict_int(entry.get("passed"))
            if passed is None or passed <= 0:
                errors.append(f"{raw_path}: package {name!r} has passed={entry.get('passed')!r} (expected int > 0)")
            else:
                total_passed += passed
            seen[name] = passed if passed is not None else 0

    missing = sorted(expected_set - set(seen))
    extra = sorted(set(seen) - expected_set)
    if missing:
        errors.append(f"missing expected macOS packages: {missing}")
    if extra:
        errors.append(f"unexpected extra packages in macOS test JSON: {extra}")

    return errors, {"packages": len(seen), "passed": total_passed, "elapsed_ms": total_elapsed_ms}


def self_test(root: Path = ROOT) -> list[str]:
    """Run deterministic self-tests on link parsing, transitive selection, and JSON verification."""
    problems: list[str] = []

    # 1. Link config parser checks (covering all pionc manifest link sections).
    toml_cases = [
        ('[link]\nlibs = ["z"]\n', True, False),
        ('[link.test]\nlibs = ["z"]\n', True, False),
        ('[link.macos]\nframeworks = ["Metal"]\n', True, True),
        ('[link.darwin]\nlibs = ["z"]\n', True, False),
        ('[link.ios]\nframeworks = ["UIKit"]\n', True, True),
        ('[link.test.macos]\nsources = ["helper.m"]\n', True, True),
        ('[link.test.darwin]\nlibs = ["z"]\n', True, False),
        ('[link.test.ios]\nframeworks = ["Foundation"]\n', True, True),
        ('[link.arm64_apple]\nsources = ["bridge.mm"]\n', True, True),
        ('[link.amd64_apple]\nc_flags = ["-fobjc-arc"]\n', True, True),
        ('[link.test.arm64_apple]\nframeworks = ["Cocoa"]\n', True, True),
        ('[link.test.amd64_apple]\nlibs = ["z"]\n', True, False),
        ('link.macos = { frameworks = ["AppKit"] }\n', True, True),
        ('link.test.arm64_apple.libs = ["z"]\n', True, False),
        ('# [link.macos]\n[link.linux]\nlibs = ["m"]\n', False, False),
        ('[link.windows]\nlibs = ["user32"]\n', False, False),
        ('[link.test.linux]\nlibs = ["m"]\n', False, False),
        ('link.linux.libs = ["m"]\n', False, False),
        ('[package]\nname = "pure"\n', False, False),
    ]
    for snippet, want_link, want_excl in toml_cases:
        got_link = has_macos_link_config(snippet)
        got_excl = has_macos_exclusive_native(snippet)
        if got_link != want_link:
            problems.append(f"has_macos_link_config({snippet!r}) = {got_link}, want {want_link}")
        if got_excl != want_excl:
            problems.append(f"has_macos_exclusive_native({snippet!r}) = {got_excl}, want {want_excl}")

    # 2. Synthetic transitive dependency test: pure pkg B depends on [link.macos] native pkg A -> B selected,
    #    while pure pkg D depending only on pure pkg C (or non-exclusive [link.macos] pkg E) is NOT selected.
    with tempfile.TemporaryDirectory(prefix="ci_macos_pkgs_graph_") as gd:
        gd_path = Path(gd)
        for name, toml in (
            ("pkg_a", '[package]\nname = "pkg_a"\n[link.macos]\nframeworks = ["Foundation"]\n'),
            ("pkg_b", '[package]\nname = "pkg_b"\n[dependencies]\npkg_a = { path = "../pkg_a" }\n'),
            ("pkg_c", '[package]\nname = "pkg_c"\n'),
            ("pkg_d", '[package]\nname = "pkg_d"\n[dependencies]\npkg_c = { path = "../pkg_c" }\n'),
            ("pkg_e", '[package]\nname = "pkg_e"\n[link.macos]\nc_sources = ["posix.c"]\n'),
            ("pkg_f", '[package]\nname = "pkg_f"\n[dev-dependencies]\npkg_e = { path = "../pkg_e" }\n'),
            ("pkg_g", '[package]\nname = "pkg_g"\n[dev-dependencies]\npkg_a = { path = "../pkg_a" }\n'),
            ("lg", '[package]\nname = "lg"\n'),
        ):
            d = gd_path / name
            d.mkdir()
            (d / "pion.toml").write_text(toml, encoding="utf-8")
        pkg_dirs = {name: gd_path / name for name in ("pkg_a", "pkg_b", "pkg_c", "pkg_d", "pkg_e", "pkg_f", "pkg_g", "lg")}
        s1, s2 = select_from_graph(
            pkg_dirs,
            testable_pkgs=["pkg_a", "pkg_b", "pkg_c", "pkg_d", "pkg_e", "pkg_f", "pkg_g", "lg"],
            core_pkgs=("lg",),
            stage1_pkgs=("lg", "pkg_a"),
        )
        if s1 != ["lg", "pkg_a"] or "lg" in s2 or "pkg_a" in s2:
            problems.append(f"synthetic stage split: stage1={s1}, rest={s2}")
        got_set = {*s1, *s2}
        want_set = {"lg", "pkg_a", "pkg_b", "pkg_e", "pkg_g"}
        if got_set != want_set:
            problems.append(f"synthetic transitive graph: got {sorted(got_set)}, want {sorted(want_set)}")

    # 3. Live workspace selection checks.
    stage1, parallel, rest = select_macos_pkgs(root)
    all_pkgs = [*stage1, *parallel, *rest]
    testable = set(discover_macos_testable_workspace_pkgs(root))
    if len(testable) < 60:
        problems.append(f"expected >= 60 testable packages, found {len(testable)}")

    def output(flag: str) -> list[str]:
        return subprocess.check_output(
            [sys.executable, str(root / "scripts" / "ci-macos-pkgs.py"), flag], text=True
        ).splitlines()

    if not all((stage1, parallel, rest)) or set(all_pkgs) != set(output("--all")):
        problems.append("the nonempty slices must cover the selected macOS packages")
    if not set(all_pkgs) <= testable or len(set(all_pkgs)) != len(all_pkgs):
        problems.append("stages must partition the selected macOS packages")
    for flag, stage in (("--exclude-for-stage1", stage1), ("--exclude-for-rest", rest)):
        excluded = output(flag)
        if excluded != sorted(testable - set(stage)) or testable - set(excluded) != set(stage):
            problems.append(f"{flag} must exclude exactly the testable packages outside {stage!r}")
    if stage1 != ["ui", "host"] or parallel != ["film", "updater_cli"]:
        problems.append(f"unexpected warm or parallel slice: {stage1!r}, {parallel!r}")
    if rest[:2] != ["lg", "view"] or rest[:len(STAGE2_PRIORITY)] != list(STAGE2_PRIORITY):
        problems.append(f"expected the longest suites first in stage2, got {rest!r}")
    tail = rest[len(STAGE2_PRIORITY):]
    if tail != sorted(tail):
        problems.append(f"expected alphabetical order after priority packages, got {tail!r}")
    for req in (*CORE_PKGS, "damage/parity", "bench", "film", "host", "hostapi", "lg_shots"):
        if req not in all_pkgs:
            problems.append(f"expected package {req!r} missing from selection: {all_pkgs}")
    for forbidden in ("bench_gpu", "packages/damage/parity", "host_web", "lg_web"):
        if forbidden in all_pkgs:
            problems.append(f"non-testable/non-workspace package {forbidden!r} leaked into selection")

    # 4. JSON verifier positive and negative tests.
    with tempfile.TemporaryDirectory(prefix="ci_macos_pkgs_test_") as td:
        td_path = Path(td)

        def write_json(name: str, obj) -> str:
            out = td_path / name
            out.write_text(json.dumps(obj), encoding="utf-8")
            return str(out)

        ok_stage1 = write_json("ok1.json", {
            "ok": True,
            "elapsed_ms": 1200,
            "total_passed": 100 * len(stage1),
            "total_failed": 0,
            "packages": [{"pkg": p, "ok": True, "passed": 100, "failed": 0} for p in stage1],
        })
        ok_film, ok_updater = (write_json(f"{p}.json", {
            "ok": True, "total_failed": 0,
            "packages": [{"pkg": p, "ok": True, "passed": 1, "failed": 0}],
        }) for p in parallel)
        ok_stage2 = write_json("ok2.json", {
            "ok": True,
            "elapsed_ms": 3400,
            "total_passed": 5 * len(rest),
            "total_failed": 0,
            "packages": [{"pkg": p, "ok": True, "passed": 5, "failed": 0} for p in rest],
        })
        errs, summary = verify_json_files([ok_stage1, ok_film, ok_updater, ok_stage2], all_pkgs)
        if errs:
            problems.append(f"valid JSON files unexpectedly failed: {errs}")
        elif summary["packages"] != len(all_pkgs) or summary["passed"] != 100 * len(stage1) + 2 + 5 * len(rest):
            problems.append(f"unexpected summary for valid JSON: {summary}")

        for files in ([ok_stage1, ok_updater, ok_stage2], [ok_stage1, ok_film, ok_stage2], [ok_stage1, ok_film, ok_film, ok_updater, ok_stage2]):
            errs, _ = verify_json_files(files, all_pkgs)
            if not errs:
                problems.append("verify_json_files accepted missing or duplicate film or updater_cli results")

        # Missing one package must fail.
        missing_stage2 = write_json("missing.json", {
            "ok": True,
            "elapsed_ms": 1000,
            "total_passed": 5 * max(0, len(rest) - 1),
            "total_failed": 0,
            "packages": [{"pkg": p, "ok": True, "passed": 5, "failed": 0} for p in rest if p != "damage/parity"],
        })
        errs, _ = verify_json_files([ok_stage1, ok_film, ok_updater, missing_stage2], all_pkgs)
        if not errs:
            problems.append("verify_json_files accepted JSON missing an expected package")

        # Zero passed package must fail.
        zero_stage1 = write_json("zero.json", {
            "ok": True,
            "elapsed_ms": 500,
            "total_passed": 0,
            "total_failed": 0,
            "packages": [{"pkg": stage1[0], "ok": True, "passed": 0, "failed": 0}] + [{"pkg": p, "ok": True, "passed": 100, "failed": 0} for p in stage1[1:]],
        })
        errs, _ = verify_json_files([zero_stage1, ok_film, ok_updater, ok_stage2], all_pkgs)
        if not errs:
            problems.append("verify_json_files accepted package with passed=0")

        # Booleans masquerading as ints must fail (bool is a subclass of int in Python).
        bool_passed = write_json("bool_passed.json", {
            "ok": True,
            "elapsed_ms": 500,
            "total_passed": 1,
            "total_failed": 0,
            "packages": [{"pkg": stage1[0], "ok": True, "passed": True, "failed": 0}] + [{"pkg": p, "ok": True, "passed": 100, "failed": 0} for p in stage1[1:]],
        })
        errs, _ = verify_json_files([bool_passed, ok_film, ok_updater, ok_stage2], all_pkgs)
        if not errs:
            problems.append("verify_json_files accepted bool True for passed")

        bool_failed = write_json("bool_failed.json", {
            "ok": True,
            "elapsed_ms": 500,
            "total_passed": 100,
            "total_failed": False,
            "packages": [{"pkg": stage1[0], "ok": True, "passed": 100, "failed": False}] + [{"pkg": p, "ok": True, "passed": 100, "failed": 0} for p in stage1[1:]],
        })
        errs, _ = verify_json_files([bool_failed, ok_film, ok_updater, ok_stage2], all_pkgs)
        if not errs:
            problems.append("verify_json_files accepted bool False for total_failed/failed")

        # Failed stage must fail.
        fail_stage1 = write_json("fail.json", {
            "ok": False,
            "elapsed_ms": 500,
            "total_passed": 99,
            "total_failed": 1,
            "packages": [{"pkg": stage1[0], "ok": False, "passed": 99, "failed": 1}] + [{"pkg": p, "ok": True, "passed": 100, "failed": 0} for p in stage1[1:]],
        })
        errs, _ = verify_json_files([fail_stage1, ok_film, ok_updater, ok_stage2], all_pkgs)
        if not errs:
            problems.append("verify_json_files accepted failed stage")

        # Duplicate package across stages must fail.
        dup_stage2 = write_json("dup.json", {
            "ok": True,
            "elapsed_ms": 1000,
            "total_passed": 5 * (len(rest) + 1),
            "total_failed": 0,
            "packages": [{"pkg": p, "ok": True, "passed": 5, "failed": 0} for p in [stage1[0], *rest]],
        })
        errs, _ = verify_json_files([ok_stage1, ok_film, ok_updater, dup_stage2], all_pkgs)
        if not errs:
            problems.append("verify_json_files accepted duplicate package across stages")

        # Extra unexpected package must fail.
        extra_stage2 = write_json("extra.json", {
            "ok": True,
            "elapsed_ms": 1000,
            "total_passed": 5 * (len(rest) + 1),
            "total_failed": 0,
            "packages": [{"pkg": p, "ok": True, "passed": 5, "failed": 0} for p in [*rest, "unexpected_pkg"]],
        })
        errs, _ = verify_json_files([ok_stage1, ok_film, ok_updater, extra_stage2], all_pkgs)
        if not errs:
            problems.append("verify_json_files accepted unexpected extra package")

        # Missing file must fail.
        errs, _ = verify_json_files([str(td_path / "does_not_exist.json")], all_pkgs)
        if not errs:
            problems.append("verify_json_files accepted missing file")

    return problems


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Select and verify macos-arm64 targeted workspace test packages.")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--all", action="store_true", help="Print all selected packages (Stage 1 first)")
    group.add_argument("--stage1", action="store_true", help="Print Stage 1 warm-core packages (one per line)")
    group.add_argument("--rest", action="store_true", help="Print Stage 2 packages except film and updater_cli (one per line)")
    group.add_argument("--exclude-for-stage1", action="store_true", help="Print testable packages outside Stage 1")
    group.add_argument("--exclude-for-rest", action="store_true", help="Print testable packages outside the Stage 2 workspace run")
    group.add_argument("--verify-json", nargs="+", metavar="PATH", help="Verify one or more `invar test --json` files")
    group.add_argument("--self-test", action="store_true", help="Run self-tests")
    args = parser.parse_args(argv)

    if args.self_test:
        problems = self_test(ROOT)
        if problems:
            for p in problems:
                print(f"FAIL: {p}", file=sys.stderr)
            return 1
        stage1, parallel, rest = select_macos_pkgs(ROOT)
        print(f"OK: ci-macos-pkgs.py self-test (stage1={','.join(stage1)}, parallel={','.join(parallel)}, rest={len(rest)}, total={len(stage1) + len(parallel) + len(rest)})")
        return 0

    stage1, parallel, rest = select_macos_pkgs(ROOT)
    all_pkgs = [*stage1, *parallel, *rest]

    if args.verify_json:
        errors, summary = verify_json_files(args.verify_json, all_pkgs)
        if errors:
            for e in errors:
                print(f"FAIL: {e}", file=sys.stderr)
            return 1
        print(
            f"OK: macOS targeted tests ({summary['packages']} packages, "
            f"{summary['passed']} passed, {summary['elapsed_ms']} ms across {len(args.verify_json)} stages)"
        )
        return 0

    if args.exclude_for_stage1 or args.exclude_for_rest:
        stage = stage1 if args.exclude_for_stage1 else rest
        packages = sorted(set(discover_macos_testable_workspace_pkgs(ROOT)) - set(stage))
    else:
        packages = stage1 if args.stage1 else rest if args.rest else all_pkgs
    for pkg in packages:
        print(pkg)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
