#!/usr/bin/env python3
"""Decide whether a pull request job may stand on an earlier green run of the same pull request.

A pull request's gate picks jobs from all the files the pull request changes, so a push that touches none of a job's
inputs runs that job again on the same bytes. This script lets the gate skip the job when an earlier run of the same
pull request passed it on a merge commit that differs from this one in none of the job's inputs.

  ci-pr-reuse.py --jobs macos-native=apple_native+web_shaders [linux-native=host ...]

takes the jobs of one gate, and prints `<job with _>=true|false` for each (true: run it) and
`record=<merge sha> <job>=<lanes> ...`. The gate names a step after the record. That name is how a later run learns
which merge commit this run tested: GitHub's API gives a pull request run's head commit, never the merge commit it
checked out.

A job is skipped only when all of this holds:
  - this is the first attempt of a same-repository pull request run into main, and HEAD is GitHub's merge of its head;
  - an earlier CI run of the same pull request, among the MAX_RUNS newest of the last MAX_AGE_S, has a green
    gate with one readable record, and ran the job to `success` no more than MAX_AGE_S ago;
  - no newer run of the job ended in anything but success, skipped or cancelled;
  - that run covered every lane this one needs, by its record and by the steps the job leaves behind (LANE_STEPS);
  - the merge commit it recorded is GitHub's merge of that run's head, and the diff between both merge commits (main's
    own moves included) has under MAX_FILES files and touches no input of the job (`touches`).
Anything else runs the job. An error or a timeout runs all of them, those already found reusable too, and leaves no
record. A skipped job is never evidence itself: the search goes back to the run that really ran it, so MAX_AGE_S counts
from there.

macos-arm64 and macos-smoke are not here and must not be: MERGING.md asks for both to pass on the head being cleared.
linux-x86_64 and linux-web-android are left out too: nearly every file is an input of theirs.
On push:main ci-main-reuse.py never takes a skipped job as evidence, so a job skipped here runs there, or stands on
main's own fresh run.
"""

from __future__ import annotations

import argparse
import contextlib
from datetime import datetime, timezone
import fnmatch
import importlib.util
import io
import itertools
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time
from unittest import mock
import urllib.parse

HERE = Path(__file__).resolve().parent
MAX_AGE_S = 7200  # as ci-main-reuse.py's MAIN_CACHE_MAX_AGE_S
MAX_RUNS = 3
MAX_FILES = 300
# All of it, under the 8 s the gate step allows: past it every job runs, and this run leaves no record.
BUDGET_S = 6.0
UNREADABLE = "earlier runs unreadable"  # why every job runs when the search for an earlier pass broke off
WORKFLOWS = {"macos-gate": "ci.yml", "linux-gate": "ci.yml", "win-gate": "win-shaders.yml"}  # each gate's
# job: (the gate that decides it, its lanes). A Windows job has one, named as ci-win-relevant.py --job names it.
JOBS = {
    "macos-native": ("macos-gate", ("apple_native", "web_shaders")),
    "linux-native": ("linux-gate", ("host", "gles_render", "webkit_probe")),
    "linux-static-js-java": ("linux-gate", ("wire", "web_js", "android_java")),
    "win-shaders-bake": ("win-gate", ("shaders-bake",)),
    "win-shaders": ("win-gate", ("shaders",)),
    "win-host-tests": ("win-gate", ("host",)),
    "win-embed-smoke": ("win-gate", ("embed",)),
}
# (job, lanes): a step of the job that must have succeeded there when this run needs all of those lanes. The steps that
# show full coverage are ci-main-reuse.py's (`covers`).
LANE_STEPS = (
    ("linux-native", {"host"}, "Run Linux native host checks"),
    ("linux-native", {"webkit_probe"}, "Run live WebKitGTK unbridged egress probe"),
    ("linux-static-js-java", {"wire"}, "Check the standalone frame codec under ASan and UBSan"),
    ("win-shaders-bake", {"shaders-bake"}, "Run Pass 1 shader compile on WARP (26 shaders)"),
    # (skipped when main verified the same shaders before: such a run baked nothing itself, so it is no evidence)
    ("win-shaders-bake", {"shaders-bake"}, "Pass 1 — Bake win_shaders_baked.h from generated .cso files"),
    ("win-shaders-bake", {"shaders-bake"}, "Verify baked key count and 0-diff vs committed header"),
    ("win-shaders", {"shaders"}, "Run baked WARP shader tests (parallel)"),
    ("win-shaders", {"shaders"}, "Verify committed baked header table count and Pass 2 0-.cso invariant"),
    ("win-host-tests", {"host"}, "Run Windows host tests (parallel)"),
    ("win-embed-smoke", {"embed"},
     "Verify DLL exports, run host and updater E2Es, then run standalone BackdropWarp probe"),
)
# These are skipped only when this step before them ran the tests itself, beside its builds (its `tests_ran`).
RAN_BY = {
    "Run baked WARP shader tests (parallel)": "Build changed Windows binaries (incremental, parallel)",
    "Run Windows host tests (parallel)": "Build changed Windows binaries (incremental, parallel)",
}
FULL_LANES = {
    "macos-native": {"apple_native", "web_shaders"},
    "linux-native": {"host", "gles_render"},
    "linux-static-js-java": {"wire", "web_js", "android_java"},
}
RECORD = "Tested merge "
RECORD_RE = re.compile(r"Tested merge ([0-9a-f]{40})((?: [a-z0-9-]+=[a-z0-9_+-]+)+)")
SHA_RE = re.compile(r"[0-9a-f]{40}")
_modules: dict[str, object] = {}
_deadline: float | None = None


def load(name: str):
    if name not in _modules:
        spec = importlib.util.spec_from_file_location(name.replace("-", "_"), HERE / f"{name}.py")
        module = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = module  # dataclasses look their module up
        spec.loader.exec_module(module)
        _modules[name] = module
    return _modules[name]


