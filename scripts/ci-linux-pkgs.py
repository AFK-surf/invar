#!/usr/bin/env python3
"""The three stages of linux-x86_64's workspace unit tests, and the check that together they ran every package once.

linux-x86_64 runs every testable workspace package across three disjoint stages:

  Stage 0 (`--pure`):   every testable package except damage/parity outside Stage 1 whose transitive dependency closure has
                        zero Linux apt/external-library native dependencies (no pkg_config, no non-base
                        system libs, no system include dirs, no precompiled objects). Runs at T=0 in
                        parallel with background apt install so idle cores warm pure-Pion CAS and finish
                        the pure suites during the ~23 s dpkg window.
  Stage 1 (`--stage1`): `ui`, `host`, `lg`, `film`, `lg_pages`, whose dependency closure (with `--pure`)
                        holds every package the `native_cas.ready` waiters build (examples/jsx_app,
                        lg_shots, examples/worker_app/mt_stress, damage, halt: the self-test proves it).
                        After `invar test --no-run --jobs 2` warms Stage 1, test execution fans out across
                        balanced 1-worker lanes (`--pkg ui`, `--pkg film`, `--stage1-other`, `--rest`) so
                        `ui`'s suite does not serialize behind `film`/`lg`/`lg_pages`/`host`.
  Stage 2 (`--rest`):   apt-dependent packages and damage/parity (reuse the Stage 1 ui build).

Each workspace slice is one `invar test --json --exclude <the other slices' packages>...` call (one
`pionc test --exclude ...` run: shared objects built once, as in a single-stage run).

Usage:
  python3 scripts/ci-linux-pkgs.py [--all]                   # every testable package (pure, stage1, rest)
  python3 scripts/ci-linux-pkgs.py --pure                    # Stage 0 (zero-apt) packages, one per line
  python3 scripts/ci-linux-pkgs.py --stage1                  # Stage 1 packages, one per line
  python3 scripts/ci-linux-pkgs.py --stage1-other            # Stage 1 packages outside ui/film (`host`, `lg`, `lg_pages`)
  python3 scripts/ci-linux-pkgs.py --rest                    # Stage 2 packages, one per line
  python3 scripts/ci-linux-pkgs.py --exclude-for-pure        # testable packages outside Stage 0
  python3 scripts/ci-linux-pkgs.py --exclude-for-stage1      # testable packages outside Stage 1
  python3 scripts/ci-linux-pkgs.py --exclude-for-stage1-other # testable packages outside Stage 1 other (`host`, `lg`, `lg_pages`)
  python3 scripts/ci-linux-pkgs.py --exclude-for-rest        # testable packages outside Stage 2
  python3 scripts/ci-linux-pkgs.py --verify-json a.json b.json ... [--merge-out ws_test.json]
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
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

STAGE1_PKGS = ("ui", "host", "lg", "film", "lg_pages")
STAGE1_PARALLEL_PKGS = ("ui", "film")
STAGE1_OTHER_PKGS = tuple(p for p in STAGE1_PKGS if p not in STAGE1_PARALLEL_PKGS)
# What waits on native_cas.ready and builds against ws-test's CAS: cli-e2e step 11 (lg_shots), step 6 / 5b
# (examples/jsx_app, damage, halt) and mt-stress's debug build (examples/worker_app/mt_stress).
CAS_WAITERS = ("examples/jsx_app", "lg_shots", "examples/worker_app/mt_stress", "damage", "halt")

# Standard glibc/POSIX libraries always present in the base Linux runner image before apt runs.
_BASE_POSIX_LIBS = frozenset({"c", "m", "pthread", "dl", "rt"})
_NON_LINUX_TARGETS = frozenset(
    {"macos", "darwin", "ios", "windows", "android", "wasm32", "arm64_apple", "amd64_apple", "amd64_win", "arm64_win"}
)
_LINUX_SECTION_RE = re.compile(
    r"^(?:native(?:\.(?:linux|amd64_sysv|arm64|rv64))?|link(?:\.(?:test(?:\.(?:linux|amd64_sysv|arm64|rv64))?|linux|amd64_sysv|arm64|rv64))?)$",
    re.I,
)
_SECTION_HEADER_RE = re.compile(r"^\s*\[([^\]]+)\]\s*$")
_INLINE_LINK_OR_NATIVE_RE = re.compile(r"^\s*(?:link|native)(?:\.[A-Za-z0-9_-]+)*\s*=", re.I)
_QUOTED_STR_RE = re.compile(r'"((?:[^"\\]|\\.)*)"')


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


def _inline_target_is_linux(key: str) -> bool:
    parts = [p.strip().lower() for p in key.split(".")]
    for part in parts[1:]:
        if part in _NON_LINUX_TARGETS:
            return False
    return True


def _value_has_apt_lib(vals: list[str]) -> bool:
    for v in vals:
        lib = v.strip()
        if lib.startswith("-l"):
            lib = lib[2:]
        if lib and lib not in _BASE_POSIX_LIBS:
            return True
    return False


def _flags_have_apt_dep(vals: list[str]) -> bool:
    for v in vals:
        tok = v.strip()
        if tok.startswith("-I/"):
            return True
        if tok.startswith("-l") and len(tok) > 2 and tok[2:] not in _BASE_POSIX_LIBS:
            return True
    return False


def _entry_has_apt_native(field: str, val_text: str) -> bool:
    key = field.lower()
    quoted = _QUOTED_STR_RE.findall(val_text)
    if key == "pkg_config" or key.endswith(".pkg_config"):
        return bool(quoted) or bool(val_text.strip() and val_text.strip() not in ("[]", '""'))
    if key == "objects" or key.endswith(".objects"):
        return bool(quoted)
    if key == "libs" or key.endswith(".libs"):
        return _value_has_apt_lib(quoted)
    if key in ("cc_flags", "flags", "ld_flags") or key.endswith((".cc_flags", ".flags", ".ld_flags")):
        return _flags_have_apt_dep(quoted)
    # Inline table such as `link.linux = { libs = ["gtk-4"], pkg_config = ["gtk4"] }`
    if val_text.lstrip().startswith("{"):
        for sub_m in re.finditer(r'([A-Za-z0-9_.-]+)\s*=\s*(\[[^\]]*\]|"(?:[^"\\]|\\.)*")', val_text):
            if _entry_has_apt_native(sub_m.group(1), sub_m.group(2)):
                return True
    return False


def has_linux_apt_native(toml_text: str) -> bool:
    """Return True if a pion.toml declares Linux apt/external-library native dependencies.

    Packages with C sources using only base glibc/POSIX headers & libs (e.g. pthread/m/dl)
    return False so they can run during the apt window alongside dpkg.
    """
    lines = [_MAC._strip_toml_comment(raw).strip() for raw in toml_text.splitlines()]
    in_linux_section = False
    i = 0
    while i < len(lines):
        line = lines[i]
        i += 1
        if not line:
            continue
        m = _SECTION_HEADER_RE.match(line)
        if m:
            sec_name = m.group(1).strip()
            in_linux_section = bool(_LINUX_SECTION_RE.match(sec_name))
            continue
        if in_linux_section or _INLINE_LINK_OR_NATIVE_RE.match(line):
            if "=" not in line:
                continue
            key, val = [s.strip() for s in line.split("=", 1)]
            while (val.count("[") > val.count("]") or val.count("{") > val.count("}")) and i < len(lines):
                val += " " + lines[i]
                i += 1
            if not in_linux_section and not _inline_target_is_linux(key):
                continue
            if _entry_has_apt_native(key, val):
                return True
    return False


def workspace_info(root: Path = ROOT) -> tuple[list[str], dict[str, list[str]], set[str]]:
    """(testable workspace packages, local dep edges incl. dev-deps, direct Linux apt-native packages)."""
    invar = _MAC._load_invar_module(root)
    all_specs, _ = invar.discover_workspace_pkgs("check")
    # host and film are tested under llvmpipe on linux-x86_64 (LIBGL_ALWAYS_SOFTWARE): count them wherever this runs.
    testable = _MAC.discover_macos_testable_workspace_pkgs(root)
    specs = sorted(set(all_specs) | set(testable))
    dirs = {s: Path(invar.resolve_pkg_dir(s)).resolve() for s in specs}
    by_dir = {d: s for s, d in dirs.items()}
    edges: dict[str, list[str]] = {}
    apt_native: set[str] = set()
    for s, d in dirs.items():
        toml = d / "pion.toml"
        txt = toml.read_text(encoding="utf-8") if toml.is_file() else ""
        edges[s] = [by_dir.get(dep, str(dep)) for dep in _MAC.parse_local_dep_dirs(d, txt)]
        if has_linux_apt_native(txt):
            apt_native.add(s)
    return testable, edges, apt_native


def workspace_graph(root: Path = ROOT) -> tuple[list[str], dict[str, list[str]]]:
    """(every testable workspace package, local dependency edges incl. dev-dependencies of every workspace package)."""
    testable, edges, _ = workspace_info(root)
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


def split(
    testable: list[str],
    edges: dict[str, list[str]],
    direct_apt_native: set[str],
    stage1: tuple[str, ...] = STAGE1_PKGS,
) -> tuple[list[str], list[str], list[str]]:
    missing = [p for p in stage1 if p not in testable]
    if missing:
        raise RuntimeError(f"Stage 1 packages not among the testable workspace packages: {missing}")
    stage1_set = set(stage1)
    pure: list[str] = []
    rest: list[str] = []
    for p in sorted(testable):
        if p in stage1_set:
            continue
        # Parity needs no apt packages, but pulling ui into the apt window delays the pure suites.
        if p == "damage/parity" or closure([p], edges) & direct_apt_native:
            rest.append(p)
        else:
            pure.append(p)
    return pure, list(stage1), rest


def select(root: Path = ROOT) -> tuple[list[str], list[str], list[str]]:
    testable, edges, apt_native = workspace_info(root)
    return split(testable, edges, apt_native)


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

    # 0. Unit-test has_linux_apt_native manifest detection.
    toml_cases = [
        ('[package]\nname = "pure"\n', False),
        ('[link.linux]\nc_sources = ["native/wake_bridge.c"]\n', False),
        ('[link.linux]\nc_sources = ["native/u.c"]\ncc_flags = ["-O2", "-Inative", "-pthread"]\nlibs = ["pthread", "m", "dl"]\n', False),
        ('[link.macos]\nframeworks = ["Metal"]\nlibs = ["z"]\n', False),
        ('[link.windows]\nlibs = ["d3d11", "user32"]\n', False),
        ('link.macos.libs = ["z"]\n', False),
        ('[link.linux]\nlibs = [\n  "gtk-4",\n  "epoxy",\n]\n', True),
        ('[link.linux]\ncc_flags = [\n  "-O2",\n  "-I/usr/include/gtk-4.0",\n]\n', True),
        ('[link.linux]\npkg_config = ["gtk4"]\n', True),
        ('[link]\nlibs = ["z"]\n', True),
        ('[link.test.linux]\nflags = ["-lssl"]\n', True),
        ('[link.amd64_sysv]\nobjects = ["prebuilt.a"]\n', True),
        ('[native]\nlibs = ["epoxy"]\n', True),
        ('link.linux = { libs = ["z"] }\n', True),
        ('link.linux.pkg_config = ["glib-2.0"]\n', True),
    ]
    for snippet, want in toml_cases:
        got = has_linux_apt_native(snippet)
        if got != want:
            problems.append(f"has_linux_apt_native({snippet!r}) = {got}, want {want}")

    testable, edges, apt_native = workspace_info(root)
    pure, stage1, rest = split(testable, edges, apt_native)

    # 1. Union == every testable package, pairwise disjoint, no duplicates.
    if set(pure) & set(stage1) or set(pure) & set(rest) or set(stage1) & set(rest):
        problems.append("stages overlap")
    if sorted([*pure, *stage1, *rest]) != sorted(testable) or len(set(testable)) != len(testable):
        problems.append("pure + stage1 + rest is not exactly the testable workspace packages")
    if len(testable) < 60:
        problems.append(f"only {len(testable)} testable packages found (expected >= 60): discovery broke")
    if len(pure) < 30:
        problems.append(f"only {len(pure)} pure packages found (expected >= 30)")
    if "damage/parity" not in rest:
        problems.append("damage/parity must reuse stage1 ui in --rest")
    cold = closure(edges.get("damage/parity", []), edges) - closure(["examples/worker_app/mt_stress"], edges)
    if cold:
        problems.append(f"mt_stress release build does not warm {sorted(cold)} for damage/parity")
    for req in ("host", "film", "ui", "lg", "examples/jsx_app", "examples/worker_app", "lg_shots", "damage"):
        if req not in testable:
            problems.append(f"expected testable package {req!r} missing: {testable}")
    for forbidden in ("bench_gpu", "host_web", "lg_web", "packages/damage/parity"):
        if forbidden in testable:
            problems.append(f"non-testable/non-workspace package {forbidden!r} leaked into selection")

    # 2. Zero apt/external-library native deps in --pure (transitively).
    for p in pure:
        bad_deps = sorted(closure([p], edges) & apt_native)
        if bad_deps:
            problems.append(f"--pure package {p!r} transitively depends on apt-native package(s) {bad_deps}")
    for apt_pkg in ("host", "film", "lg_shots", "examples/jsx_app", "examples/worker_app"):
        if apt_pkg in pure:
            problems.append(f"apt-dependent package {apt_pkg!r} leaked into --pure")

    # 3. CLI --exclude-for-* flags match exact complements of each slice.
    testable_set = set(testable)
    stage1_other = [p for p in stage1 if p not in STAGE1_PARALLEL_PKGS]
    if tuple(stage1_other) != STAGE1_OTHER_PKGS or not set(STAGE1_PARALLEL_PKGS) <= set(stage1):
        problems.append(f"stage1_other mismatch: got {stage1_other}, expected {STAGE1_OTHER_PKGS}")
    for flag, sl in (
        ("--exclude-for-pure", pure),
        ("--exclude-for-stage1", stage1),
        ("--exclude-for-stage1-other", stage1_other),
        ("--exclude-for-rest", rest),
    ):
        excluded = subprocess.check_output(
            [sys.executable, str(root / "scripts" / "ci-linux-pkgs.py"), flag], text=True
        ).splitlines()
        if excluded != sorted(testable_set - set(sl)):
            problems.append(f"{flag} does not match complement of slice")
    out_other = subprocess.check_output(
        [sys.executable, str(root / "scripts" / "ci-linux-pkgs.py"), "--stage1-other"], text=True
    ).splitlines()
    if out_other != stage1_other:
        problems.append(f"--stage1-other returned {out_other}, want {stage1_other}")

    # 4. Every dependency the native_cas.ready waiters build is warmed by (pure U stage1)'s closure.
    warm = closure([*pure, *stage1], edges)
    for w in CAS_WAITERS:
        if w not in edges:
            problems.append(f"CAS waiter {w!r} is not a workspace package")
            continue
        cold = sorted(closure(edges[w], edges) - warm)
        if cold:
            problems.append(f"{w} builds {cold} outside (pure U stage1)'s dependency closure")

    # 5. Synthetic split: unknown stage1 refused, and transitive apt-native moves a package out of pure into rest.
    try:
        split(["a", "b"], {"a": [], "b": []}, set(), stage1=("c",))
        problems.append("split accepted a Stage 1 package that is not testable")
    except RuntimeError:
        pass
    s_pure, s_stage1, s_rest = split(
        ["s1", "base_pure", "uses_apt", "apt_lib"],
        {"s1": [], "base_pure": [], "uses_apt": ["apt_lib"], "apt_lib": []},
        {"apt_lib"},
        stage1=("s1",),
    )
    if s_pure != ["base_pure"] or s_stage1 != ["s1"] or s_rest != ["apt_lib", "uses_apt"]:
        problems.append(f"synthetic transitive apt split wrong: pure={s_pure}, stage1={s_stage1}, rest={s_rest}")

    # 6. JSON verifier and merger, against the live 3-stage split.
    all_pkgs = [*pure, *stage1, *rest]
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

        s0 = write("s0.json", pure, passed=7)
        s1 = write("s1.json", stage1, passed=100)
        s1_ui = write("s1_ui.json", ["ui"], passed=3000)
        s1_film = write("s1_film.json", ["film"], passed=100)
        s1_other = write("s1_other.json", stage1_other, passed=50)
        s2 = write("s2.json", rest, passed=5)
        errs, summary = verify([s0, s1, s2], all_pkgs)
        want_passed = 7 * len(pure) + 100 * len(stage1) + 5 * len(rest)
        if errs:
            problems.append(f"valid 3-stage JSON failed: {errs}")
        elif summary["packages"] != len(all_pkgs) or summary["passed"] != want_passed:
            problems.append(f"unexpected summary: {summary}")
        errs5, summary5 = verify([s0, s1_ui, s1_film, s1_other, s2], all_pkgs)
        want_passed5 = 7 * len(pure) + 3000 + 100 + 50 * len(stage1_other) + 5 * len(rest)
        if errs5:
            problems.append(f"valid 5-slice JSON failed: {errs5}")
        elif summary5["packages"] != len(all_pkgs) or summary5["passed"] != want_passed5:
            problems.append(f"unexpected 5-slice summary: {summary5}")
        m = merge([s0, s1, s2])
        if not (m["ok"] is True and m["total_failed"] == 0 and len(m["packages"]) == len(all_pkgs)
                and m["total_passed"] == want_passed and m["elapsed_ms"] == 300):
            problems.append(f"merge of valid stages wrong: { {k: v for k, v in m.items() if k != 'packages'} }")
        cases = {
            "missing package": [s0, s1, write("miss.json", [p for p in rest if p != "damage/parity"])],
            "duplicate across stages": [s0, s1, write("dup.json", [stage1[0], *rest])],
            "extra package": [s0, s1, write("extra.json", [*rest, "unexpected_pkg"])],
            "failed package": [s0, write("fail.json", stage1, failed=1, ok=False), s2],
            "zero passed": [s0, write("zero.json", stage1, passed=0), s2],
            "bool passed": [s0, write("boolp.json", stage1, passed=True), s2],
            "bool total_failed": [s0, write("boolf.json", stage1, total_failed=False), s2],
            "missing pure stage": [s1, s2],
            "missing file": [s0, s1, str(tdp / "nope.json")],
        }
        for name, files in cases.items():
            errs, _ = verify(files, all_pkgs)
            if not errs:
                problems.append(f"verify accepted: {name}")
        bad = tdp / "bad.json"
        bad.write_text("{not json", encoding="utf-8")
        errs, _ = verify([s0, s1, str(bad)], all_pkgs)
        if not errs:
            problems.append("verify accepted malformed JSON")
        if merge([s0, write("f2.json", stage1, failed=1, ok=False), s2])["ok"] is not False:
            problems.append("merge of a failed stage is ok")
        out = tdp / "merged.json"
        if write_merged([s0, s1, s2], str(out)) or json.loads(out.read_text(encoding="utf-8"))["packages"] != \
                merge([s0, s1, s2])["packages"] or [p.name for p in tdp.glob(".ws_test_merge.*")]:
            problems.append("write_merged of valid stages did not write exactly the merge")
        if not write_merged([s0, s1, s2], str(tdp / "no_such_dir" / "merged.json")):
            problems.append("write_merged into a missing directory reported success")
        if not write_merged([s0, s1, str(bad)], str(tdp / "merged2.json")) or (tdp / "merged2.json").exists():
            problems.append("write_merged of malformed JSON reported success or left a file")
    return problems


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Split and verify linux-x86_64's three-stage workspace unit tests.")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--all", action="store_true", help="Print every testable package (pure, stage1, rest)")
    group.add_argument("--pure", action="store_true", help="Print Stage 0 (zero-apt) packages (one per line)")
    group.add_argument("--stage1", action="store_true", help="Print Stage 1 packages (one per line)")
    group.add_argument("--stage1-other", action="store_true", help="Print Stage 1 packages outside ui/film (one per line)")
    group.add_argument("--rest", action="store_true", help="Print Stage 2 packages (one per line)")
    group.add_argument("--exclude-for-pure", action="store_true", help="Print testable packages outside Stage 0")
    group.add_argument("--exclude-for-stage1", action="store_true", help="Print testable packages outside Stage 1")
    group.add_argument("--exclude-for-stage1-other", action="store_true", help="Print testable packages outside Stage 1 other")
    group.add_argument("--exclude-for-rest", action="store_true", help="Print testable packages outside Stage 2")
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
        pure, stage1, rest = select(ROOT)
        print(f"OK: ci-linux-pkgs.py self-test (pure={len(pure)}, stage1={','.join(stage1)}, rest={len(rest)},"
              f" total={len(pure) + len(stage1) + len(rest)})")
        return 0

    pure, stage1, rest = select(ROOT)
    all_pkgs = [*pure, *stage1, *rest]
    if args.verify_json:
        errors, summary = verify(args.verify_json, all_pkgs)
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
    stage1_other = [p for p in stage1 if p not in STAGE1_PARALLEL_PKGS]
    if args.exclude_for_pure or args.exclude_for_stage1 or args.exclude_for_stage1_other or args.exclude_for_rest:
        sl = (
            pure
            if args.exclude_for_pure
            else stage1
            if args.exclude_for_stage1
            else stage1_other
            if args.exclude_for_stage1_other
            else rest
        )
        out_pkgs = sorted(set(all_pkgs) - set(sl))
    else:
        out_pkgs = (
            pure
            if args.pure
            else stage1
            if args.stage1
            else stage1_other
            if args.stage1_other
            else rest
            if args.rest
            else all_pkgs
        )
    for p in out_pkgs:
        print(p)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
