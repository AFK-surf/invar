#!/usr/bin/env python3
"""Pack the Pion CAS once and gate uploads on the compiler report."""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path


def clean_ephemeral_cas(cas_dir: Path) -> int:
    removed = 0
    for name in ("ssa_tmp", "ws_stage", "pins"):
        sub = cas_dir / name
        if sub.exists():
            shutil.rmtree(sub, ignore_errors=True)
            removed += 1

    for root, dirs, files in os.walk(cas_dir, topdown=True):
        root_path = Path(root)
        keep_dirs: list[str] = []
        for d in dirs:
            if d.startswith(".pion_ld.") or d.startswith(".pion_ws.") or ".tmp." in d:
                shutil.rmtree(root_path / d, ignore_errors=True)
                removed += 1
            else:
                keep_dirs.append(d)
        dirs[:] = keep_dirs
        for f in files:
            if ".tmp." in f or ".ssa." in f or f.startswith(".pion_ld.") or f.startswith(".pion_ws."):
                try:
                    (root_path / f).unlink()
                    removed += 1
                except OSError:
                    pass
    return removed


def dir_stats(root: Path) -> tuple[int, dict[str, list[int]]]:
    total = 0
    buckets: dict[str, list[int]] = {}  # top-level subdir -> [files, bytes]
    for base, _, files in os.walk(root):
        rel = os.path.relpath(base, root)
        top = "(root)" if rel == "." else rel.split(os.sep, 1)[0]
        for f in files:
            try:
                sz = os.lstat(os.path.join(base, f)).st_size
            except OSError:
                continue
            total += sz
            row = buckets.setdefault(top, [0, 0])
            row[0] += 1
            row[1] += sz
    return total, buckets


def key_kind(key: str) -> str:
    if ":" in key:
        return key.split(":", 1)[0] + (".o" if key.endswith(".o") else "")
    if key.startswith("cstub") or key.startswith("rc_"):
        return "cstub"
    return "obj"


def index_stats(index_path: Path) -> dict[str, list[int]]:
    stats: dict[str, list[int]] = {}  # kind -> [rows, bytes]
    if not index_path.is_file():
        return stats
    for line in index_path.read_text(encoding="utf-8", errors="replace").splitlines():
        parts = line.split("\t")
        if len(parts) != 3 or not parts[1].isdigit():
            continue
        row = stats.setdefault(key_kind(parts[0]), [0, 0])
        row[0] += 1
        row[1] += int(parts[1])
    return stats


def mb(n: int) -> str:
    return f"{n / (1024.0 * 1024.0):.1f} MB"


def check_evictions(value):
    if isinstance(value, dict):
        for key, child in value.items():
            if key == "failed_evictions" and (type(child) is not int or child != 0):
                raise ValueError(f"failed_evictions={child!r}")
            check_evictions(child)
    elif isinstance(value, list):
        for child in value:
            check_evictions(child)