def touches(job: str, path: str) -> bool:
    """Is `path` an input of `job`? The union of the lists the pull request gate and push:main's reuse go by; for a
    Windows job the gate's list alone, which push:main's gate asks too (ci-main-reuse.py's is coarser there)."""
    # The workflow, the toolchain pin and the gates' other scripts are on those lists already.
    if path == "scripts/ci-pr-reuse.py":
        return True
    gate, lanes = JOBS[job]
    if gate == "win-gate":
        return load("ci-win-relevant").relevant(lanes[0], path)
    if load("ci-main-reuse").path_invalidates_job(job, WORKFLOWS[gate], path):
        return True
    if job == "macos-native":
        m = load("ci-macos-relevant")
        return m.needs_apple_native(path) or m.needs_web_shaders(path)
    if job == "linux-native":
        m = load("ci-linux-relevant")
        return m.needs_linux_native(path) or m.needs_gles_render(path) or m.needs_webkit_probe(path)
    m = load("ci-linux-relevant")
    return m.needs_static_wire(path) or m.needs_static_web_js(path) or m.needs_static_android_java(path)


def epoch(ts: object) -> float | None:
    try:
        return datetime.fromisoformat(str(ts).replace("Z", "+00:00")).timestamp()
    except ValueError:
        return None


def one(items: list, name: str) -> dict | None:
    """The only item of that name; none or several is None."""
    found = [i for i in items if isinstance(i, dict) and i.get("name") == name]
    return found[0] if len(found) == 1 else None


def passed(item: dict | None) -> bool:
    return item is not None and item.get("status") == "completed" and item.get("conclusion") == "success"


def read_record(gate: dict | None) -> tuple[str, dict[str, set[str]]] | None:
    """The merge commit a green gate says its run tested, and the lanes of each job it asked for."""
    if not passed(gate):
        return None
    steps = [s for s in gate.get("steps") or [] if isinstance(s, dict) and str(s.get("name")).startswith(RECORD)]
    if len(steps) != 1 or not passed(steps[0]):
        return None
    m = RECORD_RE.fullmatch(steps[0]["name"])
    if not m:
        return None
    pairs = [p.split("=") for p in m[2].split()]
    if len({k for k, _ in pairs}) != len(pairs):
        return None
    return m[1], {k: set(v.split("+")) for k, v in pairs}


def step_done(job_obj: dict, step: str) -> bool:
    """Did that step succeed, or was it skipped after the one that did its work (RAN_BY)? Every one of a name counts."""
    def all_ended(name: str, conclusion: str) -> bool:
        found = [s for s in job_obj.get("steps") or [] if isinstance(s, dict) and s.get("name") == name]
        return bool(found) and all(s.get("status") == "completed" and s.get("conclusion") == conclusion for s in found)

    return all_ended(step, "success") or (step in RAN_BY and all_ended(step, "skipped")
                                          and all_ended(RAN_BY[step], "success"))


def covers(job: str, need: set[str], have: set[str], job_obj: dict) -> bool:
    """Did that run of the job pass every lane this one needs? Its record says so, and its own steps must agree."""
    main = load("ci-main-reuse")
    steps = [step for j, lanes, step in LANE_STEPS if j == job and lanes <= need]
    if job in FULL_LANES and FULL_LANES[job] <= need:
        steps.append(main.FULL_COVERAGE_STEPS[job])
    if "web_shaders" in need:
        steps.append(main.PARTIAL_WEB_SHADERS_STEP)
    return need <= have and all(step_done(job_obj, step) for step in steps)


def decide(jobs, *, repo, pr, ref, run_id, run_number, fetch, changed, now) -> dict[str, tuple[bool, str]]:
    """{job: (run it, why)}. `fetch(path)` reads GitHub's API, `changed(merge, head)` lists the paths that differ
    between that recorded merge commit and HEAD, or None when it cannot tell. Both may raise: then every job runs."""
    out = {job: (True, "no earlier run of this pull request passed it on the same inputs") for job in jobs}
    left = list(jobs)
    try:
        workflow, = {WORKFLOWS[JOBS[job][0]] for job in jobs}
        payload = fetch(f"repos/{repo}/actions/workflows/{workflow}/runs?event=pull_request"
                        f"&branch={urllib.parse.quote(ref, safe='')}&per_page=20")
        runs = []
        for run in payload["workflow_runs"]:
            pulls = run.get("pull_requests") or []
            if (run["id"] != run_id and run["run_number"] < run_number and run.get("event") == "pull_request"
                    and run.get("head_branch") == ref and SHA_RE.fullmatch(str(run.get("head_sha")))
                    and ((run.get("head_repository") or {}).get("full_name") or "").lower() == repo.lower()
                    and len(pulls) == 1 and pulls[0].get("number") == pr
                    and pulls[0].get("base", {}).get("ref") == "main"
                    and 0 <= now - (epoch(run.get("created_at")) or 0) <= MAX_AGE_S):
                runs.append(run)
        runs.sort(key=lambda r: -r["run_number"])
        diffs: dict[str, list[str] | None] = {}
        for run in runs[:MAX_RUNS]:
            if not left:
                break
            listed = fetch(f"repos/{repo}/actions/runs/{run['id']}/jobs?per_page=100")
            items = listed["jobs"]
            if listed.get("total_count") != len(items):
                raise ValueError(f"incomplete job list of run {run['id']}")
            for job in list(left):
                if sum(isinstance(i, dict) and i.get("name") == job for i in items) > 1:
                    out[job] = (True, f"run {run['id']} lists it more than once")
                    left.remove(job)
                    continue
                obj = one(items, job)
                if obj is None or obj.get("status") != "completed" or obj.get("conclusion") in ("skipped", "cancelled"):
                    continue
                if obj.get("conclusion") != "success":
                    out[job] = (True, f"it ended in {obj.get('conclusion')} in run {run['id']}")
                    left.remove(job)
                    continue
                done = epoch(obj.get("completed_at"))
                record = read_record(one(items, JOBS[job][0]))
                if done is None or not 0 <= now - done <= MAX_AGE_S or record is None:
                    continue
                merge, lanes = record
                if not covers(job, jobs[job], lanes.get(job, set()), obj):
                    out[job] = (True, f"run {run['id']} passed it in part only")
                    continue
                if merge not in diffs:
                    diffs[merge] = changed(merge, run["head_sha"])
                paths = diffs[merge]
                if paths is None or len(paths) >= MAX_FILES:
                    out[job] = (True, f"cannot compare with run {run['id']}")
                    continue
                hit = next((p for p in paths if touches(job, p)), None)
                if hit is not None:
                    out[job] = (True, f"{hit} changed since run {run['id']}")
                    continue
                out[job] = (False, f"passed in run {run['id']} on merge {merge[:12]}; none of its inputs changed since "
                                   f"({len(paths)} other files did)")
                left.remove(job)
        time_left()  # an answer read slowly may end past the budget
    except Exception as exc:  # no answer in part: the jobs already found reusable run too
        out = {job: (True, f"{UNREADABLE}: {type(exc).__name__}: {exc}") for job in jobs}
    return out


