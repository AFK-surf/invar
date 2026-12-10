#!/usr/bin/env python3
"""Shrink the Pion CAS with pionc's own LRU before actions/cache/save archives it.

Each main run restores the newest CAS under the cache prefix (usually the previous commit's) and saves it again
with whatever this run added. With the in-run cap at 1024 MB nothing is ever evicted, so artifacts of old sources
pile up (macOS: 169 MB compressed cold, 263 MB / 991 MB on disk after a day of main pushes, a 22 s save that pushed
job 148865905448 past the 180 s cap).

This removes stage leftovers (`pins/`, `ssa_tmp/`, `ws_stage/`, `*.tmp.*`), then runs `pionc cache prune --json`
with `PION_CACHE_MAX_MB=$PION_CAS_TRIM_MAX_MB`: pionc takes `index.tsv.lock` and evicts the least recently used
entries (oldest `last_access_ms` first) down to 80% of that cap, and final binaries down to 24% of it. Nothing is
dropped by a fixed age, so artifacts of unchanged packages that this run only reached through a `testmeta` hit
stay as long as older entries are left to evict. The git checkout budget is kept at the in-run value.
"""

from __future__ import annotations

import importlib.util
import json
import os
import subprocess
import sys
import time
from pathlib import Path


def load_partial_helpers():
    path = Path(__file__).with_name("ci-prepare-partial-cas.py")
    spec = importlib.util.spec_from_file_location("ci_prepare_partial_cas", path)
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


def dir_bytes(root: Path) -> int:
    total = 0
    for base, _, files in os.walk(root):
        for f in files:
            try:
                total += os.lstat(os.path.join(base, f)).st_size
            except OSError:
                pass
    return total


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


def main() -> int:
    t0 = time.monotonic()
    cas_raw = os.environ.get("PION_CACHE_DIR", "")
    if not cas_raw or not Path(cas_raw).is_dir():
        print("trim-cas: PION_CACHE_DIR missing; skipping")
        return 0
    cas_dir = Path(cas_raw)
    index_path = cas_dir / "index.tsv"
    before_disk = dir_bytes(cas_dir)
    before = index_stats(index_path)

    removed_stage = load_partial_helpers().clean_ephemeral_cas(cas_dir)

    pionc = os.environ.get("PIONC", "")
    cap_mb = os.environ.get("PION_CAS_TRIM_MAX_MB", "")
    # A job that builds no wasm32 drops `ssa/` (wasm32's CAS artefacts, which native builds never write), so the
    # ones an older run of it left are not restored and saved again every run.
    drop_ssa = "skipped"
    if os.environ.get("PION_CAS_TRIM_DROP_SSA") == "1" and pionc and index_path.is_file():
        ssa_before = dir_bytes(cas_dir / "ssa")
        p = subprocess.run([pionc, "cache", "pack-ci", "--drop-ssa", "--json"], capture_output=True, text=True,
                           timeout=45, env=dict(os.environ))
        drop_ssa = f"rc={p.returncode} ssa/ {mb(ssa_before)} -> {mb(dir_bytes(cas_dir / 'ssa'))}"
        if p.returncode != 0:
            drop_ssa += f" {(p.stdout + p.stderr).strip()[-300:]}"
    prune = "skipped"
    if not index_path.is_file():
        prune = "skipped (no index.tsv)"
    elif not pionc or not cap_mb.isdigit():
        prune = "skipped (PIONC or PION_CAS_TRIM_MAX_MB not set)"
    else:
        env = dict(os.environ)
        env["PION_CACHE_MAX_MB"] = cap_mb
        env.pop("PION_CACHE_MAX_KB", None)
        env.setdefault("PION_GIT_CACHE_MAX_MB", os.environ.get("PION_CACHE_MAX_MB", "1024"))
        p = subprocess.run([pionc, "cache", "prune", "--json"], capture_output=True, text=True, timeout=45, env=env)
        try:
            d = json.loads(p.stdout.strip().splitlines()[-1])
            prune = (
                f"rc={p.returncode} cap={cap_mb} MB evicted={d.get('evicted')} "
                f"failed_evictions={d.get('failed_evictions')} indexed {mb(d.get('before_bytes', 0))} -> "
                f"{mb(d.get('after_bytes', 0))}, orphans_removed={d.get('orphans_removed')} "
                f"({mb(d.get('orphan_bytes_removed', 0))}), git_evicted={d.get('git_evicted')}"
            )
        except (ValueError, IndexError):
            prune = f"rc={p.returncode} {(p.stdout + p.stderr).strip()[-400:]}"

    after_disk = dir_bytes(cas_dir)
    after = index_stats(index_path)
    print(f"trim-cas: on disk {mb(before_disk)} -> {mb(after_disk)} (-{mb(before_disk - after_disk)}), "
          f"stage leftovers removed={removed_stage}, {time.monotonic() - t0:.1f}s")
    print(f"trim-cas: drop ssa {drop_ssa}")
    print(f"trim-cas: cache prune {prune}")
    print(f"{'kind':<14}{'rows before':>12}{'before':>12}{'rows after':>12}{'after':>12}")
    for kind in sorted(set(before) | set(after)):
        b = before.get(kind, [0, 0])
        a = after.get(kind, [0, 0])
        print(f"{kind:<14}{b[0]:>12}{mb(b[1]):>12}{a[0]:>12}{mb(a[1]):>12}")
    summary = os.environ.get("GITHUB_STEP_SUMMARY", "")
    if summary:
        with open(summary, "a", encoding="utf-8") as fp:
            fp.write(f"Pion CAS trim: on disk {mb(before_disk)} -> {mb(after_disk)}; {prune}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