def pack_ci(cas_dir: Path, *, partial: bool) -> bool:
    try:
        if not (cas_dir / "index.tsv").is_file():
            raise ValueError("missing index.tsv")
        pionc = os.environ.get("PIONC")
        if not pionc:
            raise ValueError("missing PIONC")
        args = [pionc, "cache", "pack-ci", "--json"]
        for kind in ("SSA", "BIN", "TESTBIN"):
            if os.getenv("PION_CAS_TRIM_DROP_" + kind) == "1":
                args.append("--drop-" + kind.lower())
        epoch = os.getenv("PION_CAS_TRIM_USED_SINCE")
        if epoch and not partial:
            if not re.fullmatch("[0-9]+", epoch) or not 1_700_000_000 < int(epoch) <= (2**63 - 1) // 1000:
                raise ValueError(f"invalid used-since epoch {epoch!r}")
            args.extend(["--used-since", epoch])
        locks = os.getenv("PION_CAS_TRIM_LOCKS")
        if locks:
            for path in locks.split(","):
                if not Path(path).is_file():
                    raise ValueError(f"missing lockfile {path!r}")
            args.extend(["--locks", locks])
        cap = os.getenv("PION_CAS_TRIM_MAX_MB", "800" if partial else "")
        if cap:
            if not re.fullmatch("[0-9]+", cap) or not 0 < int(cap) <= (2**63 - 1) // 1048576:
                raise ValueError(f"invalid max-mb {cap!r}")
            args.extend(["--max-mb", cap])
        git_dir = os.getenv("PION_CAS_TRIM_GIT_DIR")
        if git_dir:
            args.extend(["--git-dir", git_dir])
        proc = subprocess.run(args, capture_output=True, text=True, timeout=45,
                              env=dict(os.environ, PION_CACHE_DIR=str(cas_dir)))
        if proc.returncode:
            raise ValueError(f"exit {proc.returncode}: {(proc.stdout + proc.stderr)[-400:]}")
        report = json.loads(proc.stdout)
        if not isinstance(report, dict) or report.get("ok") is not True:
            raise ValueError(f"pack-ci did not report success: {proc.stdout[-400:]}")
        check_evictions(report)
        if type(report.get("after_bytes")) is not int or report["after_bytes"] <= 0:
            raise ValueError("missing or empty after_bytes")
        metrics = {k: report.get(k) for k in ("working_set", "removed_files", "removed_bytes", "after_bytes")}
        message = "pack-ci " + json.dumps(metrics)
        ok = True
    except (ValueError, OSError, subprocess.TimeoutExpired, RecursionError) as exc:
        message = f"pack-ci failed: {exc}"
        ok = False
    print(f"trim-cas: {message}")
    if ok and os.getenv("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as fp:
            print(f"Pion CAS `{message}`\n", file=fp)
    return ok


def lock_subdirs(locks: list) -> dict:
    """Git revision -> the subdirs the lockfiles take from it."""
    subdirs: dict[str, set[str]] = {}
    for lock in locks:
        for block in Path(lock).read_text(encoding="utf-8").split("[[package]]")[1:]:
            fields = dict(re.findall(r'^(rev|subdir) = "([^"]*)"', block, re.M))
            if "rev" in fields:
                subdirs.setdefault(fields["rev"], set()).add(fields.get("subdir", ""))
    return subdirs


def used_packages(checkout: Path, subdirs: set) -> set | None:
    """The directories of `packages/` that `subdirs` need, or None when that cannot be told."""
    used: set[str] = set()
    pending = list(subdirs)
    while pending:
        parts = os.path.normpath(pending.pop()).replace(os.sep, "/").split("/")
        if len(parts) < 2 or parts[0] != "packages":
            return None
        if parts[1] in used:
            continue
        root = checkout / "packages" / parts[1]
        if not (root / "pion.toml").is_file():
            return None
        used.add(parts[1])
        # Whatever a manifest or native source names above its own directory: path dependencies, sources, headers.
        for path in root.rglob("*"):
            if path.name != "pion.toml" and path.suffix not in (".c", ".cc", ".cpp", ".h", ".hpp", ".inc", ".m", ".mm", ".S"):
                continue
            here = path.parent.relative_to(checkout)
            text = path.read_text(encoding="utf-8", errors="replace")
            if path.name == "pion.toml" and re.search(r"\bworkspace\s*=\s*true", text):
                return None
            for rel in re.findall(r"""["<'](\.\./[^"'>\n]*)["'>]""", text):
                target = os.path.normpath(here / rel).replace(os.sep, "/")
                if target != f"packages/{parts[1]}" and not target.startswith(f"packages/{parts[1]}/"):
                    pending.append(target)
    return used


# Sparse checkouts whose needed packages were found by hand and built offline without the rest: revision -> the subdirs
# the lockfiles take from it, and the other directories of `packages/` those need. Native code can reach a directory in
# more ways than a scan can follow, so a revision or a set of subdirs that is not here is kept whole: after a dependency
# moves, trim a CAS by hand, run `pionc fetch --offline` and the tests that link native code, then add it.
SPARSE_PACKAGES = {
    # pion-packages
    "c0d083591233b644110a32d47e8d51d6008a9580": (
        {"flate", "jpeg", "ordered_collections", "png", "utf16", "webp"},
        set(),
    ),
    "5fbb0c19da9312bc5f6473d4d3c5a217227a2cd0": (
        {"base64", "crypto", "flate", "updater"},
        {"crypto_accel", "mlkem768", "mlkem_core", "semver", "sha3"},
    ),
    # pion-native
    "32746900bf6373f126624b92f2165c15ee47a1c4": ({"gpu"}, set()),
    "c5bf12240f6700e95c8d534b04377ff769c4c647": ({"updater_cli", "updater_sys"}, set()),
}


def used_sparse_packages(checkout: Path, subdirs: set) -> set | None:
    """The directories of `packages/` a sparse checkout is there for, or None when that is not known."""
    locked, others = SPARSE_PACKAGES.get(checkout.name, (set(), set()))
    if not locked or subdirs != {f"packages/{name}" for name in locked}:
        return None
    # (a manifest is only there because pionc fetched it)
    return locked | others | {path.parent.name for path in checkout.glob("packages/*/pion.toml")}


def prune_checkouts(cas_dir: Path, locks: list) -> int:
    """Drop from each git checkout, full or sparse, the packages no lockfile needs, whole; returns the files removed.

    A dependency pionc cannot check out sparsely brings all of its repository: 9,000 of the 10,400 files of the macOS
    CAS, which every save packs and every restore unpacks. A sparse one brings, next to native code, every file of the
    repository but Pion's (5,300 files, 74 MB): dropped where SPARSE_PACKAGES says what is needed. pionc checks out again
    what a restored checkout lacks: it looks for the package's pion.toml, so that goes first.
    """
    removed = 0
    subdirs = lock_subdirs(locks)
    for checkout in sorted(path for kind in ("checkouts", "sparse") for path in (cas_dir / "git" / kind).glob("*")):
        sparse = checkout.parent.name == "sparse"
        if checkout.is_symlink() or not checkout.is_dir() or checkout.name not in subdirs:
            continue
        if sparse and not (checkout / "packages").is_dir():
            continue
        used = (used_sparse_packages if sparse else used_packages)(checkout, subdirs[checkout.name])
        if used is None:
            continue
        for package in sorted((checkout / "packages").iterdir()):
            if package.name in used or package.is_symlink() or not package.is_dir():
                continue
            if not sparse and not (package / "pion.toml").is_file():
                continue
            files = sum(len(names) for _, _, names in os.walk(package))
            (package / "pion.toml").unlink(missing_ok=True)
            shutil.rmtree(package, ignore_errors=True)
            removed += files
    return removed


def trim() -> bool:
    t0 = time.monotonic()
    cas_raw = os.getenv("PION_CACHE_DIR")
    if not cas_raw or not Path(cas_raw).is_dir():
        print("trim-cas: missing PION_CACHE_DIR")
        return False
    cas_dir = Path(cas_raw)
    index_path = cas_dir / "index.tsv"
    before_disk, _ = dir_stats(cas_dir)
    before = index_stats(index_path)
    removed_stage = clean_ephemeral_cas(cas_dir)
    ok = pack_ci(cas_dir, partial=False)
    pruned = 0
    if ok and os.getenv("PION_CAS_TRIM_LOCKS"):
        try:
            pruned = prune_checkouts(cas_dir, os.environ["PION_CAS_TRIM_LOCKS"].split(","))
        except OSError as exc:
            print(f"trim-cas: git checkouts kept as they are: {exc}")
    after_disk, after_dirs = dir_stats(cas_dir)
    after = index_stats(index_path)
    indexed_before = sum(row[1] for row in before.values())
    indexed_after = sum(row[1] for row in after.values())
    lines = [
        f"trim-cas: on disk {mb(before_disk)} -> {mb(after_disk)}, "
        f"indexed {mb(indexed_before)} -> {mb(indexed_after)}, "
        f"stage leftovers removed={removed_stage}, files of unused git packages removed={pruned}, {time.monotonic() - t0:.1f}s",
        f"{'kind':<14}{'rows before':>12}{'before':>12}{'rows after':>12}{'after':>12}",
    ]
    for kind in sorted(set(before) | set(after)):
        b = before.get(kind, [0, 0])
        a = after.get(kind, [0, 0])
        lines.append(f"{kind:<14}{b[0]:>12}{mb(b[1]):>12}{a[0]:>12}{mb(a[1]):>12}")
    top_dirs = sorted(after_dirs.items(), key=lambda kv: (-kv[1][1], kv[0]))
    if top_dirs:
        summary = ", ".join(f"{name}={mb(b)}/{n}f" for name, (n, b) in top_dirs[:8])
        lines.append(f"trim-cas: dirs after: {summary}")
    print(*lines, sep="\n")
    if os.getenv("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as fp:
            print("```", *lines, "```", sep="\n", file=fp)
    return ok


def main() -> int:
    try:
        ok = trim()
    except OSError as exc:
        print(f"trim-cas: {exc}")
        ok = False
    if os.getenv("GITHUB_OUTPUT"):
        with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as fp:
            print(f"ok={str(ok).lower()}", file=fp)
    return int(not ok and os.getenv("PION_CAS_TRIM_REQUIRED") == "1")


if __name__ == "__main__":
    sys.exit(main())