def time_left() -> float:
    left = BUDGET_S if _deadline is None else _deadline - time.monotonic()
    if left <= 0:
        raise TimeoutError(f"over the {BUDGET_S:.0f} s budget")
    return left


def git_bytes(*args: str) -> bytes:
    return subprocess.run(["git", *args], check=True, capture_output=True, timeout=time_left(),
                          env={**os.environ, "GIT_TERMINAL_PROMPT": "0"}).stdout


def git(*args: str) -> str:
    return os.fsdecode(git_bytes(*args))


def merge_of(commit: str, head: str) -> bool:
    """Is `commit` a merge of two parents whose second is `head`, as GitHub makes them for a pull request?"""
    lines = git("cat-file", "commit", commit).partition("\n\n")[0].splitlines()
    parents = [line.split()[1] for line in lines if line.startswith("parent ")]
    return len(parents) == 2 and parents[1] == head


def changed_since(merge: str, head: str) -> list[str] | None:
    """Paths that differ between an earlier merge commit and HEAD. Trees only: no file contents are fetched. None when
    that merge is not GitHub's of `head`, or a submodule differs: its path does not say what changed in it."""
    git("fetch", "-q", "--no-tags", "--depth=1", "--filter=blob:none", "origin", merge)
    if not merge_of(merge, head):
        return None
    # `:<old mode> <new mode> <old id> <new id> <status>`, then the path. Bytes: reading text would turn \r into \n.
    fields = git_bytes("diff-tree", "-r", "-z", "--no-renames", "--raw", "--no-abbrev", merge, "HEAD").split(b"\0")[:-1]
    entries, paths = fields[::2], fields[1::2]
    if len(entries) != len(paths) or not all(e.startswith(b":") for e in entries):
        raise ValueError("unreadable git diff-tree")
    if any(b"160000" in e[1:].split()[:2] for e in entries):
        return None
    return [os.fsdecode(p) for p in paths]


def parse_jobs(specs: list[str]) -> dict[str, set[str]]:
    jobs: dict[str, set[str]] = {}
    for spec in specs:
        job, _, lanes = spec.partition("=")
        have = set(lanes.split("+"))
        if job in jobs or job not in JOBS or not have <= set(JOBS[job][1]):
            raise ValueError(f"unknown job or lane: {spec}")
        jobs[job] = have
    if len({JOBS[job][0] for job in jobs}) != 1:
        raise ValueError(f"not the jobs of one gate: {specs}")
    return jobs


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--jobs", nargs="+", default=[])
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    global _deadline
    _deadline = time.monotonic() + BUDGET_S
    env = os.environ
    jobs = parse_jobs(args.jobs)
    head = git("rev-parse", "HEAD").strip()
    why = None
    if env["GITHUB_RUN_ATTEMPT"] != "1":
        why = "someone asked for a re-run"
    elif env["GITHUB_EVENT_NAME"] != "pull_request" or env["GITHUB_BASE_REF"] != "main":
        why = "not a pull request into main"
    elif env["HEAD_REPO"].lower() != env["GITHUB_REPOSITORY"].lower():
        why = "from a fork"
    elif head != env["GITHUB_SHA"] or not merge_of(head, env["PR_HEAD"]):
        why = "HEAD is not the pull request's merge commit"
    if why:
        for job in jobs:
            print(f"{job}: runs ({why})", file=sys.stderr)
        return 0
    # Each request gets what is left of the budget at most, and none is sent after it.
    fetch = load("ci-main-reuse").make_github_fetcher("https://api.github.com", env["GH_TOKEN"],
                                                      _deadline - time.monotonic())
    decisions = decide(jobs, repo=env["GITHUB_REPOSITORY"], pr=int(env["PR"]),
                       ref=env["GITHUB_HEAD_REF"], run_id=int(env["GITHUB_RUN_ID"]),
                       run_number=int(env["GITHUB_RUN_NUMBER"]), fetch=fetch, changed=changed_since, now=time.time())
    print(f"took {BUDGET_S - (_deadline - time.monotonic()):.1f} s", file=sys.stderr)
    for job, (run, reason) in decisions.items():
        print(f"{job}: {'runs' if run else 'reused'} ({reason})", file=sys.stderr)
        if not run:
            print(f"::notice title={job} reused::{reason}", file=sys.stderr)
    # Written at once, when all of it is known: an answer cut short must not skip a job. No record if the
    # search broke off.
    out = [f"{job.replace('-', '_')}={'true' if run else 'false'}\n" for job, (run, _) in decisions.items()]
    if not any(why.startswith(UNREADABLE) for _, why in decisions.values()):
        out.append("record=" + " ".join([head, *(f"{j}={'+'.join(sorted(v))}" for j, v in jobs.items())]) + "\n")
    sys.stdout.write("".join(out))
    return 0


