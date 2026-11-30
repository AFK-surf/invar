#!/usr/bin/env python3
"""Quiesce lingering CI compiler processes and clean ephemeral staging files
before actions/cache/save archives a partial Pion CAS on job cancellation.
"""

from __future__ import annotations

import os
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path


def list_processes() -> list[tuple[int, int, str]]:
    out = subprocess.check_output(["ps", "-eo", "pid=,ppid=,stat=,args="], text=True)
    rows: list[tuple[int, int, str]] = []
    for raw in out.splitlines():
        line = raw.strip()
        if not line:
            continue
        parts = line.split(None, 3)
        if len(parts) < 3:
            continue
        try:
            pid = int(parts[0])
            ppid = int(parts[1])
        except ValueError:
            continue
        stat = parts[2]
        if stat.startswith("Z"):
            continue
        args = parts[3] if len(parts) > 3 else ""
        rows.append((pid, ppid, args))
    return rows


def ancestor_pids(rows: list[tuple[int, int, str]], pid: int) -> set[int]:
    parent_of = {p: pp for p, pp, _ in rows}
    keep: set[int] = {1, pid}
    cur = pid
    while cur in parent_of:
        nxt = parent_of[cur]
        if nxt <= 1 or nxt in keep:
            break
        keep.add(nxt)
        cur = nxt
    return keep


def find_target_pids(
    rows: list[tuple[int, int, str]],
    seed_pids: set[int],
    markers: list[str],
    protected: set[int],
) -> set[int]:
    children_of: dict[int, list[int]] = {}
    for pid, ppid, _ in rows:
        children_of.setdefault(ppid, []).append(pid)

    targets: set[int] = set()
    for pid, _, args in rows:
        if pid in protected:
            continue
        if pid in seed_pids or any(m in args for m in markers):
            targets.add(pid)

    # Expand full descendant closure so child linkers / compilers also stop.
    stack = list(targets)
    while stack:
        cur = stack.pop()
        for child in children_of.get(cur, ()):
            if child not in protected and child not in targets:
                targets.add(child)
                stack.append(child)
    return targets


def stop_processes(seed_pids: set[int], markers: list[str]) -> tuple[int, int]:
    me = os.getpid()
    rows = list_processes()
    protected = ancestor_pids(rows, me)
    initial = find_target_pids(rows, seed_pids, markers, protected)
    if not initial:
        return (0, 0)

    seen = set(initial)
    for pid in initial:
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            pass

    deadline = time.monotonic() + 1.5
    while time.monotonic() < deadline:
        rows = list_processes()
        rem = find_target_pids(rows, seed_pids, markers, protected)
        if not rem:
            return (len(seen), 0)
        for pid in rem - seen:
            seen.add(pid)
            try:
                os.kill(pid, signal.SIGTERM)
            except OSError:
                pass
        time.sleep(0.1)

    rows = list_processes()
    rem = find_target_pids(rows, seed_pids, markers, protected)
    for pid in rem:
        seen.add(pid)
        try:
            os.kill(pid, signal.SIGKILL)
        except OSError:
            pass

    deadline = time.monotonic() + 1.5
    while time.monotonic() < deadline:
        rows = list_processes()
        rem = find_target_pids(rows, seed_pids, markers, protected)
        if not rem:
            return (len(seen), 0)
        for pid in rem:
            seen.add(pid)
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        time.sleep(0.1)

    rows = list_processes()
    rem = find_target_pids(rows, seed_pids, markers, protected)
    return (len(seen), len(rem))


def load_seed_pids(pid_file: Path) -> set[int]:
    seeds: set[int] = set()
    if not pid_file.is_file():
        return seeds
    for line in pid_file.read_text(encoding="utf-8", errors="ignore").splitlines():
        s = line.strip()
        if s.isdigit():
            seeds.add(int(s))
    return seeds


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


def count_cas_artifacts(cas_dir: Path) -> tuple[int, int]:
    count = 0
    total_bytes = 0
    for bucket in ("sig", "ssa", "obj", "bin", "testbin"):
        bdir = cas_dir / bucket
        if not bdir.is_dir():
            continue
        for root, _, files in os.walk(bdir):
            rpath = Path(root)
            for f in files:
                try:
                    st = (rpath / f).stat()
                except OSError:
                    continue
                count += 1
                total_bytes += st.st_size
    return (count, total_bytes)


def main() -> int:
    runner_temp = os.environ.get("RUNNER_TEMP", "")
    cas_raw = os.environ.get("PION_CACHE_DIR", "") or (
        os.path.join(runner_temp, "pion-cas") if runner_temp else ""
    )
    if not cas_raw:
        print("partial-cas: PION_CACHE_DIR not set; skipping")
        return 0
    cas_dir = Path(cas_raw)
    if not cas_dir.is_dir():
        print(f"partial-cas: {cas_dir} does not exist; skipping")
        return 0

    pid_file = Path(runner_temp) / "ci-bg.pids" if runner_temp else Path("")
    seed_pids = load_seed_pids(pid_file) if runner_temp else set()

    markers: list[str] = []
    for env_key in ("PIONC", "PION_QBE", "PION_CACHE_DIR"):
        val = os.environ.get(env_key, "").strip()
        if val:
            markers.append(val)

    stopped, remaining = stop_processes(seed_pids, markers)
    removed = clean_ephemeral_cas(cas_dir)
    artifact_count, total_bytes = count_cas_artifacts(cas_dir)

    mb = total_bytes / (1024.0 * 1024.0)
    print(
        f"partial-cas: stopped={stopped} remaining={remaining} "
        f"cleaned={removed} artifacts={artifact_count} size={mb:.1f}MB"
    )

    if remaining == 0 and artifact_count > 0:
        gh_out = os.environ.get("GITHUB_OUTPUT", "")
        if gh_out:
            with open(gh_out, "a", encoding="utf-8") as fp:
                fp.write("has_cas=true\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
