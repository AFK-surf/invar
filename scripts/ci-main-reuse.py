#!/usr/bin/env python3
"""Decide whether push:main CI jobs can reuse an identical-tree same-repo PR run.

A push to main may skip a job only when ALL of the following hold:
  1. Local `git rev-parse HEAD^{tree}` yields a valid 40-char Git tree SHA.
  2. A completed same-repo pull_request run of the same workflow has
     `conclusion == "success"` and `head_commit.tree_id == head_tree`.
     Fork PR runs are never trusted.
  3. In that PR run, the target job's status is `completed` and its
     conclusion is strictly `success` (`skipped` never qualifies).
  4. `compare/{before}...{head}` is a forward (`status == "ahead"`) diff
     with non-zero `before` and `< 300` files, and neither `filename` nor
     `previous_filename` touches the workflow, this gate script, common
     cache/build scripts, or the job's cache-key / core CAS-warmup paths.
  5. For jobs with rolling caches (all except `linux-static-js-java`), a
     completed `push` run on `main` within the last 4 hours (14400s)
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
MAIN_CACHE_MAX_AGE_S = 14400  # 4 hours
MAX_MAIN_RUNS_TO_INSPECT = 4

COMMON_INVALIDATE = (
    "scripts/ci-main-reuse.py",
    "scripts/invar",
    "pion.toml",
    "pion.lock",
    "scripts/ci-prune-caches.sh",
    "scripts/ci-trim-cas.py",
    "scripts/ci-prepare-partial-cas.py",
    "scripts/native-fingerprint.py",
    "scripts/native-build-one.sh",
    "scripts/ci-macos-pkgs.py",
)

# Core transitive dependencies of view/ui/lg whose changes invalidate shared Pion CAS caches.
CORE_CAS_PACKAGES = (
    "packages/ui/**",
    "packages/view/**",
    "packages/lg/**",
    "packages/flex/**",
    "packages/signals/**",
    "packages/damage/**",
    "packages/paint/**",
    "packages/text/**",
    "packages/skia/**",
    "packages/collections/**",
    "packages/codec/**",
    "packages/dmath/**",
    "packages/utf16/**",
    "packages/pixels/**",
    "packages/halt/**",
    "packages/causal/**",
    "packages/redacted/**",
    "packages/ui_context/**",
    "packages/ui_effect/**",
    "packages/color/**",
    "packages/motion/**",
    "packages/icons/**",
    "packages/headless/**",
    "packages/headless_core/**",
    "packages/shader_source/**",
    "packages/zip/**",
)

JOB_INVALIDATE: dict[str, tuple[str, ...]] = {
    "macos-arm64": (
        "packages/host/**",
        "packages/hostapi/**",
        "packages/film/**",
        "packages/updater_sys/**",
        "examples/embed_host/**",
        "web/host.js",
        "scripts/check-ios-host.sh",
    ) + CORE_CAS_PACKAGES,
    "linux-x86_64": (
        "packages/host/**",
        "packages/hostapi/**",
        "packages/film/**",
        "packages/updater_sys/**",
        "examples/embed_host/**",
        "scripts/check-linux-host.sh",
        "scripts/ci-install-linux-deps.sh",
        "scripts/ci-bootstrap-pion-linux.sh",
    ) + CORE_CAS_PACKAGES,
    "linux-web-android": (
        "web/**",
        "packages/host/**",
        "packages/hostapi/**",
        "packages/lg_web/**",
        "packages/host_web/**",
        "packages/lg_pages/**",
        "website/**",
    ) + CORE_CAS_PACKAGES,
    "linux-static-js-java": (
        "scripts/fetch-android-compile-jars.py",
    ),
    "win-shaders": (
        "packages/host/native/**",
        "packages/host/tools/bake_win_shaders.c",
        "packages/host/tools/fetch-webview2.sh",
        "packages/host/compat/**",
        "packages/host/pion.toml",
        "packages/host/tests/**",
        "packages/updater_sys/native/**",
        "packages/film/native/**",
        "packages/film/tests/win_film_bridge_test.c",
        "examples/embed_host/host_win.c",
        "scripts/ci-win-relevant.py",
        "scripts/ci-win-pe-entry-check.ps1",
    ),
    "win-embed-smoke": (
        "packages/host/**",
        "packages/hostapi/**",
        "packages/updater_sys/native/**",
        "examples/embed_host/**",
        "scripts/ci-win-relevant.py",
    ) + CORE_CAS_PACKAGES,
}

NO_ROLLING_CACHE_JOBS = frozenset({"linux-static-js-java"})
CASE_INSENSITIVE_JOBS = frozenset({"win-shaders", "win-embed-smoke"})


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


def path_invalidates_job(job: str, workflow: str, path: str) -> bool:
    patterns = JOB_INVALIDATE.get(job)
    if patterns is None:
        return True
    all_patterns = (f".github/workflows/{workflow}",) + COMMON_INVALIDATE + patterns
    norm = normalize_path(path)
    if job in CASE_INSENSITIVE_JOBS:
        norm = norm.lower()
        return any(fnmatch.fnmatchcase(norm, p.lower()) for p in all_patterns)
    return any(fnmatch.fnmatchcase(norm, p) for p in all_patterns)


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

    # Step 4: verify rolling main cache freshness (<= 4h) by checking up to 4 recent main runs.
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
        decisions[job] = Decision(True, "no fresh (<4h) non-skipped main success for rolling cache")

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
    iso_stale = datetime.fromtimestamp(now - 15000, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    iso_pr_expired = datetime.fromtimestamp(now - 90000, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    def expect(name: str, got: dict[str, Decision], want: dict[str, bool]) -> None:
        for job, want_run in want.items():
            d = got.get(job)
            if d is None or d.run != want_run:
                errors.append(f"{name} [{job}]: got {d}, expected run={want_run}")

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
                    {"name": j, "status": "completed", "conclusion": "success", "completed_at": iso_recent}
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
            jobs=["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"],
            fetcher=make_mock(workflow="ci.yml"),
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
        "exact-match-win",
        evaluate_reuse(
            repo=repo,
            workflow="win-shaders.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["win-shaders", "win-embed-smoke"],
            fetcher=make_mock(workflow="win-shaders.yml"),
            now_epoch=now,
        ),
        {"win-shaders": False, "win-embed-smoke": False},
    )

    # 2. Skipped job in PR run must NOT qualify
    expect(
        "pr-job-skipped",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "linux-x86_64"],
            fetcher=make_mock(
                pr_jobs={
                    "jobs": [
                        {"name": "macos-arm64", "status": "completed", "conclusion": "skipped"},
                        {"name": "linux-x86_64", "status": "completed", "conclusion": "success"},
                    ]
                }
            ),
            now_epoch=now,
        ),
        {"macos-arm64": True, "linux-x86_64": False},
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

    # 5. Per-job and common invalidation paths (including previous_filename on rename)
    invalidation_cases = [
        ("ci.yml", ".github/workflows/ci.yml", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], True),
        ("ci.yml", "scripts/ci-main-reuse.py", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], True),
        ("ci.yml", "scripts/invar", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], True),
        ("win-shaders.yml", "scripts/invar", ["win-shaders", "win-embed-smoke"], True),
        ("ci.yml", "pion.toml", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], True),
        ("ci.yml", "pion.lock", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], True),
        ("ci.yml", "scripts/ci-prune-caches.sh", ["macos-arm64", "linux-x86_64"], True),
        ("ci.yml", "scripts/ci-trim-cas.py", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], True),
        ("ci.yml", "scripts/ci-prepare-partial-cas.py", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], True),
        ("ci.yml", "scripts/native-fingerprint.py", ["macos-arm64", "linux-x86_64"], True),
        ("ci.yml", "scripts/native-build-one.sh", ["macos-arm64", "linux-x86_64"], True),
        ("ci.yml", "scripts/ci-macos-pkgs.py", ["macos-arm64", "linux-x86_64"], True),
        ("ci.yml", "packages/ui/src/a.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/ui/src/a.pion", ["linux-static-js-java"], False),
        ("ci.yml", "packages/film/src/film.pion", ["macos-arm64", "linux-x86_64"], True),
        ("ci.yml", "packages/film/src/film.pion", ["linux-web-android", "linux-static-js-java"], False),
        ("ci.yml", "scripts/check-linux-host.sh", ["linux-x86_64"], True),
        ("ci.yml", "scripts/check-linux-host.sh", ["macos-arm64", "linux-web-android", "linux-static-js-java"], False),
        ("ci.yml", "scripts/ci-install-linux-deps.sh", ["linux-x86_64"], True),
        ("ci.yml", "scripts/ci-bootstrap-pion-linux.sh", ["linux-x86_64"], True),
        ("ci.yml", "scripts/check-ios-host.sh", ["macos-arm64"], True),
        ("ci.yml", "scripts/check-ios-host.sh", ["linux-x86_64", "linux-web-android", "linux-static-js-java"], False),
        ("ci.yml", "web/pion_host_bridge.mjs", ["linux-web-android"], True),
        ("ci.yml", "web/pion_host_bridge.mjs", ["macos-arm64", "linux-x86_64", "linux-static-js-java"], False),
        ("ci.yml", "packages/lg_web/src/main.pion", ["linux-web-android"], True),
        ("ci.yml", "packages/lg_web/src/main.pion", ["macos-arm64", "linux-x86_64", "linux-static-js-java"], False),
        ("ci.yml", "packages/host_web/src/host.pion", ["linux-web-android"], True),
        ("ci.yml", "packages/lg_pages/src/recipes.pion", ["linux-web-android"], True),
        ("ci.yml", "website/src/main.pion", ["linux-web-android"], True),
        ("ci.yml", "web/host.js", ["macos-arm64", "linux-web-android"], True),
        ("ci.yml", "scripts/fetch-android-compile-jars.py", ["linux-static-js-java"], True),
        ("ci.yml", "scripts/fetch-android-compile-jars.py", ["macos-arm64", "linux-x86_64", "linux-web-android"], False),
        ("win-shaders.yml", ".github/workflows/win-shaders.yml", ["win-shaders", "win-embed-smoke"], True),
        ("win-shaders.yml", "packages/host/tools/bake_win_shaders.c", ["win-shaders"], True),
        ("win-shaders.yml", "packages/host/tools/bake_win_shaders.c", ["win-embed-smoke"], True),
        ("win-shaders.yml", "packages/host/tools/fetch-webview2.sh", ["win-shaders", "win-embed-smoke"], True),
        ("win-shaders.yml", "packages/host/tests/win_render_test.cpp", ["win-shaders", "win-embed-smoke"], True),
        ("win-shaders.yml", "packages/film/native/film_bridge.c", ["win-shaders"], True),
        ("win-shaders.yml", "packages/film/native/film_bridge.c", ["win-embed-smoke"], False),
        ("win-shaders.yml", "packages/film/tests/win_film_bridge_test.c", ["win-shaders"], True),
        ("win-shaders.yml", "examples/embed_host/host_win.c", ["win-shaders", "win-embed-smoke"], True),
        ("win-shaders.yml", "scripts/ci-win-pe-entry-check.ps1", ["win-shaders"], True),
        ("win-shaders.yml", "packages/updater_sys/native/updater_sys_win.c", ["win-shaders", "win-embed-smoke"], True),
        ("win-shaders.yml", "packages/ui/src/node.pion", ["win-embed-smoke"], True),
        ("win-shaders.yml", "packages/ui/src/node.pion", ["win-shaders"], False),
        ("win-shaders.yml", "scripts/ci-win-relevant.py", ["win-shaders", "win-embed-smoke"], True),
        # Core transitive CAS dependencies: invalidate all 4 Pion CAS jobs, but keep linux-static-js-java & win-shaders skippable.
        ("ci.yml", "packages/flex/src/layout.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/flex/src/layout.pion", ["linux-static-js-java"], False),
        ("win-shaders.yml", "packages/flex/src/layout.pion", ["win-embed-smoke"], True),
        ("win-shaders.yml", "packages/flex/src/layout.pion", ["win-shaders"], False),
        ("ci.yml", "packages/signals/src/signal.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/signals/src/signal.pion", ["linux-static-js-java"], False),
        ("win-shaders.yml", "packages/signals/src/signal.pion", ["win-embed-smoke"], True),
        ("win-shaders.yml", "packages/signals/src/signal.pion", ["win-shaders"], False),
        ("ci.yml", "packages/text/src/font.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/text/src/font.pion", ["linux-static-js-java"], False),
        ("win-shaders.yml", "packages/text/src/font.pion", ["win-embed-smoke"], True),
        ("win-shaders.yml", "packages/text/src/font.pion", ["win-shaders"], False),
        ("ci.yml", "packages/zip/src/zip.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/zip/src/zip.pion", ["linux-static-js-java"], False),
        ("win-shaders.yml", "packages/zip/src/zip.pion", ["win-embed-smoke"], True),
        ("win-shaders.yml", "packages/zip/src/zip.pion", ["win-shaders"], False),
        ("ci.yml", "packages/shader_source/src/shader_source.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("win-shaders.yml", "packages/shader_source/src/shader_source.pion", ["win-embed-smoke"], True),
        # Non-core packages remain skippable across all jobs.
        ("ci.yml", "packages/bench/src/bench.pion", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], False),
        ("win-shaders.yml", "packages/bench/src/bench.pion", ["win-shaders", "win-embed-smoke"], False),
        ("ci.yml", "packages/docs/src/docs.pion", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], False),
        ("win-shaders.yml", "packages/docs/src/docs.pion", ["win-shaders", "win-embed-smoke"], False),
        ("ci.yml", "examples/demo/src/main.pion", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], False),
        ("win-shaders.yml", "examples/demo/src/main.pion", ["win-shaders", "win-embed-smoke"], False),
        ("ci.yml", "packages/charts/src/chart.pion", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], False),
        ("win-shaders.yml", "packages/charts/src/chart.pion", ["win-shaders", "win-embed-smoke"], False),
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

    # Rename previous_filename must also invalidate
    expect(
        "rename-previous-filename",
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
        {"linux-x86_64": True, "linux-static-js-java": False},
    )

    # 6. Rolling cache expired (>4h) forces rerun for 5 rolling jobs, but NOT linux-static-js-java.
    # Also verify created_at takes precedence over updated_at (a stale run touched later is still stale).
    expect(
        "stale-rolling-cache",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"],
            fetcher=make_mock(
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
            "linux-x86_64": True,
            "linux-web-android": True,
            "linux-static-js-java": False,
        },
    )

    # 7. Recent main run where job was skipped does NOT satisfy freshness; falls back to earlier <=4h run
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

    # 7b. Latest non-skipped main run failure/cancel must fail-open (never fall back to older <=4h green run)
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

    # 8. Bounded main run inspection (max 4 runs within 4h)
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
    print(f"OK: ci-main-reuse.py self-test passed ({len(invalidation_cases) + 17} scenarios)")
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