def self_test() -> int:
    """Needs the full checkout (linux-gate runs it on every pull request)."""
    global _deadline
    now, repo, bad, count = 1_000_000.0, "o/r", [], 0
    main_reuse = load("ci-main-reuse")
    stamp = lambda age: datetime.fromtimestamp(now - age, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    sha = lambda n: f"{n:040x}"
    ok = lambda name: {"name": name, "status": "completed", "conclusion": "success"}

    def job(name, lanes, conclusion="success", age=600, drop=()):
        steps = [step for j, need, step in LANE_STEPS if j == name and need <= lanes]
        steps += [main_reuse.FULL_COVERAGE_STEPS[name]] if name in FULL_LANES and FULL_LANES[name] <= lanes else []
        steps += [main_reuse.PARTIAL_WEB_SHADERS_STEP] if "web_shaders" in lanes else []
        return {**ok(name), "conclusion": conclusion, "completed_at": stamp(age),
                "steps": [ok(s) for s in steps if s not in drop]}

    def gate(name, record, conclusion="success"):
        return {**ok(name), "conclusion": conclusion, "steps": [ok("Decide"), *(ok(RECORD + r) for r in record)]}

    def run(n, jobs, **over):
        return {"id": n, "run_number": n, "event": "pull_request", "head_branch": "b", "head_sha": sha(1000 + n),
                "head_repository": {"full_name": repo}, "created_at": stamp(900),
                "pull_requests": [{"number": 7, "base": {"ref": "main"}}], "_jobs": jobs, **over}

    def ask(name, lanes, runs, paths, pr=7):
        asked = []

        def fetch(url):
            asked.append(url)
            m = re.search(r"/runs/(\d+)/jobs", url)
            if not m:
                return {"workflow_runs": runs}
            found = next(r for r in runs if r["id"] == int(m[1]))["_jobs"]
            if isinstance(found, Exception):
                raise found
            return found if isinstance(found, dict) else {"total_count": len(found), "jobs": found}

        def changed(merge, head):
            got = paths[merge]
            if isinstance(got, Exception):
                raise got
            return got

        res = decide({name: lanes}, repo=repo, pr=pr, ref="b", run_id=50, run_number=50, fetch=fetch, changed=changed,
                     now=now)[name]
        return res[0], res[1], len(asked)

    def check(what, want, got):
        nonlocal count
        count += 1
        if got != want:
            bad.append(f"{what}: wanted {want}, got {got}")

    _deadline = time.monotonic() - 1
    try:
        check("budget: spent", "TimeoutError", time_left())
    except TimeoutError:
        check("budget: spent", 0, 0)
    _deadline = None

    # What may differ and what may not, for every job. The first three are real pushes whose job then failed on a flaky
    # test or passed again; the job's inputs were the same bytes.
    unrelated = {
        "linux-static-js-java": ["packages/host/tests/gles_gpu3d_test.h", "packages/host/tests/gles_render_test.c",
                                 "examples/embed_host/host.m", "packages/signals/src/system.pion"],
        "macos-native": ["packages/host/tests/linux_gpu_retry_test.c", "packages/ui/src/view_host.pion", "README.md"],
        "linux-native": ["packages/host/tests/win_player_test.cpp", "packages/host/native/apple_render.m", "web/host.js"],
        "win-shaders-bake": ["packages/host/native/win_app.c", "packages/host/native/win_render.cpp", "pion.lock"],
        "win-shaders": ["packages/host/native/win_app.c", "packages/host/tests/win_player_test.cpp",
                        "packages/ui/src/app.pion", "packages/host/tools/win_bake_pass1.cpp"],
        "win-host-tests": ["packages/host/native/win_render.cpp", "packages/ui/src/app.pion", "pion.lock",
                           "scripts/ci-win-embed.cmd"],
        "win-embed-smoke": ["packages/host/tests/win_player_test.cpp", "packages/ui/src/app_test.pion",
                            "packages/editor/src/buf.pion", "packages/host/native/apple_render.m", "web/host.js"],
    }
    related = {
        "linux-static-js-java": ["web/host.js", "packages/host/wire/iv_wire.c", "scripts/check-web-shaders.mjs",
                                 "android/app/src/main/java/dev/invar/Streams.java", "packages/host/native/groups.h",
                                 "scripts/ci-linux-relevant.py", "scripts/ci-linux-pkgs.py"],
        "macos-native": ["packages/host/native/apple_render.m", "web/host.js", "packages/host/native/win_cookie_buf.h",
                         "packages/host/tests/mac_updater_test.m", "scripts/check-ios-host.sh",
                         ".github/workflows/macos-ready.yml", "scripts/ci-macos-relevant.py"],
        "linux-native": ["packages/host/native/linux_views.c", "packages/host/tests/linux_gpu_retry_test.c",
                         "packages/host/native/gles_render.h", "scripts/check-linux-host.sh",
                         "packages/host/tests/ios_nav_drive/native/probe.m", "scripts/ci-ccache-stats.sh"],
        "win-shaders-bake": ["packages/host/tools/win_bake_pass1.cpp", "packages/host/native/win_shaders_baked.h",
                             "Packages/Host/Native/WIN_D3D_CORE.H", "scripts/ci-win-run.ps1"],
        "win-shaders": ["packages/host/native/win_render.cpp", "packages/host/tests/win_render_test.cpp", "pion.lock",
                        "scripts/ci-win-build.ps1"],
        "win-host-tests": ["packages/host/native/win_app.c", "packages/host/tests/win_player_test.cpp",
                           "packages/host/tests/fixtures/playcheck-hold.mp4", "scripts/ci-win-live-launch.cs"],
        "win-embed-smoke": ["packages/host/native/win_app.c", "packages/ui/src/app.pion", "packages/nav/pion.toml",
                            "examples/embed_host/host_win.c", "scripts/ci-win-embed.cmd", "pion.lock"],
    }
    ci = {"ci.yml": [".github/workflows/ci.yml", ".pion-rev", "pion.lock", "pion.toml", "scripts/pion-rev.sh",
                     "scripts/invar", "scripts/ci-pr-reuse.py", "scripts/ci-main-reuse.py"],
          "win-shaders.yml": [".github/workflows/win-shaders.yml", "scripts/ci-pr-reuse.py", "scripts/ci-main-reuse.py",
                              "scripts/ci-win-relevant.py", "scripts/ci-win-vcvars.py"]}
    for name, (gate_name, lanes) in JOBS.items():
        full = set(lanes)
        rec = lambda n, have=full, names=(name,): sha(n) + "".join(f" {j}={'+'.join(sorted(have))}" for j in names)
        green = lambda n, have=full, **kw: run(n, [gate(gate_name, [rec(n, have)]), job(name, have, **kw)])
        same = {sha(n): list(unrelated[name]) for n in range(1, 50)}
        go = lambda runs, paths=same, lanes=full, **kw: ask(name, lanes, runs, paths, **kw)[0]

        check(f"{name}: same inputs", False, go([green(9)]))
        check(f"{name}: identical trees", False, go([green(9)], {sha(9): []}))
        for path in related[name] + ci[WORKFLOWS[gate_name]]:
            check(f"{name}: {path} changed", True, go([green(9)], {sha(9): unrelated[name] + [path]}))
        for n in range(1, len(lanes) + 1):
            for need in itertools.combinations(lanes, n):
                if name == "linux-native" and "host" not in need:
                    continue
                check(f"{name}: {need} of a full run", False, go([green(9)], lanes=set(need)))
                check(f"{name}: {need} of a run of just that", False, go([green(9, set(need))], lanes=set(need)))
                if set(need) != full:
                    check(f"{name}: all lanes of a run of {need}", True, go([green(9, set(need))]))
        for step in [s["name"] for s in job(name, full)["steps"]]:
            check(f"{name}: record says all, step missing: {step}", True, go([green(9, drop=(step,))]))
        check(f"{name}: record says all, no steps", True,
              go([run(9, [gate(gate_name, [rec(9)]), {**job(name, full), "steps": []}])]))
        for step in [s["name"] for s in job(name, full)["steps"]]:
            for what, want, extra in (("twice", False, ok(step)),
                                      ("skipped too", True, {**ok(step), "conclusion": "skipped"}),
                                      ("red too", True, {**ok(step), "conclusion": "failure"}),
                                      ("running too", True, {**ok(step), "status": "in_progress"}),
                                      ("without a result too", True, {**ok(step), "conclusion": None})):
                for at in (0, 99):
                    obj = job(name, full)
                    obj["steps"].insert(at, extra)
                    check(f"{name}: {step} {what}", want, go([run(9, [gate(gate_name, [rec(9)]), obj])]))
        for step in [s for j, _, s in LANE_STEPS if j == name and s in RAN_BY]:
            built, left_out = ok(RAN_BY[step]), {**ok(step), "conclusion": "skipped"}
            for what, want, steps in (("in the build step", False, [built, left_out]),
                                      ("nowhere", True, [left_out]), ("in neither step", True, [built]),
                                      ("in one of two build steps", True,
                                       [built, {**built, "conclusion": "failure"}, left_out]),
                                      ("in a red step", True, [built, {**left_out, "conclusion": "failure"}]),
                                      ("after a red build", True, [{**built, "conclusion": "failure"}, left_out])):
                obj = job(name, full, drop=(step,))
                obj["steps"] += steps
                check(f"{name}: tests ran {what}", want, go([run(9, [gate(gate_name, [rec(9)]), obj])]))
        check(f"{name}: no record", True, go([run(9, [gate(gate_name, []), job(name, full)])]))
        check(f"{name}: two records", True, go([run(9, [gate(gate_name, [rec(9), rec(8)]), job(name, full)])]))
        check(f"{name}: record of another job", True,
              go([run(9, [gate(gate_name, [sha(9) + " other=" + "+".join(full)]), job(name, full)])]))
        for text in ("", "${{ steps.pr-reuse.outputs.record }}", rec(9)[:-1] + "!", rec(9)[1:], rec(9) + rec(9)[40:],
                     rec(9) + " x"):
            check(f"{name}: record {text[:50]!r}", True, go([run(9, [gate(gate_name, [text]), job(name, full)])]))
        check(f"{name}: red gate", True, go([run(9, [gate(gate_name, [rec(9)], "failure"), job(name, full)])]))
        check(f"{name}: job listed twice", True,
              go([run(9, [gate(gate_name, [rec(9)]), job(name, full), job(name, full)]), green(8)]))
        check(f"{name}: job missing", True, go([run(9, [gate(gate_name, [rec(9)])])]))
        check(f"{name}: job list cut short", True,
              go([run(9, {"total_count": 3, "jobs": [gate(gate_name, [rec(9)]), job(name, full)]})]))
        check(f"{name}: still running", True, go([run(9, [gate(gate_name, [rec(9)]), {**job(name, full),
                                                                                      "status": "in_progress"}])]))
        check(f"{name}: too old", True, go([green(9, age=MAX_AGE_S + 1)]))
        check(f"{name}: finished in the future", True, go([green(9, age=-60)]))
        # Skipped and cancelled runs say nothing: look past them. A failure ends the search, whatever is behind it.
        for end, want in (("skipped", False), ("cancelled", False), ("failure", True), ("timed_out", True)):
            check(f"{name}: {end} after a pass", want, go([green(9, conclusion=end), green(8)]))
        check(f"{name}: broken and put back", False, go([green(9), green(8)], {**same, sha(9): related[name]}))
        skips = [green(n, conclusion="skipped") for n in range(9, 9 - MAX_RUNS + 1, -1)]
        check(f"{name}: pass is the last run looked at", False, go([*skips, green(1)]))
        check(f"{name}: pass is one run too far", True, go([*skips, green(3, conclusion="skipped"), green(1)]))
        # Runs that are not this pull request's.
        for what, over in (("fork", {"head_repository": {"full_name": "x/r"}}), ("no repository", {"head_repository": None}),
                           ("push", {"event": "push"}), ("other branch", {"head_branch": "c"}), ("this run", {"id": 50}),
                           ("later run", {"run_number": 51}), ("no pull request", {"pull_requests": []}),
                           ("other base", {"pull_requests": [{"number": 7, "base": {"ref": "dev"}}]}),
                           ("two pull requests", {"pull_requests": [{"number": 7, "base": {"ref": "main"}}] * 2}),
                           ("old run", {"created_at": stamp(MAX_AGE_S + 1)}), ("no date", {"created_at": None})):
            check(f"{name}: {what}", True, go([{**green(9), **over}]))
        check(f"{name}: other pull request", True, go([green(9)], pr=8))
        # What cannot be read or compared.
        for what, got in (("unknown merge commit", None), ("git error", RuntimeError("x")),
                          ("too many files", ["README.md"] * MAX_FILES)):
            check(f"{name}: {what}", True, go([green(9)], {sha(9): got}))
        check(f"{name}: jobs unreadable", True, go([run(9, OSError("x")), green(8)]))
        check(f"{name}: calls", 2, ask(name, full, [green(9), green(8)], same)[2])
    check("runs unreadable", (True,), decide({"linux-native": {"host"}}, repo=repo, pr=7, ref="b", run_id=1, run_number=1,
                                             fetch=lambda _: {}, changed=None, now=now)["linux-native"][:1])

    # When main's stamp says these shaders were verified, the bake step is skipped and the two around it still succeed.
    bake = "Pass 1 — Bake win_shaders_baked.h from generated .cso files"
    obj = job("win-shaders-bake", {"shaders-bake"})
    for s in obj["steps"]:
        s["conclusion"] = "skipped" if s["name"] == bake else "success"
    check("win-shaders-bake: baked nothing, main's stamp stood in", (True, 1), (
        ask("win-shaders-bake", {"shaders-bake"},
            [run(9, [gate("win-gate", [sha(9) + " win-shaders-bake=shaders-bake"]), obj])], {sha(9): []})[0],
        sum(s["conclusion"] == "skipped" for s in obj["steps"])))

    # The Windows jobs of one push are judged each by its own inputs, on one list of runs and one difference.
    windows = {name: set(lanes) for name, (gate_name, lanes) in JOBS.items() if gate_name == "win-gate"}
    record = sha(9) + "".join(f" {name}={'+'.join(lanes)}" for name, lanes in windows.items())
    green = run(9, [gate("win-gate", [record]), *(job(name, lanes) for name, lanes in windows.items())])
    for paths, want in (
            (["README.md"], set()), (["packages/host/tools/win_bake_pass1.cpp"], {"win-shaders-bake"}),
            (["packages/host/tests/win_render_test.cpp"], {"win-shaders"}),
            (["packages/host/tests/win_text_test.cpp"], {"win-host-tests"}),
            (["packages/ui/src/app.pion"], {"win-embed-smoke"}),
            # (a renamed file is listed under both its names)
            (["docs/a.cpp", "packages/host/tests/win_text_test.cpp"], {"win-host-tests"}),
            (["packages/host/native/win_render.cpp", "web/a.cpp"], {"win-shaders", "win-embed-smoke"}),
            (["packages/host/native/win.h"], {"win-shaders", "win-host-tests", "win-embed-smoke"}),
            ([".github/workflows/win-shaders.yml"], set(windows))):
        asked, compared = [], []

        def fetch(url):
            asked.append(url)
            return {"total_count": 5, "jobs": green["_jobs"]} if "/jobs" in url else {"workflow_runs": [green]}

        res = decide(windows, repo=repo, pr=7, ref="b", run_id=50, run_number=50, fetch=fetch,
                     changed=lambda *a: compared.append(a) or paths, now=now)
        check(f"windows: {paths} changed", (want, 2, 1),
              ({name for name, (again, _) in res.items() if again}, len(asked), len(compared)))
        check("windows: workflow", True, "/workflows/win-shaders.yml/runs?" in asked[0])

    # The jobs MERGING.md needs on the cleared head, and lanes of another job, can never be asked for.
    for spec in ("macos-arm64=all", "macos-smoke=all", "linux-x86_64=all", "win-host-tests=all", "macos-native=",
                 "linux-static-js-java=", "macos-native=wire", "macos-native", "win-shaders=host",
                 "win-shaders=shaders macos-native=web_shaders", ""):
        try:
            parse_jobs(spec.split())
            check(f"spec {spec}", "refused", "taken")
        except ValueError:
            check(f"spec {spec}", 0, 0)

    # A real merge commit, its record read back through git; a commit that is no such merge is refused.
    here = os.getcwd()
    with tempfile.TemporaryDirectory() as tmp:
        try:
            os.mkdir(f"{tmp}/up")
            os.chdir(f"{tmp}/up")
            commit = lambda text, *parents: git(
                "-c", "user.name=t", "-c", "user.email=t@example.com", "commit-tree", "-m", text,
                *(a for p in parents for a in ("-p", p)), git("write-tree").strip()).strip()

            def put(**files):
                for name, text in files.items():
                    Path(name).write_text(text)
                git("add", "-A")

            git("init", "-q")
            put(a="1", b="1", c="moved\n" * 9)
            base = commit("base")
            put(a="2")
            head1 = commit("head 1", base)
            merge1 = commit("merge 1", base, head1)
            os.rename("c", "d")
            put(b="2")
            head2 = commit("head 2", head1)
            merge2 = commit("merge 2", base, head2)
            for n, c in enumerate((merge1, merge2, head1)):
                git("update-ref", f"refs/heads/r{n}", c)
            git("config", "uploadpack.allowAnySHA1InWant", "true")
            git("config", "uploadpack.allowFilter", "true")
            os.mkdir(f"{tmp}/ci")
            os.chdir(f"{tmp}/ci")
            git("init", "-q")
            git("remote", "add", "origin", f"file://{tmp}/up")
            git("fetch", "-q", "--depth=1", "origin", merge2)
            git("checkout", "-q", merge2)
            check("git: this merge", True, merge_of(merge2, head2))
            check("git: other head", False, merge_of(merge2, head1))
            check("git: difference, a renamed file under both names", ["b", "c", "d"], changed_since(merge1, head1))
            for what, before, after in (("added", None, sha(1)), ("moved on", sha(1), sha(2)),
                                        ("taken out", sha(1), None)):
                merges = []
                for link in (before, after):
                    git("read-tree", merge2)
                    if link:
                        git("update-index", "--add", "--cacheinfo", f"160000,{link},sub")
                    merges.append(commit(what, base, head2))
                git("push", "-q", "origin", *(f"{m}:refs/heads/{m}" for m in merges))
                git("update-ref", "--no-deref", "HEAD", merges[1])
                check(f"git: submodule {what}", None, changed_since(merges[0], head2))
                check(f"git: submodule {what}, then the same", [], changed_since(merges[1], head2))
            names = sorted(["a\rb", "c\r\nd", "e\nf", "g\th", os.fsdecode(b"i\xff")])
            blob = git("rev-parse", f"{merge2}:a").strip()
            git("read-tree", merge2)
            for name in names:
                git("update-index", "--add", "--cacheinfo", f"100644,{blob},{name}")
            git("update-ref", "--no-deref", "HEAD", commit("odd names", base, head2))
            check("git: odd file names stay as they are", names, sorted(changed_since(merge2, head2)))
            git("update-ref", "--no-deref", "HEAD", merge2)
            git("read-tree", merge2)
            check("git: record of another head", None, changed_since(merge1, head2))
            check("git: not a merge", None, changed_since(head1, base))
            try:
                changed_since(sha(1), head1)
                check("git: gone commit", "error", "none")
            except subprocess.CalledProcessError:
                check("git: gone commit", 0, 0)

            # The whole script on that checkout, with GitHub answering, failing, or too slow to answer.
            earlier = [gate("macos-gate", [f"{merge1} macos-native=apple_native"]), job("macos-native", {"apple_native"})]
            listed = [{**run(9, earlier), "head_sha": head1, "created_at": None}]
            env = {"GITHUB_RUN_ATTEMPT": "1", "GITHUB_EVENT_NAME": "pull_request", "GITHUB_BASE_REF": "main",
                   "HEAD_REPO": repo, "GITHUB_REPOSITORY": repo, "GITHUB_SHA": merge2, "PR_HEAD": head2, "PR": "7",
                   "GITHUB_HEAD_REF": "b", "GITHUB_RUN_ID": "50", "GITHUB_RUN_NUMBER": "50", "GH_TOKEN": "x"}
            stamps = datetime.fromtimestamp(time.time() - 60, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
            listed[0]["created_at"] = earlier[1]["completed_at"] = stamps

            def answer(url):
                return {"total_count": 2, "jobs": earlier} if "/jobs" in url else {"workflow_runs": listed}

            def late(url):
                global _deadline
                got = answer(url)
                if "/jobs" in url:  # the budget is gone when git's turn comes
                    _deadline = time.monotonic() - 1
                return got

            def broken(url):
                raise OSError("x")

            def whole(fetcher, over, specs):
                """main()'s exit code, the lines it wrote and in how many writes."""
                global _deadline
                out, writes = io.StringIO(), []
                keep = out.write
                out.write = lambda text: writes.append(text) or keep(text)
                with mock.patch.dict(os.environ, {**env, **over}), mock.patch.object(
                        main_reuse, "make_github_fetcher", lambda *_: fetcher), mock.patch.object(
                        sys, "argv", ["x", "--jobs", *specs]), \
                        contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                    code = main()
                _deadline = None
                return code, out.getvalue().splitlines(), len(writes)

            record = f"record={merge2} macos-native=apple_native"
            for what, fetcher, over, want in (
                    ("answers", answer, {}, ["macos_native=false", record]),
                    ("fails", broken, {}, ["macos_native=true"]),
                    ("is too slow", late, {}, ["macos_native=true"]),
                    ("is not asked on a re-run", answer, {"GITHUB_RUN_ATTEMPT": "2"}, []),
                    ("is not asked for a fork", answer, {"HEAD_REPO": "x/r"}, []),
                    ("is not asked off main", answer, {"GITHUB_BASE_REF": "dev"}, []),
                    ("is not asked for another checkout", answer, {"GITHUB_SHA": merge1}, []),
                    ("is not asked for another head", answer, {"PR_HEAD": head1}, [])):
                code, lines, writes = whole(fetcher, over, ["macos-native=apple_native"])
                check(f"main: GitHub {what}", (0, want), (code, lines))
                check(f"main: GitHub {what}: writes", 1 if want else 0, writes)

            # Run 2 passed three of the four Windows jobs; the older run 1, read for the fourth, answers, fails or answers
            # late.
            specs = [f"{name}={'+'.join(lanes)}" for name, lanes in windows.items()]
            both = [gate("win-gate", [" ".join([merge1, *specs])]),
                    *(job(name, lanes) for name, lanes in windows.items())]
            for obj in both:
                obj["completed_at"] = stamps
                for s in obj["steps"]:
                    if s["name"] == bake:
                        s["conclusion"] = "skipped"
            pair = [{**run(n, both), "head_sha": head1, "created_at": stamps} for n in (2, 1)]
            flags = lambda *again: [f"{name.replace('-', '_')}={'true' if name in again else 'false'}"
                                    for name in windows]
            for exc, want in ((None, [*flags("win-shaders-bake"), " ".join([f"record={merge2}", *specs])]),
                              (TimeoutError("late"), flags(*windows)), (OSError("x"), flags(*windows)),
                              ("late", flags(*windows))):
                asked = []

                def older(url):
                    global _deadline
                    asked.append(url)
                    if "/runs/1/" in url and exc == "late":  # it answers, with the budget gone
                        _deadline = time.monotonic() - 1
                    elif "/runs/1/" in url and exc:
                        raise exc
                    return {"total_count": len(both), "jobs": both} if "/jobs" in url else {"workflow_runs": pair}

                res = decide(windows, repo=repo, pr=7, ref="b", run_id=50, run_number=50, fetch=older,
                             changed=changed_since, now=time.time())
                _deadline = None
                check(f"four jobs, older run {exc!r}: decide", (set(windows) if exc else {"win-shaders-bake"}, 3),
                      ({name for name, (again, _) in res.items() if again}, len(asked)))
                check(f"four jobs, older run {exc!r}: main", (0, want, 1), whole(older, {}, specs))
        finally:
            os.chdir(here)

    # The workflows: the steps this script reads are there, and the gates hand its answer to the jobs.
    aside = ("scripts/ci-timing-report.py",  # only prints what the job took
             "scripts/ci-prune-caches.py", "scripts/web_fail_stop_probe/pion.lock")  # main's caches, on main alone
    for name, (gate_name, _) in JOBS.items():
        workflow = WORKFLOWS[gate_name]
        text = (HERE.parent / ".github" / "workflows" / workflow).read_text()
        gate_block = re.split(r"\n  [a-z0-9_-]+:\n", text.split(f"\n  {gate_name}:\n", 1)[1])[0]
        block = gate_block.split("\n    steps:\n", 1)[0]
        check(f"{gate_name} leaves its record", 1,
              gate_block.count("      - name: " + RECORD + "${{ steps.pr-reuse.outputs.record }}\n"))
        # Every script the job runs, and those a shell script of its runs in turn, is an input of it.
        job_block = re.split(r"\n  [a-z0-9_-]+:\n", text.split(f"\n  {name}:\n", 1)[1])[0]
        for step in [s for j, _, s in LANE_STEPS if j == name]:
            check(f"{name} step {step}", 1, job_block.count(f"      - name: {step}\n"))
            if step in RAN_BY:
                m = re.search(rf"      - name: {re.escape(RAN_BY[step])}\n        id: ([\w-]+)\n", job_block)
                check(f"{name}: {step} is skipped for its tests alone", True, m is not None and
                      f"      - name: {step}\n        if: steps.{m[1]}.outputs.tests_ran != 'true'\n" in job_block)
        named = lambda t: {p.rstrip(".") for p in re.findall(r"scripts/[\w./-]+", t.replace("\\", "/"))}
        ran = named(job_block)
        ran |= {q for p in ran if p.endswith((".sh", ".ps1", ".cmd")) and (HERE.parent / p).is_file()
                for q in named((HERE.parent / p).read_text())}
        # (a Windows job checks out just the scripts it lists: what its suite does not use is not there)
        listed = re.findall(r"(?m)^ +/(scripts/\S+)$", job_block)
        for path in sorted(p for p in ran if (HERE.parent / p).is_file()):
            if path not in aside and (not listed or any(fnmatch.fnmatchcase(path, p) for p in listed)):
                check(f"{name}: {path} is an input", True, touches(name, path))
        check(f"{workflow} {gate_name} hands on {name}", True,
              f"steps.pr-reuse.outputs.{name.replace('-', '_')} ||" in block)

    # win-gate hands on a whole answer only: none of it when the script fails or its time is up.
    text = (HERE.parent / ".github" / "workflows" / WORKFLOWS["win-gate"]).read_text()
    script = re.search(r"        id: pr-reuse\n(?:        .*\n)*?        run: \|\n((?: {10}.*\n)+)", text)
    with tempfile.TemporaryDirectory() as tmp:
        Path(tmp, "timeout").write_text(
            '#!/bin/sh\n[ "$*" = "8s python3 scripts/ci-pr-reuse.py --jobs a=b c=d" ] || exit 9\n'
            'printf "$SAYS"\nexit "$RC"\n')
        Path(tmp, "timeout").chmod(0o755)
        for says, code, want in (("a=false\\nrecord=x y=z\\n", 0, "a=false\nrecord=x y=z\n"), ("", 0, ""),
                                 ("a=false\\n", 124, ""), ("a=false\\nc=fa", 1, "")):
            Path(tmp, "output").write_text("")
            got = subprocess.run(
                ["bash", "--noprofile", "--norc", "-eo", "pipefail", "-c", script[1]], capture_output=True,
                env={**os.environ, "PATH": f"{tmp}:{os.environ['PATH']}", "JOBS": "a=b c=d", "SAYS": says,
                     "RC": str(code), "GITHUB_OUTPUT": f"{tmp}/output"})
            check(f"win-gate: answer {says!r}, exit {code}", (code, want),
                  (got.returncode, Path(tmp, "output").read_text()))

    for line in bad:
        print(f"FAIL {line}")
    print(f"{'FAILED' if bad else 'OK'}: ci-pr-reuse.py self-test ({count} checks)")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
