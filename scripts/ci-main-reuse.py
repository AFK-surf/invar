#!/usr/bin/env python3
"""Decide whether push:main CI jobs can reuse an identical-tree same-repo PR run.

A push to main may skip a job only when ALL of the following hold:
  1. Local `git rev-parse HEAD^{tree}` yields a valid 40-char Git tree SHA.
  2. A completed same-repo pull_request run of the same workflow has
     `conclusion == "success"` and `head_commit.tree_id == head_tree`.
     Fork PR runs are never trusted.
  3. In that PR run, the target job's status is `completed` and its
     conclusion is strictly `success` (`skipped` never qualifies), and a job
     that a pull request may run in part (macos-native skips apple-native and
     web-shaders-metal, linux-native skips linux-host or gles_render_test, when no
     input of theirs changed) carries its
     full-coverage step with conclusion `success`.
  4. `compare/{before}...{head}` is a forward (`status == "ahead"`) diff
     with non-zero `before` and `< 300` files, and neither `filename` nor
     `previous_filename` touches Tier 1 immediate-reseed paths: the workflow,
     this gate script, common toolchain/cache/build scripts, job-specific
     host/build scripts, non-test sources of the 8 high-fan-out core Pion CAS
     packages, or platform-matching `packages/host/native/**` files.
  5. For jobs with rolling caches (see NO_ROLLING_CACHE_JOBS), a
     completed `push` run on `main` within the last 2 hours (7200s)
     actually executed the job with `conclusion == "success"` (non-skipped),
     inspecting at most the 4 most recent main runs within that window.

Any error, timeout, missing field, or unmet condition fails open (`true`).
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
from datetime import datetime, timezone
import fnmatch
import json
import os
import re
import subprocess
import sys
import time
from typing import Callable
import urllib.error
import urllib.request

SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
DEFAULT_TOTAL_TIMEOUT_S = 15.0
PER_REQUEST_MAX_TIMEOUT_S = 5.0
PR_RUN_MAX_AGE_S = 86400  # 24 hours
MAIN_CACHE_MAX_AGE_S = 7200  # 2 hours
MAX_MAIN_RUNS_TO_INSPECT = 4

COMMON_INVALIDATE = (
    ".pion-rev",
    "scripts/pion-rev.sh",
    "scripts/ci-main-reuse.py",
    "scripts/invar",
    "pion.toml",
    "pion.lock",
    "scripts/ci-prune-caches.sh",
    "scripts/ci-trim-cas.py",
    "scripts/ci-prepare-partial-cas.py",
    "scripts/native-fingerprint.py",
    "scripts/native-build-one.sh",
)

# Tier 1 high-fan-out foundation packages whose non-test sources (and pion.toml)
# invalidate shared Pion CAS caches immediately. Leaf/mid-tier packages (ui, lg,
# damage, text, film, etc.) and all test files use the 2h rolling freshness window.
CORE_CAS_PACKAGES = (
    "signals",
    "collections",
    "dmath",
    "utf16",
    "paint",
    "flex",
    "hostapi",
    "view",
)

CORE_CAS_JOBS = frozenset({
    "macos-arm64",
    "linux-x86_64",
    "linux-web-android",
    "win-embed-smoke",
})

ALL_NATIVE_JOBS = frozenset({
    "linux-native",
    "macos-native",
    "macos-arm64",
    "linux-x86_64",
    "linux-web-android",
    "win-shaders",
    "win-host-tests",
    "win-embed-smoke",
})

# Cross-platform headers under packages/host/native/ whose names share a prefix
# with a single-platform bucket (e.g. web_audio_hook.h is included by Apple,
# Linux, and Windows WebView hosts).
NATIVE_SHARED_FILES = frozenset({
    "web_audio_hook.h",
})

JOB_INVALIDATE: dict[str, tuple[str, ...]] = {
    "macos-arm64": (
        "packages/host/compat/**",
        "packages/host/pion.toml",
        "scripts/ci-macos-pkgs.py",
        "scripts/ci-macos-relevant.py",
    ),
    "macos-smoke": (
        "packages/host/compat/**",
        "packages/host/pion.toml",
        "examples/embed_host/**",
        "examples/jsx_app/**",
        "examples/worker_app/**",
        "examples/templates/**",
        "scripts/test-invar-cli.sh",
        "scripts/ci-macos-relevant.py",
    ),
    "macos-native": (
        "packages/hostapi/native/**",
        "scripts/check-ios-host.sh",
        "scripts/test-ios-edit-menu.sh",
        "scripts/test-native-incremental.sh",
        "scripts/check-web-shaders.mjs",
        "scripts/test-web-shaders-retry.mjs",
        "scripts/ci-macos-relevant.py",
        "packages/film/native/**",
        "packages/film/pion.toml",
        "packages/film/src/film_native.pion",
        "web/**",
        "packages/host/compat/**",
        "packages/host/pion.toml",
    ),
    "linux-native": (
        "scripts/check-linux-host.sh",
        "scripts/ci-install-linux-deps.sh",
        "scripts/ci-linux-mesa-env.sh",
        "scripts/ci-linux-relevant.py",
        "packages/hostapi/native/**",
        "packages/host/compat/**",
        "packages/host/pion.toml",
    ),
    "linux-x86_64": (
        "scripts/ci-install-linux-deps.sh",
        "scripts/ci-linux-mesa-env.sh",
        "scripts/ci-bootstrap-pion-linux.sh",
        "scripts/ci-linux-pkgs.py",
        "packages/host/compat/**",
        "packages/host/pion.toml",
    ),
    "linux-web-android": (
        "scripts/ci-bootstrap-pion-linux.sh",
        "packages/host/compat/**",
        "packages/host/pion.toml",
    ),
    "linux-static-js-java": (
        "scripts/fetch-android-compile-jars.py",
    ),
    "win-shaders": (
        "packages/host/tools/bake_win_shaders.c",
        "packages/host/compat/**",
        "packages/host/pion.toml",
        "scripts/ci-win-relevant.py",
        "scripts/ci-win-build.ps1",
        "scripts/ci-win-run.ps1",
    ),
    "win-host-tests": (
        "scripts/ci-win-build.ps1",
        "scripts/ci-win-run.ps1",
        "packages/host/tools/fetch-webview2.sh",
        "packages/host/compat/**",
        "packages/host/pion.toml",
        "scripts/ci-win-relevant.py",
        "scripts/ci-win-pe-entry-check.ps1",
    ),
    "win-embed-smoke": (
        "packages/host/tools/fetch-webview2.sh",
        "packages/host/compat/**",
        "packages/host/pion.toml",
        "scripts/ci-win-relevant.py",
    ),
}

# Jobs a pull request run may cover only in part: such a run stands in for main's only when this step of the job
# succeeded (ci.yml runs it only when every sub-task ran). Keep the names identical to ci.yml's step names.
FULL_COVERAGE_STEPS: dict[str, str] = {
    "macos-native": "Full macOS native coverage (apple-native and web-shaders-metal ran)",
    "linux-native": "Full Linux coverage (linux-host and gles_render_test ran)",
}

NO_ROLLING_CACHE_JOBS = frozenset({"linux-static-js-java", "macos-smoke"})
CASE_INSENSITIVE_JOBS = frozenset({"win-shaders", "win-host-tests", "win-embed-smoke"})


@dataclass(frozen=True)
class Decision:
    run: bool
    reason: str


class ApiError(RuntimeError):
    """Raised when a GitHub API request fails or exceeds the time budget."""


def parse_iso8601(ts: object) -> float | None:
    if not isinstance(ts, str) or not ts:
        return None
    try:
        normalized = ts[:-1] + "+00:00" if ts.endswith("Z") else ts
        dt = datetime.fromisoformat(normalized)
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        return dt.timestamp()
    except ValueError:
        return None


def is_valid_sha(val: object) -> bool:
    return isinstance(val, str) and bool(SHA40_RE.match(val.lower()))


def is_all_zero_sha(val: str) -> bool:
    return bool(val) and set(val) == {"0"}


def read_local_head_tree(cwd: str | None = None) -> str | None:
    try:
        proc = subprocess.run(
            ["git", "rev-parse", "HEAD^{tree}"],
            cwd=cwd,
            capture_output=True,
            text=True,
            timeout=5,
            check=False,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    if proc.returncode != 0:
        return None
    tree = proc.stdout.strip().lower()
    return tree if is_valid_sha(tree) else None


def normalize_path(path: str) -> str:
    p = path.replace("\\", "/")
    while p.startswith("./"):
        p = p[2:]
    return p


def is_test_source_path(norm: str) -> bool:
    low = norm.lower()
    if "/tests/" in f"/{low}/":
        return True
    base = low.rsplit("/", 1)[-1]
    return base.endswith(("_test.pion", "_wbtest.pion"))


def is_core_cas_path(norm: str) -> bool:
    low = norm.lower()
    if low.startswith("packages/hostapi/native/"):
        return not is_test_source_path(low)
    for pkg in CORE_CAS_PACKAGES:
        if low == f"packages/{pkg}/pion.toml":
            return True
        if low.startswith(f"packages/{pkg}/src/"):
            return not is_test_source_path(low)
    return False


def native_path_jobs(norm: str) -> frozenset[str]:
    low = norm.lower()
    prefix = "packages/host/native/"
    if not low.startswith(prefix):
        return frozenset()
    rel = low[len(prefix):]
    if not rel:
        return frozenset()
    base = rel.rsplit("/", 1)[-1]
    if base.endswith(".md"):
        return frozenset()
    if rel in NATIVE_SHARED_FILES:
        return ALL_NATIVE_JOBS
    if (
        rel == "apple.h"
        or rel.startswith(("apple_", "mac_", "ios_", "cocoa_", "metal_"))
        or base.endswith((".m", ".mm", ".metal", ".swift"))
    ):
        return frozenset({"macos-arm64", "macos-native"})
    if rel in ("win_render.cpp", "win_shaders_baked.h"):
        return frozenset({"win-shaders", "win-embed-smoke"})
    if (
        rel == "win.h"
        or rel.startswith(("win_", "d3d", "dxgi", "dcomp", "webview2"))
        or base.endswith(".hlsl")
    ):
        return frozenset({"win-shaders", "win-host-tests", "win-embed-smoke"})
    if rel.startswith("gles_"):
        return frozenset({"linux-native", "linux-x86_64", "linux-web-android"})
    if rel.startswith("egl_"):
        return frozenset({"linux-native", "linux-x86_64", "linux-web-android", "macos-arm64", "macos-native"})
    if (
        rel == "linux.h"
        or rel.startswith(("linux_", "gtk_", "wayland_", "x11_"))
    ):
        return frozenset({"linux-native", "linux-x86_64"})
    if rel.startswith(("android_", "android/", "jni_", "web_", "wasm_")):
        return frozenset({"linux-web-android"})
    # Cross-platform shared headers/shaders/sources fail open to all native jobs.
    return ALL_NATIVE_JOBS


def path_invalidates_job(job: str, workflow: str, path: str) -> bool:
    patterns = JOB_INVALIDATE.get(job)
    if patterns is None:
        return True
    all_patterns = (f".github/workflows/{workflow}",) + COMMON_INVALIDATE + patterns
    norm = normalize_path(path)
    if job in CASE_INSENSITIVE_JOBS:
        norm_cmp = norm.lower()
        if any(fnmatch.fnmatchcase(norm_cmp, p.lower()) for p in all_patterns):
            return True
    else:
        if any(fnmatch.fnmatchcase(norm, p) for p in all_patterns):
            return True
    if job in CORE_CAS_JOBS and is_core_cas_path(norm):
        return True
    # Native test binaries are cached only by linux-native. Include the Windows headers
    # these tests compile too (ci-linux-relevant.py's Linux hash adds them back).
    if job == "linux-native":
        if norm.startswith("packages/host/tests/"):
            return not norm.split("/", 3)[3].startswith(("apple_", "mac_", "ios_", "win_"))
        if norm.startswith("packages/host/native/win_") and norm.endswith(".h"):
            return norm.rsplit("/", 1)[1] in {
                "win_backdrop.h", "win_chain_wait.h", "win_closing.h", "win_cookie_buf.h",
                "win_fg_take.h", "win_flight.h", "win_key_trace.h", "win_reveal.h",
            }
    if job in native_path_jobs(norm):
        return True
    return False


def make_github_fetcher(
    api_base: str,
    token: str,
    total_timeout_s: float = DEFAULT_TOTAL_TIMEOUT_S,
) -> Callable[[str], object]:
    deadline = time.monotonic() + total_timeout_s
    base = api_base.rstrip("/")

    def fetch(path: str) -> object:
        remaining = deadline - time.monotonic()
        if remaining <= 0.1:
            raise ApiError("total API time budget exceeded")
        timeout = min(PER_REQUEST_MAX_TIMEOUT_S, remaining)
        url = f"{base}/{path.lstrip('/')}"
        req = urllib.request.Request(
            url,
            headers={
                "Authorization": f"Bearer {token}",
                "Accept": "application/vnd.github+json",
                "X-GitHub-Api-Version": "2022-11-28",
                "User-Agent": "invar-ci-main-reuse",
            },
        )
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                if getattr(resp, "status", 200) != 200:
                    raise ApiError(f"HTTP {resp.status} for {path}")
                raw = resp.read()
        except (urllib.error.URLError, TimeoutError, OSError) as exc:
            raise ApiError(f"request failed for {path}: {exc}") from exc
        try:
            return json.loads(raw.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            raise ApiError(f"invalid JSON for {path}: {exc}") from exc

    return fetch


def find_matching_pr_run(
    runs_payload: object,
    repo: str,
    head_tree: str,
    now_epoch: float,
) -> tuple[int, str] | None:
    if not isinstance(runs_payload, dict):
        return None
    runs = runs_payload.get("workflow_runs")
    if not isinstance(runs, list):
        return None
    repo_lc = repo.lower()
    tree_lc = head_tree.lower()
    for run in runs:
        if not isinstance(run, dict):
            continue
        if run.get("event") != "pull_request":
            continue
        if run.get("status") != "completed":
            continue
        head_repo = run.get("head_repository")
        if not isinstance(head_repo, dict):
            continue
        full_name = head_repo.get("full_name")
        if not isinstance(full_name, str) or full_name.lower() != repo_lc:
            continue
        head_commit = run.get("head_commit")
        if not isinstance(head_commit, dict):
            continue
        tree_id = head_commit.get("tree_id")
        if not isinstance(tree_id, str) or tree_id.lower() != tree_lc:
            continue
        # Only inspect the newest completed same-repo PR run for this tree: never look past a newer failure/cancel.
        if run.get("conclusion") != "success":
            return None
        ts = parse_iso8601(run.get("created_at") or run.get("updated_at"))
        if ts is None or (now_epoch - ts) > PR_RUN_MAX_AGE_S:
            return None
        head_sha = run.get("head_sha")
        if not is_valid_sha(head_sha):
            return None
        assert isinstance(head_sha, str)
        run_id = run.get("id")
        if isinstance(run_id, int) and run_id > 0:
            return (run_id, head_sha.lower())
        return None
    return None


def has_same_repo_main_base_pr(pulls_payload: object, repo: str) -> bool:
    if not isinstance(pulls_payload, list):
        return False
    repo_lc = repo.lower()
    for pr in pulls_payload:
        if not isinstance(pr, dict):
            continue
        base = pr.get("base")
        if not isinstance(base, dict) or base.get("ref") != "main":
            continue
        head = pr.get("head")
        if not isinstance(head, dict):
            continue
        head_repo = head.get("repo")
        if not isinstance(head_repo, dict):
            continue
        full_name = head_repo.get("full_name")
        if isinstance(full_name, str) and full_name.lower() == repo_lc:
            return True
    return False


def extract_completed_jobs(jobs_payload: object) -> dict[str, dict] | None:
    if not isinstance(jobs_payload, dict):
        return None
    jobs = jobs_payload.get("jobs")
    if not isinstance(jobs, list):
        return None
    result: dict[str, dict] = {}
    for job in jobs:
        if not isinstance(job, dict):
            continue
        name = job.get("name")
        if not isinstance(name, str) or not name:
            continue
        if job.get("status") == "completed":
            result[name] = job
    return result


def extract_succeeded_jobs(jobs_payload: object) -> dict[str, dict] | None:
    completed = extract_completed_jobs(jobs_payload)
    if completed is None:
        return None
    return {name: job for name, job in completed.items() if job.get("conclusion") == "success"}


def has_full_coverage(job_name: str, job_obj: dict) -> bool:
    step_name = FULL_COVERAGE_STEPS.get(job_name)
    if step_name is None:
        return True
    steps = job_obj.get("steps")
    if not isinstance(steps, list):
        return False
    return any(
        isinstance(st, dict)
        and st.get("name") == step_name
        and st.get("status") == "completed"
        and st.get("conclusion") == "success"
        for st in steps
    )


def extract_compare_paths(compare_payload: object) -> list[str] | None:
    if not isinstance(compare_payload, dict):
        return None
    if compare_payload.get("status") != "ahead":
        return None
    files = compare_payload.get("files")
    if not isinstance(files, list) or len(files) >= 300:
        return None
    paths: list[str] = []
    for entry in files:
        if not isinstance(entry, dict):
            return None
        fn = entry.get("filename")
        if not isinstance(fn, str) or not fn:
            return None
        paths.append(fn)
        prev = entry.get("previous_filename")
        if isinstance(prev, str) and prev:
            paths.append(prev)
    return paths


def evaluate_reuse(
    *,
    repo: str,
    workflow: str,
    before: str,
    head: str,
    head_tree: str | None,
    jobs: list[str],
    fetcher: Callable[[str], object],
    now_epoch: float | None = None,
    current_run_id: int | None = None,
) -> dict[str, Decision]:
    now = time.time() if now_epoch is None else now_epoch

    def fail_open_all(reason: str) -> dict[str, Decision]:
        return {job: Decision(True, reason) for job in jobs}

    if not repo or "/" not in repo:
        return fail_open_all("invalid repository")
    if not workflow:
        return fail_open_all("missing workflow filename")
    if not is_valid_sha(head_tree):
        return fail_open_all("HEAD^{tree} unreadable")
    assert head_tree is not None
    if not is_valid_sha(before) or is_all_zero_sha(before):
        return fail_open_all("missing or zero before SHA")
    if not is_valid_sha(head) or before.lower() == head.lower():
        return fail_open_all("invalid or non-forward head SHA")

    decisions: dict[str, Decision] = {}
    candidates: list[str] = []
    for job in jobs:
        if job not in JOB_INVALIDATE:
            decisions[job] = Decision(True, f"unknown job {job}")
        else:
            candidates.append(job)
    if not candidates:
        return decisions

    # Step 1: find the newest completed same-repo PR run with exact tree_id match (within 24h, strictly green).
    try:
        pr_runs = fetcher(
            f"repos/{repo}/actions/workflows/{workflow}/runs"
            "?event=pull_request&status=completed&per_page=25"
        )
    except Exception as exc:
        return {**decisions, **{j: Decision(True, f"PR runs query failed: {exc}") for j in candidates}}

    pr_match = find_matching_pr_run(pr_runs, repo, head_tree, now)
    if pr_match is None:
        return {
            **decisions,
            **{j: Decision(True, f"no fresh same-repo green PR run matches tree {head_tree[:12]}") for j in candidates},
        }
    pr_run_id, pr_head_sha = pr_match

    # Step 1b: verify the PR targets main (same repo) and before is an ancestor of pr_head_sha so the PR's
    # synthetic merge(main, pr_head_sha) tested the exact tree of pr_head_sha.
    try:
        pr_pulls_payload = fetcher(f"repos/{repo}/commits/{pr_head_sha}/pulls")
    except Exception as exc:
        return {**decisions, **{j: Decision(True, f"PR commit pulls query failed: {exc}") for j in candidates}}

    if not has_same_repo_main_base_pr(pr_pulls_payload, repo):
        return {
            **decisions,
            **{j: Decision(True, f"PR run {pr_run_id} head {pr_head_sha[:12]} has no same-repo main-base PR") for j in candidates},
        }

    try:
        pr_ancestry_payload = fetcher(f"repos/{repo}/compare/{before}...{pr_head_sha}")
    except Exception as exc:
        return {**decisions, **{j: Decision(True, f"PR ancestry compare failed: {exc}") for j in candidates}}

    if not isinstance(pr_ancestry_payload, dict) or pr_ancestry_payload.get("status") not in ("ahead", "identical"):
        return {
            **decisions,
            **{j: Decision(True, f"before {before[:12]} is not an ancestor of PR head {pr_head_sha[:12]}") for j in candidates},
        }

    # Step 2: verify each candidate job strictly succeeded (not skipped) in that PR run.
    try:
        pr_jobs_payload = fetcher(f"repos/{repo}/actions/runs/{pr_run_id}/jobs?per_page=30")
    except Exception as exc:
        return {**decisions, **{j: Decision(True, f"PR jobs query failed: {exc}") for j in candidates}}

    pr_succeeded = extract_succeeded_jobs(pr_jobs_payload)
    if pr_succeeded is None:
        return {**decisions, **{j: Decision(True, "PR jobs payload malformed") for j in candidates}}

    after_pr: list[str] = []
    for job in candidates:
        if job not in pr_succeeded:
            decisions[job] = Decision(True, f"job did not succeed in PR run {pr_run_id}")
        elif not has_full_coverage(job, pr_succeeded[job]):
            decisions[job] = Decision(True, f"job ran only in part in PR run {pr_run_id} (no full-coverage step)")
        else:
            after_pr.append(job)
    if not after_pr:
        return decisions

    # Step 3: inspect compare/{before}...{head} for cache-key / core CAS warmup paths.
    try:
        compare_payload = fetcher(f"repos/{repo}/compare/{before}...{head}")
    except Exception as exc:
        return {**decisions, **{j: Decision(True, f"compare query failed: {exc}") for j in after_pr}}

    touched_paths = extract_compare_paths(compare_payload)
    if touched_paths is None:
        return {
            **decisions,
            **{j: Decision(True, "compare not ahead or >=300 files or malformed") for j in after_pr},
        }

    need_freshness: list[str] = []
    for job in after_pr:
        hit = next((p for p in touched_paths if path_invalidates_job(job, workflow, p)), None)
        if hit is not None:
            decisions[job] = Decision(True, f"diff touches cache/core path {hit}")
        elif job in NO_ROLLING_CACHE_JOBS:
            decisions[job] = Decision(
                False,
                f"reused tree {head_tree[:12]} from PR run {pr_run_id} (no rolling cache)",
            )
        else:
            need_freshness.append(job)

    if not need_freshness:
        return decisions

    # Step 4: verify rolling main cache freshness (<= 2h) by checking up to 4 recent main runs.
    try:
        main_runs_payload = fetcher(
            f"repos/{repo}/actions/workflows/{workflow}/runs"
            "?event=push&branch=main&status=completed&per_page=15"
        )
    except Exception as exc:
        return {**decisions, **{j: Decision(True, f"main runs query failed: {exc}") for j in need_freshness}}

    if not isinstance(main_runs_payload, dict) or not isinstance(main_runs_payload.get("workflow_runs"), list):
        return {**decisions, **{j: Decision(True, "main runs payload malformed") for j in need_freshness}}

    recent_main_ids: list[int] = []
    for run in main_runs_payload["workflow_runs"]:
        if not isinstance(run, dict):
            continue
        if run.get("event") != "push" or run.get("status") != "completed":
            continue
        branch = run.get("head_branch")
        if branch is not None and branch != "main":
            continue
        run_id = run.get("id")
        if not isinstance(run_id, int) or run_id <= 0:
            continue
        if current_run_id is not None and run_id == current_run_id:
            continue
        ts = parse_iso8601(run.get("created_at") or run.get("updated_at"))
        if ts is None:
            continue
        age_s = now - ts
        if age_s > MAIN_CACHE_MAX_AGE_S:
            continue
        recent_main_ids.append(run_id)
        if len(recent_main_ids) >= MAX_MAIN_RUNS_TO_INSPECT:
            break

    unresolved = list(need_freshness)
    for main_run_id in recent_main_ids:
        if not unresolved:
            break
        try:
            main_jobs_payload = fetcher(f"repos/{repo}/actions/runs/{main_run_id}/jobs?per_page=30")
        except Exception as exc:
            for job in unresolved:
                decisions[job] = Decision(True, f"main run {main_run_id} jobs query failed: {exc}")
            unresolved = []
            break
        main_completed = extract_completed_jobs(main_jobs_payload)
        if main_completed is None:
            for job in unresolved:
                decisions[job] = Decision(True, f"main run {main_run_id} jobs payload malformed")
            unresolved = []
            break
        still_unresolved: list[str] = []
        for job in unresolved:
            job_obj = main_completed.get(job)
            if job_obj is None or job_obj.get("conclusion") == "skipped":
                still_unresolved.append(job)
                continue
            conclusion = job_obj.get("conclusion")
            if conclusion != "success":
                decisions[job] = Decision(
                    True,
                    f"latest non-skipped main run {main_run_id} ended with {conclusion}",
                )
                continue
            comp_ts = parse_iso8601(job_obj.get("completed_at"))
            if comp_ts is not None and (now - comp_ts) > MAIN_CACHE_MAX_AGE_S:
                still_unresolved.append(job)
                continue
            decisions[job] = Decision(
                False,
                f"reused tree {head_tree[:12]} from PR run {pr_run_id}; fresh main run {main_run_id}",
            )
        unresolved = still_unresolved

    for job in unresolved:
        decisions[job] = Decision(True, "no fresh (<2h) non-skipped main success for rolling cache")

    return decisions


def self_test() -> int:
    errors: list[str] = []
    repo = "AFK-surf/invar"
    tree = "a" * 40
    before = "1" * 40
    head = "2" * 40
    pr_head = "3" * 40
    now = 1_800_000_000.0
    iso_recent = datetime.fromtimestamp(now - 600, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    iso_within_2h = datetime.fromtimestamp(now - 7100, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    iso_stale = datetime.fromtimestamp(now - 7201, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    iso_pr_expired = datetime.fromtimestamp(now - 90000, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    def expect(name: str, got: dict[str, Decision], want: dict[str, bool]) -> None:
        for job, want_run in want.items():
            d = got.get(job)
            if d is None or d.run != want_run:
                errors.append(f"{name} [{job}]: got {d}, expected run={want_run}")

    def full_steps(job: str, conclusion: str = "success") -> list[dict]:
        steps = [{"name": "Checkout invar", "status": "completed", "conclusion": "success"}]
        if job in FULL_COVERAGE_STEPS:
            steps.append({"name": FULL_COVERAGE_STEPS[job], "status": "completed", "conclusion": conclusion})
        return steps

    def make_mock(
        *,
        workflow: str = "ci.yml",
        pr_runs: object = None,
        pr_pulls: object = None,
        pr_ancestry: object = None,
        pr_jobs: object = None,
        compare: object = None,
        main_runs: object = None,
        main_jobs_by_id: dict[int, object] | None = None,
        fail_on: str | None = None,
    ) -> Callable[[str], object]:
        if pr_runs is None:
            pr_runs = {
                "workflow_runs": [
                    {
                        "id": 101,
                        "event": "pull_request",
                        "status": "completed",
                        "conclusion": "success",
                        "created_at": iso_recent,
                        "updated_at": iso_recent,
                        "head_sha": pr_head,
                        "head_repository": {"full_name": repo},
                        "head_commit": {"tree_id": tree},
                    }
                ]
            }
        if pr_pulls is None:
            pr_pulls = [
                {
                    "base": {"ref": "main"},
                    "head": {"repo": {"full_name": repo}},
                }
            ]
        if pr_ancestry is None:
            pr_ancestry = {"status": "ahead", "files": []}
        if pr_jobs is None:
            pr_jobs = {
                "jobs": [
                    {
                        "name": j,
                        "status": "completed",
                        "conclusion": "success",
                        "completed_at": iso_recent,
                        "steps": full_steps(j),
                    }
                    for j in JOB_INVALIDATE
                ]
            }
        if compare is None:
            compare = {
                "status": "ahead",
                "files": [{"filename": "README.md"}],
            }
        if main_runs is None:
            main_runs = {
                "workflow_runs": [
                    {
                        "id": 201,
                        "event": "push",
                        "head_branch": "main",
                        "status": "completed",
                        "conclusion": "success",
                        "created_at": iso_recent,
                        "updated_at": iso_recent,
                    }
                ]
            }
        if main_jobs_by_id is None:
            main_jobs_by_id = {
                201: {
                    "jobs": [
                        {"name": j, "status": "completed", "conclusion": "success", "completed_at": iso_recent}
                        for j in JOB_INVALIDATE
                    ]
                }
            }

        def fetcher(path: str) -> object:
            if fail_on and fail_on in path:
                raise ApiError(f"simulated timeout on {path}")
            if f"workflows/{workflow}/runs?event=pull_request" in path:
                return pr_runs
            if f"workflows/{workflow}/runs?event=push&branch=main" in path:
                return main_runs
            if "/commits/" in path and path.endswith("/pulls"):
                return pr_pulls
            if f"compare/{before}...{pr_head}" in path:
                return pr_ancestry
            if "runs/101/jobs" in path:
                return pr_jobs
            if "compare/" in path:
                return compare
            for run_id, payload in main_jobs_by_id.items():
                if f"runs/{run_id}/jobs" in path:
                    return payload
            raise ApiError(f"unexpected path: {path}")

        return fetcher

    # 1. Exact tree match + same-repo PR success + non-invalidating diff + fresh main => skip (false)
    expect(
        "exact-match-ci",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "macos-smoke", "macos-native", "linux-native", "linux-x86_64", "linux-web-android", "linux-static-js-java"],
            fetcher=make_mock(workflow="ci.yml"),
            now_epoch=now,
        ),
        {
            "macos-arm64": False,
            "macos-smoke": False,
            "macos-native": False,
            "linux-native": False,
            "linux-x86_64": False,
            "linux-web-android": False,
            "linux-static-js-java": False,
        },
    )
    expect(
        "exact-match-win",
        evaluate_reuse(
            repo=repo,
            workflow="win-shaders.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["win-shaders", "win-host-tests", "win-embed-smoke"],
            fetcher=make_mock(workflow="win-shaders.yml"),
            now_epoch=now,
        ),
        {"win-shaders": False, "win-host-tests": False, "win-embed-smoke": False},
    )

    # 1b. A PR macos-native run that skipped apple-native or web-shaders-metal (its full-coverage step skipped or
    # absent) must NOT stand in for main's; other jobs of the same run still may.
    for label, mac_steps in (
        ("pr-macos-partial-skipped-step", full_steps("macos-native", "skipped")),
        ("pr-macos-partial-no-step", full_steps("linux-x86_64")),
        ("pr-macos-partial-no-steps-field", None),
    ):
        mac_job: dict = {"name": "macos-native", "status": "completed", "conclusion": "success", "completed_at": iso_recent}
        if mac_steps is not None:
            mac_job["steps"] = mac_steps
        expect(
            label,
            evaluate_reuse(
                repo=repo,
                workflow="ci.yml",
                before=before,
                head=head,
                head_tree=tree,
                jobs=["macos-native", "linux-x86_64"],
                fetcher=make_mock(
                    pr_jobs={
                        "jobs": [
                            mac_job,
                            {
                                "name": "linux-x86_64",
                                "status": "completed",
                                "conclusion": "success",
                                "completed_at": iso_recent,
                                "steps": full_steps("linux-x86_64"),
                            },
                        ]
                    }
                ),
                now_epoch=now,
            ),
            {"macos-native": True, "linux-x86_64": False},
        )
    # 1c. A PR linux-native run that skipped linux-host or gles_render_test (its full-coverage step skipped or
    # absent) must NOT stand in for main's. The workspace job remains independently reusable.
    for label, lx_steps in (
        ("pr-linux-partial-skipped-step", full_steps("linux-native", "skipped")),
        ("pr-linux-partial-no-step", full_steps("linux-x86_64")),
        ("pr-linux-partial-no-steps-field", None),
    ):
        lx_job: dict = {"name": "linux-native", "status": "completed", "conclusion": "success", "completed_at": iso_recent}
        if lx_steps is not None:
            lx_job["steps"] = lx_steps
        expect(
            label,
            evaluate_reuse(
                repo=repo,
                workflow="ci.yml",
                before=before,
                head=head,
                head_tree=tree,
                jobs=["linux-x86_64", "linux-native"],
                fetcher=make_mock(
                    pr_jobs={
                        "jobs": [
                            lx_job,
                            {
                                "name": "linux-x86_64",
                                "status": "completed",
                                "conclusion": "success",
                                "completed_at": iso_recent,
                            },
                        ]
                    }
                ),
                now_epoch=now,
            ),
            {"linux-x86_64": False, "linux-native": True},
        )
    workflow_text = ""
    try:
        here = os.path.dirname(os.path.abspath(__file__))
        with open(os.path.join(here, "..", ".github", "workflows", "ci.yml"), encoding="utf-8") as f:
            workflow_text = f.read()
    except OSError:
        pass  # macos-gate's sparse checkout has no workflow file: the name check runs where it is present
    if workflow_text:
        for job, step_name in FULL_COVERAGE_STEPS.items():
            body = re.search(rf"^  {re.escape(job)}:\n(.*?)(?=^  [\w-]+:|\Z)", workflow_text, re.M | re.S)
            if not body or f"- name: {step_name}\n" not in body.group(1):
                errors.append(f"ci.yml has no step named {step_name!r} for {job}")

    # 2. Skipped job in PR run must NOT qualify
    expect(
        "pr-job-skipped",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "macos-smoke", "linux-x86_64"],
            fetcher=make_mock(
                pr_jobs={
                    "jobs": [
                        {"name": "macos-arm64", "status": "completed", "conclusion": "success"},
                        {"name": "macos-smoke", "status": "completed", "conclusion": "skipped"},
                        {"name": "linux-x86_64", "status": "completed", "conclusion": "success",
                         "steps": full_steps("linux-x86_64")},
                    ]
                }
            ),
            now_epoch=now,
        ),
        {"macos-arm64": False, "macos-smoke": True, "linux-x86_64": False},
    )

    # 3. Fork PR run must be rejected even with exact tree match
    expect(
        "fork-pr-rejected",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "linux-static-js-java"],
            fetcher=make_mock(
                pr_runs={
                    "workflow_runs": [
                        {
                            "id": 101,
                            "event": "pull_request",
                            "status": "completed",
                            "conclusion": "success",
                            "head_repository": {"full_name": "external-fork/invar"},
                            "head_commit": {"tree_id": tree},
                        }
                    ]
                }
            ),
            now_epoch=now,
        ),
        {"macos-arm64": True, "linux-static-js-java": True},
    )

    # 4. Tree mismatch must fail open
    expect(
        "tree-mismatch",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree="b" * 40,
            jobs=["linux-x86_64"],
            fetcher=make_mock(),
            now_epoch=now,
        ),
        {"linux-x86_64": True},
    )

    # 4b. Non-main base PR must be rejected; diverged/behind PR ancestry must be rejected
    expect(
        "non-main-base-pr-rejected",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "linux-static-js-java"],
            fetcher=make_mock(
                pr_pulls=[{"base": {"ref": "release"}, "head": {"repo": {"full_name": repo}}}]
            ),
            now_epoch=now,
        ),
        {"macos-arm64": True, "linux-static-js-java": True},
    )
    for bad_status in ("diverged", "behind"):
        expect(
            f"pr-ancestry-{bad_status}-rejected",
            evaluate_reuse(
                repo=repo,
                workflow="ci.yml",
                before=before,
                head=head,
                head_tree=tree,
                jobs=["macos-arm64", "linux-static-js-java"],
                fetcher=make_mock(pr_ancestry={"status": bad_status, "files": []}),
                now_epoch=now,
            ),
            {"macos-arm64": True, "linux-static-js-java": True},
        )

    # 4c. Newer failed/cancelled PR run for same tree must block reuse (never fall back to older green run)
    expect(
        "newer-failed-pr-run-blocks-older-green",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "linux-static-js-java"],
            fetcher=make_mock(
                pr_runs={
                    "workflow_runs": [
                        {
                            "id": 102,
                            "event": "pull_request",
                            "status": "completed",
                            "conclusion": "failure",
                            "created_at": iso_recent,
                            "head_sha": pr_head,
                            "head_repository": {"full_name": repo},
                            "head_commit": {"tree_id": tree},
                        },
                        {
                            "id": 101,
                            "event": "pull_request",
                            "status": "completed",
                            "conclusion": "success",
                            "created_at": iso_recent,
                            "head_sha": pr_head,
                            "head_repository": {"full_name": repo},
                            "head_commit": {"tree_id": tree},
                        },
                    ]
                }
            ),
            now_epoch=now,
        ),
        {"macos-arm64": True, "linux-static-js-java": True},
    )

    # 4d. PR run older than 24h must fail open
    expect(
        "expired-pr-run-rejected",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "linux-static-js-java"],
            fetcher=make_mock(
                pr_runs={
                    "workflow_runs": [
                        {
                            "id": 101,
                            "event": "pull_request",
                            "status": "completed",
                            "conclusion": "success",
                            "created_at": iso_pr_expired,
                            "updated_at": iso_recent,
                            "head_sha": pr_head,
                            "head_repository": {"full_name": repo},
                            "head_commit": {"tree_id": tree},
                        }
                    ]
                }
            ),
            now_epoch=now,
        ),
        {"macos-arm64": True, "linux-static-js-java": True},
    )

    # 5. Per-job and common invalidation paths (Tier 1 vs Tier 2 + native platform isolation)
    all_ci_jobs = ["macos-arm64", "macos-smoke", "macos-native", "linux-native", "linux-x86_64", "linux-web-android", "linux-static-js-java"]
    all_win_jobs = ["win-shaders", "win-host-tests", "win-embed-smoke"]
    invalidation_cases = [
        # Common toolchain / workflow / cache scripts invalidate all jobs in the workflow.
        ("ci.yml", ".github/workflows/ci.yml", all_ci_jobs, True),
        ("ci.yml", ".pion-rev", all_ci_jobs, True),
        ("win-shaders.yml", ".pion-rev", all_win_jobs, True),
        ("ci.yml", "scripts/pion-rev.sh", all_ci_jobs, True),
        ("win-shaders.yml", "scripts/pion-rev.sh", all_win_jobs, True),
        ("ci.yml", "scripts/ci-main-reuse.py", all_ci_jobs, True),
        ("ci.yml", "scripts/invar", all_ci_jobs, True),
        ("win-shaders.yml", "scripts/invar", all_win_jobs, True),
        ("ci.yml", "pion.toml", all_ci_jobs, True),
        ("ci.yml", "pion.lock", all_ci_jobs, True),
        ("ci.yml", "scripts/ci-prune-caches.sh", ["macos-arm64", "linux-x86_64"], True),
        ("ci.yml", "scripts/ci-trim-cas.py", all_ci_jobs, True),
        ("ci.yml", "scripts/ci-prepare-partial-cas.py", all_ci_jobs, True),
        ("ci.yml", "scripts/native-fingerprint.py", ["macos-arm64", "linux-x86_64"], True),
        ("ci.yml", "scripts/native-build-one.sh", ["macos-arm64", "linux-x86_64"], True),
        # Job-specific scripts and shared host manifests/compat.
        ("ci.yml", "scripts/ci-macos-pkgs.py", ["macos-arm64"], True),
        ("ci.yml", "scripts/ci-macos-pkgs.py", ["macos-native", "linux-x86_64"], False),
        ("ci.yml", "scripts/ci-macos-relevant.py", ["macos-arm64", "macos-smoke", "macos-native"], True),
        ("ci.yml", "scripts/check-ios-host.sh", ["macos-native"], True),
        ("ci.yml", "scripts/check-ios-host.sh", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], False),
        ("ci.yml", "scripts/check-web-shaders.mjs", ["macos-native"], True),
        ("ci.yml", "packages/film/native/film_bridge.c", ["macos-native"], True),
        ("ci.yml", "packages/view/src/view.pion", ["macos-native"], False),
        ("ci.yml", "packages/signals/src/signal.pion", ["macos-native"], False),
        ("ci.yml", "scripts/check-linux-host.sh", ["linux-native"], True),
        ("ci.yml", "scripts/ci-linux-relevant.py", ["linux-native"], True),
        ("ci.yml", "scripts/ci-linux-mesa-env.sh", ["linux-native", "linux-x86_64"], True),
        ("ci.yml", "scripts/check-linux-host.sh", ["linux-x86_64"], False),
        ("ci.yml", "packages/flex/src/layout.pion", ["linux-native"], False),
        ("ci.yml", "packages/host/native/win_backdrop.h", ["linux-native"], True),
        ("ci.yml", "scripts/check-linux-host.sh", ["macos-arm64", "linux-web-android", "linux-static-js-java"], False),
        ("ci.yml", "scripts/ci-install-linux-deps.sh", ["linux-native", "linux-x86_64"], True),
        ("ci.yml", "scripts/ci-install-linux-deps.sh", ["macos-arm64", "linux-web-android", "linux-static-js-java"], False),
        ("ci.yml", "scripts/ci-bootstrap-pion-linux.sh", ["linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "scripts/ci-bootstrap-pion-linux.sh", ["macos-arm64", "linux-static-js-java"], False),
        ("ci.yml", "scripts/fetch-android-compile-jars.py", ["linux-static-js-java"], True),
        ("ci.yml", "scripts/fetch-android-compile-jars.py", ["macos-arm64", "linux-x86_64", "linux-web-android"], False),
        ("win-shaders.yml", ".github/workflows/win-shaders.yml", all_win_jobs, True),
        ("win-shaders.yml", "packages/host/tools/bake_win_shaders.c", ["win-shaders"], True),
        ("win-shaders.yml", "packages/host/tools/bake_win_shaders.c", ["win-host-tests", "win-embed-smoke"], False),
        ("ci.yml", "packages/host/tools/bake_win_shaders.c", all_ci_jobs, False),
        ("win-shaders.yml", "packages/host/tools/fetch-webview2.sh", ["win-host-tests", "win-embed-smoke"], True),
        ("win-shaders.yml", "packages/host/tools/fetch-webview2.sh", ["win-shaders"], False),
        ("win-shaders.yml", "scripts/ci-win-build.ps1", ["win-shaders", "win-host-tests"], True),
        ("win-shaders.yml", "scripts/ci-win-run.ps1", ["win-shaders", "win-host-tests"], True),
        ("win-shaders.yml", "scripts/ci-win-build.ps1", ["win-embed-smoke"], False),
        ("win-shaders.yml", "scripts/ci-win-run.ps1", ["win-embed-smoke"], False),
        ("ci.yml", "packages/host/tools/fetch-webview2.sh", all_ci_jobs, False),
        ("win-shaders.yml", "SCRIPTS/CI-WIN-PE-ENTRY-CHECK.PS1", ["win-host-tests"], True),
        ("win-shaders.yml", "scripts/ci-win-pe-entry-check.ps1", ["win-shaders", "win-embed-smoke"], False),
        ("win-shaders.yml", "scripts/ci-win-relevant.py", all_win_jobs, True),
        ("win-shaders.yml", "SCRIPTS/CI-WIN-RELEVANT.PY", all_win_jobs, True),
        ("ci.yml", "packages/host/compat/pion_mb_compat.c", ["macos-arm64", "macos-smoke", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/host/compat/pion_mb_compat.c", ["linux-static-js-java"], False),
        ("win-shaders.yml", "packages/host/compat/pion_mb_compat.c", all_win_jobs, True),
        ("ci.yml", "packages/host/pion.toml", ["macos-arm64", "macos-smoke", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/host/pion.toml", ["linux-static-js-java"], False),
        ("win-shaders.yml", "packages/host/pion.toml", all_win_jobs, True),
        # Tier 1 high-fan-out 8 core packages (non-test src/** and pion.toml) invalidate the 4 Pion CAS jobs.
        ("ci.yml", "packages/signals/src/signal.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/signals/src/signal.pion", ["linux-static-js-java"], False),
        ("win-shaders.yml", "packages/signals/src/signal.pion", ["win-embed-smoke"], True),
        ("win-shaders.yml", "packages/signals/src/signal.pion", ["win-shaders"], False),
        ("ci.yml", "packages/collections/src/map.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/dmath/src/vec.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/utf16/src/utf16.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/paint/src/paint.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/flex/src/layout.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("win-shaders.yml", "packages/flex/src/layout.pion", ["win-embed-smoke"], True),
        ("win-shaders.yml", "packages/flex/src/layout.pion", ["win-shaders"], False),
        ("ci.yml", "packages/hostapi/src/host.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/hostapi/native/wake_bridge.c", ["macos-arm64", "macos-native", "linux-native", "linux-x86_64", "linux-web-android"], True),
        ("win-shaders.yml", "packages/hostapi/native/wake_bridge.c", ["win-embed-smoke"], True),
        ("ci.yml", "packages/view/src/view.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/view/pion.toml", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("win-shaders.yml", "packages/view/pion.toml", ["win-embed-smoke"], True),
        ("win-shaders.yml", "packages/view/pion.toml", ["win-shaders"], False),
        # Test files inside the 8 Tier 1 packages NEVER trigger immediate re-seed.
        ("ci.yml", "packages/signals/src/signal_test.pion", all_ci_jobs, False),
        ("win-shaders.yml", "packages/signals/src/signal_test.pion", all_win_jobs, False),
        ("ci.yml", "packages/view/src/view_wbtest.pion", all_ci_jobs, False),
        ("win-shaders.yml", "packages/view/src/view_wbtest.pion", all_win_jobs, False),
        ("ci.yml", "packages/flex/src/tests/layout_helper.pion", all_ci_jobs, False),
        ("ci.yml", "packages/paint/tests/paint_test.pion", all_ci_jobs, False),
        # Only linux-native reseeds its cache for Linux host test changes.
        ("ci.yml", "packages/host/tests/apple_render_atlas_test.m", all_ci_jobs, False),
        ("win-shaders.yml", "packages/host/tests/apple_render_atlas_test.m", all_win_jobs, False),
        ("ci.yml", "packages/host/tests/win_render_test.cpp", all_ci_jobs, False),
        ("win-shaders.yml", "packages/host/tests/win_render_test.cpp", all_win_jobs, False),
        ("ci.yml", "packages/host/tests/gles_render_test.c", ["linux-native"], True),
        ("ci.yml", "packages/host/tests/gles_render_test.c", ["linux-x86_64", "linux-web-android"], False),
        ("ci.yml", "packages/film/tests/win_film_bridge_test.c", all_ci_jobs, False),
        ("win-shaders.yml", "packages/film/tests/win_film_bridge_test.c", all_win_jobs, False),
        # packages/host/native/ platform isolation.
        ("ci.yml", "packages/host/native/apple_render.m", ["macos-arm64", "macos-native"], True),
        ("ci.yml", "packages/host/native/apple_render.m", ["linux-x86_64", "linux-web-android", "linux-static-js-java"], False),
        ("win-shaders.yml", "packages/host/native/apple_render.m", all_win_jobs, False),
        ("ci.yml", "packages/host/native/apple_device.h", ["macos-arm64", "macos-native"], True),
        ("ci.yml", "packages/host/native/apple_device.h", ["linux-x86_64", "linux-web-android", "linux-static-js-java"], False),
        ("ci.yml", "packages/host/native/mac_app.m", ["macos-arm64", "macos-native"], True),
        ("ci.yml", "packages/host/native/ios_app.m", ["macos-arm64", "macos-native"], True),
        ("win-shaders.yml", "packages/host/native/win_app.c", all_win_jobs, True),
        ("win-shaders.yml", "packages/host/native/win_render.h", all_win_jobs, True),
        ("win-shaders.yml", "Packages/Host/Native/WIN_RENDER.CPP", ["win-shaders", "win-embed-smoke"], True),
        ("win-shaders.yml", "packages/host/native/win_render.cpp", ["win-host-tests"], False),
        ("win-shaders.yml", "packages/host/native/win_shaders_baked.h", ["win-shaders", "win-embed-smoke"], True),
        ("win-shaders.yml", "packages/host/native/win_shaders_baked.h", ["win-host-tests"], False),
        ("ci.yml", "packages/host/native/win_app.c", all_ci_jobs, False),
        ("ci.yml", "packages/host/native/win_render.h", all_ci_jobs, False),
        ("ci.yml", "packages/host/native/gles_render.h", ["linux-native", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/host/native/gles_render.h", ["macos-arm64", "linux-static-js-java"], False),
        ("win-shaders.yml", "packages/host/native/gles_render.h", all_win_jobs, False),
        ("ci.yml", "packages/host/native/egl_age.h", ["linux-native", "linux-x86_64", "linux-web-android", "macos-arm64", "macos-native"], True),
        ("ci.yml", "packages/host/native/egl_age.h", ["linux-static-js-java"], False),
        ("win-shaders.yml", "packages/host/native/egl_age.h", all_win_jobs, False),
        ("ci.yml", "packages/host/native/linux_app.c", ["linux-native", "linux-x86_64"], True),
        ("ci.yml", "packages/host/native/linux_app.c", ["macos-arm64", "linux-web-android", "linux-static-js-java"], False),
        ("win-shaders.yml", "packages/host/native/linux_app.c", all_win_jobs, False),
        ("ci.yml", "packages/host/native/android_host.c", ["linux-web-android"], True),
        ("ci.yml", "packages/host/native/android_host.c", ["macos-arm64", "linux-x86_64", "linux-static-js-java"], False),
        ("win-shaders.yml", "packages/host/native/android_host.c", all_win_jobs, False),
        ("ci.yml", "packages/host/native/web_bridge.c", ["linux-web-android"], True),
        ("ci.yml", "packages/host/native/web_bridge.c", ["macos-arm64", "linux-x86_64", "linux-static-js-java"], False),
        ("win-shaders.yml", "packages/host/native/web_bridge.c", all_win_jobs, False),
        # Cross-platform shared native headers/shaders fail open to all native jobs.
        ("ci.yml", "packages/host/native/bands.h", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/host/native/bands.h", ["linux-static-js-java"], False),
        ("win-shaders.yml", "packages/host/native/bands.h", all_win_jobs, True),
        ("ci.yml", "packages/host/native/corner.sl", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("win-shaders.yml", "packages/host/native/corner.sl", all_win_jobs, True),
        ("ci.yml", "packages/host/native/web_audio_hook.h", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("win-shaders.yml", "packages/host/native/web_audio_hook.h", all_win_jobs, True),
        # Tier 2 packages use the 2h rolling freshness window (skippable when main is fresh).
        ("ci.yml", "packages/ui/src/a.pion", all_ci_jobs, False),
        ("win-shaders.yml", "packages/ui/src/a.pion", all_win_jobs, False),
        ("ci.yml", "packages/lg/src/button.pion", all_ci_jobs, False),
        ("win-shaders.yml", "packages/lg/src/button.pion", all_win_jobs, False),
        ("ci.yml", "packages/damage/src/damage.pion", all_ci_jobs, False),
        ("win-shaders.yml", "packages/damage/src/damage.pion", all_win_jobs, False),
        ("ci.yml", "packages/text/src/font.pion", all_ci_jobs, False),
        ("win-shaders.yml", "packages/text/src/font.pion", all_win_jobs, False),
        ("ci.yml", "packages/film/src/film.pion", all_ci_jobs, False),
        ("win-shaders.yml", "packages/film/native/film_bridge.c", all_win_jobs, False),
        ("ci.yml", "packages/updater_sys/native/updater_sys_win.c", all_ci_jobs, False),
        ("win-shaders.yml", "packages/updater_sys/native/updater_sys_win.c", all_win_jobs, False),
        ("ci.yml", "examples/embed_host/host_win.c", [j for j in all_ci_jobs if j != "macos-smoke"], False),
        ("ci.yml", "examples/embed_host/run_smoke.sh", ["macos-smoke"], True),
        ("ci.yml", "examples/jsx_app/pion.toml", ["macos-smoke"], True),
        ("ci.yml", "examples/worker_app/scripts/verify-mt.sh", ["macos-smoke"], True),
        ("ci.yml", "examples/templates/jsx_app/pion.toml", ["macos-smoke"], True),
        ("ci.yml", "scripts/test-invar-cli.sh", ["macos-smoke"], True),
        # Smoke reads main's CAS but never needs to refresh it after a passing exact-tree PR.
        ("ci.yml", "packages/view/src/view.pion", ["macos-smoke"], False),
        ("ci.yml", "packages/hostapi/native/wake_bridge.c", ["macos-smoke"], False),
        ("ci.yml", "packages/host/native/apple_render.m", ["macos-smoke"], False),
        ("ci.yml", "packages/host/native/egl_age.h", ["macos-smoke"], False),
        ("ci.yml", "packages/host/native/bands.h", ["macos-smoke"], False),
        ("win-shaders.yml", "examples/embed_host/host_win.c", all_win_jobs, False),
        ("ci.yml", "packages/lg_web/src/main.pion", all_ci_jobs, False),
        ("ci.yml", "packages/host_web/src/host.pion", all_ci_jobs, False),
        ("ci.yml", "packages/lg_pages/src/recipes.pion", all_ci_jobs, False),
        ("ci.yml", "website/src/main.pion", all_ci_jobs, False),
        ("ci.yml", "web/host.js", ["macos-native"], True),
        ("ci.yml", "web/host.js", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], False),
        ("ci.yml", "web/pion_host_bridge.mjs", ["macos-native"], True),
        ("ci.yml", "web/pion_host_bridge.mjs", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], False),
        ("ci.yml", "packages/zip/src/zip.pion", all_ci_jobs, False),
        ("ci.yml", "packages/shader_source/src/shader_source.pion", all_ci_jobs, False),
        ("ci.yml", "packages/bench/src/bench.pion", all_ci_jobs, False),
        ("win-shaders.yml", "packages/bench/src/bench.pion", all_win_jobs, False),
        ("ci.yml", "packages/docs/src/docs.pion", all_ci_jobs, False),
        ("ci.yml", "examples/demo/src/main.pion", all_ci_jobs, False),
        ("ci.yml", "packages/charts/src/chart.pion", all_ci_jobs, False),
    ]
    for wf, path, job_list, want_run in invalidation_cases:
        expect(
            f"path-{path}",
            evaluate_reuse(
                repo=repo,
                workflow=wf,
                before=before,
                head=head,
                head_tree=tree,
                jobs=job_list,
                fetcher=make_mock(
                    workflow=wf,
                    compare={"status": "ahead", "files": [{"filename": path}]},
                ),
                now_epoch=now,
            ),
            {j: want_run for j in job_list},
        )

    # Rename previous_filename must also invalidate for Tier 1 paths, but not Tier 2 paths.
    expect(
        "rename-previous-filename-tier1",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["linux-x86_64", "linux-static-js-java"],
            fetcher=make_mock(
                compare={
                    "status": "ahead",
                    "files": [{"filename": "docs/moved.txt", "previous_filename": "packages/view/src/old.pion"}],
                }
            ),
            now_epoch=now,
        ),
        {"linux-x86_64": True, "linux-static-js-java": False},
    )
    expect(
        "rename-previous-filename-tier2",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["linux-x86_64", "linux-static-js-java"],
            fetcher=make_mock(
                compare={
                    "status": "ahead",
                    "files": [{"filename": "docs/moved.txt", "previous_filename": "packages/lg/src/old.pion"}],
                }
            ),
            now_epoch=now,
        ),
        {"linux-x86_64": False, "linux-static-js-java": False},
    )

    # 6. Rolling cache boundary (2h = 7200s): Tier 2 skips within 2h, forces rerun past 7200s
    # (for rolling jobs, but NOT linux-static-js-java). Also verify created_at takes precedence over updated_at.
    expect(
        "tier2-within-2h-skips",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"],
            fetcher=make_mock(
                compare={"status": "ahead", "files": [{"filename": "packages/ui/src/a.pion"}]},
                main_runs={
                    "workflow_runs": [
                        {
                            "id": 201,
                            "event": "push",
                            "head_branch": "main",
                            "status": "completed",
                            "conclusion": "success",
                            "created_at": iso_within_2h,
                            "updated_at": iso_within_2h,
                        }
                    ]
                },
                main_jobs_by_id={
                    201: {
                        "jobs": [
                            {"name": j, "status": "completed", "conclusion": "success", "completed_at": iso_within_2h}
                            for j in JOB_INVALIDATE
                        ]
                    }
                },
            ),
            now_epoch=now,
        ),
        {
            "macos-arm64": False,
            "linux-x86_64": False,
            "linux-web-android": False,
            "linux-static-js-java": False,
        },
    )
    expect(
        "stale-rolling-cache",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "macos-smoke", "linux-x86_64", "linux-web-android", "linux-static-js-java"],
            fetcher=make_mock(
                compare={"status": "ahead", "files": [{"filename": "packages/ui/src/a.pion"}]},
                main_runs={
                    "workflow_runs": [
                        {
                            "id": 201,
                            "event": "push",
                            "head_branch": "main",
                            "status": "completed",
                            "conclusion": "success",
                            "created_at": iso_stale,
                            "updated_at": iso_recent,
                        }
                    ]
                }
            ),
            now_epoch=now,
        ),
        {
            "macos-arm64": True,
            "macos-smoke": False,
            "linux-x86_64": True,
            "linux-web-android": True,
            "linux-static-js-java": False,
        },
    )
    expect(
        "stale-rolling-cache-win",
        evaluate_reuse(
            repo=repo,
            workflow="win-shaders.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["win-shaders", "win-host-tests", "win-embed-smoke"],
            fetcher=make_mock(
                workflow="win-shaders.yml",
                compare={"status": "ahead", "files": [{"filename": "packages/lg/src/button.pion"}]},
                main_runs={
                    "workflow_runs": [
                        {
                            "id": 201,
                            "event": "push",
                            "head_branch": "main",
                            "status": "completed",
                            "conclusion": "success",
                            "created_at": iso_stale,
                            "updated_at": iso_stale,
                        }
                    ]
                },
            ),
            now_epoch=now,
        ),
        {"win-shaders": True, "win-host-tests": True, "win-embed-smoke": True},
    )

    # 7. Recent main run where job was skipped does NOT satisfy freshness; falls back to earlier <=2h run
    expect(
        "main-skipped-falls-back",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "linux-x86_64"],
            fetcher=make_mock(
                main_runs={
                    "workflow_runs": [
                        {"id": 301, "event": "push", "head_branch": "main", "status": "completed", "updated_at": iso_recent},
                        {"id": 302, "event": "push", "head_branch": "main", "status": "completed", "updated_at": iso_recent},
                    ]
                },
                main_jobs_by_id={
                    301: {
                        "jobs": [
                            {"name": "macos-arm64", "status": "completed", "conclusion": "skipped", "completed_at": iso_recent},
                            {"name": "linux-x86_64", "status": "completed", "conclusion": "skipped", "completed_at": iso_recent},
                        ]
                    },
                    302: {
                        "jobs": [
                            {"name": "macos-arm64", "status": "completed", "conclusion": "success", "completed_at": iso_recent},
                            {"name": "linux-x86_64", "status": "completed", "conclusion": "skipped", "completed_at": iso_recent},
                        ]
                    },
                },
            ),
            now_epoch=now,
        ),
        {"macos-arm64": False, "linux-x86_64": True},
    )

    # 7b. Latest non-skipped main run failure/cancel must fail-open (never fall back to older <=2h green run)
    expect(
        "main-failed-or-cancelled-blocks-older-green",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "linux-x86_64", "linux-web-android"],
            fetcher=make_mock(
                main_runs={
                    "workflow_runs": [
                        {"id": 311, "event": "push", "head_branch": "main", "status": "completed", "created_at": iso_recent},
                        {"id": 312, "event": "push", "head_branch": "main", "status": "completed", "created_at": iso_recent},
                    ]
                },
                main_jobs_by_id={
                    311: {
                        "jobs": [
                            {"name": "macos-arm64", "status": "completed", "conclusion": "cancelled", "completed_at": iso_recent},
                            {"name": "linux-x86_64", "status": "completed", "conclusion": "failure", "completed_at": iso_recent},
                            {"name": "linux-web-android", "status": "completed", "conclusion": "skipped", "completed_at": iso_recent},
                        ]
                    },
                    312: {
                        "jobs": [
                            {"name": "macos-arm64", "status": "completed", "conclusion": "success", "completed_at": iso_recent},
                            {"name": "linux-x86_64", "status": "completed", "conclusion": "success", "completed_at": iso_recent},
                            {"name": "linux-web-android", "status": "completed", "conclusion": "success", "completed_at": iso_recent},
                        ]
                    },
                },
            ),
            now_epoch=now,
        ),
        {"macos-arm64": True, "linux-x86_64": True, "linux-web-android": False},
    )

    # 8. Bounded main run inspection (max 4 runs within 2h)
    expect(
        "main-inspect-bounded-to-4",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64"],
            fetcher=make_mock(
                main_runs={
                    "workflow_runs": [
                        {"id": rid, "event": "push", "head_branch": "main", "status": "completed", "updated_at": iso_recent}
                        for rid in (401, 402, 403, 404, 405)
                    ]
                },
                main_jobs_by_id={
                    401: {"jobs": [{"name": "macos-arm64", "status": "completed", "conclusion": "skipped"}]},
                    402: {"jobs": [{"name": "macos-arm64", "status": "completed", "conclusion": "skipped"}]},
                    403: {"jobs": [{"name": "macos-arm64", "status": "completed", "conclusion": "skipped"}]},
                    404: {"jobs": [{"name": "macos-arm64", "status": "completed", "conclusion": "skipped"}]},
                    405: {"jobs": [{"name": "macos-arm64", "status": "completed", "conclusion": "success", "completed_at": iso_recent}]},
                },
            ),
            now_epoch=now,
        ),
        {"macos-arm64": True},
    )

    # 9. Fail-open on API timeout, non-ahead compare, >=300 files, zero before SHA
    for label, kwargs in (
        ("api-timeout-pr-runs", {"fetcher": make_mock(fail_on="event=pull_request")}),
        ("api-timeout-pr-jobs", {"fetcher": make_mock(fail_on="runs/101/jobs")}),
        ("api-timeout-compare", {"fetcher": make_mock(fail_on="compare/")}),
        ("api-timeout-main-runs", {"fetcher": make_mock(fail_on="event=push")}),
        ("compare-diverged", {"fetcher": make_mock(compare={"status": "diverged", "files": [{"filename": "README.md"}]})}),
        ("compare-300-files", {"fetcher": make_mock(compare={"status": "ahead", "files": [{"filename": f"f{i}.txt"} for i in range(300)]})}),
        ("zero-before-sha", {"before": "0" * 40, "fetcher": make_mock()}),
        ("bad-head-tree", {"head_tree": None, "fetcher": make_mock()}),
    ):
        call_kwargs = dict(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64"],
            now_epoch=now,
        )
        call_kwargs.update(kwargs)
        expect(label, evaluate_reuse(**call_kwargs), {"macos-arm64": True})

    if errors:
        for err in errors:
            print(f"FAIL: {err}", file=sys.stderr)
        return 1
    print(f"OK: ci-main-reuse.py self-test passed ({len(invalidation_cases) + 20} scenarios)")
    return 0


def parse_job_specs(specs: list[str]) -> list[tuple[str, str]]:
    out: list[tuple[str, str]] = []
    for spec in specs:
        if "=" in spec:
            job, key = spec.split("=", 1)
        else:
            job, key = spec, spec
        if not job or not key:
            raise ValueError(f"invalid --jobs entry: {spec!r}")
        out.append((job, key))
    return out


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="run offline unit tests")
    parser.add_argument("--workflow", help="workflow filename, e.g. ci.yml or win-shaders.yml")
    parser.add_argument("--repo", default=os.environ.get("REPO") or os.environ.get("GITHUB_REPOSITORY", ""))
    parser.add_argument("--before", default=os.environ.get("BEFORE", ""))
    parser.add_argument("--head", default=os.environ.get("HEAD") or os.environ.get("GITHUB_SHA", ""))
    parser.add_argument("--head-tree", default="", help="override local git HEAD^{tree} SHA")
    parser.add_argument("--timeout", type=float, default=DEFAULT_TOTAL_TIMEOUT_S)
    parser.add_argument("--jobs", nargs="+", default=[], help="job_name or job_name=output_key pairs")
    args = parser.parse_args(argv)

    if args.self_test:
        return self_test()

    if not args.jobs:
        print("FAIL: --jobs is required unless --self-test is passed", file=sys.stderr)
        return 2

    specs = parse_job_specs(args.jobs)
    job_names = [job for job, _ in specs]
    token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN") or ""
    head_tree = args.head_tree.strip().lower() if args.head_tree else read_local_head_tree()
    current_run_id_raw = os.environ.get("GITHUB_RUN_ID", "")
    current_run_id = int(current_run_id_raw) if current_run_id_raw.isdigit() else None

    if not token:
        decisions = {job: Decision(True, "missing GitHub token") for job in job_names}
    else:
        api_base = os.environ.get("GITHUB_API_URL", "https://api.github.com")
        fetcher = make_github_fetcher(api_base, token, total_timeout_s=args.timeout)
        decisions = evaluate_reuse(
            repo=args.repo,
            workflow=args.workflow or "",
            before=args.before,
            head=args.head,
            head_tree=head_tree,
            jobs=job_names,
            fetcher=fetcher,
            current_run_id=current_run_id,
        )

    for job, key in specs:
        dec = decisions.get(job, Decision(True, "missing decision"))
        val = "true" if dec.run else "false"
        print(f"{key}={val}")
        print(f"ci-main-reuse: {job} -> {val} ({dec.reason})", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
