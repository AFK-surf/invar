#!/usr/bin/env python3
"""Decide whether push:main CI jobs can reuse prior green runs.

A push to main may skip a job in either of two ways:

Path A — identical-tree same-repo PR reuse (all workflows/jobs):
  1. Local `git rev-parse HEAD^{tree}` yields a valid 40-char Git tree SHA.
  2. A completed same-repo pull_request run of the same workflow has
     `conclusion == "success"` and `head_commit.tree_id == head_tree`.
     Fork PR runs are never trusted.
  3. In that PR run, the target job's status is `completed` and its
     conclusion is strictly `success` (`skipped` never qualifies), and a job
     that a pull request may run in part (macos-smoke skips host_remote or update_kill,
     macos-native skips apple-native and
     web-shaders-metal, linux-native skips linux-host or gles_render_test,
     linux-static-js-java skips wire, web-js, or android-static/java when no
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

For partial macos-smoke PRs, a fresh full main run can supply the missing
host_remote coverage if its complete input closure is unchanged. A skipped
parent push can also be covered by its own verified full exact-tree PR.
That proof is limited to the first parent and never follows another skip.
The host_remote marker alone cannot waive update_kill. Both cache-only
smoke runs and unrelated platform changes need separate update_kill
coverage from the exact-tree PR or an unchanged main baseline (<2h).

For macos-native PRs that passed web-shaders-metal on the exact tree (with or
without apple-native), a fresh full-coverage main run (<2h) can supply the
apple-native coverage and rolling native-host cache when a complete forward or
identical compare touches no apple-native input. When a push to main skips
web-shaders-metal (either macos-native skipped or apple-native-only) and the
next commit touches no web-shaders input, a single-hop proof may reuse the
direct parent commit's verified PR web-shaders-metal run (<6h) without
bypassing a failed or malformed earlier main baseline.

Path B — unchanged-input main baseline reuse (ci.yml only):
  macos-arm64, macos-smoke, linux-x86_64 and linux-web-android require a nonempty forward diff consisting
  exclusively of known unrelated platform files against a fresh main run.
  When macos-native, linux-native, linux-update-kill, or linux-static-js-java still needs to run after Path A
  (for example because a rebase merge changed the tree SHA or the PR skipped/partially ran
  the job), inspect up to 12 recent push:main runs within 2 hours to find
  the newest non-skipped run of that job. If that first non-skipped run
  completed with `conclusion == "success"`, passed its full-coverage step,
  finished within 2 hours, has a valid 40-char `head_sha`, and
  `compare/{baseline_sha}...{head}` (`ahead` or `identical`, `< 300` files)
  touches no path matching `path_invalidates_job`, the job may be skipped.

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
import urllib.parse
import urllib.request

SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
DEFAULT_TOTAL_TIMEOUT_S = 15.0
PER_REQUEST_MAX_TIMEOUT_S = 5.0
PR_RUN_MAX_AGE_S = 86400  # 24 hours
MAIN_CACHE_MAX_AGE_S = 7200  # 2 hours
WEB_SHADERS_CACHE_MAX_AGE_S = 21600  # 6 hours
MAX_MAIN_RUNS_TO_INSPECT = 4
MAX_NATIVE_MAIN_RUNS_TO_INSPECT = 12
LINUX_BASELINE_JOBS = frozenset({"linux-x86_64", "linux-web-android"})
MACOS_BASELINE_JOBS = frozenset({"macos-arm64", "macos-smoke"})
PURE_NATIVE_JOBS = frozenset({"macos-native", "linux-native", "linux-update-kill", "linux-static-js-java"})

# Windows-prefixed headers under packages/host/native/ that are also compiled by
# cross-platform native host tests on macOS and Linux (e.g. hotkey_and_single_instance_test.c,
# browser_settings_test.c).
NATIVE_TEST_WIN_HEADERS = frozenset({
    "win_backdrop.h",
    "win_chain_wait.h",
    "win_closing.h",
    "win_cookie_buf.h",
    "win_fg_take.h",
    "win_flight.h",
    "win_key_trace.h",
    "win_reveal.h",
})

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
    "linux-static-js-java",
    "macos-native",
    "macos-arm64",
    "linux-x86_64",
    "linux-web-android",
    "win-shaders-bake",
    "win-shaders",
    "win-host-tests",
    "win-embed-smoke",
})

WINDOWS_TESTS = (
    "packages/host/tests/iv_d3d11_test.cpp",
    "packages/host/tests/iv_d3d11_e2e_test.cpp",
    "packages/host/tests/iv_win_text_remote_test.cpp",
)
WINDOWS_DEVICE = "packages/host/remote/iv_d3d11.cpp"

# Cross-platform headers under packages/host/native/ whose names share a prefix
# with a single-platform bucket (e.g. web_audio_hook.h is included by Apple,
# Linux, and Windows WebView hosts).
NATIVE_SHARED_FILES = frozenset({
    "web_audio_hook.h",
    "web_host_bridge.h",
})

JOB_INVALIDATE: dict[str, tuple[str, ...]] = {
    "macos-arm64": (
        "packages/host/compat/**",
        "packages/host/pion.toml",
        "scripts/ci-macos-pkgs.py",
        "scripts/ci-macos-relevant.py",
        "scripts/ci-warm-smoke-cas.py",
    ),
    "macos-smoke": (
        "packages/host/compat/**",
        "packages/host/pion.toml",
        "examples/embed_host/**",
        "examples/jsx_app/**",
        "examples/worker_app/**",
        "examples/templates/**",
        "scripts/test-invar-cli.sh",
        "scripts/ci-macos-relevant.py", "scripts/ci-caches/**", "scripts/test-ci-caches.mjs",
        # Killing a macOS update at each step (ci-macos-relevant.py's self-test compares these with UPDATE_KILL)
        "scripts/check-mac-update-kill.sh",
        "packages/host/tests/mac_update_kill_test.m",
        "packages/host/tests/mac_kill_step.c",
        "packages/host/tests/mac_app_stubs.h",
        "packages/host/native/mac_app.m",
        "packages/updater_cli/**",
        "packages/updater_sys/pion.toml",
        "packages/updater_sys/src/**",
    ),
    "macos-native": (
        "packages/hostapi/native/**",
        "packages/host_gpu3d/pion.toml",
        "packages/host/tools/bake_apple_shaders.py",
        "scripts/check-ios-host.sh",
        "scripts/native-slot-run.py",
        "scripts/test-ios-edit-menu.sh",
        "scripts/test-native-incremental.sh",
        "scripts/check-web-shaders.mjs",
        "scripts/test-web-shaders-retry.mjs",
        "scripts/ci-macos-relevant.py",
        ".github/workflows/macos-ready.yml",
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
        "scripts/ci-ccache-stats.sh",
        "packages/hostapi/native/**",
        "packages/host/compat/**",
        "packages/host/pion.toml",
    ),
    # (ci-linux-relevant.py's self-test compares these with the pull request scope)
    "linux-update-kill": (
        "scripts/ci-linux-relevant.py",
        "scripts/check-linux-update-kill.sh",
        "scripts/ci-install-linux-deps.sh",
        "scripts/ci-fetch-pion-prebuilt.sh",
        "scripts/ci-bootstrap-pion-linux.sh",
        "packages/host/tests/linux_updater_test.c",
        "packages/host/tests/linux_kill_step.c",
        "packages/host/compat/**",
        "packages/host/native/invar_env.h",
        "packages/host/native/linux_closing.h",
        "packages/host/native/linux_slot_path.h",
        "packages/host/native/linux_soup.h",
        "packages/host/native/linux_spawn_env.h",
        "packages/host/native/linux_update.h",
        "packages/host/native/mini_json.h",
        "packages/host/native/relaunch_argv.h",
        "packages/host/native/update_delta.h",
        "packages/updater_cli/**",
        "packages/updater_sys/pion.toml",
        "packages/updater_sys/src/**",
    ),
    "linux-x86_64": (
        "scripts/ci-install-linux-deps.sh",
        "scripts/ci-linux-mesa-env.sh",
        "scripts/ci-bootstrap-pion-linux.sh",
        "scripts/ci-linux-pkgs.py",
        "scripts/ci-macos-pkgs.py",
        "scripts/ci-linux-seed.sh",
        "scripts/ci-linux-relevant.py",
        "packages/host/compat/**",
        "packages/host/pion.toml",
    ),
    "linux-web-android": (
        "scripts/ci-bootstrap-pion-linux.sh",
        "scripts/ci-linux-relevant.py",
        "scripts/ci-macos-pkgs.py",
        "scripts/ci-warm-smoke-cas.py",
        "scripts/check-ios-host.sh",
        "scripts/native-slot-run.py",
        ".github/workflows/win-shaders.yml",
        ".github/workflows/macos-ready.yml",
        "packages/host/compat/**",
        "packages/host/pion.toml",
    ),
    "linux-static-js-java": (
        "packages/host/wire/**",
        "web/**",
        "packages/host_web/**",
        "packages/lg_web/**",
        "packages/shader_source/**",
        "packages/hostapi/src/invar_ext.pion",
        "packages/hostapi/src/bridge_native.pion",
        "packages/hostapi/src/bridge_wasm.pion",
        "scripts/*.mjs",
        "android/**",
        "packages/host/compat/**",
        "packages/host/pion.toml",
        "packages/host/tests/egl_age_test.c",
        "packages/host/tests/android_*",
        "packages/host/src/*.pion",
        "packages/hostapi/native/**",
        "packages/film/**",
        "scripts/check-android-host.sh",
        "scripts/fetch-android-compile-jars.py",
        "scripts/test-fetch-android-compile-jars.sh",
        "scripts/test-ci-install-linux-deps.sh",
        "scripts/ci-install-linux-deps.sh",
        "scripts/ci-linux-relevant.py",
        "scripts/ci-linux-pkgs.py",
        "scripts/ci-macos-pkgs.py",
        "scripts/ci-warm-smoke-cas.py",
    ),
    "win-shaders-bake": (
        "packages/host/tools/win_bake_pass1.cpp",
        "packages/host/tools/bake_win_shaders.c",
        "packages/host/compat/**",
        "packages/host/pion.toml",
        "scripts/ci-win-relevant.py",
        "scripts/ci-win-vcvars.py",
        "scripts/ci-win-build.ps1",
        "scripts/ci-win-run.ps1",
    ),
    "win-shaders": (
        "packages/host/compat/**",
        "packages/host/pion.toml",
        "scripts/ci-win-relevant.py",
        "scripts/ci-win-vcvars.py",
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
        "scripts/ci-win-vcvars.py",
        "scripts/ci-win-pe-entry-check.ps1",
    ),
    "win-embed-smoke": (
        "scripts/ci-win-updater.ps1",
        "scripts/ci-win-embed.cmd",
        "packages/host/tools/fetch-webview2.sh",
        "packages/host/compat/**",
        "packages/host/pion.toml",
        "scripts/ci-win-relevant.py",
        "scripts/ci-win-vcvars.py",
    ),
}

# Jobs a pull request run may cover only in part: such a run stands in for main's only when this step of the job
# succeeded (ci.yml runs it only when every sub-task ran). Keep the names identical to ci.yml's step names.
FULL_COVERAGE_STEPS: dict[str, str] = {
    "macos-smoke": "Full macOS smoke coverage",
    "macos-native": "Full macOS native coverage (apple-native and web-shaders-metal ran)",
    "linux-native": "Full Linux coverage (linux-host and gles_render_test ran)",
    "linux-static-js-java": "Full Linux static coverage (wire, web-js, and android-static/java ran)",
}

UPDATE_KILL_STEP = "Kill a macOS update at each step of its install"

# Inputs of scripts/check-mac-update-kill.sh (kept in lockstep with ci-macos-relevant.py UPDATE_KILL;
# self_test() verifies both pattern parity and the real include/dependency closure).
UPDATE_KILL_INVALIDATE = (
    "packages/host/tests/mac_update_kill_test.m",
    "packages/host/tests/mac_kill_step.c",
    "packages/host/tests/mac_app_stubs.h",
    "packages/host/compat/**",
    "packages/host/native/mac_app.m",
    "packages/host/native/*.h",
    "packages/updater_cli/**",
    "packages/updater_sys/pion.toml",
    "packages/updater_sys/src/**",
    "scripts/check-mac-update-kill.sh",
    "scripts/ci-macos-relevant.py",
)

PARTIAL_WEB_SHADERS_STEP = "Web shaders Metal coverage (web-shaders-metal ran)"
PARTIAL_APPLE_NATIVE_STEP = "Apple native coverage (apple-native ran)"
MACOS_NATIVE_EXEC_STEP = "Run Apple/iOS native & Metal WebGL shader checks (pipelined)"

WARM_ONLY_ARM64_MODE_STEP = "macOS arm64 warm-only mode (exact-tree PR verified)"
WARM_ONLY_ARM64_SAVED_STEP = "macOS arm64 cache warmed (exact-tree PR verified)"
WARM_ONLY_NATIVE_MODE_STEP = "macOS native warm-only mode (exact-tree PR verified)"
WARM_ONLY_APPLE_NATIVE_STEP = "Apple native cache warmed (exact-tree PR verified)"
WARM_ONLY_SMOKE_MODE_STEP = "macOS smoke warm-only mode (exact-tree PR verified)"
WARM_ONLY_SMOKE_STEP = "macOS smoke cstub-cdylib cache warmed (exact-tree PR verified)"

# Meta-infrastructure paths that prevent push:main from entering cache-warm-only mode:
# any change to workflows, reuse/placement gates, or test/build harnesses fails open to full runs.
WARM_ONLY_BLOCKING_PATHS = (
    "scripts/ci-pr-reuse.py",
    "scripts/ci-macos-relevant.py",
    "scripts/ci-macos-pkgs.py",
    "scripts/ci-warm-smoke-cas.py",
    "scripts/check-ios-host.sh",
    "scripts/check-mac-update-kill.sh",
    "scripts/test-invar-cli.sh",
    "scripts/ci-caches/**",
    "scripts/test-ci-caches.mjs",
    "examples/embed_host/run_smoke.sh",
    "examples/worker_app/scripts/verify-mt.sh",
    "packages/host/tests/mac_update_kill_test.m",
    "packages/host/tests/mac_kill_step.c",
    "packages/host/tests/mac_app_stubs.h",
    "packages/host_remote/tests/check.sh",
    "packages/host/remote/check_metal.sh",
)

# Exact ordered hashFiles(...) patterns for macOS CSTUB_HASH (pion-cstub-cdylib-v2-*).
# self_test() verifies this list matches ci.yml verbatim.
MACOS_CSTUB_HASH_PATTERNS = (
    "packages/**/pion.toml",
    "examples/**/pion.toml",
    "packages/**/*.c",
    "packages/**/*.m",
    "packages/**/*.h",
    "packages/host/native/corner.sl",
    "!packages/host/native/win.h",
    "!packages/host/native/win_*",
    "!packages/host/native/android_*",
    "!packages/host/native/android/**",
    "!packages/host/native/linux.h",
    "!packages/host/native/linux_*",
    "!packages/host/native/ios_*",
    "!packages/**/*_test.c",
    "!packages/**/*_test.m",
    "!packages/**/*_test.h",
    "!packages/host_remote/tests/consumer.m",
    "!packages/host_remote/tests/producer.m",
    "!packages/host_remote/tests/reliability.m",
    "!packages/host_remote/tests/target.m",
    "!packages/host_remote/tests/bench_hair/**",
)

# Unconditional ubuntu-latest gate jobs emit this step only on same-repo PRs targeting main.
# GitHub clears workflow_runs[].pull_requests to [] after merge, so push:main checks this marker
# on every reused PR run to prove the run targeted main at execution time.
PR_MAIN_TARGET_GATE_JOB: dict[str, str] = {
    "ci.yml": "macos-gate",
    "win-shaders.yml": "win-gate",
}
PR_MAIN_TARGET_CHECK_STEP = "Check exact PR target branch for main reuse"
PR_MAIN_TARGET_CHECK_SCRIPT = (
    'if [ "$GITHUB_EVENT_NAME" = "pull_request" ] && [ "$GITHUB_BASE_REF" = "main" ] '
    '&& [ "$HEAD_REPO" = "$GITHUB_REPOSITORY" ]; then\n'
    '  echo "ok=true" >> "$GITHUB_OUTPUT"\n'
    'else\n'
    '  echo "ok=false" >> "$GITHUB_OUTPUT"\n'
    'fi\n'
)
PR_MAIN_TARGET_STEP = "PR target branch is main (reusable by main)"
PR_MAIN_TARGET_MARKER_IF = "steps.main-target.outputs.ok == 'true'"

# Pure JS bridge/runtime files never read or imported by scripts/check-web-shaders.mjs.
# The rest of web/** remains fail-open for macos-native.
WEB_SHADERS_EXEMPT = frozenset({
    "web/pion_host_bridge.mjs",
    "web/pion_wasm_rt_web.mjs",
    "web/pion_wasm_rt_web.min.mjs",
})
CI_WORKFLOW = ".github/workflows/ci.yml"
HUNK_HEADER_RE = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@(?: .*)?$")
PION_SHA_LINE = re.compile(r"(  PION_SHA:[ \t]+)([0-9a-f]{40})([ \t]*)")

WEB_SHADERS_INVALIDATE = (
    "web/**",
    "scripts/check-web-shaders.mjs",
    "scripts/test-web-shaders-retry.mjs",
    "scripts/check-ios-host.sh",
    "scripts/native-build-one.sh",
    "scripts/native-slot-run.py",
    "scripts/ci-macos-relevant.py",
    "scripts/ci-main-reuse.py",
    ".github/workflows/ci.yml",
    ".github/workflows/macos-ready.yml",
)

APPLE_NATIVE_INVALIDATE = (
    "packages/host/native/**",
    "packages/host/compat/**",
    "packages/host/tests/**",
    "packages/host/pion.toml",
    "packages/hostapi/native/**",
    "packages/host_gpu3d/pion.toml",
    "packages/film/native/**",
    "packages/film/pion.toml",
    "packages/film/src/film_native.pion",
    "scripts/check-ios-host.sh",
    "scripts/native-fingerprint.py",
    "scripts/native-build-one.sh",
    "scripts/native-slot-run.py",
    "scripts/test-native-incremental.sh",
    "scripts/test-ios-edit-menu.sh",
    "packages/host/tools/bake_apple_shaders.py",
    "scripts/ci-macos-relevant.py",
    ".github/workflows/ci.yml",
    ".github/workflows/macos-ready.yml",
)

APPLE_NATIVE_EXCLUDES = (
    "packages/host/native/linux.h",
    "packages/host/native/linux_*",
    "packages/host/native/gles_*",
    "packages/host/native/win.h",
    "packages/host/native/win_*",
    "packages/host/native/android_*",
    "packages/host/native/android/**",
    "packages/host/native/frame_pace.h",
    "packages/host/native/layer_op_queue.h",
    "packages/host/tests/linux_*",
    "packages/host/tests/gles_*",
    "packages/host/tests/win_*",
    "packages/host/tests/android_*",
    "packages/host/tests/frame_pace_test.c",
    "packages/host/tests/layer_op_queue_test.c",
    *WINDOWS_TESTS,
)

NO_ROLLING_CACHE_JOBS = frozenset({"linux-static-js-java", "linux-update-kill", "macos-smoke"})
CASE_INSENSITIVE_JOBS = frozenset({"win-shaders-bake", "win-shaders", "win-host-tests", "win-embed-smoke"})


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
    if rel in ("win_d3d_core.h", "win_shaders_baked.h"):
        return frozenset({"win-shaders-bake", "win-shaders", "win-embed-smoke"})
    if rel in ("win_render.cpp", "win_d3d_passes.h"):
        return frozenset({"win-shaders", "win-embed-smoke"})
    if (
        rel == "win.h"
        or rel.startswith(("win_", "d3d", "dxgi", "dcomp", "webview2"))
        or base.endswith(".hlsl")
    ):
        return frozenset({"win-shaders-bake", "win-shaders", "win-host-tests", "win-embed-smoke"})
    if rel == "linux_render.c":
        return frozenset({"linux-native", "linux-x86_64", "linux-static-js-java"})
    if rel.startswith("gles_"):
        return frozenset({"linux-native", "linux-x86_64", "linux-web-android", "linux-static-js-java"})
    if rel.startswith("egl_"):
        return frozenset({"linux-native", "linux-x86_64", "linux-web-android", "macos-arm64", "macos-native", "linux-static-js-java"})
    if (
        rel == "linux.h"
        or rel.startswith(("linux_", "gtk_", "wayland_", "x11_"))
    ):
        return frozenset({"linux-native", "linux-x86_64"})
    if rel == "frame_pace.h":
        return frozenset({"linux-native", "linux-x86_64", "win-shaders-bake", "win-shaders", "win-host-tests", "win-embed-smoke"})
    if rel == "layer_op_queue.h":
        return frozenset({"linux-native", "linux-x86_64", "linux-web-android", "linux-static-js-java"})
    if rel.startswith(("android_", "android/", "jni_", "web_", "wasm_")):
        return frozenset({"linux-web-android", "linux-static-js-java"})
    # Cross-platform shared headers/shaders/sources fail open to all native jobs.
    return ALL_NATIVE_JOBS


def path_invalidates_job(
    job: str,
    workflow: str,
    path: str,
    *,
    pion_sha_only_ci_workflow: bool = False,
) -> bool:
    patterns = JOB_INVALIDATE.get(job)
    if patterns is None:
        return True
    common_patterns = (f".github/workflows/{workflow}",) + COMMON_INVALIDATE
    norm = normalize_path(path)
    if job in CASE_INSENSITIVE_JOBS:
        norm_cmp = norm.lower()
        if any(fnmatch.fnmatchcase(norm_cmp, p.lower()) for p in common_patterns + patterns):
            return True
    else:
        if (
            pion_sha_only_ci_workflow
            and job == "macos-native"
            and workflow == "ci.yml"
            and norm == CI_WORKFLOW
        ):
            return False
        if any(fnmatch.fnmatchcase(norm, p) for p in common_patterns):
            return True
        if job == "macos-native" and norm in WEB_SHADERS_EXEMPT:
            return False
        if any(fnmatch.fnmatchcase(norm, p) for p in patterns):
            return True
    if job in CORE_CAS_JOBS and is_core_cas_path(norm):
        return True
    # Native test binaries are cached by macos-native and linux-native. Include the Windows
    # headers compiled by cross-platform native tests too.
    if job in ("macos-native", "linux-native") and path in WINDOWS_TESTS:
        return False
    if job == "macos-native" and norm in (
        "packages/host/native/frame_pace.h",
        "packages/host/tests/frame_pace_test.c",
        "packages/host/native/layer_op_queue.h",
        "packages/host/tests/layer_op_queue_test.c",
    ):
        return False
    if job == "macos-native":
        if norm.startswith("packages/host/tests/"):
            rel_test = norm.split("/", 3)[3]
            if rel_test.lower().endswith(".md"):
                return False
            return not rel_test.startswith(("linux_", "win_", "gles_", "android_"))
        if norm.startswith("packages/host/native/win_") and norm.endswith(".h"):
            return norm.rsplit("/", 1)[1] in NATIVE_TEST_WIN_HEADERS
    if job == "linux-native":
        if norm.startswith("packages/host/tests/"):
            rel_test = norm.split("/", 3)[3]
            if rel_test.lower().endswith(".md"):
                return False
            return not rel_test.startswith(("apple_", "mac_", "ios_", "win_"))
        if norm.startswith("packages/host/native/win_") and norm.endswith(".h"):
            return norm.rsplit("/", 1)[1] in NATIVE_TEST_WIN_HEADERS
    if job in native_path_jobs(norm):
        return True
    if job == "macos-native":
        return (
            path_invalidates_apple_native(
                workflow, path, pion_sha_only_ci_workflow=pion_sha_only_ci_workflow
            )
            or path_invalidates_web_shaders(
                workflow, path, pion_sha_only_ci_workflow=pion_sha_only_ci_workflow
            )
        )
    return False


# The gate checks out only two scripts. The full-checkout self-test verifies
# this local dependency closure for the remote library and its guest.
HOST_REMOTE_PACKAGES = frozenset({
    "causal", "codec", "collections", "color", "damage", "flex", "halt", "host_remote",
    "hostapi", "paint", "pixels", "redacted", "shader_source", "signals",
    "skia", "text", "ui", "ui_context", "ui_effect", "view",
})


def other_platform_file(name: str) -> bool:
    return ("/" not in name and name not in NATIVE_SHARED_FILES and name not in NATIVE_TEST_WIN_HEADERS
            and name.startswith(("linux_", "gles_", "win_", "android_"))
            and not name.endswith((".m", ".mm", ".metal", ".swift")))


def only_pion_sha(rec: object) -> bool:
    """Return True iff rec's complete single-hunk patch replaces only a top-level env PION_SHA 40-hex value."""
    if not isinstance(rec, dict) or rec.get("status") != "modified" or rec.get("previous_filename") is not None:
        return False
    if (
        type(rec.get("changes")) is not int or rec["changes"] != 2
        or type(rec.get("additions")) is not int or rec["additions"] != 1
        or type(rec.get("deletions")) is not int or rec["deletions"] != 1
    ):
        return False
    patch = rec.get("patch")
    if not isinstance(patch, str) or not patch:
        return False
    lines = patch.split("\n")
    hm = HUNK_HEADER_RE.fullmatch(lines[0])
    if hm is None:
        return False
    old_count = int(hm.group(2)) if hm.group(2) is not None else 1
    new_count = int(hm.group(4)) if hm.group(4) is not None else 1
    body = lines[1:]
    if not body or any(line[:1] not in (" ", "-", "+") for line in body):
        return False
    if sum(1 for line in body if line[:1] in (" ", "-")) != old_count:
        return False
    if sum(1 for line in body if line[:1] in (" ", "+")) != new_count:
        return False
    changed = [(idx, line) for idx, line in enumerate(body) if line[:1] in ("+", "-")]
    if len(changed) != 2:
        return False
    (i0, l0), (i1, l1) = changed
    if i1 != i0 + 1 or l0[:1] != "-" or l1[:1] != "+":
        return False
    # Prove the changed line sits directly inside the top-level YAML env: mapping.
    in_top_env = False
    for k in range(i0 - 1, -1, -1):
        ctx = body[k][1:]
        if ctx == "env:":
            in_top_env = True
            break
        if ctx == "" or ctx.startswith("#"):
            continue
        if ctx.startswith("  ") and not ctx.startswith(("   ", "  \t")):
            continue
        return False
    if not in_top_env:
        return False
    m_old = PION_SHA_LINE.fullmatch(l0[1:])
    m_new = PION_SHA_LINE.fullmatch(l1[1:])
    if not (m_old and m_new):
        return False
    return (
        m_old.group(1) == m_new.group(1)
        and m_old.group(3) == m_new.group(3)
        and m_old.group(2) != m_new.group(2)
    )


def compare_waives_ci_workflow_pion_sha(workflow: str, compare_payload: object) -> bool:
    """Return True when a non-truncated ci.yml compare lists ci.yml once and only bumps top-level PION_SHA."""
    if workflow != "ci.yml" or not isinstance(compare_payload, dict):
        return False
    if compare_payload.get("truncated") not in (None, False):
        return False
    files = compare_payload.get("files")
    if not isinstance(files, list) or not files or len(files) >= 300:
        return False
    ci_count = 0
    for entry in files:
        if not isinstance(entry, dict):
            return False
        fn = entry.get("filename")
        if not isinstance(fn, str) or not fn.strip():
            return False
        prev = entry.get("previous_filename")
        if prev is not None and not isinstance(prev, str):
            return False
        if isinstance(prev, str) and prev.strip() and normalize_path(prev.strip()) == CI_WORKFLOW:
            return False
        if normalize_path(fn.strip()) == CI_WORKFLOW:
            ci_count += 1
            if ci_count != 1 or not only_pion_sha(entry):
                return False
    return ci_count == 1


def path_invalidates_web_shaders(
    workflow: str,
    path: str,
    *,
    pion_sha_only_ci_workflow: bool = False,
) -> bool:
    norm = normalize_path(path)
    if pion_sha_only_ci_workflow and workflow == "ci.yml" and norm == CI_WORKFLOW:
        return False
    if any(fnmatch.fnmatchcase(norm, p) for p in (workflow, f".github/workflows/{workflow}") + COMMON_INVALIDATE):
        return True
    if norm.lower().endswith(".md") or norm in WEB_SHADERS_EXEMPT:
        return False
    return any(fnmatch.fnmatchcase(norm, p) for p in WEB_SHADERS_INVALIDATE)


def path_invalidates_apple_native(
    workflow: str,
    path: str,
    *,
    pion_sha_only_ci_workflow: bool = False,
) -> bool:
    norm = normalize_path(path)
    if pion_sha_only_ci_workflow and workflow == "ci.yml" and norm == CI_WORKFLOW:
        return False
    if any(fnmatch.fnmatchcase(norm, p) for p in (workflow, f".github/workflows/{workflow}") + COMMON_INVALIDATE):
        return True
    if norm.lower().endswith(".md"):
        return False
    if norm.startswith("packages/host/native/win_") and norm.endswith(".h"):
        if norm.rsplit("/", 1)[1] in NATIVE_TEST_WIN_HEADERS:
            return True
    if "macos-native" in native_path_jobs(norm):
        return True
    return (
        any(fnmatch.fnmatchcase(norm, p) for p in APPLE_NATIVE_INVALIDATE)
        and not any(fnmatch.fnmatchcase(norm, p) for p in APPLE_NATIVE_EXCLUDES)
    )


def path_invalidates_update_kill(workflow: str, path: str) -> bool:
    """Return True if path affects macOS check-mac-update-kill.sh (fail-open closure)."""
    norm = normalize_path(path).lower()
    wf = normalize_path(workflow).lower()
    if norm in (wf, f".github/workflows/{wf}"):
        return True
    if any(fnmatch.fnmatchcase(norm, p.lower()) for p in COMMON_INVALIDATE):
        return True
    if norm.startswith("packages/host/native/"):
        if other_platform_file(norm.removeprefix("packages/host/native/")):
            return False
    return any(fnmatch.fnmatchcase(norm, p.lower()) for p in UPDATE_KILL_INVALIDATE)


def path_invalidates_host_remote(workflow: str, path: str) -> bool:
    if path in (WINDOWS_DEVICE, "packages/host_remote/README.md"):
        return False
    path = normalize_path(path).lower()
    workflow = normalize_path(workflow).lower()
    if path in (workflow, f".github/workflows/{workflow}", "scripts/ci-macos-relevant.py"):
        return True
    if any(fnmatch.fnmatchcase(path, pattern.lower()) for pattern in COMMON_INVALIDATE):
        return True
    if path.startswith(("packages/host_remote/", "packages/host/remote/", "packages/host/wire/",
                        "packages/host/compat/")) or path == "packages/host/pion.toml":
        return True
    if path.startswith("packages/host/native/"):
        return not other_platform_file(path.removeprefix("packages/host/native/"))
    root, _, rest = path.partition("/")
    package, _, rel = rest.partition("/")
    return (root == "packages" and package in HOST_REMOTE_PACKAGES
            and not rel.startswith("tests/") and not rel.endswith("_test.pion"))


# Cross-platform inputs of doctor, renderer audits and the macOS CAS trim.
MACOS_SHARED_INPUTS = frozenset({
    "packages/host/tests/win_v19_portable_hlsl.h",  # Read by film tests on Metal.
    "packages/host/native/win_shaders_baked.h", "packages/host/native/win_render.cpp",
    "packages/host/native/win_d3d_core.h", "packages/host/native/win_d3d_passes.h",
    "packages/host/native/gles_render.h", "website/app/pion.lock",
    "packages/host_web/pion.lock", "packages/lg_web/pion.lock",
    "web/host.js", "web/host_webgpu.js", "web/pion_host_bridge.mjs",
    "web/pion_wasm_rt_web.mjs", "web/pion_wasm_rt_web.min.mjs", "web/index.html",
})


def unrelated_linux_source(job: str, path: str) -> bool:
    if job not in LINUX_BASELINE_JOBS:
        return False
    # main-gate repeats the repository static audit. Only implementation
    # files and workflows/scripts exclusively for other hosts qualify.
    # Never exempt headers, compiler inputs, or scripts loaded by Linux jobs:
    # - scripts/ci-macos-pkgs.py is loaded by scripts/ci-linux-pkgs.py and
    #   tested by scripts/ci-check-placement.py --self-test;
    # - scripts/check-ios-host.sh is read by scripts/test-native-incremental.sh
    #   in linux-web-android, so only linux-x86_64 may exempt it;
    # - .github/workflows/win-shaders.yml and .github/workflows/macos-ready.yml are
    #   read by scripts/ci-check-placement.py --self-test (glob *.yml) in
    #   linux-web-android on push:main, so only linux-x86_64 may exempt them;
    # - linux-web-android also scans win_* sources for first-window checks.
    if re.fullmatch(r"packages/host/native/(?:apple|mac|ios)_[A-Za-z0-9_]+\.m", path):
        return True
    if path == "packages/host/native/android_host.c":
        return True
    if path in {
        "scripts/ci-macos-relevant.py",
        "scripts/test-ios-edit-menu.sh",
        "packages/host/tools/bake_win_shaders.c",
        "packages/host/tools/fetch-webview2.sh",
    }:
        return True
    if re.fullmatch(r"scripts/ci-win-[A-Za-z0-9_-]+\.(?:ps1|cmd|cs|py)", path):
        return True
    if job == "linux-x86_64":
        # linux-static-js-java runs the Android host checks. Keep headers,
        # Pion inputs and unknown file types outside this allowlist.
        if path.startswith("android/") and path.endswith((".java", ".xml", ".c", ".py", ".sh", ".md")):
            return True
        if path in {
            "android/CMakeLists.txt",
            "android/jzlib/LICENSE",
            "scripts/check-android-host.sh",
            "scripts/fetch-android-compile-jars.py",
            "scripts/test-fetch-android-compile-jars.sh",
            "scripts/check-ios-host.sh",
            ".github/workflows/win-shaders.yml",
            ".github/workflows/macos-ready.yml",
        }:
            return True
        # Linux hashes package C sources and headers, and film reads win_v19_portable_hlsl.h.
        if (re.fullmatch(r"packages/host/tests/(?:apple|mac|ios)_[A-Za-z0-9_]+_test\.m", path)
                or re.fullmatch(r"packages/host/tests/win_[A-Za-z0-9_]+_test\.cpp", path)):
            return True
        if (path != "packages/host/native/win_render.cpp"
                and re.fullmatch(r"packages/host/native/win_[A-Za-z0-9_]+\.(?:c|cpp)", path)):
            return True
    return False


def is_strictly_non_macos_path(path: str) -> bool:
    if path in WINDOWS_TESTS or path == WINDOWS_DEVICE:
        return True
    if path.rsplit("/", 1)[-1].startswith(("apple_", "mac_", "ios_", "egl_")):
        return False
    if path.lower() in MACOS_SHARED_INPUTS or path.endswith(".md"):
        return False
    if path.startswith(("android/", "web/", "website/", "packages/host_web/", "packages/lg_web/")):
        return True
    if path.startswith(("packages/host/native/", "packages/host/tests/")):
        return other_platform_file(path.split("/", 3)[3])
    return path in {
        "packages/host/tools/win_bake_pass1.cpp",
        "packages/host/tools/bake_win_shaders.c", "packages/host/tools/fetch-webview2.sh",
        ".github/workflows/win-shaders.yml", "scripts/ci-win-relevant.py",
        "scripts/check-linux-host.sh", "scripts/check-android-host.sh",
    }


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
) -> tuple[int, str, dict] | None:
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
            return (run_id, head_sha.lower(), run)
        return None
    return None


def _repo_obj_matches(repo_obj: object, repo_lc: str) -> bool:
    if not isinstance(repo_obj, dict):
        return False
    matched = False
    full_name = repo_obj.get("full_name")
    if full_name is not None:
        if not isinstance(full_name, str) or full_name.lower() != repo_lc:
            return False
        matched = True
    url = repo_obj.get("url")
    if url is not None:
        if not isinstance(url, str):
            return False
        parsed = urllib.parse.urlparse(url)
        if parsed.scheme != "https" or not parsed.netloc or parsed.query or parsed.fragment:
            return False
        path = parsed.path.rstrip("/").lower()
        expected = f"/repos/{repo_lc}"
        if path != expected and path != f"/api/v3{expected}":
            return False
        matched = True
    return matched


def _pr_url_matches(url: object, repo_lc: str, number: int) -> bool:
    if not isinstance(url, str):
        return False
    parsed = urllib.parse.urlparse(url)
    if parsed.scheme != "https" or not parsed.netloc or parsed.query or parsed.fragment:
        return False
    path = parsed.path.rstrip("/").lower()
    expected = f"/repos/{repo_lc}/pulls/{number}"
    return path == expected or path == f"/api/v3{expected}"


def pr_run_matches_main_pr(
    pr_run: dict,
    pr_pulls_payload: object,
    repo: str,
    pr_head_sha: str,
) -> bool:
    """Verify commits/<sha>/pulls has a same-repo main-base PR and bind non-empty pr_run.pull_requests.

    GitHub clears workflow_runs[].pull_requests to [] once a PR closes/merges. When pull_requests
    is None or [], execution-time main-target proof is completed in the jobs phase via
    PR_MAIN_TARGET_STEP on the workflow's gate job.
    """
    if not isinstance(pr_run, dict) or not is_valid_sha(pr_head_sha):
        return False
    if not isinstance(pr_pulls_payload, list):
        return False
    repo_lc = repo.lower()
    sha_lc = pr_head_sha.lower()
    rprs = pr_run.get("pull_requests")
    bound_number: int | None = None
    if rprs is not None and not isinstance(rprs, list):
        return False
    if isinstance(rprs, list) and len(rprs) > 0:
        if len(rprs) != 1:
            return False
        rpr = rprs[0]
        if not isinstance(rpr, dict):
            return False
        number = rpr.get("number")
        if type(number) is not int or number <= 0:
            return False
        if rpr.get("url") is not None and not _pr_url_matches(rpr.get("url"), repo_lc, number):
            return False
        rbase = rpr.get("base")
        if not isinstance(rbase, dict) or rbase.get("ref") != "main":
            return False
        if not _repo_obj_matches(rbase.get("repo"), repo_lc):
            return False
        rhead = rpr.get("head")
        if not isinstance(rhead, dict):
            return False
        rhead_sha = rhead.get("sha")
        if not is_valid_sha(rhead_sha) or rhead_sha.lower() != sha_lc:
            return False
        if not _repo_obj_matches(rhead.get("repo"), repo_lc):
            return False
        bound_number = number
    for pr in pr_pulls_payload:
        if not isinstance(pr, dict):
            continue
        if bound_number is not None:
            if type(pr.get("number")) is not int or pr["number"] != bound_number:
                continue
            if pr.get("url") is not None and not _pr_url_matches(pr.get("url"), repo_lc, bound_number):
                continue
        else:
            pr_num = pr.get("number")
            if "number" in pr and (type(pr_num) is not int or pr_num <= 0):
                continue
            if pr.get("url") is not None:
                if type(pr_num) is not int or pr_num <= 0 or not _pr_url_matches(pr.get("url"), repo_lc, pr_num):
                    continue
        base = pr.get("base")
        if not isinstance(base, dict) or base.get("ref") != "main":
            continue
        if not _repo_obj_matches(base.get("repo"), repo_lc):
            continue
        head = pr.get("head")
        if not isinstance(head, dict):
            continue
        head_sha = head.get("sha")
        if not is_valid_sha(head_sha) or head_sha.lower() != sha_lc:
            continue
        if not _repo_obj_matches(head.get("repo"), repo_lc):
            continue
        return True
    return False


def pr_jobs_prove_main_target(workflow: str, pr_jobs_payload: object, pr_run: dict) -> bool:
    """Verify the workflow's unique gate job succeeded for pr_run with the immutable main-target marker."""
    gate_job_name = PR_MAIN_TARGET_GATE_JOB.get(workflow)
    if gate_job_name is None or not isinstance(pr_run, dict) or not isinstance(pr_jobs_payload, dict):
        return False
    run_id = pr_run.get("id")
    run_head_sha = pr_run.get("head_sha")
    run_attempt = pr_run.get("run_attempt")
    if (
        type(run_id) is not int
        or run_id <= 0
        or not is_valid_sha(run_head_sha)
        or type(run_attempt) is not int
        or run_attempt < 1
    ):
        return False
    jobs = pr_jobs_payload.get("jobs")
    if not isinstance(jobs, list):
        return False
    if "total_count" in pr_jobs_payload:
        total_count = pr_jobs_payload["total_count"]
        if type(total_count) is not int or len(jobs) != total_count:
            return False
    gates = [j for j in jobs if isinstance(j, dict) and j.get("name") == gate_job_name]
    if len(gates) != 1:
        return False
    gate = gates[0]
    if (
        gate.get("status") != "completed"
        or gate.get("conclusion") != "success"
        or type(gate.get("run_id")) is not int
        or gate["run_id"] != run_id
        or not is_valid_sha(gate.get("head_sha"))
        or gate["head_sha"].lower() != run_head_sha.lower()
    ):
        return False
    gate_attempt = gate.get("run_attempt")
    if type(gate_attempt) is not int or not 1 <= gate_attempt <= run_attempt:
        return False
    return has_step(gate, PR_MAIN_TARGET_STEP)


def extract_completed_jobs(jobs_payload: object) -> dict[str, dict] | None:
    if not isinstance(jobs_payload, dict):
        return None
    jobs = jobs_payload.get("jobs")
    if not isinstance(jobs, list):
        return None
    if "total_count" in jobs_payload:
        total_count = jobs_payload["total_count"]
        if type(total_count) is not int or len(jobs) != total_count:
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


def _inspect_strict_main_native_job(run_obj: object, raw_jobs_payload: object, repo: str, now: float) -> bool:
    """Strictly verify one main push run and its unique completed macos-native job record."""
    if not isinstance(run_obj, dict) or not isinstance(raw_jobs_payload, dict):
        return False
    run_id = run_obj.get("id")
    run_sha = run_obj.get("head_sha")
    if type(run_id) is not int or run_id <= 0 or not is_valid_sha(run_sha) or is_all_zero_sha(run_sha):
        return False
    run_created = parse_iso8601(run_obj.get("created_at") or run_obj.get("updated_at"))
    if run_created is None or run_created > now:
        return False
    assert isinstance(run_sha, str)
    repo_lc = repo.lower()
    run_repo = run_obj.get("repository")
    run_repo_name = run_repo.get("full_name") if isinstance(run_repo, dict) else None
    if not isinstance(run_repo_name, str) or run_repo_name.lower() != repo_lc:
        return False
    run_attempt = run_obj.get("run_attempt")
    if type(run_attempt) is not int or run_attempt < 1:
        return False
    jobs = raw_jobs_payload.get("jobs")
    if not isinstance(jobs, list) or any(not isinstance(j, dict) for j in jobs):
        return False
    if "total_count" not in raw_jobs_payload:
        return False
    total_count = raw_jobs_payload["total_count"]
    if type(total_count) is not int or len(jobs) != total_count:
        return False
    natives = [j for j in jobs if j.get("name") == "macos-native"]
    if len(natives) != 1:
        return False
    native = natives[0]
    if native.get("status") != "completed":
        return False
    if type(native.get("run_id")) is not int or native["run_id"] != run_id:
        return False
    native_sha = native.get("head_sha")
    if not is_valid_sha(native_sha) or native_sha.lower() != run_sha.lower():
        return False
    native_attempt = native.get("run_attempt")
    if type(native_attempt) is not int or native_attempt < 1 or native_attempt != run_attempt:
        return False
    return True


def _validate_strict_compare(
    payload: object,
    *,
    expected_base: str,
    expected_head: str,
    allow_identical: bool = False,
    require_single_commit: bool = False,
    require_nonempty_files: bool = False,
    require_base_commit: bool = True,
    expected_tip_sha: str | None = None,
    expected_tip_tree: str | None = None,
) -> bool:
    """Strictly verify compare metadata, counts, file statuses, and commit endpoints."""
    if not isinstance(payload, dict) or not is_valid_sha(expected_base) or not is_valid_sha(expected_head):
        return False
    if payload.get("truncated") not in (None, False):
        return False
    status = payload.get("status")
    if status == "identical":
        if not allow_identical or expected_base.lower() != expected_head.lower():
            return False
        commits = payload.get("commits")
        files = payload.get("files")
        if (type(payload.get("total_commits")) is not int or payload["total_commits"] != 0
                or not isinstance(commits, list) or len(commits) != 0
                or not isinstance(files, list) or len(files) != 0):
            return False
        if "ahead_by" in payload and (type(payload["ahead_by"]) is not int or payload["ahead_by"] != 0):
            return False
        if "behind_by" in payload and (type(payload["behind_by"]) is not int or payload["behind_by"] != 0):
            return False
        if require_base_commit or "base_commit" in payload:
            base_commit = payload.get("base_commit")
            bc_sha = base_commit.get("sha") if isinstance(base_commit, dict) else None
            if not is_valid_sha(bc_sha) or bc_sha.lower() != expected_base.lower():
                return False
        return True
    if status != "ahead":
        return False
    total_commits = payload.get("total_commits")
    commits = payload.get("commits")
    if (type(total_commits) is not int or not 0 < total_commits < 250
            or not isinstance(commits, list) or len(commits) != total_commits):
        return False
    if require_single_commit and total_commits != 1:
        return False
    if "ahead_by" in payload and (type(payload["ahead_by"]) is not int or payload["ahead_by"] != total_commits):
        return False
    if "behind_by" in payload and (type(payload["behind_by"]) is not int or payload["behind_by"] != 0):
        return False
    files = payload.get("files")
    if not isinstance(files, list) or len(files) >= 300:
        return False
    if require_nonempty_files and not files:
        return False
    if any(not isinstance(f, dict) or f.get("status") not in ("added", "removed", "modified", "renamed") for f in files):
        return False
    if extract_compare_paths(payload, allow_identical=False) is None:
        return False
    if require_base_commit or "base_commit" in payload:
        base_commit = payload.get("base_commit")
        bc_sha = base_commit.get("sha") if isinstance(base_commit, dict) else None
        if not is_valid_sha(bc_sha) or bc_sha.lower() != expected_base.lower():
            return False
    if expected_tip_sha is not None:
        tip = commits[-1]
        if not isinstance(tip, dict):
            return False
        tip_sha = tip.get("sha")
        if not is_valid_sha(tip_sha) or tip_sha.lower() != expected_tip_sha.lower():
            return False
        if expected_tip_tree is not None:
            tip_commit = tip.get("commit")
            tree_obj = tip_commit.get("tree") if isinstance(tip_commit, dict) else None
            tip_tree = tree_obj.get("sha") if isinstance(tree_obj, dict) else None
            if not is_valid_sha(tip_tree) or tip_tree.lower() != expected_tip_tree.lower():
                return False
    by_sha: dict[str, list[str]] = {}
    for c in commits:
        c_sha = c.get("sha") if isinstance(c, dict) else None
        ps = c.get("parents") if isinstance(c, dict) else None
        p_shas = [
            p["sha"].lower()
            for p in ps
            if isinstance(p, dict) and is_valid_sha(p.get("sha")) and not is_all_zero_sha(p.get("sha"))
        ] if isinstance(ps, list) else []
        if (not is_valid_sha(c_sha) or is_all_zero_sha(c_sha)
                or c_sha.lower() in by_sha or not ps or len(p_shas) != len(ps)):
            return False
        by_sha[c_sha.lower()] = p_shas
    base_lc, seen, stack, hit_base = expected_base.lower(), set(), [commits[-1]["sha"].lower()], False
    while stack:
        cur = stack.pop()
        if cur in seen:
            continue
        seen.add(cur)
        hit_base = hit_base or base_lc in by_sha[cur]
        stack.extend(p for p in by_sha[cur] if p in by_sha and p not in seen)
    return len(seen) == len(commits) and hit_base


def extract_succeeded_jobs(jobs_payload: object) -> dict[str, dict] | None:
    completed = extract_completed_jobs(jobs_payload)
    if completed is None:
        return None
    return {name: job for name, job in completed.items() if job.get("conclusion") == "success"}


def has_step(job_obj: dict, step_name: str) -> bool:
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


def has_full_coverage(job_name: str, job_obj: dict) -> bool:
    step_name = FULL_COVERAGE_STEPS.get(job_name)
    if step_name is None:
        return True
    return has_step(job_obj, step_name)


def _glob_to_re(pattern: str) -> re.Pattern[str]:
    out: list[str] = ["^"]
    i = 0
    n = len(pattern)
    while i < n:
        ch = pattern[i]
        if ch == "*":
            if i + 1 < n and pattern[i + 1] == "*":
                if i + 2 < n and pattern[i + 2] == "/":
                    out.append("(?:.*/)?")
                    i += 3
                else:
                    out.append(".*")
                    i += 2
            else:
                out.append("[^/]*")
                i += 1
        elif ch == "?":
            out.append("[^/]")
            i += 1
        else:
            out.append(re.escape(ch))
            i += 1
    out.append("$")
    return re.compile("".join(out))


_MACOS_CSTUB_HASH_RES = tuple(
    (pat.startswith("!"), _glob_to_re(pat[1:] if pat.startswith("!") else pat))
    for pat in MACOS_CSTUB_HASH_PATTERNS
)


def path_invalidates_macos_cstub_cdylib(path: str) -> bool:
    """Return True if path affects macOS CSTUB_HASH (ordered hashFiles include/exclude semantics)."""
    norm = normalize_path(path)
    matched = False
    for negated, regex in _MACOS_CSTUB_HASH_RES:
        if regex.match(norm):
            matched = not negated
    return matched


def path_blocks_cache_warm_only(workflow: str, path: str) -> bool:
    """Return True if touching path forces a full push:main run instead of cache-warm-only."""
    norm = normalize_path(path)
    block_patterns = (workflow, f".github/workflows/{workflow}") + COMMON_INVALIDATE + WARM_ONLY_BLOCKING_PATHS
    return any(fnmatch.fnmatchcase(norm, p) for p in block_patterns)


def has_warm_only_cache_fresh(job: str, job_obj: dict) -> bool:
    """For warm-only main runs, require the matching cache-warmed marker step."""
    if job == "macos-arm64" and has_step(job_obj, WARM_ONLY_ARM64_MODE_STEP):
        return has_step(job_obj, WARM_ONLY_ARM64_SAVED_STEP)
    if job == "macos-native" and has_step(job_obj, WARM_ONLY_NATIVE_MODE_STEP):
        return has_step(job_obj, WARM_ONLY_APPLE_NATIVE_STEP)
    return True


def has_apple_native_coverage(job_obj: dict) -> bool:
    return (
        has_step(job_obj, FULL_COVERAGE_STEPS["macos-native"])
        or has_step(job_obj, PARTIAL_APPLE_NATIVE_STEP)
        or has_step(job_obj, WARM_ONLY_APPLE_NATIVE_STEP)
    )


def has_apple_native_pr_test_coverage(job_obj: dict) -> bool:
    """Only accept real test execution on a PR (never a warm-only marker)."""
    return (
        has_step(job_obj, FULL_COVERAGE_STEPS["macos-native"])
        or has_step(job_obj, PARTIAL_APPLE_NATIVE_STEP)
    )


def has_web_shaders_coverage(job_obj: dict) -> bool:
    return (
        has_step(job_obj, FULL_COVERAGE_STEPS["macos-native"])
        or has_step(job_obj, PARTIAL_WEB_SHADERS_STEP)
    )


def has_update_kill_coverage(job_obj: dict) -> bool:
    """Require exactly one completed, successful update_kill step on the PR."""
    return update_kill_step_completed_at(job_obj)[0]


def update_kill_step_completed_at(job_obj: dict) -> tuple[bool, float | None]:
    """Return (present_and_ok, completed_epoch) for UPDATE_KILL_STEP on a succeeded job."""
    steps = job_obj.get("steps")
    if not isinstance(steps, list):
        return False, None
    matches = [st for st in steps if isinstance(st, dict) and st.get("name") == UPDATE_KILL_STEP]
    if len(matches) != 1:
        return False, None
    st = matches[0]
    if st.get("status") != "completed" or st.get("conclusion") != "success":
        return False, None
    if "completed_at" in st and st["completed_at"] is not None:
        st_ts = parse_iso8601(st["completed_at"])
        return (st_ts is not None), st_ts
    return True, None


def extract_compare_paths(compare_payload: object, *, allow_identical: bool = False) -> list[str] | None:
    if not isinstance(compare_payload, dict):
        return None
    if compare_payload.get("truncated") not in (None, False):
        return None
    allowed = ("ahead", "identical") if allow_identical else ("ahead",)
    status = compare_payload.get("status")
    if status not in allowed:
        return None
    files = compare_payload.get("files")
    if not isinstance(files, list) or len(files) >= 300:
        return None
    if status == "identical":
        commits = compare_payload.get("commits")
        if (
            type(compare_payload.get("total_commits")) is not int
            or compare_payload["total_commits"] != 0
            or not isinstance(commits, list)
            or len(commits) != 0
            or len(files) != 0
        ):
            return None
        return []
    paths: list[str] = []
    for entry in files:
        if not isinstance(entry, dict):
            return None
        fn = entry.get("filename")
        if not isinstance(fn, str) or not fn.strip():
            return None
        paths.append(fn)
        prev = entry.get("previous_filename")
        if entry.get("status") == "renamed" or "previous_filename" in entry:
            if not isinstance(prev, str) or not prev.strip():
                return None
            paths.append(prev)
    return paths


def complete_forward_paths(payload: object) -> list[str] | None:
    if not isinstance(payload, dict):
        return None
    count = payload.get("total_commits")
    commits = payload.get("commits")
    if type(count) is not int or not 0 < count < 250 or not isinstance(commits, list) or len(commits) != count:
        return None
    return extract_compare_paths(payload) or None


def verified_smoke_run(run: dict, pulls: list, payload: dict, repo: str, base: str,
                       now: float, coverage: str) -> bool:
    """Bind one exact-tree run to its main-base PR and the smoke job of that attempt."""
    created = parse_iso8601(run["created_at"])
    attempt = run["run_attempt"]
    if (created is None or not 0 <= now - created <= PR_RUN_MAX_AGE_S
            or type(attempt) is not int or attempt < 1 or type(run["id"]) is not int):
        return False
    if not isinstance(pulls, list) or len(pulls) != 1:
        return False
    pr = pulls[0]
    if (pr["head"]["sha"] != run["head_sha"] or pr["base"]["sha"] != base
            or pr["base"]["ref"] != "main"
            or any(pr[side]["repo"]["full_name"].lower() != repo.lower() for side in ("base", "head"))):
        return False
    jobs = payload["jobs"]
    if not isinstance(jobs, list) or len(jobs) != payload["total_count"]:
        return False
    if not pr_jobs_prove_main_target("ci.yml", payload, run):
        return False
    smokes = [j for j in jobs if isinstance(j, dict) and j.get("name") == "macos-smoke"]
    if len(smokes) != 1:
        return False
    smoke = smokes[0]
    if (smoke["run_id"] != run["id"] or type(smoke["run_attempt"]) is not int
            or smoke["run_attempt"] != attempt
            or smoke["head_sha"] != run["head_sha"] or smoke["status"] != "completed"
            or smoke["conclusion"] != "success"):
        return False
    marker, = [s for s in smoke["steps"] if s["name"] == FULL_COVERAGE_STEPS["macos-smoke"]]
    ended = parse_iso8601(smoke["completed_at"])
    marked = parse_iso8601(marker["completed_at"])
    return (marker["status"] == "completed" and marker["conclusion"] == coverage
            and marked is not None and ended is not None and created <= marked <= ended <= now
            and (coverage == "skipped" or now - marked < MAIN_CACHE_MAX_AGE_S))


def parent_smoke_run(repo: str, head: str, head_tree: str, before: str, compare: dict,
                     pr_runs: dict, current_id: int, current_pulls: list, current_jobs: dict,
                     now: float, fetcher: Callable[[str], object]) -> int | None:
    """Use the compare's Git objects, never a skipped push, as evidence of HEAD^1."""
    paths = complete_forward_paths(compare)
    if (not paths or len(compare["commits"]) != 1
            or any(f.get("status") not in ("added", "removed", "modified", "renamed") for f in compare["files"])
            or any(path_invalidates_host_remote("ci.yml", p) for p in paths)):
        return None
    tip = compare["commits"][0]
    parent = compare["base_commit"]
    if (tip["sha"] != head or tip["commit"]["tree"]["sha"] != head_tree
            or tip["parents"][0]["sha"] != before or parent["sha"] != before):
        return None
    parent_tree = parent["commit"]["tree"]["sha"]
    grandparent = parent["parents"][0]["sha"]
    if not all(is_valid_sha(s) and not is_all_zero_sha(s) for s in (parent_tree, grandparent)):
        return None
    runs = pr_runs["workflow_runs"]
    current, = [run for run in runs if run["id"] == current_id]
    if not verified_smoke_run(current, current_pulls, current_jobs, repo, before, now, "skipped"):
        return None
    match = find_matching_pr_run(pr_runs, repo, parent_tree, now)
    if not match or match[0] == current_id:
        return None
    run_id, sha, run = match
    pulls = fetcher(f"repos/{repo}/commits/{sha}/pulls")
    if not pr_run_matches_main_pr(run, pulls, repo, sha):
        return None
    ancestry = fetcher(f"repos/{repo}/compare/{grandparent}...{sha}")
    if ancestry["status"] not in ("ahead", "identical"):
        return None
    jobs = fetcher(f"repos/{repo}/actions/runs/{run_id}/jobs?per_page=30")
    if verified_smoke_run(run, pulls, jobs, repo, grandparent, now, "success"):
        return run_id
    return None


def verified_web_shaders_run(run: dict, pulls: list, payload: dict, repo: str, base: str,
                             now: float, *, expected_tree: str | None = None) -> bool:
    """Bind one exact-tree run to its main-base PR and the web-shaders step of that attempt."""
    if not isinstance(run, dict) or not isinstance(payload, dict) or not is_valid_sha(base):
        return False
    created = parse_iso8601(run.get("created_at"))
    attempt = run.get("run_attempt")
    run_id = run.get("id")
    run_head_sha = run.get("head_sha")
    if (created is None or not 0 <= now - created <= PR_RUN_MAX_AGE_S
            or type(attempt) is not int or attempt < 1
            or type(run_id) is not int or run_id <= 0
            or not is_valid_sha(run_head_sha)):
        return False
    repo_lc = repo.lower()
    run_repo = run.get("repository")
    run_repo_name = run_repo.get("full_name") if isinstance(run_repo, dict) else None
    if not isinstance(run_repo_name, str) or run_repo_name.lower() != repo_lc:
        return False
    head_commit = run.get("head_commit")
    if not isinstance(head_commit, dict):
        return False
    if expected_tree is not None:
        hc_tree = head_commit.get("tree_id")
        if not is_valid_sha(hc_tree) or hc_tree.lower() != expected_tree.lower():
            return False
    hc_id = head_commit.get("id")
    if not is_valid_sha(hc_id) or hc_id.lower() != run_head_sha.lower():
        return False
    rprs = run.get("pull_requests")
    if rprs is not None:
        if not isinstance(rprs, list) or len(rprs) > 1:
            return False
        if len(rprs) == 1:
            rpr = rprs[0]
            if not isinstance(rpr, dict):
                return False
            rpr_base = rpr.get("base")
            if rpr_base is not None:
                if not isinstance(rpr_base, dict):
                    return False
                if "sha" in rpr_base and rpr_base["sha"] is not None:
                    rpr_base_sha = rpr_base["sha"]
                    if not is_valid_sha(rpr_base_sha) or rpr_base_sha.lower() != base.lower():
                        return False
                if "ref" in rpr_base and rpr_base["ref"] != "main":
                    return False
            rpr_head = rpr.get("head")
            if rpr_head is not None:
                if not isinstance(rpr_head, dict):
                    return False
                if "sha" in rpr_head and rpr_head["sha"] is not None:
                    rpr_head_sha = rpr_head["sha"]
                    if not is_valid_sha(rpr_head_sha) or rpr_head_sha.lower() != run_head_sha.lower():
                        return False
    if not isinstance(pulls, list) or len(pulls) != 1 or not isinstance(pulls[0], dict):
        return False
    pr = pulls[0]
    pr_head = pr.get("head")
    pr_base = pr.get("base")
    if not isinstance(pr_head, dict) or not isinstance(pr_base, dict):
        return False
    pr_head_sha = pr_head.get("sha")
    pr_base_sha = pr_base.get("sha")
    if (not is_valid_sha(pr_head_sha) or pr_head_sha.lower() != run_head_sha.lower()
            or not is_valid_sha(pr_base_sha) or pr_base_sha.lower() != base.lower()
            or pr_base.get("ref") != "main"):
        return False
    for side in (pr_base, pr_head):
        side_repo = side.get("repo")
        full_name = side_repo.get("full_name") if isinstance(side_repo, dict) else None
        if not isinstance(full_name, str) or full_name.lower() != repo_lc:
            return False
    jobs = payload.get("jobs")
    total_count = payload.get("total_count")
    if not isinstance(jobs, list) or type(total_count) is not int or len(jobs) != total_count:
        return False
    if not pr_jobs_prove_main_target("ci.yml", payload, run):
        return False
    natives = [j for j in jobs if isinstance(j, dict) and j.get("name") == "macos-native"]
    if len(natives) != 1:
        return False
    native = natives[0]
    native_head_sha = native.get("head_sha")
    if (type(native.get("run_id")) is not int or native["run_id"] != run_id
            or type(native.get("run_attempt")) is not int or native["run_attempt"] != attempt
            or not is_valid_sha(native_head_sha) or native_head_sha.lower() != run_head_sha.lower()
            or native.get("status") != "completed"
            or native.get("conclusion") != "success"):
        return False
    steps = native.get("steps")
    if not isinstance(steps, list):
        return False
    exec_steps = [s for s in steps if isinstance(s, dict) and s.get("name") == MACOS_NATIVE_EXEC_STEP]
    if len(exec_steps) != 1:
        return False
    exec_step = exec_steps[0]
    markers = [s for s in steps if isinstance(s, dict) and s.get("name") == PARTIAL_WEB_SHADERS_STEP]
    if len(markers) != 1:
        return False
    marker = markers[0]
    exec_ended = parse_iso8601(exec_step.get("completed_at"))
    ended = parse_iso8601(native.get("completed_at"))
    marked = parse_iso8601(marker.get("completed_at"))
    raw_exec_started = exec_step.get("started_at")
    exec_started = parse_iso8601(raw_exec_started) if raw_exec_started is not None else None
    exec_num, marker_num = exec_step.get("number"), marker.get("number")
    return (
        exec_step.get("status") == "completed"
        and exec_step.get("conclusion") == "success"
        and marker.get("status") == "completed"
        and marker.get("conclusion") == "success"
        and exec_ended is not None
        and marked is not None
        and ended is not None
        and created <= exec_ended <= marked <= ended <= now
        and (raw_exec_started is None or (exec_started is not None and created <= exec_started <= exec_ended))
        and (type(exec_num) is not int or type(marker_num) is not int or exec_num < marker_num)
        and now - marked < WEB_SHADERS_CACHE_MAX_AGE_S
    )


def parent_web_shaders_run(repo: str, head: str, head_tree: str, before: str, compare: dict,
                           pr_runs: object, current_pr_run_id: int | None, now: float,
                           fetcher: Callable[[str], object]) -> int | None:
    """Use the compare's Git objects, never a skipped push, as web-shaders evidence of HEAD^1."""
    if not isinstance(compare, dict) or not isinstance(pr_runs, dict):
        return None
    if not _validate_strict_compare(
        compare,
        expected_base=before,
        expected_head=head,
        allow_identical=False,
        require_single_commit=True,
        require_nonempty_files=True,
        require_base_commit=True,
        expected_tip_sha=head,
        expected_tip_tree=head_tree,
    ):
        return None
    paths = complete_forward_paths(compare)
    commits = compare.get("commits")
    pion_sha_only_cmp = compare_waives_ci_workflow_pion_sha("ci.yml", compare)
    if (not paths or not isinstance(commits, list) or len(commits) != 1
            or any(path_invalidates_web_shaders("ci.yml", p, pion_sha_only_ci_workflow=pion_sha_only_cmp) for p in paths)):
        return None
    tip = commits[0]
    parent = compare.get("base_commit")
    if not isinstance(tip, dict) or not isinstance(parent, dict):
        return None
    tip_parents = tip.get("parents")
    parent_parents = parent.get("parents")
    if (not isinstance(tip_parents, list) or len(tip_parents) != 1 or not isinstance(tip_parents[0], dict)
            or not isinstance(parent_parents, list) or len(parent_parents) != 1 or not isinstance(parent_parents[0], dict)):
        return None
    tip_sha = tip.get("sha")
    tip_commit = tip.get("commit")
    tip_tree = tip_commit.get("tree", {}).get("sha") if isinstance(tip_commit, dict) and isinstance(tip_commit.get("tree"), dict) else None
    tip_parent_sha = tip_parents[0].get("sha")
    parent_sha = parent.get("sha")
    if (not is_valid_sha(tip_sha) or tip_sha.lower() != head.lower()
            or not is_valid_sha(tip_tree) or tip_tree.lower() != head_tree.lower()
            or not is_valid_sha(tip_parent_sha) or tip_parent_sha.lower() != before.lower()
            or not is_valid_sha(parent_sha) or parent_sha.lower() != before.lower()):
        return None
    parent_commit = parent.get("commit")
    parent_tree = parent_commit.get("tree", {}).get("sha") if isinstance(parent_commit, dict) and isinstance(parent_commit.get("tree"), dict) else None
    grandparent = parent_parents[0].get("sha")
    if not all(is_valid_sha(s) and not is_all_zero_sha(s) for s in (parent_tree, grandparent)):
        return None
    assert isinstance(parent_tree, str) and isinstance(grandparent, str)
    parent_tree_lc = parent_tree.lower()
    match = find_matching_pr_run(pr_runs, repo, parent_tree_lc, now)
    if not match or (current_pr_run_id is not None and match[0] == current_pr_run_id):
        return None
    run_id, sha, run = match
    pulls = fetcher(f"repos/{repo}/commits/{sha}/pulls")
    if not pr_run_matches_main_pr(run, pulls, repo, sha):
        return None
    gp_lc = grandparent.lower()
    ancestry = fetcher(f"repos/{repo}/compare/{gp_lc}...{sha}")
    if not _validate_strict_compare(
        ancestry,
        expected_base=gp_lc,
        expected_head=sha,
        allow_identical=True,
        require_base_commit=True,
        expected_tip_sha=sha,
        expected_tip_tree=parent_tree_lc,
    ):
        return None
    jobs = fetcher(f"repos/{repo}/actions/runs/{run_id}/jobs?per_page=30")
    if verified_web_shaders_run(run, pulls, jobs, repo, gp_lc, now, expected_tree=parent_tree_lc):
        return run_id
    return None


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
    macos_native_lanes: dict[str, Decision] | None = None,
    macos_smoke_lanes: dict[str, Decision] | None = None,
    macos_cache_warm_only: dict[str, Decision] | None = None,
) -> dict[str, Decision]:
    now = time.time() if now_epoch is None else now_epoch

    def fail_open_all(reason: str) -> dict[str, Decision]:
        if macos_native_lanes is not None:
            macos_native_lanes["apple_native"] = Decision(True, reason)
            macos_native_lanes["web_shaders"] = Decision(True, reason)
        if macos_smoke_lanes is not None:
            macos_smoke_lanes["update_kill"] = Decision(True, reason)
        if macos_cache_warm_only is not None:
            for wj in ("macos-arm64", "macos-smoke", "macos-native"):
                macos_cache_warm_only[wj] = Decision(False, reason)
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

    main_runs_fetched = False
    main_runs_list: list[dict] | None = None
    main_runs_total_count: object = None
    main_runs_err: str | None = None
    main_runs_since_ts = int(now) - WEB_SHADERS_CACHE_MAX_AGE_S - 3600
    main_runs_since_iso = datetime.fromtimestamp(
        main_runs_since_ts, tz=timezone.utc
    ).strftime("%Y-%m-%dT%H:%M:%SZ")
    main_jobs_cache: dict[int, tuple[dict[str, dict] | None, str | None]] = {}
    main_jobs_raw_cache: dict[int, object] = {}
    compare_cache: dict[str, tuple[object | None, str | None]] = {}

    def get_main_runs() -> tuple[list[dict] | None, str | None]:
        nonlocal main_runs_fetched, main_runs_list, main_runs_total_count, main_runs_err
        if not main_runs_fetched:
            main_runs_fetched = True
            try:
                payload = fetcher(
                    f"repos/{repo}/actions/workflows/{workflow}/runs"
                    f"?event=push&branch=main&status=completed&created=%3E%3D{main_runs_since_iso}&per_page=100"
                )
            except Exception as exc:
                main_runs_err = f"main runs query failed: {exc}"
            else:
                if not isinstance(payload, dict) or not isinstance(payload.get("workflow_runs"), list):
                    main_runs_err = "main runs payload malformed"
                else:
                    main_runs_list = payload["workflow_runs"]
                    main_runs_total_count = payload.get("total_count")
        return main_runs_list, main_runs_err

    def collect_recent_main_runs(
        workflow_runs: list[dict],
        limit: int,
        max_age_s: float = MAIN_CACHE_MAX_AGE_S,
    ) -> list[tuple[int, object]]:
        recent: list[tuple[int, object]] = []
        for run in workflow_runs:
            if not isinstance(run, dict):
                continue
            if run.get("event") != "push" or run.get("status") != "completed":
                continue
            branch = run.get("head_branch")
            if branch != "main":
                continue
            run_id = run.get("id")
            if not isinstance(run_id, int) or run_id <= 0:
                continue
            if current_run_id is not None and run_id == current_run_id:
                continue
            ts = parse_iso8601(run.get("created_at") or run.get("updated_at"))
            if ts is None:
                continue
            if (now - ts) > max_age_s:
                continue
            recent.append((run_id, run.get("head_sha")))
            if len(recent) >= limit:
                break
        return recent

    def collect_recent_main_runs_strict(
        workflow_runs: list[dict],
        total_count: object,
        limit: int,
        max_age_s: float = MAIN_CACHE_MAX_AGE_S,
    ) -> tuple[list[tuple[int, object, float]], bool, list[float], list[float]]:
        recent_rows: list[tuple[int, object, float]] = []
        overflow_ts: list[float] = []
        older_ts: list[float] = []
        seen_ids: set[int] = set()
        list_complete = (
            type(total_count) is int
            and total_count == len(workflow_runs)
            and len(workflow_runs) < 100
        )
        for run in workflow_runs:
            if not isinstance(run, dict):
                list_complete = False
                continue
            if (
                run.get("event") != "push"
                or run.get("status") != "completed"
                or run.get("head_branch") != "main"
            ):
                list_complete = False
                continue
            run_id = run.get("id")
            if type(run_id) is not int or run_id <= 0:
                list_complete = False
                continue
            if run_id in seen_ids:
                list_complete = False
            else:
                seen_ids.add(run_id)
            raw_created = run.get("created_at")
            created_ts = parse_iso8601(raw_created) if raw_created not in (None, "") else None
            if created_ts is None or created_ts > now:
                list_complete = False
            ts = (
                created_ts
                if created_ts is not None
                else (parse_iso8601(run.get("updated_at")) if raw_created in (None, "") else None)
            )
            if ts is None:
                continue
            if current_run_id is not None and run_id == current_run_id:
                continue
            if (now - ts) > max_age_s:
                older_ts.append(ts)
                continue
            if len(recent_rows) < limit:
                recent_rows.append((run_id, run.get("head_sha"), ts))
            else:
                overflow_ts.append(ts)
        return recent_rows, list_complete, overflow_ts, older_ts

    def get_main_completed_jobs(main_run_id: int) -> tuple[dict[str, dict] | None, str | None]:
        cached = main_jobs_cache.get(main_run_id)
        if cached is not None:
            return cached
        try:
            payload = fetcher(f"repos/{repo}/actions/runs/{main_run_id}/jobs?per_page=30")
        except Exception as exc:
            res: tuple[dict[str, dict] | None, str | None] = (
                None,
                f"main run {main_run_id} jobs query failed: {exc}",
            )
        else:
            main_jobs_raw_cache[main_run_id] = payload
            completed = extract_completed_jobs(payload)
            if completed is None:
                res = (None, f"main run {main_run_id} jobs payload malformed")
            else:
                res = (completed, None)
        main_jobs_cache[main_run_id] = res
        return res

    def get_compare_payload(base_sha: str) -> tuple[object | None, str | None]:
        key = base_sha.lower()
        cached = compare_cache.get(key)
        if cached is not None:
            return cached
        try:
            payload = fetcher(f"repos/{repo}/compare/{base_sha}...{head}")
        except Exception as exc:
            res: tuple[object | None, str | None] = (None, str(exc))
        else:
            res = (payload, None)
        compare_cache[key] = res
        return res

    partial_smoke_pr: int | None = None
    partial_smoke_direct_only = False
    pr_smoke_needs_uk: tuple[int, str] | None = None
    partial_web_shaders_pr: int | None = None
    parent_proof = None
    cached_pr_runs: object | None = None
    current_pr_run_id: int | None = None
    exact_pr_succeeded: dict[str, dict] = {}
    exact_pr_touched_paths: list[str] | None = None

    def run_pr_exact_tree_reuse() -> None:
        nonlocal partial_smoke_pr, partial_smoke_direct_only, pr_smoke_needs_uk, partial_web_shaders_pr, parent_proof
        nonlocal cached_pr_runs, current_pr_run_id, exact_pr_succeeded, exact_pr_touched_paths
        # Step 1: find the newest completed same-repo PR run with exact tree_id match (within 24h, strictly green).
        try:
            pr_runs = fetcher(
                f"repos/{repo}/actions/workflows/{workflow}/runs"
                "?event=pull_request&status=completed&per_page=100"
            )
        except Exception as exc:
            for j in candidates:
                decisions[j] = Decision(True, f"PR runs query failed: {exc}")
            return
        cached_pr_runs = pr_runs

        pr_match = find_matching_pr_run(pr_runs, repo, head_tree, now)
        if pr_match is None:
            for j in candidates:
                decisions[j] = Decision(True, f"no fresh same-repo green PR run matches tree {head_tree[:12]}")
            return
        pr_run_id, pr_head_sha, pr_run = pr_match
        current_pr_run_id = pr_run_id

        # Step 1b: verify pr_run itself binds to a single same-repo main-base PR (matching commits/<sha>/pulls)
        # and before is an ancestor of pr_head_sha so the PR's synthetic merge(main, pr_head_sha) tested the exact
        # tree of pr_head_sha.
        try:
            pr_pulls_payload = fetcher(f"repos/{repo}/commits/{pr_head_sha}/pulls")
        except Exception as exc:
            for j in candidates:
                decisions[j] = Decision(True, f"PR commit pulls query failed: {exc}")
            return

        if not pr_run_matches_main_pr(pr_run, pr_pulls_payload, repo, pr_head_sha):
            for j in candidates:
                decisions[j] = Decision(
                    True,
                    f"PR run {pr_run_id} is not bound to a single same-repo main-base PR for {pr_head_sha[:12]}",
                )
            return

        try:
            pr_ancestry_payload = fetcher(f"repos/{repo}/compare/{before}...{pr_head_sha}")
        except Exception as exc:
            for j in candidates:
                decisions[j] = Decision(True, f"PR ancestry compare failed: {exc}")
            return

        if not isinstance(pr_ancestry_payload, dict) or pr_ancestry_payload.get("status") not in ("ahead", "identical"):
            for j in candidates:
                decisions[j] = Decision(
                    True,
                    f"before {before[:12]} is not an ancestor of PR head {pr_head_sha[:12]}",
                )
            return

        # Step 2: verify each candidate job strictly succeeded (not skipped) in that PR run.
        try:
            pr_jobs_payload = fetcher(f"repos/{repo}/actions/runs/{pr_run_id}/jobs?per_page=30")
        except Exception as exc:
            for j in candidates:
                decisions[j] = Decision(True, f"PR jobs query failed: {exc}")
            return

        pr_succeeded = extract_succeeded_jobs(pr_jobs_payload)
        if pr_succeeded is None:
            for j in candidates:
                decisions[j] = Decision(True, "PR jobs payload malformed")
            return

        if not pr_jobs_prove_main_target(workflow, pr_jobs_payload, pr_run):
            gate_name = PR_MAIN_TARGET_GATE_JOB.get(workflow, workflow)
            for j in candidates:
                decisions[j] = Decision(
                    True,
                    f"PR run {pr_run_id} lacks main-target gate marker ({gate_name})",
                )
            return

        exact_pr_succeeded = pr_succeeded
        after_pr: list[str] = []
        for job in candidates:
            if job not in pr_succeeded:
                decisions[job] = Decision(True, f"job did not succeed in PR run {pr_run_id}")
            else:
                if (
                    workflow == "ci.yml"
                    and job == "macos-native"
                    and has_step(pr_succeeded[job], PARTIAL_WEB_SHADERS_STEP)
                ):
                    partial_web_shaders_pr = pr_run_id
                if job != "macos-smoke" and not has_full_coverage(job, pr_succeeded[job]):
                    decisions[job] = Decision(True, f"job ran only in part in PR run {pr_run_id} (no full-coverage step)")
                else:
                    after_pr.append(job)
        if not after_pr:
            return

        # Step 3: inspect compare/{before}...{head} for cache-key / core CAS warmup paths.
        compare_payload, compare_err = get_compare_payload(before)
        if compare_err is not None:
            for j in after_pr:
                decisions[j] = Decision(True, f"compare query failed: {compare_err}")
            return

        touched_paths = extract_compare_paths(compare_payload)
        if touched_paths is None:
            for j in after_pr:
                decisions[j] = Decision(True, "compare not ahead or >=300 files or malformed")
            return
        exact_pr_touched_paths = touched_paths

        need_freshness: list[str] = []
        pion_sha_only_pr = compare_waives_ci_workflow_pion_sha(workflow, compare_payload)
        for job in after_pr:
            hit = next(
                (p for p in touched_paths if path_invalidates_job(
                    job, workflow, p, pion_sha_only_ci_workflow=pion_sha_only_pr)),
                None,
            )
            if hit is not None:
                if (
                    workflow == "ci.yml"
                    and job == "macos-smoke"
                    and not any(path_blocks_cache_warm_only(workflow, p) for p in touched_paths)
                    and not any(path_invalidates_macos_cstub_cdylib(p) for p in touched_paths)
                ):
                    if has_full_coverage(job, pr_succeeded[job]):
                        reuse_reason = (
                            f"reused tree {head_tree[:12]} from PR run {pr_run_id} "
                            "(macos-smoke cstub-cdylib inputs unchanged)"
                        )
                        if has_update_kill_coverage(pr_succeeded[job]):
                            decisions[job] = Decision(False, reuse_reason)
                        else:
                            pr_smoke_needs_uk = (pr_run_id, reuse_reason)
                            decisions[job] = Decision(
                                True,
                                f"exact-tree PR run {pr_run_id} passed host_remote, awaiting update_kill baseline",
                            )
                    elif (
                        not any(path_invalidates_host_remote(workflow, p) for p in touched_paths)
                        and not any(path_invalidates_update_kill(workflow, p) for p in touched_paths)
                    ):
                        decisions[job] = Decision(
                            True,
                            f"partial smoke coverage in PR run {pr_run_id} (non-cstub path {hit})",
                        )
                        steps = pr_succeeded[job].get("steps")
                        if (complete_forward_paths(compare_payload) and isinstance(steps, list) and steps
                                and all(isinstance(st, dict) and (st.get("name") != FULL_COVERAGE_STEPS[job]
                                        or st.get("conclusion") == "skipped") for st in steps)):
                            partial_smoke_pr = pr_run_id
                            partial_smoke_direct_only = True
                    else:
                        decisions[job] = Decision(True, f"diff touches cache/core path {hit}")
                else:
                    decisions[job] = Decision(True, f"diff touches cache/core path {hit}")
            elif job == "macos-smoke" and not has_full_coverage(job, pr_succeeded[job]):
                decisions[job] = Decision(True, f"partial smoke coverage in PR run {pr_run_id}")
                steps = pr_succeeded[job].get("steps")
                if (complete_forward_paths(compare_payload) and isinstance(steps, list) and steps
                        and all(isinstance(st, dict) and (st.get("name") != FULL_COVERAGE_STEPS[job]
                                or st.get("conclusion") == "skipped") for st in steps)):
                    partial_smoke_pr = pr_run_id
                    parent_proof = (compare_payload, pr_runs, pr_run_id, pr_pulls_payload, pr_jobs_payload)
            elif job in NO_ROLLING_CACHE_JOBS:
                reuse_reason = f"reused tree {head_tree[:12]} from PR run {pr_run_id} (no rolling cache)"
                if (
                    workflow == "ci.yml"
                    and job == "macos-smoke"
                    and not has_update_kill_coverage(pr_succeeded[job])
                ):
                    pr_smoke_needs_uk = (pr_run_id, reuse_reason)
                    decisions[job] = Decision(
                        True,
                        f"exact-tree PR run {pr_run_id} passed host_remote, awaiting update_kill baseline",
                    )
                else:
                    decisions[job] = Decision(False, reuse_reason)
            else:
                need_freshness.append(job)

        if not need_freshness:
            return

        # Step 4: verify rolling main cache freshness (<= 2h) by checking up to 4 recent main runs.
        workflow_runs, err = get_main_runs()
        if workflow_runs is None:
            for j in need_freshness:
                decisions[j] = Decision(True, err or "main runs unavailable")
            return

        recent_main_runs = collect_recent_main_runs(workflow_runs, MAX_MAIN_RUNS_TO_INSPECT)
        unresolved = list(need_freshness)
        for main_run_id, _ in recent_main_runs:
            if not unresolved:
                break
            main_completed, jerr = get_main_completed_jobs(main_run_id)
            if main_completed is None:
                for job in unresolved:
                    decisions[job] = Decision(True, jerr or f"main run {main_run_id} jobs unavailable")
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
                if not has_warm_only_cache_fresh(job, job_obj):
                    decisions[job] = Decision(
                        True,
                        f"latest non-skipped main run {main_run_id} ran warm-only without saving cache",
                    )
                    continue
                decisions[job] = Decision(
                    False,
                    f"reused tree {head_tree[:12]} from PR run {pr_run_id}; fresh main run {main_run_id}",
                )
            unresolved = still_unresolved

        for job in unresolved:
            decisions[job] = Decision(True, "no fresh (<2h) non-skipped main success for rolling cache")

    run_pr_exact_tree_reuse()

    # Step 5: share the same baseline scan and compare cache for partial PRs and Path B.
    # Keep the verdict even when the caller doesn't request per-lane outputs.
    lane_update_kill: Decision | None = None
    if workflow == "ci.yml":
        def eval_update_kill_lane(wf_runs: list[dict] | None, wf_err: str | None) -> Decision:
            nonlocal lane_update_kill
            if lane_update_kill is not None:
                return lane_update_kill
            if "macos-smoke" not in candidates:
                lane_update_kill = Decision(True, "macos-smoke not requested")
                return lane_update_kill
            if not decisions["macos-smoke"].run:
                lane_update_kill = Decision(False, decisions["macos-smoke"].reason)
                return lane_update_kill
            pr_smoke_job = exact_pr_succeeded.get("macos-smoke")
            if (
                pr_smoke_job is not None
                and has_update_kill_coverage(pr_smoke_job)
                and exact_pr_touched_paths is not None
                and not any(path_invalidates_update_kill(workflow, p) for p in exact_pr_touched_paths)
            ):
                lane_update_kill = Decision(
                    False,
                    f"exact-tree PR run {current_pr_run_id} passed update_kill",
                )
                return lane_update_kill
            if wf_runs is None:
                lane_update_kill = Decision(True, wf_err or "main runs unavailable")
                return lane_update_kill
            recent_uk_runs = collect_recent_main_runs(wf_runs, MAX_NATIVE_MAIN_RUNS_TO_INSPECT)
            uk_base: tuple[int, str] | None = None
            for main_run_id, raw_head_sha in recent_uk_runs:
                main_completed, jerr = get_main_completed_jobs(main_run_id)
                if main_completed is None:
                    lane_update_kill = Decision(True, jerr or f"main run {main_run_id} jobs unavailable")
                    return lane_update_kill
                job_obj = main_completed.get("macos-smoke")
                if job_obj is None:
                    lane_update_kill = Decision(True, f"missing macos-smoke in main run {main_run_id}")
                    return lane_update_kill
                if job_obj.get("conclusion") == "skipped":
                    continue
                if job_obj.get("status") != "completed" or job_obj.get("conclusion") != "success":
                    lane_update_kill = Decision(
                        True,
                        f"latest macos-smoke main run {main_run_id} ended with {job_obj.get('conclusion')}",
                    )
                    return lane_update_kill
                # A reported success with duplicate or malformed data must fail
                # open here, not fall through as a skip to an older baseline.
                if has_step(job_obj, UPDATE_KILL_STEP):
                    st_ok, st_ts = update_kill_step_completed_at(job_obj)
                    comp_ts = parse_iso8601(job_obj.get("completed_at"))
                    if (
                        not st_ok
                        or comp_ts is None
                        or not 0 <= now - comp_ts < MAIN_CACHE_MAX_AGE_S
                        or (st_ts is not None and not 0 <= now - st_ts < MAIN_CACHE_MAX_AGE_S)
                        or (st_ts is not None and st_ts > comp_ts)
                    ):
                        lane_update_kill = Decision(
                            True,
                            f"latest update_kill main run {main_run_id} completed_at missing or >2h old",
                        )
                        return lane_update_kill
                    if not is_valid_sha(raw_head_sha) or is_all_zero_sha(raw_head_sha):
                        lane_update_kill = Decision(
                            True,
                            f"latest update_kill main run {main_run_id} has invalid head_sha",
                        )
                        return lane_update_kill
                    assert isinstance(raw_head_sha, str)
                    uk_base = (main_run_id, raw_head_sha.lower())
                    break
                # Known partial/warm-only smoke runs do NOT refresh and do NOT mask an earlier <2h update_kill run.
                if has_full_coverage("macos-smoke", job_obj) or has_step(job_obj, WARM_ONLY_SMOKE_MODE_STEP):
                    continue
                lane_update_kill = Decision(
                    True,
                    f"latest macos-smoke main run {main_run_id} lacked update_kill coverage step",
                )
                return lane_update_kill
            if uk_base is None:
                lane_update_kill = Decision(True, "no fresh (<2h) update_kill main baseline")
                return lane_update_kill
            rid, base_sha = uk_base
            cmp_payload, cmp_err = get_compare_payload(base_sha)
            if cmp_err is not None:
                lane_update_kill = Decision(True, f"compare since update_kill main run {rid} failed: {cmp_err}")
                return lane_update_kill
            cmp_paths = extract_compare_paths(cmp_payload, allow_identical=True)
            if cmp_paths is None or not (
                cmp_payload.get("status") == "identical" or complete_forward_paths(cmp_payload) is not None
            ):
                lane_update_kill = Decision(
                    True,
                    f"compare since update_kill main run {rid} incomplete or malformed",
                )
                return lane_update_kill
            hit = next((p for p in cmp_paths if path_invalidates_update_kill(workflow, p)), None)
            if hit is None:
                lane_update_kill = Decision(
                    False,
                    f"no update_kill inputs changed since fresh (<2h) main run {rid} ({base_sha[:12]})",
                )
            else:
                lane_update_kill = Decision(
                    True,
                    f"diff since main run {rid} touches update_kill input {hit}",
                )
            return lane_update_kill

        native_unresolved = [
            j for j in candidates
            if j in (PURE_NATIVE_JOBS | MACOS_BASELINE_JOBS | LINUX_BASELINE_JOBS)
            and decisions[j].run
            and not (j == "macos-smoke" and pr_smoke_needs_uk is not None)
        ]
        if native_unresolved:
            workflow_runs, err = get_main_runs()
            if workflow_runs is not None:
                recent_native_runs = collect_recent_main_runs(workflow_runs, MAX_NATIVE_MAIN_RUNS_TO_INSPECT)
                parent_skipped = False
                baselines: dict[str, tuple[int, str]] = {}
                for main_run_id, raw_head_sha in recent_native_runs:
                    if not native_unresolved:
                        break
                    main_completed, jerr = get_main_completed_jobs(main_run_id)
                    if main_completed is None:
                        for job in native_unresolved:
                            decisions[job] = Decision(True, jerr or f"main run {main_run_id} jobs unavailable")
                        native_unresolved = []
                        break
                    still_unresolved: list[str] = []
                    for job in native_unresolved:
                        job_obj = main_completed.get(job)
                        if job_obj is None and job in (MACOS_BASELINE_JOBS | LINUX_BASELINE_JOBS):
                            decisions[job] = Decision(True, f"missing {job} in main run {main_run_id}")
                            continue
                        if (job == "macos-smoke" and main_run_id == recent_native_runs[0][0]
                                and raw_head_sha == before and job_obj.get("conclusion") == "skipped"):
                            parent_skipped = any(
                                run.get("id") == main_run_id and run.get("conclusion") == "success"
                                for run in workflow_runs if isinstance(run, dict)
                            )
                        if job_obj is None or job_obj.get("conclusion") == "skipped":
                            still_unresolved.append(job)
                            continue
                        conclusion = job_obj.get("conclusion")
                        if job_obj.get("status") != "completed" or conclusion != "success":
                            decisions[job] = Decision(
                                True,
                                f"latest non-skipped main run {main_run_id} ended with {conclusion}",
                            )
                            continue
                        if not has_full_coverage(job, job_obj):
                            decisions[job] = Decision(
                                True,
                                f"latest non-skipped main run {main_run_id} lacked full-coverage step",
                            )
                            continue
                        if not has_warm_only_cache_fresh(job, job_obj):
                            decisions[job] = Decision(
                                True,
                                f"latest non-skipped main run {main_run_id} ran warm-only without saving cache",
                            )
                            continue
                        comp_ts = parse_iso8601(job_obj.get("completed_at"))
                        if comp_ts is None or not 0 <= now - comp_ts < MAIN_CACHE_MAX_AGE_S:
                            decisions[job] = Decision(
                                True,
                                f"latest non-skipped main run {main_run_id} completed_at missing or >2h old",
                            )
                            continue
                        if not is_valid_sha(raw_head_sha) or is_all_zero_sha(raw_head_sha):
                            decisions[job] = Decision(
                                True,
                                f"latest non-skipped main run {main_run_id} has invalid head_sha",
                            )
                            continue
                        assert isinstance(raw_head_sha, str)
                        baselines[job] = (main_run_id, raw_head_sha.lower())
                    native_unresolved = still_unresolved

                need_parent = "macos-smoke" in native_unresolved
                for job, (rid, baseline_sha) in baselines.items():
                    cmp_payload, cmp_err = get_compare_payload(baseline_sha)
                    if cmp_err is not None:
                        decisions[job] = Decision(True, f"compare since green main run {rid} failed: {cmp_err}")
                        continue
                    if job in (MACOS_BASELINE_JOBS | LINUX_BASELINE_JOBS):
                        paths = complete_forward_paths(cmp_payload)
                        baseline = f"full main run {rid} ({baseline_sha[:12]})"
                        if not paths:
                            decisions[job] = Decision(True, f"empty or incomplete compare since {baseline}")
                        elif job in LINUX_BASELINE_JOBS:
                            if all(unrelated_linux_source(job, p) for p in paths):
                                decisions[job] = Decision(False, f"only unrelated host sources since {baseline}")
                            else:
                                decisions[job] = Decision(True, f"possible {job} input changes since {baseline}")
                        elif (job == "macos-smoke" and partial_smoke_pr is not None
                              and not any(path_invalidates_host_remote(workflow, p) for p in paths)):
                            uk_dec = eval_update_kill_lane(workflow_runs, err)
                            if not uk_dec.run:
                                decisions[job] = Decision(
                                    False,
                                    f"exact-tree PR run {partial_smoke_pr}, host_remote unchanged since {baseline}; "
                                    f"update_kill ({uk_dec.reason})",
                                )
                            else:
                                decisions[job] = Decision(
                                    True,
                                    f"partial smoke PR {partial_smoke_pr} needs update_kill: {uk_dec.reason}",
                                )
                        elif all(is_strictly_non_macos_path(p) for p in paths):
                            reason = f"only non-macOS changes since {baseline}"
                            if job == "macos-smoke":
                                uk_dec = eval_update_kill_lane(workflow_runs, err)
                                decisions[job] = Decision(uk_dec.run, f"{reason}; update_kill ({uk_dec.reason})")
                            else:
                                decisions[job] = Decision(False, reason)
                        else:
                            decisions[job] = Decision(True, f"possible {job} input changes since {baseline}")
                            if job == "macos-smoke":
                                need_parent = True
                        continue
                    cmp_paths = extract_compare_paths(cmp_payload, allow_identical=True)
                    if cmp_paths is None:
                        decisions[job] = Decision(
                            True,
                            f"compare since green main run {rid} not ahead/identical or >=300 files or malformed",
                        )
                        continue
                    identical_ok = cmp_payload.get("status") == "identical"
                    forward_ok = complete_forward_paths(cmp_payload) is not None
                    if job == "macos-native" and partial_web_shaders_pr is not None and not (identical_ok or forward_ok):
                        decisions[job] = Decision(
                            True,
                            f"compare since green main run {rid} incomplete or malformed for partial web-shaders reuse",
                        )
                        continue
                    pion_sha_only_cmp = compare_waives_ci_workflow_pion_sha(workflow, cmp_payload)
                    hit = next(
                        (p for p in cmp_paths if path_invalidates_job(
                            job, workflow, p, pion_sha_only_ci_workflow=pion_sha_only_cmp)),
                        None,
                    )
                    if hit is None:
                        decisions[job] = Decision(
                            False,
                            f"no {job} inputs changed since fresh full-coverage main run {rid} ({baseline_sha[:12]})",
                        )
                    elif (
                        job == "macos-native"
                        and partial_web_shaders_pr is not None
                        and not any(
                            path_invalidates_apple_native(workflow, p, pion_sha_only_ci_workflow=pion_sha_only_cmp)
                            for p in cmp_paths
                        )
                    ):
                        decisions[job] = Decision(
                            False,
                            f"exact-tree PR run {partial_web_shaders_pr} passed web-shaders-metal, "
                            f"apple-native unchanged since fresh full-coverage main run {rid} ({baseline_sha[:12]})",
                        )
                    else:
                        decisions[job] = Decision(True, f"diff since green main run {rid} touches {hit}")

                # Try a single hop only after normal reuse. A failed or malformed baseline
                # must never be bypassed. An exhausted list of skips has no baseline.
                smoke = "macos-smoke"
                if parent_skipped and parent_proof and not partial_smoke_direct_only and need_parent:
                    try:
                        rid = parent_smoke_run(repo, head, head_tree, before, *parent_proof, now, fetcher)
                    except Exception as exc:
                        decisions[smoke] = Decision(True, f"parent smoke evidence unavailable: {exc}")
                    else:
                        if rid is not None:
                            uk_dec = eval_update_kill_lane(workflow_runs, err)
                            if not uk_dec.run:
                                decisions[smoke] = Decision(
                                    False, f"exact-tree PR run {partial_smoke_pr}, host_remote unchanged "
                                    f"since parent {before[:12]} covered by PR run {rid}",
                                )
                            else:
                                decisions[smoke] = Decision(
                                    True,
                                    f"partial smoke PR {partial_smoke_pr} needs update_kill: {uk_dec.reason}",
                                )

        if pr_smoke_needs_uk is not None:
            pr_uk_rid, pr_uk_reason = pr_smoke_needs_uk
            wf_runs, wf_err = get_main_runs()
            uk_dec = eval_update_kill_lane(wf_runs, wf_err)
            if not uk_dec.run:
                decisions["macos-smoke"] = Decision(
                    False,
                    f"{pr_uk_reason}; update_kill ({uk_dec.reason})",
                )
            else:
                decisions["macos-smoke"] = Decision(
                    True,
                    f"exact-tree PR run {pr_uk_rid} passed host_remote, needs update_kill: {uk_dec.reason}",
                )

        if "macos-smoke" in candidates:
            if not decisions["macos-smoke"].run:
                lane_update_kill = Decision(False, decisions["macos-smoke"].reason)
            elif lane_update_kill is None:
                wf_runs, wf_err = get_main_runs()
                lane_update_kill = eval_update_kill_lane(wf_runs, wf_err)
            if macos_smoke_lanes is not None:
                macos_smoke_lanes["update_kill"] = lane_update_kill

        # Independent push:main sub-task baseline evaluation for macos-native:
        # apple-native uses <2h baseline with full or partial apple-native marker;
        # web-shaders-metal uses <6h baseline with full or partial web-shaders marker.
        if "macos-native" in candidates:
            lane_apple = Decision(True, "default fail-open")
            lane_web = Decision(True, "default fail-open")
            if not decisions["macos-native"].run:
                lane_apple = Decision(False, decisions["macos-native"].reason)
                lane_web = Decision(False, decisions["macos-native"].reason)
            elif workflow_runs is not None:
                (
                    recent_6h_runs,
                    web_list_complete,
                    web_overflow_ts,
                    web_older_ts,
                ) = collect_recent_main_runs_strict(
                    workflow_runs,
                    main_runs_total_count,
                    MAX_NATIVE_MAIN_RUNS_TO_INSPECT,
                    max_age_s=WEB_SHADERS_CACHE_MAX_AGE_S,
                )
                web_window_complete = web_list_complete and not web_overflow_ts
                apple_base: tuple[int, str] | None = None
                web_base: tuple[int, str] | None = None
                web_base_idx: int | None = None
                web_base_ts: float | None = None
                apple_done = False
                web_done = partial_web_shaders_pr is not None
                web_parent_eligible = False
                web_need_parent = False
                web_strict_ok = True
                if web_done:
                    lane_web = Decision(False, f"exact-tree PR run {partial_web_shaders_pr} passed web-shaders-metal")
                for idx, (main_run_id, raw_head_sha, row_ts) in enumerate(recent_6h_runs):
                    if apple_done and web_done:
                        break
                    main_completed, jerr = get_main_completed_jobs(main_run_id)
                    if main_completed is None:
                        web_strict_ok = False
                        if not apple_done:
                            lane_apple = Decision(True, jerr or f"main run {main_run_id} jobs unavailable")
                            apple_done = True
                        if not web_done:
                            lane_web = Decision(True, jerr or f"main run {main_run_id} jobs unavailable")
                            web_done = True
                        break
                    matching_runs = [
                        r for r in workflow_runs
                        if isinstance(r, dict) and r.get("id") == main_run_id
                    ]
                    run_obj = matching_runs[0] if len(matching_runs) == 1 else None
                    strict_valid = _inspect_strict_main_native_job(
                        run_obj, main_jobs_raw_cache.get(main_run_id), repo, now
                    )
                    if not web_done and not strict_valid:
                        web_strict_ok = False
                    job_obj = main_completed.get("macos-native")
                    if (
                        strict_valid
                        and main_run_id == recent_6h_runs[0][0]
                        and isinstance(raw_head_sha, str)
                        and raw_head_sha.lower() == before.lower()
                        and job_obj is not None
                        and run_obj is not None
                        and run_obj.get("conclusion") == "success"
                        and (
                            job_obj.get("conclusion") == "skipped"
                            or (
                                job_obj.get("status") == "completed"
                                and job_obj.get("conclusion") == "success"
                                and has_apple_native_coverage(job_obj)
                                and not has_web_shaders_coverage(job_obj)
                            )
                        )
                    ):
                        web_parent_eligible = True
                    if job_obj is None or job_obj.get("conclusion") == "skipped":
                        continue
                    ok_status = job_obj.get("status") == "completed" and job_obj.get("conclusion") == "success"
                    comp_ts = parse_iso8601(job_obj.get("completed_at"))
                    sha_ok = is_valid_sha(raw_head_sha) and not is_all_zero_sha(raw_head_sha)
                    has_apple = has_apple_native_coverage(job_obj)
                    has_web = has_web_shaders_coverage(job_obj)
                    if not apple_done:
                        if ok_status and has_web and not has_apple:
                            pass  # web-shaders-only run does not block an earlier <2h apple-native baseline
                        elif not ok_status:
                            lane_apple = Decision(True, f"latest apple-native main run {main_run_id} ended with {job_obj.get('conclusion')}")
                            apple_done = True
                        elif not has_apple:
                            lane_apple = Decision(True, f"latest apple-native main run {main_run_id} lacked apple-native coverage step")
                            apple_done = True
                        elif comp_ts is None or not 0 <= now - comp_ts < MAIN_CACHE_MAX_AGE_S:
                            lane_apple = Decision(True, f"latest apple-native main run {main_run_id} completed_at missing or >2h old")
                            apple_done = True
                        elif not sha_ok:
                            lane_apple = Decision(True, f"latest apple-native main run {main_run_id} has invalid head_sha")
                            apple_done = True
                        else:
                            assert isinstance(raw_head_sha, str)
                            apple_base = (main_run_id, raw_head_sha.lower())
                            apple_done = True
                    if not web_done:
                        if ok_status and has_apple and not has_web:
                            pass  # apple-native-only run does not block an earlier <6h web-shaders baseline
                        elif not ok_status:
                            lane_web = Decision(True, f"latest web-shaders main run {main_run_id} ended with {job_obj.get('conclusion')}")
                            web_done = True
                        elif not has_web:
                            lane_web = Decision(True, f"latest web-shaders main run {main_run_id} lacked web-shaders coverage step")
                            web_done = True
                        elif comp_ts is None or not 0 <= now - comp_ts < WEB_SHADERS_CACHE_MAX_AGE_S:
                            lane_web = Decision(True, f"latest web-shaders main run {main_run_id} completed_at missing or >6h old")
                            web_done = True
                        elif not sha_ok:
                            lane_web = Decision(True, f"latest web-shaders main run {main_run_id} has invalid head_sha")
                            web_done = True
                        else:
                            assert isinstance(raw_head_sha, str)
                            web_base = (main_run_id, raw_head_sha.lower())
                            web_base_idx = idx
                            web_base_ts = row_ts
                            web_done = True
                if not apple_done:
                    lane_apple = Decision(True, "no fresh (<2h) apple-native main baseline")
                if not web_done:
                    lane_web = Decision(True, "no fresh (<6h) web-shaders main baseline")
                    web_need_parent = web_window_complete
                if apple_base is not None:
                    rid, base_sha = apple_base
                    cmp_payload, cmp_err = get_compare_payload(base_sha)
                    if cmp_err is not None:
                        lane_apple = Decision(True, f"compare since apple-native main run {rid} failed: {cmp_err}")
                    else:
                        cmp_paths = extract_compare_paths(cmp_payload, allow_identical=True)
                        if cmp_paths is None:
                            lane_apple = Decision(True, f"compare since apple-native main run {rid} not ahead/identical or >=300 files or malformed")
                        elif partial_web_shaders_pr is not None and not (
                            cmp_payload.get("status") == "identical" or complete_forward_paths(cmp_payload) is not None
                        ):
                            lane_apple = Decision(True, f"compare since apple-native main run {rid} incomplete or malformed for partial web-shaders reuse")
                        else:
                            pion_sha_only_cmp = compare_waives_ci_workflow_pion_sha(workflow, cmp_payload)
                            hit = next(
                                (p for p in cmp_paths if path_invalidates_apple_native(
                                    workflow, p, pion_sha_only_ci_workflow=pion_sha_only_cmp)),
                                None,
                            )
                            if hit is None:
                                lane_apple = Decision(False, f"no apple-native inputs changed since main run {rid} ({base_sha[:12]})")
                            else:
                                lane_apple = Decision(True, f"diff since main run {rid} touches apple-native input {hit}")
                if web_base is not None:
                    rid, base_sha = web_base
                    cmp_payload, cmp_err = get_compare_payload(base_sha)
                    if cmp_err is not None:
                        lane_web = Decision(True, f"compare since web-shaders main run {rid} failed: {cmp_err}")
                    else:
                        cmp_paths = extract_compare_paths(cmp_payload, allow_identical=True)
                        if cmp_paths is None:
                            lane_web = Decision(True, f"compare since web-shaders main run {rid} not ahead/identical or >=300 files or malformed")
                        else:
                            pion_sha_only_cmp = compare_waives_ci_workflow_pion_sha(workflow, cmp_payload)
                            hit = next(
                                (p for p in cmp_paths if path_invalidates_web_shaders(
                                    workflow, p, pion_sha_only_ci_workflow=pion_sha_only_cmp)),
                                None,
                            )
                            if hit is None:
                                lane_web = Decision(False, f"no web-shaders inputs changed since main run {rid} ({base_sha[:12]})")
                            else:
                                lane_web = Decision(True, f"diff since main run {rid} touches web-shaders input {hit}")
                                web_base_covers_tail = (
                                    web_list_complete
                                    and web_base_idx is not None
                                    and web_base_ts is not None
                                    and web_base_ts > main_runs_since_ts
                                    and all(row_ts >= web_base_ts for _, _, row_ts in recent_6h_runs[:web_base_idx])
                                    and all(row_ts < web_base_ts for _, _, row_ts in recent_6h_runs[web_base_idx + 1:])
                                    and all(ts < web_base_ts for ts in web_overflow_ts)
                                    and all(ts < web_base_ts for ts in web_older_ts)
                                )
                                if web_base_covers_tail and _validate_strict_compare(
                                    cmp_payload,
                                    expected_base=base_sha,
                                    expected_head=head,
                                    allow_identical=False,
                                    require_base_commit=True,
                                    expected_tip_sha=head,
                                    expected_tip_tree=head_tree,
                                ):
                                    web_need_parent = True
                if lane_web.run and web_strict_ok and web_parent_eligible and web_need_parent and cached_pr_runs is not None:
                    parent_cmp, parent_cmp_err = get_compare_payload(before)
                    if parent_cmp_err is None and isinstance(parent_cmp, dict):
                        try:
                            parent_web_rid = parent_web_shaders_run(
                                repo, head, head_tree, before, parent_cmp,
                                cached_pr_runs, current_pr_run_id, now, fetcher,
                            )
                        except Exception as exc:
                            lane_web = Decision(True, f"parent web-shaders evidence unavailable: {exc}")
                        else:
                            if parent_web_rid is not None:
                                lane_web = Decision(
                                    False,
                                    f"web-shaders inputs unchanged since parent {before[:12]} "
                                    f"covered by PR run {parent_web_rid}",
                                )
                if not lane_apple.run and not lane_web.run:
                    decisions["macos-native"] = Decision(
                        False, f"apple-native ({lane_apple.reason}); web-shaders-metal ({lane_web.reason})"
                    )
            if macos_native_lanes is not None:
                macos_native_lanes["apple_native"] = lane_apple
                macos_native_lanes["web_shaders"] = lane_web
    if macos_smoke_lanes is not None and workflow == "ci.yml" and "macos-smoke" in candidates:
        if "update_kill" not in macos_smoke_lanes:
            macos_smoke_lanes["update_kill"] = Decision(
                decisions["macos-smoke"].run, decisions["macos-smoke"].reason
            )
    if macos_native_lanes is not None and workflow == "ci.yml" and "macos-native" in candidates:
        if "apple_native" not in macos_native_lanes:
            macos_native_lanes["apple_native"] = Decision(
                decisions["macos-native"].run, decisions["macos-native"].reason
            )
        if "web_shaders" not in macos_native_lanes:
            macos_native_lanes["web_shaders"] = Decision(
                decisions["macos-native"].run, decisions["macos-native"].reason
            )

    if macos_cache_warm_only is not None:
        for wj in ("macos-arm64", "macos-smoke", "macos-native"):
            macos_cache_warm_only[wj] = Decision(False, "not eligible for cache-warm-only")
        if workflow == "ci.yml" and current_pr_run_id is not None and exact_pr_touched_paths is not None:
            blocker = next(
                (p for p in exact_pr_touched_paths if path_blocks_cache_warm_only(workflow, p)),
                None,
            )
            if blocker is not None:
                msg = f"diff touches meta-infra path {blocker} (fail-open full run)"
                for wj in ("macos-arm64", "macos-smoke", "macos-native"):
                    macos_cache_warm_only[wj] = Decision(False, msg)
            else:
                if "macos-arm64" in candidates and decisions["macos-arm64"].run:
                    pr_arm64 = exact_pr_succeeded.get("macos-arm64")
                    if (
                        pr_arm64 is not None
                        and pr_arm64.get("conclusion") == "success"
                        and not has_step(pr_arm64, WARM_ONLY_ARM64_MODE_STEP)
                    ):
                        macos_cache_warm_only["macos-arm64"] = Decision(
                            True,
                            f"exact-tree PR run {current_pr_run_id} passed macos-arm64; warming CAS/cstub only",
                        )
                    else:
                        macos_cache_warm_only["macos-arm64"] = Decision(
                            False,
                            f"PR run {current_pr_run_id} lacks verified macos-arm64 full run",
                        )
                if "macos-smoke" in candidates and decisions["macos-smoke"].run:
                    pr_smoke = exact_pr_succeeded.get("macos-smoke")
                    if pr_smoke is not None and has_full_coverage("macos-smoke", pr_smoke):
                        cstub_hit = next(
                            (p for p in exact_pr_touched_paths if path_invalidates_macos_cstub_cdylib(p)),
                            None,
                        )
                        if not has_update_kill_coverage(pr_smoke) and (
                            lane_update_kill is None or lane_update_kill.run
                        ):
                            macos_cache_warm_only["macos-smoke"] = Decision(False, "update_kill still required")
                        elif cstub_hit is not None:
                            macos_cache_warm_only["macos-smoke"] = Decision(
                                True,
                                f"exact-tree PR run {current_pr_run_id} passed host_remote; update_kill covered; "
                                f"warming cstub-cdylib for {cstub_hit}",
                            )
                        else:
                            macos_cache_warm_only["macos-smoke"] = Decision(
                                False,
                                "cstub-cdylib inputs unchanged",
                            )
                    else:
                        macos_cache_warm_only["macos-smoke"] = Decision(
                            False,
                            f"PR run {current_pr_run_id} lacks Full macOS smoke coverage step",
                        )
                if "macos-native" in candidates and decisions["macos-native"].run:
                    pr_native = exact_pr_succeeded.get("macos-native")
                    lane_web_dec = (
                        macos_native_lanes.get("web_shaders")
                        if macos_native_lanes is not None
                        else None
                    )
                    if pr_native is None or not has_apple_native_pr_test_coverage(pr_native):
                        macos_cache_warm_only["macos-native"] = Decision(
                            False,
                            f"PR run {current_pr_run_id} lacks verified apple-native test step",
                        )
                    elif lane_web_dec is None or lane_web_dec.run:
                        macos_cache_warm_only["macos-native"] = Decision(
                            False,
                            "web-shaders-metal still required",
                        )
                    else:
                        macos_cache_warm_only["macos-native"] = Decision(
                            True,
                            f"exact-tree PR run {current_pr_run_id} passed apple-native; "
                            "warming native-host cache only",
                        )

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

    scenarios = 0

    def expect(name: str, got: dict[str, Decision], want: dict[str, bool]) -> None:
        nonlocal scenarios
        scenarios += 1
        for job, want_run in want.items():
            d = got.get(job)
            if d is None or d.run != want_run:
                errors.append(f"{name} [{job}]: got {d}, expected run={want_run}")

    def full_steps(
        job: str,
        conclusion: str = "success",
        *,
        update_kill_conclusion: str | None = "success",
    ) -> list[dict]:
        steps = [{"name": "Checkout invar", "status": "completed", "conclusion": "success"}]
        if job == "macos-smoke" and update_kill_conclusion is not None:
            steps.append({"name": UPDATE_KILL_STEP, "status": "completed", "conclusion": update_kill_conclusion})
        if job in FULL_COVERAGE_STEPS:
            steps.append({"name": FULL_COVERAGE_STEPS[job], "status": "completed", "conclusion": conclusion})
        return steps

    def make_gate_job(
        workflow_name: str = "ci.yml",
        *,
        status: str = "completed",
        conclusion: str = "success",
        step_conclusion: str | None = "success",
        step_status: str = "completed",
        with_steps: bool = True,
        run_id: object = 101,
        head_sha: object = pr_head,
        run_attempt: object = 1,
    ) -> dict:
        job_obj: dict = {
            "name": PR_MAIN_TARGET_GATE_JOB[workflow_name],
            "status": status,
            "conclusion": conclusion,
            "completed_at": iso_recent,
        }
        if run_id is not ...:
            job_obj["run_id"] = run_id
        if head_sha is not ...:
            job_obj["head_sha"] = head_sha
        if run_attempt is not ...:
            job_obj["run_attempt"] = run_attempt
        if with_steps:
            steps = [{"name": "Checkout invar", "status": "completed", "conclusion": "success"}]
            if step_conclusion is not None:
                steps.append({
                    "name": PR_MAIN_TARGET_STEP,
                    "status": step_status,
                    "conclusion": step_conclusion,
                })
            job_obj["steps"] = steps
        return job_obj

    def make_mock(
        *,
        workflow: str = "ci.yml",
        pr_runs: object = None,
        pr_pulls: object = None,
        pr_ancestry: object = None,
        pr_jobs: object = None,
        compare: object = None,
        compare_by_base: dict[str, object] | None = None,
        main_runs: object = None,
        main_jobs_by_id: dict[int, object] | None = None,
        fail_on: str | None = None,
        calls_out: list[str] | None = None,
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
                        "run_attempt": 1,
                        "head_sha": pr_head,
                        "head_repository": {"full_name": repo},
                        "head_commit": {"tree_id": tree},
                        "pull_requests": [
                            {
                                "number": 51,
                                "url": f"https://api.github.com/repos/{repo}/pulls/51",
                                "base": {
                                    "ref": "main",
                                    "repo": {"url": f"https://api.github.com/repos/{repo}"},
                                },
                                "head": {
                                    "sha": pr_head,
                                    "repo": {"url": f"https://api.github.com/repos/{repo}"},
                                },
                            }
                        ],
                    }
                ]
            }
        if pr_pulls is None:
            pr_pulls = [
                {
                    "number": 51,
                    "url": f"https://api.github.com/repos/{repo}/pulls/51",
                    "base": {"ref": "main", "repo": {"full_name": repo}},
                    "head": {"sha": pr_head, "repo": {"full_name": repo}},
                }
            ]
        if pr_ancestry is None:
            pr_ancestry = {"status": "ahead", "files": []}
        if pr_jobs is None:
            jobs_list = [
                {
                    "name": j,
                    "status": "completed",
                    "conclusion": "success",
                    "completed_at": iso_recent,
                    "steps": full_steps(j),
                }
                for j in JOB_INVALIDATE
            ]
            if workflow in PR_MAIN_TARGET_GATE_JOB:
                jobs_list.insert(0, make_gate_job(workflow))
            pr_jobs = {"jobs": jobs_list}
        if compare is None:
            compare = {
                "status": "ahead",
                "files": [{"filename": "README.md"}],
            }
        if main_runs is None:
            main_runs = {
                "total_count": 1,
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
                ],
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
            if calls_out is not None:
                calls_out.append(path)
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
            if compare_by_base is not None:
                for base_sha, payload in compare_by_base.items():
                    if f"compare/{base_sha}..." in path:
                        return payload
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
            jobs=["win-shaders-bake", "win-shaders", "win-host-tests", "win-embed-smoke"],
            fetcher=make_mock(workflow="win-shaders.yml"),
            now_epoch=now,
        ),
        {"win-shaders-bake": False, "win-shaders": False, "win-host-tests": False, "win-embed-smoke": False},
    )

    # A matching smoke job covers main only if the dual-process test also ran.
    for label, steps, rerun in (
        ("full", full_steps("macos-smoke"), False),
        ("skipped", full_steps("macos-smoke", "skipped"), True),
        ("missing", [], True),
    ):
        smoke = {"name": "macos-smoke", "status": "completed", "conclusion": "success",
                 "completed_at": iso_recent, "steps": steps}
        expect(
            f"pr-macos-smoke-{label}",
            evaluate_reuse(
                repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
                jobs=["macos-smoke"], fetcher=make_mock(pr_jobs={"jobs": [make_gate_job("ci.yml"), smoke]}), now_epoch=now,
            ),
            {"macos-smoke": rerun},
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
                            make_gate_job("ci.yml"),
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
                            make_gate_job("ci.yml"),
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
    here = os.path.dirname(os.path.abspath(__file__))
    workflow_text = ""
    try:
        with open(os.path.join(here, "..", ".github", "workflows", "ci.yml"), encoding="utf-8") as f:
            workflow_text = f.read()
    except OSError:
        pass  # macos-gate's sparse checkout has no workflow file: the name check runs where it is present
    if workflow_text:
        for job, step_name in FULL_COVERAGE_STEPS.items():
            body = re.search(rf"^  {re.escape(job)}:\n(.*?)(?=^  [\w-]+:|\Z)", workflow_text, re.M | re.S)
            if not body or f"- name: {step_name}\n" not in body.group(1):
                errors.append(f"ci.yml has no step named {step_name!r} for {job}")
        mac_native_body = re.search(r"^  macos-native:\n(.*?)(?=^  [\w-]+:|\Z)", workflow_text, re.M | re.S)
        if not mac_native_body or f"- name: {PARTIAL_WEB_SHADERS_STEP}\n" not in mac_native_body.group(1):
            errors.append(f"ci.yml has no step named {PARTIAL_WEB_SHADERS_STEP!r} for macos-native")
        if not mac_native_body or f"- name: {PARTIAL_APPLE_NATIVE_STEP}\n" not in mac_native_body.group(1):
            errors.append(f"ci.yml has no step named {PARTIAL_APPLE_NATIVE_STEP!r} for macos-native")
        if not mac_native_body or f"- name: {MACOS_NATIVE_EXEC_STEP}\n" not in mac_native_body.group(1):
            errors.append(f"ci.yml has no step named {MACOS_NATIVE_EXEC_STEP!r} for macos-native")
    expected_gate_block = (
        f"      - name: {PR_MAIN_TARGET_CHECK_STEP}\n"
        "        id: main-target\n"
        "        if: github.event_name == 'pull_request'\n"
        "        env:\n"
        "          HEAD_REPO: ${{ github.event.pull_request.head.repo.full_name }}\n"
        "        shell: bash\n"
        "        run: |\n"
        + "".join(f"          {line}\n" for line in PR_MAIN_TARGET_CHECK_SCRIPT.splitlines())
        + "\n"
        f"      - name: {PR_MAIN_TARGET_STEP}\n"
        f"        if: {PR_MAIN_TARGET_MARKER_IF}\n"
        '        run: "true"\n'
    )
    import tempfile
    for wf_name, gate_name in PR_MAIN_TARGET_GATE_JOB.items():
        wf_path = os.path.join(here, "..", ".github", "workflows", wf_name)
        if not os.path.isfile(wf_path):
            continue
        with open(wf_path, encoding="utf-8") as f:
            wf_text = f.read()
        gate_body = re.search(rf"^  {re.escape(gate_name)}:\n(.*?)(?=^  [\w-]+:|\Z)", wf_text, re.M | re.S)
        if not gate_body:
            errors.append(f"{wf_name} has no job named {gate_name!r}")
        elif gate_body.group(1).count(expected_gate_block) != 1:
            errors.append(f"{wf_name} job {gate_name!r} missing exact two-step main-target gate marker block")
        else:
            step_pos = gate_body.group(1).find(expected_gate_block)
            check_pos = gate_body.group(1).find("      - name: Check 60s duration target\n")
            if check_pos < 0 or step_pos > check_pos:
                errors.append(f"{wf_name} job {gate_name!r} must place {PR_MAIN_TARGET_CHECK_STEP!r} before duration check")
            script_match = re.search(
                rf"      - name: {re.escape(PR_MAIN_TARGET_CHECK_STEP)}\n.*?        run: \|\n((?:          [^\n]*\n)+)",
                gate_body.group(1),
                re.S,
            )
            if not script_match:
                errors.append(f"{wf_name} job {gate_name!r} could not extract {PR_MAIN_TARGET_CHECK_STEP!r} script")
            else:
                extracted = "\n".join(line[10:] for line in script_match.group(1).splitlines()) + "\n"
                for ev_name, base_ref, head_repo, gh_repo, want_out in (
                    ("pull_request", "main", repo, repo, "ok=true\n"),
                    ("pull_request", "Main", repo, repo, "ok=false\n"),
                    ("pull_request", "MAIN", repo, repo, "ok=false\n"),
                    ("pull_request", "release", repo, repo, "ok=false\n"),
                    ("push", "main", repo, repo, "ok=false\n"),
                    ("pull_request", "main", "external/invar", repo, "ok=false\n"),
                    ("pull_request", "main", repo.lower(), repo, "ok=false\n"),
                    ("pull_request", "main", "", repo, "ok=false\n"),
                ):
                    with tempfile.NamedTemporaryFile("r", encoding="utf-8") as gh_out:
                        proc = subprocess.run(
                            ["bash", "-euo", "pipefail", "-c", extracted],
                            env={
                                "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
                                "GITHUB_EVENT_NAME": ev_name,
                                "GITHUB_BASE_REF": base_ref,
                                "HEAD_REPO": head_repo,
                                "GITHUB_REPOSITORY": gh_repo,
                                "GITHUB_OUTPUT": gh_out.name,
                            },
                            capture_output=True,
                            text=True,
                            timeout=5,
                            check=False,
                        )
                        gh_out.seek(0)
                        got_out = gh_out.read()
                        if proc.returncode != 0 or got_out != want_out:
                            errors.append(
                                f"{wf_name} main-target shell check ({ev_name}, {base_ref}, {head_repo}): "
                                f"rc={proc.returncode} out={got_out!r} want={want_out!r} err={proc.stderr!r}"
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
            jobs=["macos-arm64", "macos-smoke", "linux-x86_64"],
            fetcher=make_mock(
                pr_jobs={
                    "jobs": [
                        make_gate_job("ci.yml"),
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
    all_win_jobs = ["win-shaders-bake", "win-shaders", "win-host-tests", "win-embed-smoke"]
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
        ("ci.yml", "scripts/ci-macos-pkgs.py", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], True),
        ("ci.yml", "scripts/ci-macos-pkgs.py", ["macos-native"], False),
        ("ci.yml", "scripts/ci-warm-smoke-cas.py", ["macos-arm64", "linux-web-android", "linux-static-js-java"], True),
        ("ci.yml", "scripts/ci-macos-relevant.py", ["macos-arm64", "macos-smoke", "macos-native"], True),
        ("ci.yml", "scripts/check-ios-host.sh", ["macos-native", "linux-web-android"], True),
        ("ci.yml", "scripts/check-ios-host.sh", ["macos-arm64", "linux-x86_64", "linux-static-js-java"], False),
        ("ci.yml", ".github/workflows/win-shaders.yml", ["linux-web-android"], True),
        ("ci.yml", ".github/workflows/win-shaders.yml", ["macos-arm64", "macos-smoke", "macos-native", "linux-native", "linux-x86_64", "linux-static-js-java"], False),
        ("ci.yml", "scripts/check-web-shaders.mjs", ["macos-native", "linux-static-js-java"], True),
        ("ci.yml", "packages/film/native/film_bridge.c", ["macos-native", "linux-static-js-java"], True),
        ("ci.yml", "packages/view/src/view.pion", ["macos-native", "linux-static-js-java"], False),
        ("ci.yml", "packages/signals/src/signal.pion", ["macos-native", "linux-static-js-java"], False),
        ("ci.yml", "scripts/check-linux-host.sh", ["linux-native"], True),
        ("ci.yml", "scripts/ci-linux-relevant.py", ["linux-native", "linux-static-js-java"], True),
        ("ci.yml", "scripts/ci-linux-pkgs.py", ["linux-x86_64", "linux-static-js-java"], True),
        ("ci.yml", "scripts/ci-linux-mesa-env.sh", ["linux-native", "linux-x86_64"], True),
        ("ci.yml", "scripts/check-linux-host.sh", ["linux-x86_64"], False),
        ("ci.yml", "packages/flex/src/layout.pion", ["linux-native", "linux-static-js-java"], False),
        ("ci.yml", "packages/host/native/win_backdrop.h", ["macos-native", "linux-native"], True),
        ("ci.yml", "packages/host/native/win_backdrop.h", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], False),
        ("ci.yml", "scripts/ci-ccache-stats.sh", ["linux-native"], True),
        ("ci.yml", "scripts/check-linux-update-kill.sh", ["linux-update-kill"], True),
        ("ci.yml", "packages/updater_cli/src/main.pion", ["linux-update-kill"], True),
        ("ci.yml", "packages/updater_sys/pion.toml", ["linux-update-kill"], True),
        ("ci.yml", "packages/host/native/linux_update.h", ["linux-update-kill", "linux-native"], True),
        ("ci.yml", "packages/host/native/gles_render.h", ["linux-update-kill"], False),
        ("ci.yml", "scripts/ci-ccache-stats.sh", ["macos-native", "macos-arm64"], False),
        ("ci.yml", "scripts/check-linux-host.sh", ["macos-arm64", "linux-web-android", "linux-static-js-java"], False),
        ("ci.yml", "scripts/ci-install-linux-deps.sh", ["linux-native", "linux-x86_64", "linux-static-js-java"], True),
        ("ci.yml", "scripts/ci-install-linux-deps.sh", ["macos-arm64", "linux-web-android"], False),
        ("ci.yml", "scripts/ci-bootstrap-pion-linux.sh", ["linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "scripts/ci-bootstrap-pion-linux.sh", ["macos-arm64", "linux-static-js-java"], False),
        ("ci.yml", "scripts/fetch-android-compile-jars.py", ["linux-static-js-java"], True),
        ("ci.yml", "scripts/fetch-android-compile-jars.py", ["macos-arm64", "linux-x86_64", "linux-web-android"], False),
        ("win-shaders.yml", ".github/workflows/win-shaders.yml", all_win_jobs, True),
        ("win-shaders.yml", "packages/host/tools/win_bake_pass1.cpp", ["win-shaders-bake"], True),
        ("win-shaders.yml", "packages/host/tools/win_bake_pass1.cpp", ["win-shaders", "win-host-tests", "win-embed-smoke"], False),
        ("ci.yml", "packages/host/tools/win_bake_pass1.cpp", all_ci_jobs, False),
        ("win-shaders.yml", "packages/host/tools/bake_win_shaders.c", ["win-shaders-bake"], True),
        ("win-shaders.yml", "packages/host/tools/bake_win_shaders.c", ["win-shaders", "win-host-tests", "win-embed-smoke"], False),
        ("ci.yml", "packages/host/tools/bake_win_shaders.c", all_ci_jobs, False),
        ("win-shaders.yml", "packages/host/tools/fetch-webview2.sh", ["win-host-tests", "win-embed-smoke"], True),
        ("win-shaders.yml", "packages/host/tools/fetch-webview2.sh", ["win-shaders-bake", "win-shaders"], False),
        ("win-shaders.yml", "scripts/ci-win-build.ps1", ["win-shaders-bake", "win-shaders", "win-host-tests"], True),
        ("win-shaders.yml", "scripts/ci-win-run.ps1", ["win-shaders-bake", "win-shaders", "win-host-tests"], True),
        ("win-shaders.yml", "scripts/ci-win-build.ps1", ["win-embed-smoke"], False),
        ("win-shaders.yml", "scripts/ci-win-run.ps1", ["win-embed-smoke"], False),
        ("win-shaders.yml", "scripts/ci-win-updater.ps1", ["win-embed-smoke"], True),
        ("win-shaders.yml", "scripts/ci-win-embed.cmd", ["win-embed-smoke"], True),
        ("ci.yml", "packages/host/tools/fetch-webview2.sh", all_ci_jobs, False),
        ("win-shaders.yml", "SCRIPTS/CI-WIN-PE-ENTRY-CHECK.PS1", ["win-host-tests"], True),
        ("win-shaders.yml", "scripts/ci-win-pe-entry-check.ps1", ["win-shaders-bake", "win-shaders", "win-embed-smoke"], False),
        ("win-shaders.yml", "scripts/ci-win-relevant.py", all_win_jobs, True),
        ("win-shaders.yml", "scripts/ci-win-vcvars.py", all_win_jobs, True),
        ("win-shaders.yml", "SCRIPTS/CI-WIN-RELEVANT.PY", all_win_jobs, True),
        ("ci.yml", "packages/host/compat/pion_mb_compat.c", ["macos-arm64", "macos-smoke", "linux-x86_64", "linux-web-android", "linux-static-js-java"], True),
        ("win-shaders.yml", "packages/host/compat/pion_mb_compat.c", all_win_jobs, True),
        ("ci.yml", "packages/host/pion.toml", ["macos-arm64", "macos-smoke", "linux-x86_64", "linux-web-android", "linux-static-js-java"], True),
        ("win-shaders.yml", "packages/host/pion.toml", all_win_jobs, True),
        # Tier 1 high-fan-out 8 core packages (non-test src/** and pion.toml) invalidate the 4 Pion CAS jobs.
        ("ci.yml", "packages/signals/src/signal.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/signals/src/signal.pion", ["linux-static-js-java"], False),
        ("win-shaders.yml", "packages/signals/src/signal.pion", ["win-embed-smoke"], True),
        ("win-shaders.yml", "packages/signals/src/signal.pion", ["win-shaders-bake", "win-shaders"], False),
        ("ci.yml", "packages/collections/src/map.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/dmath/src/vec.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/utf16/src/utf16.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/paint/src/paint.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/flex/src/layout.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("win-shaders.yml", "packages/flex/src/layout.pion", ["win-embed-smoke"], True),
        ("win-shaders.yml", "packages/flex/src/layout.pion", ["win-shaders-bake", "win-shaders"], False),
        ("ci.yml", "packages/hostapi/src/host.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/hostapi/native/wake_bridge.c", ["macos-arm64", "macos-native", "linux-native", "linux-x86_64", "linux-web-android"], True),
        ("win-shaders.yml", "packages/hostapi/native/wake_bridge.c", ["win-embed-smoke"], True),
        ("ci.yml", "packages/view/src/view.pion", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("ci.yml", "packages/view/pion.toml", ["macos-arm64", "linux-x86_64", "linux-web-android"], True),
        ("win-shaders.yml", "packages/view/pion.toml", ["win-embed-smoke"], True),
        ("win-shaders.yml", "packages/view/pion.toml", ["win-shaders-bake", "win-shaders"], False),
        # Test files inside the 8 Tier 1 packages NEVER trigger immediate re-seed.
        ("ci.yml", "packages/signals/src/signal_test.pion", all_ci_jobs, False),
        ("win-shaders.yml", "packages/signals/src/signal_test.pion", all_win_jobs, False),
        ("ci.yml", "packages/view/src/view_wbtest.pion", all_ci_jobs, False),
        ("win-shaders.yml", "packages/view/src/view_wbtest.pion", all_win_jobs, False),
        ("ci.yml", "packages/flex/src/tests/layout_helper.pion", all_ci_jobs, False),
        ("ci.yml", "packages/paint/tests/paint_test.pion", all_ci_jobs, False),
        # macos-native and linux-native invalidate on their respective packages/host/tests/** files.
        ("ci.yml", "packages/host/tests/apple_render_atlas_test.m", ["macos-native"], True),
        ("ci.yml", "packages/host/tests/apple_render_atlas_test.m", [j for j in all_ci_jobs if j != "macos-native"], False),
        ("win-shaders.yml", "packages/host/tests/apple_render_atlas_test.m", all_win_jobs, False),
        ("ci.yml", "packages/host/tests/hotkey_and_single_instance_test.c", ["macos-native", "linux-native"], True),
        ("ci.yml", "packages/host/tests/hotkey_and_single_instance_test.c", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], False),
        ("ci.yml", "packages/host/tests/linux_idle_test.c", ["linux-native"], True),
        ("ci.yml", "packages/host/tests/linux_idle_test.c", ["macos-native", "macos-arm64", "linux-x86_64"], False),
        ("ci.yml", "packages/host/tests/android_host_test.c", ["macos-native"], False),
        ("ci.yml", "packages/host/tests/android_host_test.c", ["linux-static-js-java"], True),
        ("ci.yml", "packages/host/tests/egl_age_test.c", ["linux-static-js-java"], True),
        ("ci.yml", "packages/host/tests/README.md", all_ci_jobs, False),
        ("ci.yml", "packages/host/tests/win_render_test.cpp", all_ci_jobs, False),
        ("win-shaders.yml", "packages/host/tests/win_render_test.cpp", all_win_jobs, False),
        ("ci.yml", "packages/host/tests/gles_render_test.c", ["linux-native"], True),
        ("ci.yml", "packages/host/tests/gles_render_test.c", ["macos-native", "linux-x86_64", "linux-web-android", "linux-static-js-java"], False),
        ("ci.yml", "packages/film/tests/win_film_bridge_test.c", [j for j in all_ci_jobs if j != "linux-static-js-java"], False),
        ("ci.yml", "packages/film/tests/win_film_bridge_test.c", ["linux-static-js-java"], True),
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
        ("win-shaders.yml", "packages/host/native/win_render.cpp", ["win-shaders-bake", "win-host-tests"], False),
        ("win-shaders.yml", "packages/host/native/win_d3d_core.h", ["win-shaders-bake", "win-shaders", "win-embed-smoke"], True),
        ("win-shaders.yml", "packages/host/native/win_d3d_core.h", ["win-host-tests"], False),
        ("win-shaders.yml", "packages/host/native/win_d3d_passes.h", ["win-shaders", "win-embed-smoke"], True),
        ("win-shaders.yml", "packages/host/native/win_d3d_passes.h", ["win-shaders-bake", "win-host-tests"], False),
        ("win-shaders.yml", "packages/host/native/win_shaders_baked.h", ["win-shaders-bake", "win-shaders", "win-embed-smoke"], True),
        ("win-shaders.yml", "packages/host/native/win_shaders_baked.h", ["win-host-tests"], False),
        ("ci.yml", "packages/host/native/win_app.c", all_ci_jobs, False),
        ("ci.yml", "packages/host/native/win_render.h", all_ci_jobs, False),
        ("ci.yml", "packages/host/native/corner_sl.h", ["linux-static-js-java"], True),
        ("ci.yml", "android/app/src/main/java/dev/invar/Streams.java", ["linux-static-js-java"], True),
        ("ci.yml", "packages/host/native/linux_render.c", ["linux-static-js-java"], True),
        ("ci.yml", "packages/host/native/gles_render.h", ["linux-native", "linux-x86_64", "linux-web-android", "linux-static-js-java"], True),
        ("ci.yml", "packages/host/native/gles_render.h", ["macos-arm64"], False),
        ("win-shaders.yml", "packages/host/native/gles_render.h", all_win_jobs, False),
        ("ci.yml", "packages/host/native/egl_age.h", ["linux-native", "linux-x86_64", "linux-web-android", "macos-arm64", "macos-native", "linux-static-js-java"], True),
        ("win-shaders.yml", "packages/host/native/egl_age.h", all_win_jobs, False),
        ("ci.yml", "packages/host/native/linux_app.c", ["linux-native", "linux-x86_64"], True),
        ("ci.yml", "packages/host/native/linux_app.c", ["macos-arm64", "linux-web-android", "linux-static-js-java"], False),
        ("win-shaders.yml", "packages/host/native/linux_app.c", all_win_jobs, False),
        ("ci.yml", "packages/host/native/android_host.c", ["linux-web-android", "linux-static-js-java"], True),
        ("ci.yml", "packages/host/native/android_host.c", ["macos-arm64", "linux-x86_64"], False),
        ("win-shaders.yml", "packages/host/native/android_host.c", all_win_jobs, False),
        ("ci.yml", "packages/host/native/web_bridge.c", ["linux-web-android", "linux-static-js-java"], True),
        ("ci.yml", "packages/host/native/web_bridge.c", ["macos-arm64", "linux-x86_64"], False),
        ("win-shaders.yml", "packages/host/native/web_bridge.c", all_win_jobs, False),
        # Cross-platform shared native headers/shaders fail open to all native jobs.
        ("ci.yml", "packages/host/native/bands.h", ["macos-arm64", "linux-x86_64", "linux-web-android", "linux-static-js-java"], True),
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
        ("ci.yml", "packages/film/src/film.pion", [j for j in all_ci_jobs if j != "linux-static-js-java"], False),
        ("ci.yml", "packages/film/src/film.pion", ["linux-static-js-java"], True),
        ("win-shaders.yml", "packages/film/native/film_bridge.c", all_win_jobs, False),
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
        ("ci.yml", "packages/lg_web/src/main.pion", [j for j in all_ci_jobs if j != "linux-static-js-java"], False),
        ("ci.yml", "packages/lg_web/src/main.pion", ["linux-static-js-java"], True),
        ("ci.yml", "packages/host_web/src/host.pion", [j for j in all_ci_jobs if j != "linux-static-js-java"], False),
        ("ci.yml", "packages/host_web/src/host.pion", ["linux-static-js-java"], True),
        ("ci.yml", "packages/lg_pages/src/recipes.pion", all_ci_jobs, False),
        ("ci.yml", "website/src/main.pion", all_ci_jobs, False),
        ("ci.yml", "web/host.js", ["macos-native", "linux-static-js-java"], True),
        ("ci.yml", "web/host.js", ["macos-arm64", "linux-x86_64", "linux-web-android"], False),
        ("ci.yml", "web/pion_host_bridge.mjs", ["linux-static-js-java"], True),
        ("ci.yml", "web/pion_host_bridge.mjs", ["macos-native", "macos-arm64", "linux-x86_64", "linux-web-android"], False),
        ("ci.yml", "web/pion_wasm_rt_web.mjs", ["linux-static-js-java"], True),
        ("ci.yml", "web/pion_wasm_rt_web.mjs", ["macos-native", "macos-arm64", "linux-x86_64", "linux-web-android"], False),
        ("ci.yml", "web/pion_wasm_rt_web.min.mjs", ["linux-static-js-java"], True),
        ("ci.yml", "web/pion_wasm_rt_web.min.mjs", ["macos-native", "macos-arm64", "linux-x86_64", "linux-web-android"], False),
        ("ci.yml", "web/new_shader_helper.js", ["macos-native", "linux-static-js-java"], True),
        ("ci.yml", "web/new_shader_helper.js", ["macos-arm64", "linux-x86_64", "linux-web-android"], False),
        ("ci.yml", "packages/host_gpu3d/pion.toml", ["macos-native"], True),
        ("ci.yml", "packages/codec/src/json.pion", all_ci_jobs, False),
        ("ci.yml", "packages/shader_source/src/shader_source.pion", [j for j in all_ci_jobs if j != "linux-static-js-java"], False),
        ("ci.yml", "packages/shader_source/src/shader_source.pion", ["linux-static-js-java"], True),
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
            jobs=["win-shaders-bake", "win-shaders", "win-host-tests", "win-embed-smoke"],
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
        {"win-shaders-bake": True, "win-shaders": True, "win-host-tests": True, "win-embed-smoke": True},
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

    # 10. Pure native jobs (macos-native, linux-native in ci.yml) reuse fresh full-coverage main baseline
    # when no native inputs changed since that baseline.
    base_sha = "4" * 40
    base_sha_older = "5" * 40

    def native_main_run(rid: int, sha: object = base_sha, ts: str = iso_recent) -> dict:
        return {
            "id": rid,
            "event": "push",
            "head_branch": "main",
            "status": "completed",
            "conclusion": "success",
            "created_at": ts,
            "updated_at": ts,
            "head_sha": sha,
        }

    def native_main_job(
        name: str,
        *,
        conclusion: str = "success",
        completed_at: str | None = iso_recent,
        with_full_step: bool = True,
        step_conclusion: str = "success",
        update_kill_conclusion: object = ...,
    ) -> dict:
        j: dict = {"name": name, "status": "completed", "conclusion": conclusion}
        if completed_at is not None:
            j["completed_at"] = completed_at
        if with_full_step:
            uk = step_conclusion if update_kill_conclusion is ... else update_kill_conclusion
            j["steps"] = full_steps(name, step_conclusion, update_kill_conclusion=uk)  # type: ignore[arg-type]
        return j

    linux_jobs = sorted(LINUX_BASELINE_JOBS)
    native = "packages/host/native/"
    android = native + "android_host.c"
    android_host = [{"filename": "android/app/src/main/java/dev/invar/MainActivity.java"},
                    {"filename": "scripts/check-android-host.sh"}]
    for name, files, want, result, completed in (
        ("android", [{"filename": android}], False, "success", iso_recent),
        ("android-host", android_host, False, "success", iso_recent),
        ("android-shared", [*android_host, {"filename": "packages/host/tests/win_v19_portable_hlsl.h"}],
         True, "success", iso_recent),
        ("apple", [{"filename": native + "mac_app.m"}], False, "success", iso_recent),
        ("windows", [{"filename": native + "win_app.c"}], False, "success", iso_recent),
        ("rename", [{"filename": android, "previous_filename": native + "linux_app.c"}], True, "success", iso_recent),
        ("missing-old", [{"filename": android, "status": "renamed"}], True, "success", iso_recent),
        ("incomplete", [{"filename": android}], True, "success", iso_recent),
        ("diverged", [{"filename": android}], True, "success", iso_recent),
        ("empty", [], True, "success", iso_recent),
        ("truncated", [{"filename": android}] * 300, True, "success", iso_recent),
        ("failure", [{"filename": android}], True, "failure", iso_recent),
        ("stale", [{"filename": android}], True, "success", iso_stale),
        *((path, [{"filename": path}], True, "success", iso_recent) for path in (
            native + "web_audio_hook.h", native + "linux_app.c", native + "win_shaders_baked.h",
            native + "win_render.cpp", "packages/host/tests/win_v19_portable_hlsl.h",
            "packages/ui/src/native.pion", "README.md", "website/index.html")),
    ):
        payload = {"status": "ahead", "total_commits": 1, "commits": [{}], "files": files}
        if name == "incomplete":
            payload["commits"] = []
        if name == "diverged":
            payload["status"] = "diverged"
        got = evaluate_reuse(
            repo=repo, workflow="ci.yml", before=before, head=head, head_tree="b" * 40,
            jobs=linux_jobs, now_epoch=now, fetcher=make_mock(
                main_runs={"workflow_runs": [native_main_run(504), native_main_run(503), native_main_run(502)]},
                main_jobs_by_id={
                    504: {"jobs": [native_main_job(j, conclusion="skipped") for j in linux_jobs]},
                    503: {"jobs": [native_main_job(j, conclusion=result, completed_at=completed) for j in linux_jobs]},
                    502: {"jobs": [native_main_job(j) for j in linux_jobs]},
                }, compare_by_base={base_sha: payload}))
        expect("linux-baseline-" + name, got,
               {"linux-x86_64": want, "linux-web-android": want or name in ("windows", "android-host")})

    for name, path, want_x64, want_wa in (
        ("win-shaders-yml", ".github/workflows/win-shaders.yml", False, True),
        ("macos-ready-yml", ".github/workflows/macos-ready.yml", False, True),
        ("ci-win-relevant", "scripts/ci-win-relevant.py", False, False),
        ("ci-win-build", "scripts/ci-win-build.ps1", False, False),
        ("ci-win-embed", "scripts/ci-win-embed.cmd", False, False),
        ("ci-win-live-launch", "scripts/ci-win-live-launch.cs", False, False),
        ("ci-macos-relevant", "scripts/ci-macos-relevant.py", False, False),
        ("test-ios-edit-menu", "scripts/test-ios-edit-menu.sh", False, False),
        ("bake-win-shaders", "packages/host/tools/bake_win_shaders.c", False, False),
        ("fetch-webview2", "packages/host/tools/fetch-webview2.sh", False, False),
        ("check-ios-host", "scripts/check-ios-host.sh", False, True),
        ("check-android-host", "scripts/check-android-host.sh", False, True),
        ("android-jars", "scripts/fetch-android-compile-jars.py", False, True),
        ("android-jars-test", "scripts/test-fetch-android-compile-jars.sh", False, True),
        ("android-java", "android/url/auth/StartedWithTest.java", False, True),
        ("android-manifest", "android/app/src/main/AndroidManifest.xml", False, True),
        ("android-native", "android/drive-e2e/src/android_drive_app.c", False, True),
        ("android-doc", "android/jzlib/README.md", False, True),
        ("android-pion", "android/app/src/main.pion", True, True),
        ("android-toml", "android/app/pion.toml", True, True),
        ("android-lock", "android/pion.lock", True, True),
        ("android-rev", "android/.pion-rev", True, True),
        ("android-header", "android/app/shared.h", True, True),
        ("apple-test", "packages/host/tests/apple_idle_test.m", False, True),
        ("mac-test", "packages/host/tests/mac_updater_test.m", False, True),
        ("ios-test", "packages/host/tests/ios_ime_test.m", False, True),
        ("win-test", "packages/host/tests/win_gpu3d_test.cpp", False, True),
        ("win-c-test", "packages/host/tests/win_altgr_test.c", True, True),
        ("ci-macos-pkgs", "scripts/ci-macos-pkgs.py", True, True),
        ("ci-win-pion-guard", "scripts/ci-win-foo.pion", True, True),
        ("ci-win-toml-guard", "scripts/ci-win-foo.toml", True, True),
        ("ci-win-lock-guard", "scripts/ci-win-foo.lock", True, True),
        ("ci-win-nested-guard", "scripts/ci-win-sub/foo.py", True, True),
        ("tools-toml-guard", "packages/host/tools/pion.toml", True, True),
        ("win-header-guard", "packages/host/tools/win_shared.h", True, True),
    ):
        got = evaluate_reuse(
            repo=repo, workflow="ci.yml", before=before, head=head, head_tree="b" * 40,
            jobs=linux_jobs, now_epoch=now, fetcher=make_mock(
                main_runs={"workflow_runs": [native_main_run(503)]},
                main_jobs_by_id={503: {"jobs": [native_main_job(j) for j in linux_jobs]}},
                compare_by_base={base_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": path}]}}))
        expect("linux-baseline-" + name, got, {"linux-x86_64": want_x64, "linux-web-android": want_wa})
    for path in (".github/workflows/win-shaders.yml", ".github/workflows/macos-ready.yml"):
        if path_invalidates_job("linux-x86_64", "ci.yml", path):
            errors.append(f"wrong JOB_INVALIDATE linux-x86_64 scope for {path}")
        if not path_invalidates_job("linux-web-android", "ci.yml", path):
            errors.append(f"wrong JOB_INVALIDATE linux-web-android scope for {path}")

    # 10a. Rebase merge (no PR tree match) + zero native changes since fresh full-coverage main baseline
    # => macos-native=False, linux-native=False, non-native jobs stay True; compare is deduplicated.
    dedup_calls: list[str] = []
    expect(
        "native-rebase-no-pr-match-unchanged",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree="b" * 40,  # does not match PR tree
            jobs=["macos-arm64", "macos-smoke", "macos-native", "linux-native", "linux-x86_64"],
            fetcher=make_mock(
                main_runs={"workflow_runs": [native_main_run(501, base_sha)]},
                main_jobs_by_id={
                    501: {
                        "jobs": [
                            native_main_job("macos-native"),
                            native_main_job("linux-native"),
                            native_main_job("macos-arm64", with_full_step=False),
                            native_main_job("linux-x86_64", with_full_step=False),
                        ]
                    }
                },
                compare_by_base={
                    base_sha: {"status": "ahead", "files": [{"filename": "packages/ui/src/view_host.pion"}]}
                },
                calls_out=dedup_calls,
            ),
            now_epoch=now,
        ),
        {
            "macos-arm64": True,
            "macos-smoke": True,
            "macos-native": False,
            "linux-native": False,
            "linux-x86_64": True,
        },
    )
    compare_calls = [c for c in dedup_calls if f"compare/{base_sha}..." in c]
    if len(compare_calls) != 1:
        errors.append(f"native-compare-dedup: expected 1 compare call for {base_sha[:12]}, got {len(compare_calls)}")

    # 10b. Exact PR tree match, but PR skipped/partially ran native jobs + fresh full-coverage main baseline
    # with zero native changes => macos-native=False, linux-native=False (while non-native jobs reuse PR).
    expect(
        "native-pr-skipped-or-partial-main-unchanged",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "macos-native", "linux-x86_64", "linux-native"],
            fetcher=make_mock(
                pr_jobs={
                    "jobs": [
                        make_gate_job("ci.yml"),
                        {"name": "macos-arm64", "status": "completed", "conclusion": "success", "completed_at": iso_recent},
                        {"name": "macos-native", "status": "completed", "conclusion": "skipped", "completed_at": iso_recent},
                        {"name": "linux-x86_64", "status": "completed", "conclusion": "success", "completed_at": iso_recent},
                        {
                            "name": "linux-native",
                            "status": "completed",
                            "conclusion": "success",
                            "completed_at": iso_recent,
                            "steps": full_steps("linux-native", "skipped"),
                        },
                    ]
                },
                main_runs={"workflow_runs": [native_main_run(502, base_sha)]},
                main_jobs_by_id={
                    502: {
                        "jobs": [
                            native_main_job("macos-arm64", with_full_step=False),
                            native_main_job("macos-native"),
                            native_main_job("linux-x86_64", with_full_step=False),
                            native_main_job("linux-native"),
                        ]
                    }
                },
                compare_by_base={
                    base_sha: {"status": "ahead", "files": [{"filename": "packages/lg/src/button.pion"}]}
                },
            ),
            now_epoch=now,
        ),
        {"macos-arm64": False, "macos-native": False, "linux-x86_64": False, "linux-native": False},
    )

    # 10c. Diff since green main baseline touches platform-specific native paths (including previous_filename)
    # => affected platform runs (True), unaffected platform skips (False).
    for label, files, want_mac, want_linux in (
        ("native-diff-apple-test", [{"filename": "packages/host/tests/apple_idle_test.m"}], True, False),
        ("native-diff-gles-test", [{"filename": "packages/host/tests/gles_render_test.c"}], False, True),
        ("native-diff-web-host", [{"filename": "web/host.js"}], True, False),
        ("native-diff-check-linux", [{"filename": "scripts/check-linux-host.sh"}], False, True),
        (
            "native-diff-rename-prev-mac",
            [{"filename": "docs/moved.txt", "previous_filename": "packages/host/tests/apple_spin_test.m"}],
            True,
            False,
        ),
        (
            "native-diff-rename-prev-linux",
            [{"filename": "docs/moved.txt", "previous_filename": "scripts/check-linux-host.sh"}],
            False,
            True,
        ),
        ("native-diff-shared-win-hdr", [{"filename": "packages/host/native/win_backdrop.h"}], True, True),
        ("native-diff-web-bridge", [{"filename": "web/pion_host_bridge.mjs"}], False, False),
        ("native-diff-web-rt", [{"filename": "web/pion_wasm_rt_web.mjs"}], False, False),
        ("native-diff-web-rt-min", [{"filename": "web/pion_wasm_rt_web.min.mjs"}], False, False),
        ("native-diff-web-unknown", [{"filename": "web/new_shader_helper.js"}], True, False),
        ("native-diff-identical", [], False, False),
    ):
        status = "identical" if not files else "ahead"
        cmp_body: dict = {"status": status, "files": files}
        if status == "identical":
            cmp_body["total_commits"] = 0
            cmp_body["commits"] = []
        expect(
            label,
            evaluate_reuse(
                repo=repo,
                workflow="ci.yml",
                before=before,
                head=head,
                head_tree="b" * 40,
                jobs=["macos-native", "linux-native"],
                fetcher=make_mock(
                    main_runs={"workflow_runs": [native_main_run(503, base_sha)]},
                    main_jobs_by_id={
                        503: {"jobs": [native_main_job("macos-native"), native_main_job("linux-native")]}
                    },
                    compare_by_base={base_sha: cmp_body},
                ),
                now_epoch=now,
            ),
            {"macos-native": want_mac, "linux-native": want_linux},
        )
    # Malformed identical compares without web marker must also fail open via extract_compare_paths.
    for bad_label, bad_cmp in (
        ("nonempty-commits", {"status": "identical", "total_commits": 0, "commits": [{}], "files": []}),
        ("missing-commits", {"status": "identical", "total_commits": 0, "files": []}),
        ("nonzero-total-commits", {"status": "identical", "total_commits": 1, "commits": [], "files": []}),
        ("bool-total-commits", {"status": "identical", "total_commits": False, "commits": [], "files": []}),
        ("nonempty-files", {"status": "identical", "total_commits": 0, "commits": [], "files": [{"filename": "README.md"}]}),
        ("truncated-true", {"status": "identical", "truncated": True, "total_commits": 0, "commits": [], "files": []}),
    ):
        expect(
            f"native-diff-identical-bad-{bad_label}",
            evaluate_reuse(
                repo=repo,
                workflow="ci.yml",
                before=before,
                head=head,
                head_tree="b" * 40,
                jobs=["macos-native", "linux-native"],
                fetcher=make_mock(
                    main_runs={"workflow_runs": [native_main_run(503, base_sha)]},
                    main_jobs_by_id={
                        503: {"jobs": [native_main_job("macos-native"), native_main_job("linux-native")]}
                    },
                    compare_by_base={base_sha: bad_cmp},
                ),
                now_epoch=now,
            ),
            {"macos-native": True, "linux-native": True},
        )

    # 10d. Multiple skipped push:main runs in between are traversed up to MAX_NATIVE_MAIN_RUNS_TO_INSPECT (12).
    runs_12 = [native_main_run(600 + i, base_sha if i == 11 else base_sha_older) for i in range(12)]
    jobs_12 = {
        600 + i: {
            "jobs": [
                native_main_job("macos-native", conclusion="success" if i == 11 else "skipped"),
                native_main_job("linux-native", conclusion="success" if i == 5 else "skipped"),
            ]
        }
        for i in range(12)
    }
    expect(
        "native-traverse-skipped-within-12",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree="b" * 40,
            jobs=["macos-native", "linux-native"],
            fetcher=make_mock(
                main_runs={"workflow_runs": runs_12},
                main_jobs_by_id=jobs_12,
                compare_by_base={
                    base_sha: {"status": "ahead", "files": [{"filename": "packages/ui/src/a.pion"}]},
                    base_sha_older: {"status": "ahead", "files": [{"filename": "packages/ui/src/a.pion"}]},
                },
            ),
            now_epoch=now,
        ),
        {"macos-native": False, "linux-native": False},
    )
    runs_13 = [native_main_run(620 + i, base_sha) for i in range(13)]
    jobs_13 = {
        620 + i: {"jobs": [native_main_job("macos-native", conclusion="success" if i == 12 else "skipped")]}
        for i in range(13)
    }
    expect(
        "native-traverse-bounded-to-12",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree="b" * 40,
            jobs=["macos-native"],
            fetcher=make_mock(
                main_runs={"workflow_runs": runs_13},
                main_jobs_by_id=jobs_13,
                compare_by_base={base_sha: {"status": "ahead", "files": [{"filename": "README.md"}]}},
            ),
            now_epoch=now,
        ),
        {"macos-native": True},
    )

    # 10e. Fail-open conditions on main baseline: latest non-skipped failed (must NOT look past it to older green),
    # missing full-coverage step, stale (>2h) or missing completed_at, invalid head_sha, compare error / >=300 / diverged.
    for label, mock_kwargs in (
        (
            "native-latest-non-skipped-failed",
            {
                "main_runs": {"workflow_runs": [native_main_run(701, base_sha), native_main_run(702, base_sha_older)]},
                "main_jobs_by_id": {
                    701: {"jobs": [native_main_job("macos-native", conclusion="failure")]},
                    702: {"jobs": [native_main_job("macos-native", conclusion="success")]},
                },
            },
        ),
        (
            "native-missing-full-coverage-step",
            {
                "main_runs": {"workflow_runs": [native_main_run(703, base_sha), native_main_run(704, base_sha_older)]},
                "main_jobs_by_id": {
                    703: {"jobs": [native_main_job("macos-native", with_full_step=False)]},
                    704: {"jobs": [native_main_job("macos-native", with_full_step=True)]},
                },
            },
        ),
        (
            "native-full-coverage-step-skipped",
            {
                "main_runs": {"workflow_runs": [native_main_run(705, base_sha)]},
                "main_jobs_by_id": {705: {"jobs": [native_main_job("macos-native", step_conclusion="skipped")]}},
            },
        ),
        (
            "native-stale-run-over-2h",
            {
                "main_runs": {"workflow_runs": [native_main_run(706, base_sha, ts=iso_stale)]},
                "main_jobs_by_id": {706: {"jobs": [native_main_job("macos-native", completed_at=iso_stale)]}},
            },
        ),
        (
            "native-stale-job-completed-at",
            {
                "main_runs": {"workflow_runs": [native_main_run(707, base_sha, ts=iso_recent)]},
                "main_jobs_by_id": {707: {"jobs": [native_main_job("macos-native", completed_at=iso_stale)]}},
            },
        ),
        (
            "native-missing-completed-at",
            {
                "main_runs": {"workflow_runs": [native_main_run(708, base_sha)]},
                "main_jobs_by_id": {708: {"jobs": [native_main_job("macos-native", completed_at=None)]}},
            },
        ),
        (
            "native-invalid-head-sha",
            {
                "main_runs": {"workflow_runs": [native_main_run(709, "not-a-sha")]},
                "main_jobs_by_id": {709: {"jobs": [native_main_job("macos-native")]}},
            },
        ),
        (
            "native-compare-api-error",
            {
                "main_runs": {"workflow_runs": [native_main_run(710, base_sha)]},
                "main_jobs_by_id": {710: {"jobs": [native_main_job("macos-native")]}},
                "fail_on": f"compare/{base_sha}",
            },
        ),
        (
            "native-compare-300-files",
            {
                "main_runs": {"workflow_runs": [native_main_run(711, base_sha)]},
                "main_jobs_by_id": {711: {"jobs": [native_main_job("macos-native")]}},
                "compare_by_base": {
                    base_sha: {"status": "ahead", "files": [{"filename": f"docs/f{i}.md"} for i in range(300)]}
                },
            },
        ),
        (
            "native-compare-diverged",
            {
                "main_runs": {"workflow_runs": [native_main_run(712, base_sha)]},
                "main_jobs_by_id": {712: {"jobs": [native_main_job("macos-native")]}},
                "compare_by_base": {base_sha: {"status": "diverged", "files": [{"filename": "README.md"}]}},
            },
        ),
    ):
        expect(
            label,
            evaluate_reuse(
                repo=repo,
                workflow="ci.yml",
                before=before,
                head=head,
                head_tree="b" * 40,
                jobs=["macos-native"],
                fetcher=make_mock(**mock_kwargs),
                now_epoch=now,
            ),
            {"macos-native": True},
        )

    # 10f. linux-static-js-java Path B unchanged-input main baseline reuse:
    # pure .pion diff skips; touching any wire/web-js/android-java/self-test input reruns;
    # stale (>2h) or partial baseline reruns; skipped runs in between are traversed.
    expect(
        "static-unchanged-pion-skips",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree="b" * 40,
            jobs=["linux-static-js-java"],
            fetcher=make_mock(
                main_runs={"workflow_runs": [native_main_run(801, base_sha)]},
                main_jobs_by_id={801: {"jobs": [native_main_job("linux-static-js-java")]}},
                compare_by_base={
                    base_sha: {"status": "ahead", "files": [{"filename": "packages/ui/src/app.pion"}]}
                },
            ),
            now_epoch=now,
        ),
        {"linux-static-js-java": False},
    )
    for label, touched in (
        ("static-diff-web-host", "web/host.js"),
        ("static-diff-android-java", "android/app/src/main/java/dev/invar/FramePacer.java"),
        ("static-diff-wire", "packages/host/wire/iv_wire.c"),
        ("static-diff-invar-ext", "packages/hostapi/src/invar_ext.pion"),
        ("static-diff-bridge-native", "packages/hostapi/src/bridge_native.pion"),
        ("static-diff-bridge-wasm", "packages/hostapi/src/bridge_wasm.pion"),
        ("static-diff-test-mjs", "scripts/test-foo.mjs"),
        ("static-diff-wasm-delta", "scripts/wasm-delta.mjs"),
        ("static-diff-host-native-pion", "packages/host/src/host_native.pion"),
        ("static-diff-ci-linux-pkgs", "scripts/ci-linux-pkgs.py"),
    ):
        expect(
            label,
            evaluate_reuse(
                repo=repo,
                workflow="ci.yml",
                before=before,
                head=head,
                head_tree="b" * 40,
                jobs=["linux-static-js-java"],
                fetcher=make_mock(
                    main_runs={"workflow_runs": [native_main_run(802, base_sha)]},
                    main_jobs_by_id={802: {"jobs": [native_main_job("linux-static-js-java")]}},
                    compare_by_base={base_sha: {"status": "ahead", "files": [{"filename": touched}]}},
                ),
                now_epoch=now,
            ),
            {"linux-static-js-java": True},
        )
    expect(
        "static-stale-baseline-reruns",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree="b" * 40,
            jobs=["linux-static-js-java"],
            fetcher=make_mock(
                main_runs={"workflow_runs": [native_main_run(803, base_sha, ts=iso_stale)]},
                main_jobs_by_id={
                    803: {"jobs": [native_main_job("linux-static-js-java", completed_at=iso_stale)]}
                },
                compare_by_base={
                    base_sha: {"status": "ahead", "files": [{"filename": "packages/ui/src/app.pion"}]}
                },
            ),
            now_epoch=now,
        ),
        {"linux-static-js-java": True},
    )
    expect(
        "static-missing-full-coverage-reruns",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree="b" * 40,
            jobs=["linux-static-js-java"],
            fetcher=make_mock(
                main_runs={"workflow_runs": [native_main_run(804, base_sha)]},
                main_jobs_by_id={
                    804: {"jobs": [native_main_job("linux-static-js-java", with_full_step=False)]}
                },
                compare_by_base={
                    base_sha: {"status": "ahead", "files": [{"filename": "packages/ui/src/app.pion"}]}
                },
            ),
            now_epoch=now,
        ),
        {"linux-static-js-java": True},
    )
    expect(
        "static-traverse-skipped-finds-fresh-baseline",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree="b" * 40,
            jobs=["linux-static-js-java"],
            fetcher=make_mock(
                main_runs={
                    "workflow_runs": [
                        native_main_run(805, base_sha_older),
                        native_main_run(806, base_sha_older),
                        native_main_run(807, base_sha),
                    ]
                },
                main_jobs_by_id={
                    805: {"jobs": [native_main_job("linux-static-js-java", conclusion="skipped")]},
                    806: {"jobs": [native_main_job("linux-static-js-java", conclusion="skipped")]},
                    807: {"jobs": [native_main_job("linux-static-js-java", conclusion="success")]},
                },
                compare_by_base={
                    base_sha: {"status": "ahead", "files": [{"filename": "packages/ui/src/app.pion"}]}
                },
            ),
            now_epoch=now,
        ),
        {"linux-static-js-java": False},
    )

    # Both new paths must use the newest actual execution and a complete forward diff.
    def mac_baseline(path: str, *, partial=False, previous=None, conclusion="success",
                     full=True, ts=iso_recent, diff=None, step3=None, fail_on=None):
        names = ["macos-smoke"] if partial else ["macos-arm64", "macos-smoke"]
        entry = {"filename": path}
        if previous is not None:
            entry.update(status="renamed", previous_filename=previous)
        compare = {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [entry]}
        return evaluate_reuse(
            repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree if partial else "b" * 40,
            jobs=names, now_epoch=now,
            fetcher=make_mock(
                pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
                compare={**compare, **(step3 or {})},
                main_runs={"workflow_runs": [native_main_run(901), native_main_run(902, ts=ts),
                                             native_main_run(903, base_sha_older, ts=ts)]},
                main_jobs_by_id={
                    901: {"jobs": [native_main_job(j, conclusion="skipped") for j in names]},
                    902: {"jobs": [native_main_job(j, conclusion=conclusion, with_full_step=full,
                                                  completed_at=ts) for j in names]},
                    903: {"jobs": [native_main_job(j) for j in names]},
                },
                compare_by_base={base_sha: {**compare, **(diff or {})}}, fail_on=fail_on,
            ),
        )

    for path in ("packages/UI/src/x.pion", "packages/Host_remote/src/a.pion", "Pion.lock",
                 "./.github/workflows/CI.yml", r"packages\Host\native\WIN_BACKDROP.H"):
        if not path_invalidates_host_remote("ci.yml", path):
            errors.append(f"case-insensitive host_remote input missed: {path}")

    ui_test = "packages/ui/tests/foo_test.pion"
    for path in (ui_test, "packages/host/native/gles_render.h", "packages/ui/src/journal_test.pion"):
        got = mac_baseline(path, partial=True)
        expect(path, got, {"macos-smoke": False})
        if not all(key in got["macos-smoke"].reason for key in ("101", "902", base_sha[:12])):
            errors.append(f"missing partial smoke provenance: {got}")
    for path in ("packages/ui/src/journal.pion", "packages/ui/pion.toml", "packages/host_remote/tests/check.sh",
                 "packages/host/native/apple_render.m", "packages/host/native/egl_context.c",
                 "packages/host/remote/iv_mac.m", "packages/host/wire/iv_wire.h", "packages/host/compat/moonbit.h",
                 "packages/host/native/win_backdrop.h", "pion.lock", "scripts/ci-macos-relevant.py"):
        expect(path, mac_baseline(path, partial=True), {"macos-smoke": True})
    expect("partial step 3", mac_baseline(ui_test, partial=True, step3={"files": [{"filename": "pion.lock"}]}),
           {"macos-smoke": True})

    android = "android/src/App.java"
    for path in (android, "packages/host/native/gles_extra.h", "packages/host/native/win_app.c",
                 "packages/host/tests/android_sp_present_test.c", "packages/host/tests/linux_idle_test.c",
                 ".github/workflows/win-shaders.yml", "scripts/check-android-host.sh"):
        expect(path, mac_baseline(path), {"macos-arm64": False, "macos-smoke": False})
    for path in ("unknown", "pion.lock", ".github/workflows/ci.yml", "packages/host/native/egl_context.c",
                 ui_test, "packages/ui/src/journal.pion", "docs/new.md", *MACOS_SHARED_INPUTS,
                 *(f"packages/host/native/{p}" for p in NATIVE_SHARED_FILES | NATIVE_TEST_WIN_HEADERS)):
        expect(path, mac_baseline(path), {"macos-arm64": True, "macos-smoke": True})
    expect("partial main", mac_baseline(android, full=False), {"macos-arm64": False, "macos-smoke": True})
    for partial in (True, False):
        for kwargs in (
            {"conclusion": "failure"}, {"ts": iso_stale}, {"previous": "packages/host/native/mac_app.m"},
            {"previous": ""}, {"fail_on": f"compare/{base_sha}"}, {"diff": {"files": []}},
            {"diff": {"status": "diverged"}}, {"diff": {"total_commits": 2}},
            {"diff": {"total_commits": 250, "commits": [{}] * 250}},
            {"diff": {"files": [{"filename": android}] * 300}},
        ):
            got = mac_baseline(ui_test if partial else android, partial=partial, **kwargs)
            expect(f"mac baseline partial={partial} {str(kwargs)[:60]}", got, {j: True for j in got})

    readme = "packages/host_remote/README.md"
    shared = "packages/host/remote/iv_gpu.h"
    for path in (*WINDOWS_TESTS, WINDOWS_DEVICE, readme):
        other = path.replace("/iv_", "/nested/iv_")
        if is_strictly_non_macos_path(path) != (path != readme) or is_strictly_non_macos_path(other):
            errors.append(f"wrong macOS platform scope for {path}")
        if path in WINDOWS_TESTS:
            for job in ("macos-native", "linux-native"):
                if path_invalidates_job(job, "ci.yml", path) or not path_invalidates_job(job, "ci.yml", other):
                    errors.append(f"wrong {job} scope for {path}")
        expect(path, mac_baseline(path, partial=True), {"macos-smoke": False})
    for path in (shared, WINDOWS_DEVICE.replace("/iv_", "/nested/iv_"), "packages/host_remote/other.md"):
        for pair in ((path, readme), (readme, path)):
            expect(str(pair), mac_baseline(pair[0], previous=pair[1], partial=True), {"macos-smoke": True})

    # HEAD's PR ran everything except host_remote. The parent push skipped smoke;
    # an older full push predates a shared header change.
    smoke = "macos-smoke"
    parent_tree, parent_pr = "b" * 40, "6" * 40
    future = datetime.fromtimestamp(now + 1, tz=timezone.utc).isoformat()

    def check_parent(case, want_run=True):
        def evidence(rid, sha, tree_id, base, marker):
            run = dict(
                id=rid, event="pull_request", status="completed", conclusion="success",
                created_at=iso_recent, run_attempt=2, head_sha=sha,
                head_commit=dict(tree_id=tree_id), head_repository=dict(full_name=repo),
                pull_requests=[dict(
                    number=rid,
                    url=f"https://api.github.com/repos/{repo}/pulls/{rid}",
                    base=dict(ref="main", repo=dict(url=f"https://api.github.com/repos/{repo}")),
                    head=dict(sha=sha, repo=dict(url=f"https://api.github.com/repos/{repo}")),
                )],
            )
            pull = dict(
                number=rid,
                url=f"https://api.github.com/repos/{repo}/pulls/{rid}",
                head=dict(sha=sha, repo=dict(full_name=repo)),
                base=dict(sha=base, ref="main", repo=dict(full_name=repo)),
            )
            job = native_main_job(smoke, step_conclusion=marker)
            job.update(run_id=rid, head_sha=sha, run_attempt=2)
            job["steps"][-1]["completed_at"] = iso_recent
            gate = make_gate_job("ci.yml", run_id=rid, head_sha=sha, run_attempt=1)
            return run, pull, job, gate

        current, pull, job, cur_gate = evidence(101, pr_head, tree, before, "skipped")
        parent, prior_pull, prior_job, prior_gate = evidence(102, parent_pr, parent_tree, base_sha, "success")
        runs = [current, parent]
        prior_jobs_list = [prior_gate, prior_job]
        tip = dict(sha=head, parents=[dict(sha=before)], commit=dict(tree=dict(sha=tree)))
        base = dict(sha=before, parents=[dict(sha=base_sha)], commit=dict(tree=dict(sha=parent_tree)))
        diff = dict(status="ahead", total_commits=1, commits=[tip], base_commit=base,
                    files=[dict(filename=ui_test, status="modified")])
        parent_push = native_main_run(901, before)
        older = dict(status="ahead", total_commits=2, commits=[base, tip], files=[dict(filename=shared)])
        earlier = native_main_job(smoke)
        marker = prior_job["steps"][-1]
        mutations = {
            "valid": lambda: None,
            "post-merge empty pull_requests": lambda: (current.update(pull_requests=[]), parent.update(pull_requests=[])),
            "gate attempt equals run": lambda: prior_gate.update(run_attempt=2),
            "gate attempt absent": lambda: prior_gate.pop("run_attempt"),
            "timeout": lambda: None,
            "old PR": lambda: parent.update(created_at=iso_pr_expired),
            "future PR": lambda: parent.update(created_at=future),
            "old coverage": lambda: (parent.update(created_at=iso_stale), marker.update(completed_at=iso_stale)),
            "future job": lambda: prior_job.update(completed_at=future),
            "future marker": lambda: marker.update(completed_at=future),
            "wrong tree": lambda: base["commit"]["tree"].update(sha="c" * 40),
            "wrong tip": lambda: tip.update(sha=before),
            "not parent": lambda: tip["parents"][0].update(sha=base_sha),
            "wrong base": lambda: base.update(sha=head),
            "missing grandparent": lambda: base.update(parents=[]),
            "wrong grandparent": lambda: base["parents"][0].update(sha=head),
            "fork": lambda: parent["head_repository"].update(full_name="other/invar"),
            "fork pull": lambda: prior_pull["head"]["repo"].update(full_name="other/invar"),
            "wrong target": lambda: prior_pull["base"].update(ref="other"),
            "wrong repo": lambda: prior_pull["base"]["repo"].update(full_name="other/invar"),
            "wrong PR head": lambda: prior_pull["head"].update(sha=pr_head),
            "wrong current target": lambda: pull["base"].update(sha=head),
            "newest failed": lambda: runs.insert(1, dict(parent, id=103, conclusion="failure")),
            "diverged PR": lambda: None,
            "truncated jobs": lambda: None,
            "wrong attempt": lambda: prior_job.update(run_attempt=1),
            "wrong job": lambda: prior_job.update(run_id=103),
            "failed job": lambda: prior_job.update(conclusion="failure"),
            "skipped job": lambda: prior_job.update(conclusion="skipped"),
            "missing marker": lambda: prior_job.update(steps=[]),
            "skipped marker": lambda: marker.update(conclusion="skipped"),
            "failed marker": lambda: marker.update(conclusion="failure"),
            "unfinished marker": lambda: marker.update(status="in_progress"),
            "missing current marker": lambda: job.update(steps=[]),
            "failed current marker": lambda: job["steps"][-1].update(conclusion="failure"),
            "wrong current attempt": lambda: job.update(run_attempt=1),
            "failed main": lambda: earlier.update(conclusion="failure"),
            "failed parent push": lambda: parent_push.update(conclusion="failure"),
            "missing status": lambda: diff["files"][0].pop("status"),
            "wrong parent push": lambda: parent_push.update(head_sha=head),
            "truncated main": lambda: older.update(commits=[base]),
            "truncated diff": lambda: diff.update(total_commits=2),
            "too many files": lambda: diff.update(files=diff["files"] * 300),
            "cache input": lambda: diff.update(files=[dict(filename="pion.lock")]),
            "rename in": lambda: diff.update(files=[dict(filename=shared, status="renamed", previous_filename=WINDOWS_DEVICE)]),
            "rename out": lambda: diff.update(files=[dict(filename=WINDOWS_DEVICE, status="renamed", previous_filename=shared)]),
            "missing previous": lambda: diff["files"][0].update(status="renamed"),
            "mixed": lambda: diff["files"].append(dict(filename=shared, status="modified")),
            "missing prior gate": lambda: prior_jobs_list.remove(prior_gate),
            "skipped prior gate": lambda: prior_gate.update(conclusion="skipped"),
            "failed prior gate": lambda: prior_gate.update(conclusion="failure"),
            "unfinished prior gate": lambda: prior_gate.update(status="in_progress"),
            "missing prior gate marker": lambda: prior_gate.update(steps=[]),
            "skipped prior gate marker": lambda: prior_gate["steps"][-1].update(conclusion="skipped"),
            "failed prior gate marker": lambda: prior_gate["steps"][-1].update(conclusion="failure"),
            "unfinished prior gate marker": lambda: prior_gate["steps"][-1].update(status="in_progress"),
            "wrong prior gate run_id": lambda: prior_gate.update(run_id=999),
            "wrong prior gate head_sha": lambda: prior_gate.update(head_sha=head),
            "prior gate attempt too high": lambda: prior_gate.update(run_attempt=3),
            "prior gate attempt zero": lambda: prior_gate.update(run_attempt=0),
            "prior gate attempt bool": lambda: prior_gate.update(run_attempt=True),
            "prior gate attempt none": lambda: prior_gate.update(run_attempt=None),
            "missing current gate marker": lambda: cur_gate.update(steps=[]),
            "post-merge missing prior gate marker": lambda: (
                current.update(pull_requests=[]),
                parent.update(pull_requests=[]),
                prior_gate["steps"][-1].update(conclusion="skipped"),
            ),
        }
        mutations[case]()
        mock = make_mock(
            pr_runs={"workflow_runs": runs}, pr_pulls=[pull], pr_jobs=dict(jobs=[cur_gate, job], total_count=2),
            compare=diff, compare_by_base={base_sha: older},
            main_runs={"workflow_runs": [parent_push, native_main_run(902)]},
            main_jobs_by_id={901: {"jobs": [native_main_job(smoke, conclusion="skipped")]},
                             902: {"jobs": [earlier]}},
        )

        def fetch(path):
            if path.endswith(f"commits/{parent_pr}/pulls"):
                return [prior_pull]
            if path.endswith(f"compare/{base_sha}...{parent_pr}"):
                return {"status": "diverged" if case == "diverged PR" else "ahead"}
            if "runs/102/jobs" in path:
                if case == "timeout":
                    raise ApiError("timeout")
                return dict(jobs=prior_jobs_list, total_count=len(prior_jobs_list) + (1 if case == "truncated jobs" else 0))
            return mock(path)

        got = evaluate_reuse(repo=repo, workflow="ci.yml", before=before, head=head,
                             head_tree=tree, jobs=[smoke], now_epoch=now, fetcher=fetch)
        expect(f"parent smoke {case}", got, {smoke: want_run})
        if not want_run and "102" not in got[smoke].reason:
            errors.append(f"missing parent PR provenance: {got}")
        return mutations.keys()

    parent_allow = {"valid", "post-merge empty pull_requests", "gate attempt equals run"}
    for case in check_parent("valid", False):
        if case != "valid":
            check_parent(case, case not in parent_allow)

    # 10f2. Symmetric partial macos-native PR reuse: an exact-tree PR that passed web-shaders-metal
    # covers push:main macos-native when apple-native inputs are unchanged since a fresh (<2h)
    # full-coverage main run and the compare is complete forward or identical.
    def web_shaders_pr_job(
        *,
        full_conclusion: str | None = "skipped",
        web_conclusion: str | None = "success",
        with_steps: bool = True,
    ) -> dict:
        job_obj: dict = {
            "name": "macos-native",
            "status": "completed",
            "conclusion": "success",
            "completed_at": iso_recent,
        }
        if with_steps:
            steps = [{"name": "Checkout invar", "status": "completed", "conclusion": "success"}]
            if full_conclusion is not None:
                steps.append({
                    "name": FULL_COVERAGE_STEPS["macos-native"],
                    "status": "completed",
                    "conclusion": full_conclusion,
                })
            if web_conclusion is not None:
                steps.append({
                    "name": PARTIAL_WEB_SHADERS_STEP,
                    "status": "completed",
                    "conclusion": web_conclusion,
                })
            job_obj["steps"] = steps
        return job_obj

    def make_pr_run_entry(
        *,
        run_id: int = 101,
        run_attempt: object = 1,
        pr_repo: str = repo,
        pull_requests: object = ...,
    ) -> dict:
        entry: dict = {
            "id": run_id,
            "event": "pull_request",
            "status": "completed",
            "conclusion": "success",
            "created_at": iso_recent,
            "updated_at": iso_recent,
            "head_sha": pr_head,
            "head_repository": {"full_name": pr_repo},
            "head_commit": {"tree_id": tree},
        }
        if run_attempt is not ...:
            entry["run_attempt"] = run_attempt
        if pull_requests is ...:
            entry["pull_requests"] = [
                {
                    "number": 51,
                    "url": f"https://api.github.com/repos/{repo}/pulls/51",
                    "base": {
                        "ref": "main",
                        "repo": {"url": f"https://api.github.com/repos/{repo}"},
                    },
                    "head": {
                        "sha": pr_head,
                        "repo": {"url": f"https://api.github.com/repos/{repo}"},
                    },
                }
            ]
        elif pull_requests is not None:
            entry["pull_requests"] = pull_requests
        return entry

    def web_shaders_reuse(
        files: list[dict],
        *,
        pr_job: dict | None = None,
        pr_gate_job: dict | None = ...,
        pr_repo: str = repo,
        pr_pull_requests: object = ...,
        pr_pulls_override: object = None,
        main_conclusion: str = "success",
        main_full_step: bool = True,
        main_web_only: bool = False,
        main_ts: str = iso_recent,
        main_runs_override: list[dict] | None = None,
        main_jobs_override: dict[int, dict] | None = None,
        cmp_override: dict | None = None,
    ) -> dict[str, Decision]:
        if pr_job is None:
            pr_job = web_shaders_pr_job()
        pr_jobs_list = [pr_job]
        if pr_gate_job is ...:
            pr_jobs_list.insert(0, make_gate_job("ci.yml"))
        elif pr_gate_job is not None:
            pr_jobs_list.insert(0, pr_gate_job)
        main_job = native_main_job("macos-native", conclusion=main_conclusion, completed_at=main_ts, with_full_step=main_full_step)
        if main_web_only:
            main_job["steps"] = [
                {"name": "Checkout invar", "status": "completed", "conclusion": "success"},
                {"name": PARTIAL_WEB_SHADERS_STEP, "status": "completed", "conclusion": "success"},
            ]
        cmp_payload = cmp_override if cmp_override is not None else {
            "status": "ahead",
            "total_commits": 1,
            "commits": [{}],
            "files": files,
        }
        return evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-native"],
            now_epoch=now,
            fetcher=make_mock(
                pr_runs={
                    "workflow_runs": [make_pr_run_entry(pr_repo=pr_repo, pull_requests=pr_pull_requests)]
                },
                pr_pulls=pr_pulls_override,
                pr_jobs={"jobs": pr_jobs_list},
                compare=cmp_payload,
                main_runs={"workflow_runs": main_runs_override if main_runs_override is not None else [native_main_run(951, base_sha, ts=main_ts)]},
                main_jobs_by_id=main_jobs_override if main_jobs_override is not None else {951: {"jobs": [main_job]}},
                compare_by_base={base_sha: cmp_payload},
            ),
        )

    for label, files in (
        ("web-only-host-js", [{"filename": "web/host.js"}]),
        ("web-only-host-webgpu-js", [{"filename": "web/host_webgpu.js"}]),
        ("web-only-check-script", [{"filename": "scripts/check-web-shaders.mjs"}]),
        ("web-only-combined", [
            {"filename": "web/host.js"},
            {"filename": "web/host_webgpu.js"},
            {"filename": "scripts/check-web-shaders.mjs"},
            {"filename": "scripts/test-web-shaders-retry.mjs"},
            {"filename": "web/new_shader_helper.js"},
        ]),
    ):
        got = web_shaders_reuse(files)
        expect(f"partial-web-shaders-{label}", got, {"macos-native": False})
        if not all(tok in got["macos-native"].reason for tok in ("101", "951", base_sha[:12])):
            errors.append(f"missing partial web-shaders provenance for {label}: {got}")

    # Full PR run touching web/host.js also reuses fresh full-coverage main baseline via web-shaders-metal marker.
    expect(
        "partial-web-shaders-full-pr-web-only",
        web_shaders_reuse([{"filename": "web/host.js"}], pr_job=web_shaders_pr_job(full_conclusion="success", web_conclusion="success")),
        {"macos-native": False},
    )
    expect(
        "partial-web-shaders-identical",
        web_shaders_reuse([], cmp_override={"status": "identical", "total_commits": 0, "commits": [], "files": []}),
        {"macos-native": False},
    )
    # Any apple-native / workflow / common input forces macos-native to run.
    for path in (
        "packages/host/native/apple_render.m",
        "packages/film/native/film_bridge.c",
        "packages/host_gpu3d/pion.toml",
        "packages/host/native/win_backdrop.h",
        "scripts/check-ios-host.sh",
        ".github/workflows/ci.yml",
        ".github/workflows/macos-ready.yml",
        "pion.lock",
        "scripts/ci-main-reuse.py",
    ):
        expect(
            f"partial-web-shaders-apple-input-{path}",
            web_shaders_reuse([{"filename": "web/host.js"}, {"filename": path}]),
            {"macos-native": True},
        )
    expect(
        "partial-web-shaders-rename-apple-prev",
        web_shaders_reuse([{"filename": "web/host.js", "status": "renamed", "previous_filename": "packages/host/native/apple_render.m"}]),
        {"macos-native": True},
    )
    # Missing/non-success web-shaders marker or untrusted fork PR must run.
    for label, kwargs in (
        ("missing-step", {"pr_job": web_shaders_pr_job(web_conclusion=None)}),
        ("skipped-step", {"pr_job": web_shaders_pr_job(web_conclusion="skipped")}),
        ("failed-step", {"pr_job": web_shaders_pr_job(web_conclusion="failure")}),
        ("no-steps-field", {"pr_job": web_shaders_pr_job(with_steps=False)}),
        ("full-without-web-marker", {"pr_job": web_shaders_pr_job(full_conclusion="success", web_conclusion="skipped")}),
        ("fork-pr", {"pr_repo": "external/invar"}),
        ("main-stale", {"main_ts": iso_stale}),
        ("main-failed", {"main_conclusion": "failure"}),
        ("main-no-full-step", {"main_full_step": False}),
        ("main-web-only-step", {"main_web_only": True}),
        ("cmp-250-commits", {"cmp_override": {"status": "ahead", "total_commits": 250, "commits": [{}] * 250, "files": [{"filename": "web/host.js"}]}}),
        ("cmp-missing-commits", {"cmp_override": {"status": "ahead", "total_commits": 2, "commits": [{}], "files": [{"filename": "web/host.js"}]}}),
        ("cmp-300-files", {"cmp_override": {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "web/host.js"}] * 300}}),
        ("cmp-empty-ahead", {"cmp_override": {"status": "ahead", "total_commits": 1, "commits": [{}], "files": []}}),
        ("cmp-diverged", {"cmp_override": {"status": "diverged", "total_commits": 1, "commits": [{}], "files": [{"filename": "web/host.js"}]}}),
        ("cmp-identical-nonzero", {"cmp_override": {"status": "identical", "total_commits": 1, "commits": [{}], "files": []}}),
        ("cmp-identical-with-commits", {"cmp_override": {"status": "identical", "total_commits": 0, "commits": [{}], "files": []}}),
        ("cmp-identical-missing-commits", {"cmp_override": {"status": "identical", "total_commits": 0, "files": []}}),
        ("cmp-identical-with-files", {"cmp_override": {"status": "identical", "total_commits": 0, "commits": [], "files": [{"filename": "web/host.js"}]}}),
        ("cmp-truncated-true", {"cmp_override": {"status": "ahead", "truncated": True, "total_commits": 1, "commits": [{}], "files": [{"filename": "web/host.js"}]}}),
    ):
        expect(f"partial-web-shaders-reject-{label}", web_shaders_reuse([{"filename": "web/host.js"}], **kwargs), {"macos-native": True})

    # 10f3. Bind pr_run.pull_requests to the target main-base PR (both ordinary exact-tree reuse and partial web-shaders).
    release_pr_entry = {
        "number": 50,
        "url": f"https://api.github.com/repos/{repo}/pulls/50",
        "base": {"ref": "release", "repo": {"url": f"https://api.github.com/repos/{repo}"}},
        "head": {"sha": pr_head, "repo": {"url": f"https://api.github.com/repos/{repo}"}},
    }
    main_pr_entry = {
        "number": 51,
        "url": f"https://api.github.com/repos/{repo}/pulls/51",
        "base": {"ref": "main", "repo": {"url": f"https://api.github.com/repos/{repo}"}},
        "head": {"sha": pr_head, "repo": {"url": f"https://api.github.com/repos/{repo}"}},
    }
    dual_pr_pulls = [
        {
            "number": 50,
            "url": f"https://api.github.com/repos/{repo}/pulls/50",
            "base": {"ref": "release", "repo": {"full_name": repo}},
            "head": {"sha": pr_head, "repo": {"full_name": repo}},
        },
        {
            "number": 51,
            "url": f"https://api.github.com/repos/{repo}/pulls/51",
            "base": {"ref": "main", "repo": {"full_name": repo}},
            "head": {"sha": pr_head, "repo": {"full_name": repo}},
        },
    ]
    for label, rprs, pulls_override, want_run in (
        ("real-api-url-only-main", [main_pr_entry], dual_pr_pulls, False),
        (
            "mock-full-name-only-main",
            [{
                "number": 51,
                "base": {"ref": "main", "repo": {"full_name": repo}},
                "head": {"sha": pr_head, "repo": {"full_name": repo}},
            }],
            None,
            False,
        ),
        ("dual-pr-run-bound-to-release", [release_pr_entry], dual_pr_pulls, True),
        ("pull-requests-missing-with-gate-marker", None, None, False),
        ("pull-requests-empty-with-gate-marker", [], None, False),
        ("pull-requests-nonlist", {"number": 51}, None, True),
        ("pull-requests-empty-release-only-pulls", [], [{"number": 50, "url": f"https://api.github.com/repos/{repo}/pulls/50", "base": {"ref": "release", "repo": {"full_name": repo}}, "head": {"sha": pr_head, "repo": {"full_name": repo}}}], True),
        ("pull-requests-empty-missing-base-repo", [], [{"number": 51, "base": {"ref": "main"}, "head": {"sha": pr_head, "repo": {"full_name": repo}}}], True),
        ("pull-requests-empty-missing-head-sha", [], [{"number": 51, "base": {"ref": "main", "repo": {"full_name": repo}}, "head": {"repo": {"full_name": repo}}}], True),
        ("pull-requests-empty-fork-head-repo", [], [{"number": 51, "base": {"ref": "main", "repo": {"full_name": repo}}, "head": {"sha": pr_head, "repo": {"full_name": "external/invar"}}}], True),
        ("pull-requests-empty-empty-pulls", [], [], True),
        ("pull-requests-ambiguous-multiple", [release_pr_entry, main_pr_entry], dual_pr_pulls, True),
        (
            "pull-requests-fork-head-url",
            [{
                **main_pr_entry,
                "head": {"sha": pr_head, "repo": {"url": "https://api.github.com/repos/external-fork/invar"}},
            }],
            None,
            True,
        ),
        (
            "pull-requests-wrong-base-repo-url",
            [{
                **main_pr_entry,
                "base": {"ref": "main", "repo": {"url": "https://api.github.com/repos/other/invar"}},
            }],
            None,
            True,
        ),
        (
            "pull-requests-spoofed-repo-url-prefix",
            [{
                **main_pr_entry,
                "base": {"ref": "main", "repo": {"url": f"https://api.github.com/evil/repos/{repo}"}},
            }],
            None,
            True,
        ),
        (
            "pull-requests-wrong-pr-url",
            [{**main_pr_entry, "url": f"https://api.github.com/repos/{repo}/pulls/52"}],
            None,
            True,
        ),
        (
            "pull-requests-head-sha-mismatch",
            [{**main_pr_entry, "head": {"sha": "f" * 40, "repo": {"url": f"https://api.github.com/repos/{repo}"}}}],
            None,
            True,
        ),
        (
            "pull-requests-number-mismatch",
            [{**main_pr_entry, "number": 52, "url": f"https://api.github.com/repos/{repo}/pulls/52"}],
            None,
            True,
        ),
        (
            "pull-requests-bound-missing-pulls-number",
            [main_pr_entry],
            [{
                "url": f"https://api.github.com/repos/{repo}/pulls/51",
                "base": {"ref": "main", "repo": {"full_name": repo}},
                "head": {"sha": pr_head, "repo": {"full_name": repo}},
            }],
            True,
        ),
        (
            "pull-requests-bound-missing-pulls-number-no-url",
            [main_pr_entry],
            [{
                "base": {"ref": "main", "repo": {"full_name": repo}},
                "head": {"sha": pr_head, "repo": {"full_name": repo}},
            }],
            True,
        ),
        ("pull-requests-bool-number", [{**main_pr_entry, "number": True, "url": None}], None, True),
        ("pull-requests-zero-number", [{**main_pr_entry, "number": 0, "url": None}], None, True),
    ):
        expect(
            f"pr-run-binding-partial-{label}",
            web_shaders_reuse([{"filename": "web/host.js"}], pr_pull_requests=rprs, pr_pulls_override=pulls_override),
            {"macos-native": want_run},
        )
        expect(
            f"pr-run-binding-exact-{label}",
            evaluate_reuse(
                repo=repo,
                workflow="ci.yml",
                before=before,
                head=head,
                head_tree=tree,
                jobs=["macos-arm64", "linux-x86_64"],
                now_epoch=now,
                fetcher=make_mock(
                    pr_runs={"workflow_runs": [make_pr_run_entry(pull_requests=rprs)]},
                    pr_pulls=pulls_override,
                ),
            ),
            {"macos-arm64": want_run, "linux-x86_64": want_run},
        )
    # 10f4. Execution-time main-target gate marker enforcement (post-merge pull_requests: [] and open PRs alike).
    if pr_jobs_prove_main_target("unknown.yml", {"jobs": []}, {"id": 101, "head_sha": pr_head, "run_attempt": 1}):
        errors.append("pr_jobs_prove_main_target must reject unknown workflow")
    for wf_name, gate_name, wf_jobs in (
        ("ci.yml", "macos-gate", ["macos-arm64", "linux-x86_64"]),
        ("win-shaders.yml", "win-gate", ["win-shaders-bake", "win-shaders", "win-host-tests", "win-embed-smoke"]),
    ):
        expect(
            f"post-merge-empty-prs-{wf_name}-valid-marker",
            evaluate_reuse(
                repo=repo,
                workflow=wf_name,
                before=before,
                head=head,
                head_tree=tree,
                jobs=wf_jobs,
                now_epoch=now,
                fetcher=make_mock(
                    workflow=wf_name,
                    pr_runs={"workflow_runs": [make_pr_run_entry(pull_requests=[])]},
                ),
            ),
            {j: False for j in wf_jobs},
        )
        # Compatible --failed rerun: gate ran on attempt 1, workflow run is on attempt 2.
        expect(
            f"post-merge-empty-prs-{wf_name}-gate-attempt-1-of-2",
            evaluate_reuse(
                repo=repo,
                workflow=wf_name,
                before=before,
                head=head,
                head_tree=tree,
                jobs=wf_jobs,
                now_epoch=now,
                fetcher=make_mock(
                    workflow=wf_name,
                    pr_runs={"workflow_runs": [make_pr_run_entry(run_attempt=2, pull_requests=[])]},
                ),
            ),
            {j: False for j in wf_jobs},
        )
        for gate_label, gate_overrides, run_attempt, total_count in (
            ("missing-gate-job", [], 1, ...),
            ("duplicate-gate-job", [make_gate_job(wf_name), make_gate_job(wf_name)], 1, ...),
            ("gate-job-skipped", [make_gate_job(wf_name, conclusion="skipped")], 1, ...),
            ("gate-job-failure", [make_gate_job(wf_name, conclusion="failure")], 1, ...),
            ("gate-job-in-progress", [make_gate_job(wf_name, status="in_progress", conclusion="success")], 1, ...),
            ("gate-wrong-run-id", [make_gate_job(wf_name, run_id=999)], 1, ...),
            ("gate-bool-run-id", [make_gate_job(wf_name, run_id=True)], 1, ...),
            ("gate-missing-run-id", [make_gate_job(wf_name, run_id=...)], 1, ...),
            ("gate-wrong-head-sha", [make_gate_job(wf_name, head_sha="f" * 40)], 1, ...),
            ("gate-missing-head-sha", [make_gate_job(wf_name, head_sha=...)], 1, ...),
            ("gate-attempt-too-high", [make_gate_job(wf_name, run_attempt=2)], 1, ...),
            ("gate-attempt-zero", [make_gate_job(wf_name, run_attempt=0)], 1, ...),
            ("gate-attempt-bool", [make_gate_job(wf_name, run_attempt=True)], 1, ...),
            ("gate-attempt-none", [make_gate_job(wf_name, run_attempt=None)], 1, ...),
            ("gate-attempt-absent", [make_gate_job(wf_name, run_attempt=...)], 1, ...),
            ("run-attempt-zero", [make_gate_job(wf_name)], 0, ...),
            ("run-attempt-bool", [make_gate_job(wf_name)], True, ...),
            ("run-attempt-none", [make_gate_job(wf_name)], None, ...),
            ("run-attempt-absent", [make_gate_job(wf_name)], ..., ...),
            ("jobs-total-count-mismatch", [make_gate_job(wf_name)], 1, 99),
            ("jobs-total-count-bool", [make_gate_job(wf_name)], 1, True),
            ("jobs-total-count-none", [make_gate_job(wf_name)], 1, None),
            ("marker-missing", [make_gate_job(wf_name, step_conclusion=None)], 1, ...),
            ("marker-skipped", [make_gate_job(wf_name, step_conclusion="skipped")], 1, ...),
            ("marker-failure", [make_gate_job(wf_name, step_conclusion="failure")], 1, ...),
            ("marker-in-progress", [make_gate_job(wf_name, step_status="in_progress", step_conclusion="success")], 1, ...),
            ("marker-no-steps-field", [make_gate_job(wf_name, with_steps=False)], 1, ...),
        ):
            base_pr_jobs = [
                {
                    "name": j,
                    "status": "completed",
                    "conclusion": "success",
                    "completed_at": iso_recent,
                    "steps": full_steps(j),
                }
                for j in JOB_INVALIDATE
            ]
            pr_jobs_obj: dict = {"jobs": gate_overrides + base_pr_jobs}
            if total_count is not ...:
                pr_jobs_obj["total_count"] = total_count
            for pr_mode, rprs in (("empty-prs", []), ("open-main-pr", [main_pr_entry])):
                got = evaluate_reuse(
                    repo=repo,
                    workflow=wf_name,
                    before=before,
                    head=head,
                    head_tree=tree,
                    jobs=wf_jobs,
                    now_epoch=now,
                    fetcher=make_mock(
                        workflow=wf_name,
                        pr_runs={"workflow_runs": [make_pr_run_entry(run_attempt=run_attempt, pull_requests=rprs)]},
                        pr_jobs=pr_jobs_obj,
                        main_runs={"workflow_runs": []},
                    ),
                )
                expect(f"gate-marker-{wf_name}-{pr_mode}-{gate_label}", got, {j: True for j in wf_jobs})
                expected_reason = (
                    "PR jobs payload malformed"
                    if gate_label.startswith("jobs-total-count-")
                    else f"lacks main-target gate marker ({gate_name})"
                )
                for j in wf_jobs:
                    if expected_reason not in got[j].reason:
                        errors.append(f"unexpected gate-marker reason for {wf_name}/{pr_mode}/{gate_label}/{j}: {got[j].reason}")
    for gate_label, gate_override in (
        ("missing-gate-job", None),
        ("marker-skipped", make_gate_job("ci.yml", step_conclusion="skipped")),
        ("marker-failure", make_gate_job("ci.yml", step_conclusion="failure")),
    ):
        expect(
            f"partial-web-shaders-empty-prs-{gate_label}",
            web_shaders_reuse(
                [{"filename": "web/host.js"}],
                pr_pull_requests=[],
                pr_gate_job=gate_override,
            ),
            {"macos-native": True},
        )
    expect(
        "exact-tree-cmp-truncated-rejected",
        evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "linux-x86_64"],
            now_epoch=now,
            fetcher=make_mock(
                compare={"status": "ahead", "truncated": True, "files": [{"filename": "README.md"}]}
            ),
        ),
        {"macos-arm64": True, "linux-x86_64": True},
    )

    # 10g. Structural closure guard (when full repo checkout is present; skipped in sparse checkout):
    # every source & local #include/#import compiled by check-ios-host.sh / check-linux-host.sh /
    # check-android-host.sh / packages/host/wire must invalidate its respective job.
    from pathlib import Path

    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    root = Path(repo_root)
    linux_gate = root / "scripts/ci-linux-relevant.py"
    remote_sources = []
    if os.path.isfile(os.path.join(repo_root, "packages/host_remote/pion.toml")):
        import ast
        import tomllib

        remote = root / "packages/host_remote"
        guest = remote / "tests/guest"
        pending = [remote, guest]
        visited = set()
        while pending:
            directory = pending.pop()
            if directory in visited:
                continue
            visited.add(directory)
            manifest_path = directory / "pion.toml"
            if not manifest_path.is_file():
                raise AssertionError(f"Missing host_remote dependency manifest: {manifest_path}")
            manifest = tomllib.loads(manifest_path.read_text(encoding="utf-8"))
            for dep in manifest.get("dependencies", {}).values():
                if isinstance(dep, dict) and "path" in dep:
                    pending.append((directory / dep["path"]).resolve())
            for source in manifest.get("link", {}).get("macos", {}).get("c_sources", []):
                remote_sources.append((directory / source).resolve().relative_to(root).as_posix())
        expected = {root / "packages" / name for name in HOST_REMOTE_PACKAGES} | {guest}
        if visited != expected:
            errors.append(f"host_remote dependency mismatch: {visited ^ expected}")

        print(f"Checked {len(visited) - 1} remote packages")

        # The Windows gate checks out package manifests without the macOS selector or CLI.
        if (
            (root / "scripts/ci-macos-pkgs.py").is_file()
            and (root / ".github/workflows/ci.yml").is_file()
            and (root / "scripts/invar").is_file()
        ):
            # Check the package selector, actual CI locks and CLI inputs independently of the allowlist.
            selected = subprocess.check_output(
                [sys.executable, "scripts/ci-macos-pkgs.py", "--all"], cwd=root, text=True
            ).splitlines()
            protected = set(COMMON_INVALIDATE)
            for job in MACOS_BASELINE_JOBS:
                protected.update(JOB_INVALIDATE[job])
            # Runtime fixtures need not appear in a manifest or a native include.
            import runpy
            mac = runpy.run_path(str(root / "scripts/ci-macos-relevant.py"))
            needs_macos = mac["needs_macos"]
            if mac["WINDOWS_TESTS"] != WINDOWS_TESTS or mac["WINDOWS_DEVICE"] != WINDOWS_DEVICE:
                errors.append("macOS and main Windows exclusions differ")
            for exempt in sorted(WEB_SHADERS_EXEMPT):
                if exempt not in mac["WEB_SHADERS_OTHER"]:
                    errors.append(f"ci-macos-relevant.py WEB_SHADERS_OTHER missing {exempt}")
                if mac["needs_web_shaders"](exempt) or path_invalidates_job("macos-native", "ci.yml", exempt):
                    errors.append(f"exempt web file still triggers web_shaders/macos-native: {exempt}")
            web_check_paths = sorted(
                {p.relative_to(root).as_posix() for p in (root / "web").rglob("*") if p.is_file() and p.suffix.lower() != ".md"}
                | {
                    "web/pion_host_bridge.mjs",
                    "web/pion_wasm_rt_web.mjs",
                    "web/pion_wasm_rt_web.min.mjs",
                    "web/host.js",
                    "web/host_webgpu.js",
                    "web/new_shader_helper.js",
                    "scripts/check-web-shaders.mjs",
                    "scripts/test-web-shaders-retry.mjs",
                }
            )
            for p in web_check_paths:
                if path_invalidates_job("macos-native", "ci.yml", p) != mac["needs_web_shaders"](p):
                    errors.append(f"web_shaders drift between ci-main-reuse and ci-macos-relevant for {p}")
                if path_invalidates_apple_native("ci.yml", p):
                    errors.append(f"web shader input unexpectedly invalidates apple-native: {p}")
            apple_check_paths = sorted(
                {
                    p.relative_to(root).as_posix()
                    for d in (
                        "packages/host/native",
                        "packages/host/compat",
                        "packages/host/tests",
                        "packages/hostapi/native",
                        "packages/film/native",
                    )
                    for p in (root / d).rglob("*")
                    if p.is_file()
                }
                | {
                    "packages/host/pion.toml",
                    "packages/host_gpu3d/pion.toml",
                    "packages/film/pion.toml",
                    "packages/film/src/film_native.pion",
                    "packages/film/src/film.pion",
                    "scripts/check-ios-host.sh",
                    "scripts/native-fingerprint.py",
                    "scripts/native-build-one.sh",
                    "scripts/test-native-incremental.sh",
                    "scripts/test-ios-edit-menu.sh",
                    "packages/host/tools/bake_apple_shaders.py",
                    "scripts/ci-macos-relevant.py",
                    "scripts/ci-main-reuse.py",
                    ".github/workflows/ci.yml",
                    ".github/workflows/macos-ready.yml",
                    ".github/workflows/win-shaders.yml",
                    "packages/host/native/win_backdrop.h",
                    "packages/host/native/win_app.c",
                    "packages/host/native/linux_app.c",
                    "packages/host/native/gles_render.h",
                    "packages/host/native/android_host.c",
                    "packages/host/native/android/Foo.java",
                    "packages/host/native/web_bridge.c",
                    "packages/host/native/README.md",
                    "packages/host/tests/android_sp_present_test.c",
                    "packages/host/tests/iv_d3d11_test.cpp",
                    "packages/host/tests/win_idle_test.c",
                    "packages/host/tests/mac_app_test.m",
                    "packages/host/tests/README.md",
                    "packages/ui/src/a.pion",
                    "README.md",
                }
            )
            intentional_apple_supersets = (
                set(COMMON_INVALIDATE)
                | {"packages/host/pion.toml"}
                | {f"packages/host/native/{name}" for name in NATIVE_TEST_WIN_HEADERS}
            )
            for p in apple_check_paths:
                want_apple = mac["needs_apple_native"](p)
                got_apple = path_invalidates_apple_native("ci.yml", p)
                if want_apple and not got_apple:
                    errors.append(f"apple-native drift: {p} triggers needs_apple_native but not path_invalidates_apple_native")
                if got_apple != want_apple and p not in intentional_apple_supersets:
                    errors.append(f"apple-native mismatch for {p}: reuse={got_apple} relevant={want_apple}")
            # Full macos-native union invariant: anything invalidating apple_native or web_shaders
            # (here or in ci-macos-relevant.py) must also invalidate the whole macos-native job.
            union_check_paths = sorted(
                set(web_check_paths)
                | set(apple_check_paths)
                | set(mac["SELF_TEST"])
                | set(mac["SCOPE_SELF_TEST"])
                | set(COMMON_INVALIDATE)
            )
            for p in union_check_paths:
                if (
                    path_invalidates_apple_native("ci.yml", p)
                    or path_invalidates_web_shaders("ci.yml", p)
                    or mac["needs_apple_native"](p)
                    or mac["needs_web_shaders"](p)
                ) and not path_invalidates_job("macos-native", "ci.yml", p):
                    errors.append(f"macos-native union invariant broken for {p}")
            if linux_gate.is_file():
                linux = runpy.run_path(str(linux_gate))
                for platform in ("linux", "android", "ios", "macos"):
                    _, sources, _ = linux["cstub_closure"](root, platform)
                    for source in set(sources).intersection((*WINDOWS_TESTS, WINDOWS_DEVICE)):
                        errors.append(f"Windows-only input in {platform} manifest closure: {source}")
            literal = re.compile(r'"(?:\.\.?/)*(packages/[^"\n]+)"')
            runtime_inputs = set()
            for spec in selected:
                directory = spec if spec.startswith("examples/") else f"packages/{spec}"
                protected.add(f"{directory}/pion.toml")
                for source in (root / directory).rglob("*.pion"):
                    for ref in literal.findall(source.read_text(encoding="utf-8")):
                        if (root / ref).is_file():
                            runtime_inputs.add(os.path.normpath(ref).replace(os.sep, "/"))
            for ref in sorted(runtime_inputs):
                if not needs_macos(ref) or is_strictly_non_macos_path(ref):
                    errors.append(f"macOS runtime fixture excluded by gate: {ref}")
            print(f"Checked macOS runtime fixtures: {sorted(runtime_inputs)}")
            workflow_text = (root / ".github/workflows/ci.yml").read_text(encoding="utf-8")
            protected.update(re.search(r"^  CAS_LOCKS: (.+)$", workflow_text, re.M).group(1).split(","))
            cli = (root / "scripts/invar").read_text(encoding="utf-8")
            for node in ast.parse(cli).body:
                if isinstance(node, ast.Assign) and isinstance(node.targets[0], ast.Name):
                    if node.targets[0].id == "WEB_RUNTIME_FILES":
                        protected.update(f"web/{name}" for name in ast.literal_eval(node.value))
                    if node.targets[0].id == "RENDERER_LOCKSTEP":
                        protected.update(path for path, _ in ast.literal_eval(node.value))
            protected.update(f"packages/host/native/{name}" for name in re.findall(
                r'"native", "((?:win|linux|gles|android)_[-.\w]+)"', cli))
            print(f"Checked {len(selected)} macOS package selections")
            for path in protected:
                if is_strictly_non_macos_path(path):
                    errors.append(f"allowlisted macOS input: {path}")
            for path in root.glob("packages/host/*/*"):
                rel = path.relative_to(root).as_posix()
                if is_strictly_non_macos_path(rel) and (
                    path.name.startswith(("apple_", "mac_", "ios_", "egl_"))
                    or any(path_invalidates_job(job, "ci.yml", rel) for job in MACOS_BASELINE_JOBS)
                ):
                    errors.append(f"allowlisted macOS host input: {rel}")

    for script_rel, job_name in (
        ("packages/host_remote/tests/check.sh", "host_remote"),
        ("scripts/check-ios-host.sh", "macos-native"),
        ("scripts/check-linux-host.sh", "linux-native"),
        ("scripts/check-android-host.sh", "linux-static-js-java"),
    ):
        script_path = os.path.join(repo_root, script_rel)
        if not os.path.isfile(script_path):
            continue
        with open(script_path, encoding="utf-8") as f:
            script_text = f.read()
        if job_name == "host_remote":
            # check.sh runs from its own directory. External GPU sources are pinned by pion.lock.
            script_text = script_text.replace('$host/', 'packages/host/').replace('-I"', '-I')
            for source in re.findall(r'(?:^|\s)"?([.\w/-]+\.(?:c|cc|cpp|m|mm))(?=["\s])', script_text, re.M):
                if not source.startswith("packages/"):
                    source = os.path.normpath(os.path.join(os.path.dirname(script_rel), source))
                remote_sources.append(source)
        roots = sorted(
            {
                m
                for m in re.findall(r"packages/[A-Za-z0-9_/.-]+\.(?:c|cc|cpp|m|mm)\b", script_text)
                if os.path.isfile(os.path.join(repo_root, m))
            }
        )
        inc_dirs = sorted(set(re.findall(r"-I(packages/[A-Za-z0-9_/.-]+)", script_text)))
        inc_re = re.compile(r'^[ \t]*#[ \t]*(?:include|import)[ \t]*"([^"]+)"', re.M)
        seen: set[str] = set()
        todo = list(roots)
        if job_name == "host_remote":
            todo.extend(remote_sources)
        while todo:
            rel = todo.pop()
            if rel in seen:
                continue
            seen.add(rel)
            with open(os.path.join(repo_root, rel), encoding="utf-8", errors="replace") as sf:
                src_text = sf.read()
            for inc_name in inc_re.findall(src_text):
                for d in (os.path.dirname(rel), *inc_dirs):
                    cand = os.path.normpath(os.path.join(d, inc_name)).replace(os.sep, "/")
                    if os.path.isfile(os.path.join(repo_root, cand)):
                        todo.append(cand)
                        break
        if job_name == "host_remote":
            print(f"Checked {len(seen)} local host_remote sources and headers")
        for p in sorted(seen):
            if p in WINDOWS_TESTS or p == WINDOWS_DEVICE:
                errors.append(f"Windows-only input in {job_name} closure: {p}")
            if job_name in ("host_remote", "macos-native") and is_strictly_non_macos_path(p):
                errors.append(f"allowlisted {job_name} input: {p}")
            if job_name == "host_remote":
                if not path_invalidates_host_remote("ci.yml", p):
                    errors.append(f"host_remote closure: {p} does not invalidate host_remote")
            elif not path_invalidates_job(job_name, "ci.yml", p):
                errors.append(f"{job_name} closure: {p} (from {script_rel}) does not invalidate {job_name}")
    wire_test_path = os.path.join(repo_root, "packages", "host", "wire", "iv_wire_test.c")
    if os.path.isfile(wire_test_path):
        inc_re = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"]+)"', re.M)
        seen_wire: set[str] = set()
        todo_wire = ["packages/host/wire/iv_wire.c", "packages/host/wire/iv_wire_test.c"]
        while todo_wire:
            rel = todo_wire.pop()
            if rel in seen_wire:
                continue
            seen_wire.add(rel)
            with open(os.path.join(repo_root, rel), encoding="utf-8", errors="replace") as sf:
                src_text = sf.read()
            for inc_name in inc_re.findall(src_text):
                cand = os.path.normpath(os.path.join(os.path.dirname(rel), inc_name)).replace(os.sep, "/")
                if os.path.isfile(os.path.join(repo_root, cand)):
                    todo_wire.append(cand)
        for p in sorted(seen_wire):
            if not path_invalidates_job("linux-static-js-java", "ci.yml", p):
                errors.append(f"linux-static-js-java wire closure: {p} does not invalidate linux-static-js-java")

    # 10g. Independent push:main macos-native lane reuse (apple-native <2h, web-shaders-metal <6h).
    def lane_run(
        name: str,
        *,
        main_runs: list[dict],
        main_jobs_by_id: dict[int, dict],
        compare_by_base: dict[str, object],
        want_native: bool,
        want_apple: bool,
        want_web: bool,
    ) -> None:
        nonlocal scenarios
        scenarios += 1
        lanes: dict[str, Decision] = {}
        got = evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-native"],
            now_epoch=now,
            macos_native_lanes=lanes,
            fetcher=make_mock(
                pr_runs={"workflow_runs": []},
                main_runs={"workflow_runs": main_runs},
                main_jobs_by_id=main_jobs_by_id,
                compare_by_base=compare_by_base,
            ),
        )
        got_tuple = (got["macos-native"].run, lanes["apple_native"].run, lanes["web_shaders"].run)
        want_tuple = (want_native, want_apple, want_web)
        if got_tuple != want_tuple:
            errors.append(f"{name}: got (native,apple,web)={got_tuple} ({got}, {lanes}), expected {want_tuple}")

    base_a = "8" * 40
    base_w = "9" * 40
    iso_4h = datetime.fromtimestamp(now - 4 * 3600, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    iso_6h_stale = datetime.fromtimestamp(now - WEB_SHADERS_CACHE_MAX_AGE_S - 1, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    def partial_main_job(step_name: str, ts: str) -> dict:
        return {
            "name": "macos-native",
            "status": "completed",
            "conclusion": "success",
            "completed_at": ts,
            "steps": [
                {"name": "Checkout invar", "status": "completed", "conclusion": "success"},
                {"name": step_name, "status": "completed", "conclusion": "success"},
            ],
        }

    # ① Only apple_text.m changed -> run apple-native, skip web-shaders-metal.
    lane_run(
        "lane-apple-only-skips-web",
        main_runs=[native_main_run(1101, base_a, ts=iso_recent)],
        main_jobs_by_id={1101: {"jobs": [native_main_job("macos-native", completed_at=iso_recent)]}},
        compare_by_base={base_a: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/host/native/apple_text.m"}]}},
        want_native=True, want_apple=True, want_web=False,
    )
    # ② Pure Pion change with <2h partial apple-native and <6h partial web-shaders -> skip whole job.
    lane_run(
        "lane-partial-apple-plus-4h-partial-web-skips-all",
        main_runs=[
            native_main_run(1102, base_a, ts=iso_recent),
            native_main_run(1103, base_w, ts=iso_4h),
        ],
        main_jobs_by_id={
            1102: {"jobs": [partial_main_job(PARTIAL_APPLE_NATIVE_STEP, iso_recent)]},
            1103: {"jobs": [partial_main_job(PARTIAL_WEB_SHADERS_STEP, iso_4h)]},
        },
        compare_by_base={
            base_a: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/button.pion"}]},
            base_w: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/host/native/apple_text.m"}, {"filename": "packages/ui/src/button.pion"}]},
        },
        want_native=False, want_apple=False, want_web=False,
    )
    # ③ web/host.js forces web-shaders-metal; check-ios-host.sh forces both.
    lane_run(
        "lane-web-host-js-runs-web-only",
        main_runs=[native_main_run(1104, base_a, ts=iso_recent)],
        main_jobs_by_id={1104: {"jobs": [native_main_job("macos-native", completed_at=iso_recent)]}},
        compare_by_base={base_a: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "web/host.js"}]}},
        want_native=True, want_apple=False, want_web=True,
    )
    lane_run(
        "lane-check-ios-host-runs-both",
        main_runs=[native_main_run(1105, base_a, ts=iso_recent)],
        main_jobs_by_id={1105: {"jobs": [native_main_job("macos-native", completed_at=iso_recent)]}},
        compare_by_base={base_a: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "scripts/check-ios-host.sh"}]}},
        want_native=True, want_apple=True, want_web=True,
    )
    # ④ web-shaders baseline > 6h forces web-shaders-metal rerun.
    lane_run(
        "lane-web-baseline-over-6h-reruns-web",
        main_runs=[
            native_main_run(1106, base_a, ts=iso_recent),
            native_main_run(1107, base_w, ts=iso_6h_stale),
        ],
        main_jobs_by_id={
            1106: {"jobs": [partial_main_job(PARTIAL_APPLE_NATIVE_STEP, iso_recent)]},
            1107: {"jobs": [partial_main_job(PARTIAL_WEB_SHADERS_STEP, iso_6h_stale)]},
        },
        compare_by_base={
            base_a: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/button.pion"}]},
        },
        want_native=True, want_apple=False, want_web=True,
    )
    # ⑤ compare failure or >= 300 files fails open for both lanes.
    lane_run(
        "lane-compare-300-files-fail-open",
        main_runs=[native_main_run(1108, base_a, ts=iso_recent)],
        main_jobs_by_id={1108: {"jobs": [native_main_job("macos-native", completed_at=iso_recent)]}},
        compare_by_base={base_a: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "docs/a.md"}] * 300}},
        want_native=True, want_apple=True, want_web=True,
    )
    lane_run(
        "lane-compare-error-fail-open",
        main_runs=[native_main_run(1109, base_a, ts=iso_recent)],
        main_jobs_by_id={1109: {"jobs": [native_main_job("macos-native", completed_at=iso_recent)]}},
        compare_by_base={base_a: ApiError("compare 500")},
        want_native=True, want_apple=True, want_web=True,
    )

    # ⑥ Single-hop parent PR web-shaders-metal coverage reuse (real patterns + adversarial matrix).
    iso_6h_future = datetime.fromtimestamp(now + 1, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    iso_6h_edge = datetime.fromtimestamp(now - WEB_SHADERS_CACHE_MAX_AGE_S - 1, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    ws_parent_tree = "d" * 40
    ws_parent_pr = "7" * 40
    ws_gp = "e" * 40

    def check_parent_web_shaders(
        case: str,
        *,
        want_tuple: tuple[bool, bool, bool] = (True, True, True),
        head_files: list[dict] | None = None,
        parent_files: list[dict] | None = None,
        before_mode: str = "skipped",
        older_mode: str = "full",
        older_ts: str = iso_4h,
        full_pr: bool = False,
        expect_parent_id: bool = False,
        expect_compare_path: str | None = None,
        expect_web_reason: str | None = None,
    ) -> list[str]:
        nonlocal scenarios
        scenarios += 1
        h_files = head_files if head_files is not None else [
            {"filename": "packages/host/native/apple_text.m", "status": "modified"},
            {"filename": "packages/host/tests/apple_text_test.m", "status": "modified"},
        ]
        p_files = parent_files if parent_files is not None else [
            {"filename": "scripts/ci-macos-relevant.py", "status": "modified"},
        ]
        pr_run: dict = {
            "id": 202,
            "event": "pull_request",
            "status": "completed",
            "conclusion": "success",
            "created_at": iso_recent,
            "run_attempt": 2,
            "head_sha": ws_parent_pr,
            "repository": {"full_name": repo},
            "head_commit": {"id": ws_parent_pr, "tree_id": ws_parent_tree},
            "head_repository": {"full_name": repo},
            "pull_requests": [{
                "number": 202,
                "url": f"https://api.github.com/repos/{repo}/pulls/202",
                "base": {"sha": ws_gp, "ref": "main", "repo": {"url": f"https://api.github.com/repos/{repo}"}},
                "head": {"sha": ws_parent_pr, "repo": {"url": f"https://api.github.com/repos/{repo}"}},
            }],
        }
        pr_pull: dict = {
            "number": 202,
            "url": f"https://api.github.com/repos/{repo}/pulls/202",
            "head": {"sha": ws_parent_pr, "repo": {"full_name": repo}},
            "base": {"sha": ws_gp, "ref": "main", "repo": {"full_name": repo}},
        }
        pr_native = web_shaders_pr_job(full_conclusion="success" if full_pr else "skipped", web_conclusion="success")
        pr_native.update(run_id=202, head_sha=ws_parent_pr, run_attempt=2, completed_at=iso_recent)
        pr_native["steps"].insert(-1, {
            "name": MACOS_NATIVE_EXEC_STEP,
            "status": "completed",
            "conclusion": "success",
            "completed_at": iso_recent,
        })
        pr_native["steps"][-1]["completed_at"] = iso_recent
        pr_gate = make_gate_job("ci.yml", run_id=202, head_sha=ws_parent_pr, run_attempt=1)
        pr_jobs_list = [pr_gate, pr_native]
        pr_runs_list = [pr_run]

        tip = {"sha": head, "parents": [{"sha": before}], "commit": {"tree": {"sha": tree}}}
        base = {"sha": before, "parents": [{"sha": ws_gp}], "commit": {"tree": {"sha": ws_parent_tree}}}
        cmp_before: dict = {
            "status": "ahead",
            "total_commits": 1,
            "ahead_by": 1,
            "behind_by": 0,
            "commits": [tip],
            "base_commit": base,
            "files": h_files,
        }
        cmp_older: object = {
            "status": "ahead",
            "total_commits": 2,
            "ahead_by": 2,
            "behind_by": 0,
            "commits": [base, tip],
            "base_commit": {"sha": ws_gp},
            "files": p_files + h_files,
        }
        ancestry: dict = {
            "status": "ahead",
            "total_commits": 1,
            "ahead_by": 1,
            "behind_by": 0,
            "commits": [{"sha": ws_parent_pr, "parents": [{"sha": ws_gp}], "commit": {"tree": {"sha": ws_parent_tree}}}],
            "base_commit": {"sha": ws_gp},
            "files": list(p_files),
        }

        before_push = native_main_run(1201, before, ts=iso_recent)
        before_push.update(repository={"full_name": repo}, run_attempt=1)
        if before_mode == "skipped":
            before_job: dict | None = native_main_job("macos-native", conclusion="skipped", completed_at=iso_recent)
        elif before_mode == "apple_only":
            before_job = partial_main_job(PARTIAL_APPLE_NATIVE_STEP, iso_recent)
        elif before_mode == "missing":
            before_job = None
        elif before_mode == "failed":
            before_job = native_main_job("macos-native", conclusion="failure", completed_at=iso_recent)
        else:
            raise AssertionError(before_mode)
        if before_job is not None:
            before_job.update(run_id=1201, head_sha=before, run_attempt=1)

        main_runs_list = [before_push]
        main_jobs_map: dict[int, dict] = {
            1201: {"jobs": [] if before_job is None else [before_job], "total_count": 0 if before_job is None else 1}
        }
        if older_mode != "none":
            older_push = native_main_run(1202, ws_gp, ts=older_ts)
            older_push.update(repository={"full_name": repo}, run_attempt=1)
            main_runs_list.append(older_push)
            if older_mode == "full":
                oj = native_main_job("macos-native", completed_at=older_ts)
                oj.update(run_id=1202, head_sha=ws_gp, run_attempt=1)
                main_jobs_map[1202] = {"jobs": [oj], "total_count": 1}
            elif older_mode == "skipped":
                oj = native_main_job("macos-native", conclusion="skipped", completed_at=older_ts)
                oj.update(run_id=1202, head_sha=ws_gp, run_attempt=1)
                main_jobs_map[1202] = {"jobs": [oj], "total_count": 1}
            elif older_mode == "failed":
                oj = native_main_job("macos-native", conclusion="failure", completed_at=older_ts)
                oj.update(run_id=1202, head_sha=ws_gp, run_attempt=1)
                main_jobs_map[1202] = {"jobs": [oj], "total_count": 1}
            elif older_mode == "compare_error":
                oj = native_main_job("macos-native", completed_at=older_ts)
                oj.update(run_id=1202, head_sha=ws_gp, run_attempt=1)
                main_jobs_map[1202] = {"jobs": [oj], "total_count": 1}
                cmp_older = ApiError("compare 500")
            elif older_mode == "compare_300":
                oj = native_main_job("macos-native", completed_at=older_ts)
                oj.update(run_id=1202, head_sha=ws_gp, run_attempt=1)
                main_jobs_map[1202] = {"jobs": [oj], "total_count": 1}
                cmp_older = {
                    "status": "ahead",
                    "total_commits": 2,
                    "ahead_by": 2,
                    "behind_by": 0,
                    "commits": [base, tip],
                    "base_commit": {"sha": ws_gp},
                    "files": [{"filename": "docs/a.md", "status": "modified"}] * 300,
                }
            else:
                raise AssertionError(older_mode)

        exec_step = pr_native["steps"][-2]
        marker = pr_native["steps"][-1]
        jobs_total_delta = 0
        raise_pr_jobs = False

        def apply_mutation() -> None:
            nonlocal jobs_total_delta, raise_pr_jobs, ancestry
            if case in ("valid", "post-merge empty pull_requests"):
                if case == "post-merge empty pull_requests":
                    pr_run["pull_requests"] = []
            elif case == "head touches web/host.js":
                cmp_before["files"] = [{"filename": "web/host.js", "status": "modified"}]
            elif case == "rename into WEB_SHADERS_INVALIDATE":
                cmp_before["files"] = [{"filename": "web/host.js", "status": "renamed", "previous_filename": "docs/a.md"}]
            elif case == "rename out of WEB_SHADERS_INVALIDATE":
                cmp_before["files"] = [{"filename": "docs/a.md", "status": "renamed", "previous_filename": "web/host.js"}]
            elif case == "two-hop total_commits=2":
                cmp_before["total_commits"] = 2
                cmp_before["ahead_by"] = 2
                cmp_before["commits"] = [base, tip]
            elif case == "two-hop 2 commits":
                cmp_before["commits"] = [base, tip]
            elif case == "tip merge commit":
                tip["parents"] = [{"sha": before}, {"sha": ws_gp}]
            elif case == "parent merge commit":
                base["parents"] = [{"sha": ws_gp}, {"sha": "f" * 40}]
            elif case == "parent missing grandparent":
                base["parents"] = []
            elif case == "failed before push":
                before_push["conclusion"] = "failure"
            elif case == "wrong before push sha":
                before_push["head_sha"] = head
            elif case == "over 6h marker":
                pr_run["created_at"] = iso_6h_edge
                exec_step["completed_at"] = iso_6h_edge
                marker["completed_at"] = iso_6h_edge
            elif case == "over 24h PR":
                pr_run["created_at"] = iso_pr_expired
            elif case == "future PR":
                pr_run["created_at"] = iso_6h_future
            elif case == "future job":
                pr_native["completed_at"] = iso_6h_future
            elif case == "future marker":
                marker["completed_at"] = iso_6h_future
            elif case == "missing marker":
                pr_native["steps"] = [
                    {"name": "Checkout invar", "status": "completed", "conclusion": "success"},
                    exec_step,
                ]
            elif case == "full without web marker":
                pr_native["steps"] = [
                    {"name": "Checkout invar", "status": "completed", "conclusion": "success"},
                    exec_step,
                    {"name": FULL_COVERAGE_STEPS["macos-native"], "status": "completed", "conclusion": "success"},
                ]
            elif case == "skipped marker":
                marker["conclusion"] = "skipped"
            elif case == "failed marker":
                marker["conclusion"] = "failure"
            elif case == "unfinished marker":
                marker["status"] = "in_progress"
            elif case == "exec step skipped":
                exec_step["conclusion"] = "skipped"
            elif case == "exec step failure":
                exec_step["conclusion"] = "failure"
            elif case == "exec step absent":
                pr_native["steps"].remove(exec_step)
            elif case == "exec step duplicate":
                pr_native["steps"].insert(1, dict(exec_step))
            elif case == "exec step unfinished":
                exec_step["status"] = "in_progress"
            elif case == "exec step after marker":
                exec_step["completed_at"] = iso_6h_future
            elif case == "fork PR":
                pr_run["head_repository"]["full_name"] = "other/invar"
            elif case == "fork pull":
                pr_pull["head"]["repo"]["full_name"] = "other/invar"
            elif case == "PR wrong run repository":
                pr_run["repository"]["full_name"] = "other/invar"
            elif case == "PR missing run repository":
                pr_run.pop("repository")
            elif case == "PR wrong head_commit id":
                pr_run["head_commit"]["id"] = head
            elif case == "PR missing head_commit id":
                pr_run["head_commit"].pop("id")
            elif case == "PR wrong attached base sha":
                pr_run["pull_requests"][0]["base"]["sha"] = head
            elif case == "PR attached base ref wrong":
                pr_run["pull_requests"][0]["base"]["ref"] = "other"
            elif case == "PR attached head sha wrong":
                pr_run["pull_requests"][0]["head"]["sha"] = head
            elif case == "PR pull_requests len gt 1":
                pr_run["pull_requests"].append(dict(pr_run["pull_requests"][0], number=203))
            elif case == "PR pull_requests non-dict":
                pr_run["pull_requests"] = ["bad"]
            elif case == "wrong base ref":
                pr_pull["base"]["ref"] = "other"
            elif case == "wrong base sha":
                pr_pull["base"]["sha"] = head
            elif case == "wrong repo":
                pr_pull["base"]["repo"]["full_name"] = "other/invar"
            elif case == "wrong PR head":
                pr_pull["head"]["sha"] = head
            elif case == "diverged ancestry":
                ancestry["status"] = "diverged"
            elif case == "truncated jobs":
                jobs_total_delta = 1
            elif case == "bad gate":
                pr_gate["conclusion"] = "failure"
            elif case == "missing gate":
                pr_jobs_list.remove(pr_gate)
            elif case == "wrong attempt":
                pr_native["run_attempt"] = 1
            elif case == "wrong job run_id":
                pr_native["run_id"] = 999
            elif case == "failed native job":
                pr_native["conclusion"] = "failure"
            elif case == "skipped native job":
                pr_native["conclusion"] = "skipped"
            elif case == "newest failed same tree":
                pr_runs_list.insert(0, dict(pr_run, id=203, conclusion="failure"))
            elif case == "api error":
                raise_pr_jobs = True
            elif case == "compare 300 files":
                cmp_before["files"] = h_files * 150
            elif case == "cb ahead_by mismatch":
                cmp_before["ahead_by"] = 2
            elif case == "cb behind_by nonzero":
                cmp_before["behind_by"] = 1
            elif case == "cb flagged truncated":
                cmp_before["truncated"] = True
            elif case == "cg partial commits":
                assert isinstance(cmp_older, dict)
                cmp_older["commits"].pop()
            elif case == "cg inconsistent total":
                assert isinstance(cmp_older, dict)
                cmp_older["total_commits"] += 1
            elif case == "cg wrong base_commit":
                assert isinstance(cmp_older, dict)
                cmp_older["base_commit"]["sha"] = head
            elif case == "cg bad file status":
                assert isinstance(cmp_older, dict)
                cmp_older["files"][0]["status"] = "unknown"
            elif case == "cg ahead_by mismatch":
                assert isinstance(cmp_older, dict)
                cmp_older["ahead_by"] += 1
            elif case == "anc 300 files":
                ancestry["files"] = [{"filename": f"web/{i}.js", "status": "modified"} for i in range(300)]
            elif case == "anc flagged truncated":
                ancestry["truncated"] = True
            elif case == "anc partial commits":
                ancestry["commits"].pop()
            elif case == "anc inconsistent total":
                ancestry["total_commits"] += 1
            elif case == "anc wrong base_commit":
                ancestry["base_commit"]["sha"] = head
            elif case == "anc bad file status":
                ancestry["files"][0]["status"] = "unknown"
            elif case == "anc ahead_by mismatch":
                ancestry["ahead_by"] += 1
            elif case == "anc wrong tip tree":
                ancestry["commits"][-1]["commit"]["tree"]["sha"] = tree
            elif case == "anc missing tip tree":
                ancestry["commits"][-1]["commit"].pop("tree")
            elif case == "anc missing tip commit":
                ancestry["commits"][-1].pop("commit")
            elif case == "cg missing tip tree":
                assert isinstance(cmp_older, dict)
                cmp_older["commits"][-1]["commit"].pop("tree")
            elif case == "anc identical distinct sha":
                ancestry = {"status": "identical", "total_commits": 0, "commits": [], "files": []}
            elif case == "bjobs truncated":
                main_jobs_map[1201]["total_count"] += 1
            elif case == "bjobs duplicate failed then skipped":
                dup = dict(main_jobs_map[1201]["jobs"][0], conclusion="failure")
                main_jobs_map[1201]["jobs"].insert(0, dup)
                main_jobs_map[1201]["total_count"] += 1
            elif case == "bjobs missing repository":
                before_push.pop("repository")
            elif case == "bjobs missing run_attempt on run":
                before_push.pop("run_attempt")
            elif case == "bjobs missing run_id":
                main_jobs_map[1201]["jobs"][0].pop("run_id")
            elif case == "bjobs missing head_sha":
                main_jobs_map[1201]["jobs"][0].pop("head_sha")
            elif case == "bjobs missing run_attempt":
                main_jobs_map[1201]["jobs"][0].pop("run_attempt")
            elif case == "bjobs wrong run_attempt":
                main_jobs_map[1201]["jobs"][0]["run_attempt"] = 2
            elif case == "bjobs wrong run_id":
                main_jobs_map[1201]["jobs"][0]["run_id"] = 999
            elif case == "bjobs wrong head_sha":
                main_jobs_map[1201]["jobs"][0]["head_sha"] = head
            elif case == "bjobs wrong total_count type":
                main_jobs_map[1201]["total_count"] = True
            elif case == "gjobs truncated":
                main_jobs_map[1202]["total_count"] += 1
            elif case == "gjobs missing native":
                main_jobs_map[1202]["jobs"] = []
                main_jobs_map[1202]["total_count"] = 0
            elif case == "gjobs unfinished native":
                main_jobs_map[1202]["jobs"][0]["status"] = "in_progress"
            elif case == "gjobs duplicate failed then skipped":
                base_j = main_jobs_map[1202]["jobs"][0]
                base_j.update(conclusion="skipped", steps=[])
                main_jobs_map[1202]["jobs"].insert(0, dict(base_j, conclusion="failure"))
                main_jobs_map[1202]["total_count"] += 1
            elif case == "gjobs missing run_id":
                main_jobs_map[1202]["jobs"][0].pop("run_id")
            elif case == "gjobs missing head_sha":
                main_jobs_map[1202]["jobs"][0].pop("head_sha")
            elif case == "gjobs missing run_attempt":
                main_jobs_map[1202]["jobs"][0].pop("run_attempt")
            elif case == "gjobs wrong run_attempt":
                main_jobs_map[1202]["jobs"][0]["run_attempt"] = 2
            elif case == "gjobs wrong run_id":
                main_jobs_map[1202]["jobs"][0]["run_id"] = 999
            elif case == "gjobs wrong head_sha":
                main_jobs_map[1202]["jobs"][0]["head_sha"] = head
            elif case == "gjobs wrong total_count type":
                main_jobs_map[1202]["total_count"] = True
            elif case == "wrong tree":
                base["commit"]["tree"]["sha"] = "c" * 40
            elif case == "wrong tip":
                tip["sha"] = before
            elif case == "wrong tip parent":
                tip["parents"][0]["sha"] = ws_gp
            elif case == "wrong base commit sha":
                base["sha"] = head
            elif case == "wrong grandparent":
                base["parents"][0]["sha"] = head
            elif case == "missing file status":
                cmp_before["files"][0].pop("status")
            elif case == "main list non-dict row":
                main_runs_list.append(None)  # type: ignore[arg-type]
            elif case == "main list bad id":
                main_runs_list.append(dict(before_push, id=None))
            elif case == "main list zero id":
                main_runs_list.append(dict(before_push, id=0))
            elif case == "main list invalid created_at":
                main_runs_list.append(dict(before_push, id=1299, created_at="invalid", updated_at=iso_recent))
            elif case == "main list absent created_at valid updated_at":
                assert before_job is not None
                main_runs_list.append(dict(before_push, id=1299, created_at=None, updated_at=iso_recent, conclusion="failure"))
                main_jobs_map[1299] = {"jobs": [dict(before_job, run_id=1299, conclusion="failure")], "total_count": 1}
            elif case == "main list 13 in-window runs":
                for extra in range(12):
                    eid = 1300 + extra
                    main_runs_list.append(dict(before_push, id=eid))
                    main_jobs_map[eid] = {"jobs": [dict(before_job, run_id=eid, conclusion="skipped")], "total_count": 1}
            elif case == "main list 20 no older":
                for extra in range(18):
                    main_runs_list.append(dict(before_push, id=1400 + extra, event="pull_request"))
            elif case == "ancestry single commit wrong parent":
                ancestry["commits"][0]["parents"][0]["sha"] = head
            elif case == "ancestry multi-parent merge PR":
                c1 = {"sha": "1" * 40, "parents": [{"sha": ws_gp}], "commit": {"tree": {"sha": "3" * 40}}}
                c2 = {"sha": "2" * 40, "parents": [{"sha": ws_gp}], "commit": {"tree": {"sha": "4" * 40}}}
                ancestry.update(
                    total_commits=3,
                    ahead_by=3,
                    commits=[c1, c2, {"sha": ws_parent_pr, "parents": [{"sha": c1["sha"]}, {"sha": c2["sha"]}], "commit": {"tree": {"sha": ws_parent_tree}}}],
                )
            elif case == "cg first commit null":
                assert isinstance(cmp_older, dict)
                cmp_older["commits"][0] = None
            elif case == "cg tip wrong parent":
                assert isinstance(cmp_older, dict)
                cmp_older["commits"][-1]["parents"][0]["sha"] = ws_gp
            elif case == "cg duplicate commit sha":
                assert isinstance(cmp_older, dict)
                cmp_older.update(total_commits=3, ahead_by=3, commits=[base, dict(base), tip])
            elif case == "PR exec started_at after ended":
                exec_step["started_at"] = iso_6h_future
            elif case == "PR exec number after marker":
                exec_step["number"] = 18
                marker["number"] = 17
            elif case == "parent push in future":
                before_push["created_at"] = iso_6h_future
            else:
                raise AssertionError(f"unknown case {case}")

        mutations = [
            "valid",
            "post-merge empty pull_requests",
            "ancestry multi-parent merge PR",
            "head touches web/host.js",
            "rename into WEB_SHADERS_INVALIDATE",
            "rename out of WEB_SHADERS_INVALIDATE",
            "two-hop total_commits=2",
            "two-hop 2 commits",
            "tip merge commit",
            "parent merge commit",
            "parent missing grandparent",
            "failed before push",
            "wrong before push sha",
            "over 6h marker",
            "over 24h PR",
            "future PR",
            "future job",
            "future marker",
            "missing marker",
            "full without web marker",
            "skipped marker",
            "failed marker",
            "unfinished marker",
            "exec step skipped",
            "exec step failure",
            "exec step absent",
            "exec step duplicate",
            "exec step unfinished",
            "exec step after marker",
            "fork PR",
            "fork pull",
            "PR wrong run repository",
            "PR missing run repository",
            "PR wrong head_commit id",
            "PR missing head_commit id",
            "PR wrong attached base sha",
            "PR attached base ref wrong",
            "PR attached head sha wrong",
            "PR pull_requests len gt 1",
            "PR pull_requests non-dict",
            "wrong base ref",
            "wrong base sha",
            "wrong repo",
            "wrong PR head",
            "diverged ancestry",
            "truncated jobs",
            "bad gate",
            "missing gate",
            "wrong attempt",
            "wrong job run_id",
            "failed native job",
            "skipped native job",
            "newest failed same tree",
            "api error",
            "compare 300 files",
            "cb ahead_by mismatch",
            "cb behind_by nonzero",
            "cb flagged truncated",
            "cg partial commits",
            "cg inconsistent total",
            "cg wrong base_commit",
            "cg bad file status",
            "cg ahead_by mismatch",
            "anc 300 files",
            "anc flagged truncated",
            "anc partial commits",
            "anc inconsistent total",
            "anc wrong base_commit",
            "anc bad file status",
            "anc ahead_by mismatch",
            "anc wrong tip tree",
            "anc missing tip tree",
            "anc missing tip commit",
            "cg missing tip tree",
            "anc identical distinct sha",
            "bjobs truncated",
            "bjobs duplicate failed then skipped",
            "bjobs missing repository",
            "bjobs missing run_attempt on run",
            "bjobs missing run_id",
            "bjobs missing head_sha",
            "bjobs missing run_attempt",
            "bjobs wrong run_attempt",
            "bjobs wrong run_id",
            "bjobs wrong head_sha",
            "bjobs wrong total_count type",
            "gjobs truncated",
            "gjobs missing native",
            "gjobs unfinished native",
            "gjobs duplicate failed then skipped",
            "gjobs missing run_id",
            "gjobs missing head_sha",
            "gjobs missing run_attempt",
            "gjobs wrong run_attempt",
            "gjobs wrong run_id",
            "gjobs wrong head_sha",
            "gjobs wrong total_count type",
            "wrong tree",
            "wrong tip",
            "wrong tip parent",
            "wrong base commit sha",
            "wrong grandparent",
            "missing file status",
            "main list non-dict row",
            "main list bad id",
            "main list zero id",
            "main list invalid created_at",
            "main list 13 in-window runs",
            "main list 20 no older",
            "ancestry single commit wrong parent",
            "cg first commit null",
            "cg tip wrong parent",
            "cg duplicate commit sha",
            "PR exec started_at after ended",
            "PR exec number after marker",
            "parent push in future",
        ]
        apply_mutation()

        calls: list[str] = []
        base_mock = make_mock(
            pr_runs={"workflow_runs": pr_runs_list},
            main_runs={"workflow_runs": main_runs_list, "total_count": len(main_runs_list)},
            main_jobs_by_id=main_jobs_map,
            compare_by_base={before: cmp_before, ws_gp: cmp_older},
            calls_out=calls,
        )

        def fetch(path: str) -> object:
            if path.endswith(f"compare/{ws_gp}...{head}") and isinstance(cmp_older, Exception):
                calls.append(path)
                raise cmp_older
            if path.endswith(f"commits/{ws_parent_pr}/pulls"):
                calls.append(path)
                return [pr_pull]
            if path.endswith(f"compare/{ws_gp}...{ws_parent_pr}"):
                calls.append(path)
                return ancestry
            if "runs/202/jobs" in path:
                calls.append(path)
                if raise_pr_jobs:
                    raise ApiError("timeout")
                return {"jobs": pr_jobs_list, "total_count": len(pr_jobs_list) + jobs_total_delta}
            return base_mock(path)

        lanes: dict[str, Decision] = {}
        got = evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-native"],
            now_epoch=now,
            macos_native_lanes=lanes,
            fetcher=fetch,
        )
        got_tuple = (got["macos-native"].run, lanes["apple_native"].run, lanes["web_shaders"].run)
        if got_tuple != want_tuple:
            errors.append(f"parent-web {case}: got {got_tuple} ({got}, {lanes}), expected {want_tuple}")
        if expect_parent_id and "202" not in lanes["web_shaders"].reason:
            errors.append(f"parent-web {case}: missing parent PR run id in {lanes['web_shaders'].reason!r}")
        if expect_compare_path is not None and not any(expect_compare_path in c for c in calls):
            errors.append(f"parent-web {case}: expected call {expect_compare_path!r} in {calls}")
        if expect_web_reason is not None and expect_web_reason not in lanes["web_shaders"].reason:
            errors.append(f"parent-web {case}: expected {expect_web_reason!r} in {lanes['web_shaders'].reason!r}")
        return mutations

    # Real case 1: a13ab18e (parent apple-native-only + PR web-shaders-metal; head changes apple_text.{m,test.m})
    check_parent_web_shaders(
        "valid",
        before_mode="apple_only",
        older_mode="full",
        want_tuple=(True, True, False),
        expect_parent_id=True,
    )
    # Real case 2: d2b61950 (parent skipped + PR web-shaders-metal; head only changes packages/ui/src/corners.pion)
    check_parent_web_shaders(
        "valid",
        head_files=[{"filename": "packages/ui/src/corners.pion", "status": "modified"}],
        parent_files=[{"filename": "web/host.js", "status": "modified"}],
        before_mode="skipped",
        older_mode="full",
        older_ts=iso_recent,
        want_tuple=(False, False, False),
        expect_parent_id=True,
    )
    # Real case 3: 2cc01681 (parent skipped + PR web-shaders-metal; head changes ios_app.m / ios_ime.h / ios_ime_test.m)
    check_parent_web_shaders(
        "valid",
        head_files=[
            {"filename": "packages/host/native/ios_app.m", "status": "modified"},
            {"filename": "packages/host/native/ios_ime.h", "status": "modified"},
            {"filename": "packages/host/tests/ios_ime_test.m", "status": "modified"},
        ],
        parent_files=[{"filename": "web/host.js", "status": "modified"}],
        before_mode="skipped",
        older_mode="full",
        want_tuple=(True, True, False),
        expect_parent_id=True,
    )
    # No earlier <6h main web-shaders baseline (all skipped) -> single-hop parent PR still covers web-shaders.
    check_parent_web_shaders(
        "valid",
        before_mode="skipped",
        older_mode="skipped",
        want_tuple=(True, True, False),
        expect_parent_id=True,
    )
    check_parent_web_shaders(
        "valid",
        before_mode="skipped",
        older_mode="none",
        want_tuple=(True, True, False),
        expect_parent_id=True,
    )
    # Non-bypassable main baseline / parent job failures.
    check_parent_web_shaders(
        "valid",
        before_mode="skipped",
        older_mode="failed",
        want_tuple=(True, True, True),
    )
    check_parent_web_shaders(
        "valid",
        before_mode="failed",
        older_mode="full",
        want_tuple=(True, True, True),
    )
    check_parent_web_shaders(
        "valid",
        before_mode="missing",
        older_mode="full",
        want_tuple=(True, True, True),
    )
    check_parent_web_shaders(
        "valid",
        before_mode="skipped",
        older_mode="compare_error",
        want_tuple=(True, True, True),
        expect_compare_path=f"compare/{ws_gp}...{head}",
        expect_web_reason="compare since web-shaders main run 1202",
    )
    check_parent_web_shaders(
        "valid",
        before_mode="skipped",
        older_mode="compare_300",
        want_tuple=(True, True, True),
        expect_compare_path=f"compare/{ws_gp}...{head}",
        expect_web_reason="compare since web-shaders main run 1202",
    )
    # Full PR missing PARTIAL_WEB_SHADERS_STEP must fail closed.
    check_parent_web_shaders(
        "full without web marker",
        before_mode="skipped",
        older_mode="full",
        full_pr=True,
        want_tuple=(True, True, True),
    )
    # Absent created_at with valid updated_at must still be inspected (not skipped as incomplete).
    check_parent_web_shaders(
        "main list absent created_at valid updated_at",
        before_mode="skipped",
        older_mode="skipped",
        want_tuple=(True, True, True),
        expect_web_reason="1299",
    )
    # Full adversarial mutation matrix.
    ws_allow = {"valid", "post-merge empty pull_requests", "ancestry multi-parent merge PR"}
    for ws_case in check_parent_web_shaders("valid", want_tuple=(True, True, False), expect_parent_id=True):
        if ws_case == "valid":
            continue
        if ws_case in ws_allow:
            check_parent_web_shaders(ws_case, want_tuple=(True, True, False), expect_parent_id=True)
        else:
            check_parent_web_shaders(ws_case, want_tuple=(True, True, True))

    # --- cache-warm-only, per_page=100, CSTUB_HASH parity, and C1 -> C2 safety ---
    def expect_warm(
        name: str,
        got: dict[str, Decision],
        warm: dict[str, Decision],
        want_run: dict[str, bool],
        want_warm: dict[str, bool],
    ) -> None:
        nonlocal scenarios
        scenarios += 1
        for job, wr in want_run.items():
            d = got.get(job)
            if d is None or d.run != wr:
                errors.append(f"{name} run[{job}]: got {d}, expected run={wr}")
        for job, ww in want_warm.items():
            wd = warm.get(job)
            if wd is None or wd.run != ww:
                errors.append(f"{name} warm[{job}]: got {wd}, expected warm={ww}")

    def make_pr_jobs_full(
        *,
        native_steps: list[dict] | None = None,
        smoke_steps: list[dict] | None = None,
        arm64_conclusion: str = "success",
        arm64_steps: list[dict] | None = None,
        native_conclusion: str = "success",
        smoke_conclusion: str = "success",
    ) -> dict:
        if native_steps is None:
            native_steps = full_steps("macos-native") + [
                {"name": PARTIAL_WEB_SHADERS_STEP, "status": "completed", "conclusion": "success"},
                {"name": PARTIAL_APPLE_NATIVE_STEP, "status": "completed", "conclusion": "success"},
            ]
        if smoke_steps is None:
            smoke_steps = full_steps("macos-smoke")
        if arm64_steps is None:
            arm64_steps = full_steps("macos-arm64")
        return {
            "jobs": [
                make_gate_job("ci.yml"),
                {
                    "name": "macos-arm64",
                    "status": "completed",
                    "conclusion": arm64_conclusion,
                    "completed_at": iso_recent,
                    "steps": arm64_steps,
                },
                {
                    "name": "macos-smoke",
                    "status": "completed",
                    "conclusion": smoke_conclusion,
                    "completed_at": iso_recent,
                    "steps": smoke_steps,
                },
                {
                    "name": "macos-native",
                    "status": "completed",
                    "conclusion": native_conclusion,
                    "completed_at": iso_recent,
                    "steps": native_steps,
                },
            ]
        }

    # 1) per_page=100 in PR runs query URL
    calls_100: list[str] = []
    evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-arm64"], fetcher=make_mock(calls_out=calls_100), now_epoch=now,
    )
    scenarios += 1
    if not any("event=pull_request&status=completed&per_page=100" in c for c in calls_100):
        errors.append(f"pr-runs-per-page-100: query missing per_page=100 in {calls_100}")

    # 2) ci.yml CSTUB_HASH parity and warm-only step names
    if workflow_text:
        scenarios += 1
        mac_smoke_body = re.search(r"^  macos-smoke:\n(.*?)(?=^  [\w-]+:|\Z)", workflow_text, re.M | re.S)
        cstub_match = (
            re.search(r"CSTUB_HASH: \$\{\{ hashFiles\(([^)]+)\) \}\}", mac_smoke_body.group(1))
            if mac_smoke_body else None
        )
        if not cstub_match:
            errors.append("ci.yml macos-smoke missing CSTUB_HASH hashFiles(...) definition")
        else:
            parsed_pats = tuple(re.findall(r"'([^']+)'", cstub_match.group(1)))
            if parsed_pats != MACOS_CSTUB_HASH_PATTERNS:
                errors.append(
                    f"MACOS_CSTUB_HASH_PATTERNS drift vs ci.yml:\n  py={MACOS_CSTUB_HASH_PATTERNS}\n  yml={parsed_pats}"
                )
        scenarios += 1
        for job_name, step_list in (
            ("macos-arm64", (WARM_ONLY_ARM64_MODE_STEP, WARM_ONLY_ARM64_SAVED_STEP)),
            ("macos-smoke", (WARM_ONLY_SMOKE_MODE_STEP, WARM_ONLY_SMOKE_STEP)),
            ("macos-native", (WARM_ONLY_NATIVE_MODE_STEP, WARM_ONLY_APPLE_NATIVE_STEP)),
        ):
            jbody = re.search(rf"^  {re.escape(job_name)}:\n(.*?)(?=^  [\w-]+:|\Z)", workflow_text, re.M | re.S)
            for sname in step_list:
                if not jbody or f"- name: {sname}\n" not in jbody.group(1):
                    errors.append(f"ci.yml {job_name} missing warm-only step {sname!r}")

    # 3) path_invalidates_macos_cstub_cdylib ordered glob semantics
    for cpath, want_hit in (
        ("packages/host/native/mac_app.m", True),
        ("packages/host/native/apple_views.m", True),
        ("packages/host/native/corner.sl", True),
        ("packages/host/compat/pion_mb_compat.c", True),
        ("packages/host/pion.toml", True),
        ("examples/embed_host/guest/pion.toml", True),
        ("packages/host/native/win_backdrop.h", False),
        ("packages/host/native/linux_host.c", False),
        ("packages/host/native/ios_app.m", False),
        ("packages/host/tests/mac_update_kill_test.m", False),
        ("packages/host_remote/tests/consumer.m", False),
        ("packages/host_remote/tests/bench_hair/a.h", False),
        ("examples/jsx_app/src/main.pion", False),
        ("packages/host/compat/README.md", False),
    ):
        scenarios += 1
        got_hit = path_invalidates_macos_cstub_cdylib(cpath)
        if got_hit != want_hit:
            errors.append(f"cstub-hash[{cpath}]: got {got_hit}, expected {want_hit}")

    # 4) CORE_CAS_PACKAGES change -> macos-arm64 warm-only; smoke/native reuse
    warm_res: dict[str, Decision] = {}
    lanes_res: dict[str, Decision] = {}
    got_core = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-arm64", "macos-smoke", "macos-native"],
        fetcher=make_mock(
            pr_jobs=make_pr_jobs_full(),
            compare={"status": "ahead", "files": [{"filename": "packages/view/src/layout.pion"}]},
        ),
        now_epoch=now, macos_native_lanes=lanes_res, macos_cache_warm_only=warm_res,
    )
    expect_warm(
        "warm-only-core-cas", got_core, warm_res,
        {"macos-arm64": True, "macos-smoke": False, "macos-native": False},
        {"macos-arm64": True, "macos-smoke": False, "macos-native": False},
    )

    # 5) mac_app.m (in CSTUB_HASH + smoke + arm64 + native) -> all 3 enter warm-only
    warm_res, lanes_res = {}, {}
    got_mac = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-arm64", "macos-smoke", "macos-native"],
        fetcher=make_mock(
            pr_jobs=make_pr_jobs_full(),
            compare={"status": "ahead", "files": [{"filename": "packages/host/native/mac_app.m"}]},
        ),
        now_epoch=now, macos_native_lanes=lanes_res, macos_cache_warm_only=warm_res,
    )
    expect_warm(
        "warm-only-mac-app-all-three", got_mac, warm_res,
        {"macos-arm64": True, "macos-smoke": True, "macos-native": True},
        {"macos-arm64": True, "macos-smoke": True, "macos-native": True},
    )

    # 6) Non-CSTUB_HASH macos-smoke input (examples/jsx_app/src/main.pion) skips directly (0s)
    warm_res, lanes_res = {}, {}
    got_jsx = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-arm64", "macos-smoke", "macos-native"],
        fetcher=make_mock(
            pr_jobs=make_pr_jobs_full(),
            compare={"status": "ahead", "files": [{"filename": "examples/jsx_app/src/main.pion"}]},
        ),
        now_epoch=now, macos_native_lanes=lanes_res, macos_cache_warm_only=warm_res,
    )
    expect_warm(
        "smoke-skip-non-cstub-input", got_jsx, warm_res,
        {"macos-arm64": False, "macos-smoke": False, "macos-native": False},
        {"macos-arm64": False, "macos-smoke": False, "macos-native": False},
    )

    # 7) Fork PR rejected (never warm-only)
    warm_res, lanes_res = {}, {}
    fork_pr_runs = {
        "workflow_runs": [{
            "id": 101, "event": "pull_request", "status": "completed", "conclusion": "success",
            "created_at": iso_recent, "updated_at": iso_recent, "run_attempt": 1, "head_sha": pr_head,
            "head_repository": {"full_name": "external/invar-fork"},
            "head_commit": {"tree_id": tree}, "pull_requests": [],
        }]
    }
    got_fork = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-arm64", "macos-smoke", "macos-native"],
        fetcher=make_mock(
            pr_runs=fork_pr_runs,
            pr_jobs=make_pr_jobs_full(),
            compare={"status": "ahead", "files": [{"filename": "packages/host/native/mac_app.m"}]},
        ),
        now_epoch=now, macos_native_lanes=lanes_res, macos_cache_warm_only=warm_res,
    )
    expect_warm(
        "warm-only-reject-fork-pr", got_fork, warm_res,
        {"macos-arm64": True, "macos-smoke": True, "macos-native": True},
        {"macos-arm64": False, "macos-smoke": False, "macos-native": False},
    )

    # 8) PR skipped by ci-pr-reuse.py or missing coverage marker rejected
    warm_res, lanes_res = {}, {}
    got_skipped = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-arm64", "macos-smoke", "macos-native"],
        fetcher=make_mock(
            pr_jobs=make_pr_jobs_full(
                arm64_conclusion="skipped",
                smoke_steps=[],
                native_steps=[{"name": "Tested merge abc", "status": "completed", "conclusion": "success"}],
            ),
            compare={"status": "ahead", "files": [{"filename": "packages/host/native/mac_app.m"}]},
        ),
        now_epoch=now, macos_native_lanes=lanes_res, macos_cache_warm_only=warm_res,
    )
    expect_warm(
        "warm-only-reject-skipped-and-missing-markers", got_skipped, warm_res,
        {"macos-arm64": True, "macos-smoke": True, "macos-native": True},
        {"macos-arm64": False, "macos-smoke": False, "macos-native": False},
    )

    # 9) PR macos-native carrying warm-only marker instead of real test step rejected
    warm_res, lanes_res = {}, {}
    got_warm_marker_pr = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-native"],
        fetcher=make_mock(
            pr_jobs=make_pr_jobs_full(
                native_steps=[
                    {"name": WARM_ONLY_APPLE_NATIVE_STEP, "status": "completed", "conclusion": "success"},
                    {"name": PARTIAL_WEB_SHADERS_STEP, "status": "completed", "conclusion": "success"},
                ],
            ),
            compare={"status": "ahead", "files": [{"filename": "packages/host/native/mac_app.m"}]},
        ),
        now_epoch=now, macos_native_lanes=lanes_res, macos_cache_warm_only=warm_res,
    )
    expect_warm(
        "warm-only-reject-warm-marker-on-pr", got_warm_marker_pr, warm_res,
        {"macos-native": True},
        {"macos-native": False},
    )

    # 10) Meta-infra paths force fail-open full run (never warm-only, never non-cstub smoke skip)
    for meta_path in (
        ".github/workflows/ci.yml",
        ".pion-rev",
        "scripts/pion-rev.sh",
        "scripts/ci-main-reuse.py",
        "scripts/check-ios-host.sh",
        "scripts/ci-pr-reuse.py",
    ):
        warm_res, lanes_res = {}, {}
        got_meta = evaluate_reuse(
            repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
            jobs=["macos-arm64", "macos-smoke", "macos-native"],
            fetcher=make_mock(
                pr_jobs=make_pr_jobs_full(),
                compare={
                    "status": "ahead",
                    "files": [
                        {"filename": "packages/host/native/mac_app.m"},
                        {"filename": meta_path},
                    ],
                },
            ),
            now_epoch=now, macos_native_lanes=lanes_res, macos_cache_warm_only=warm_res,
        )
        expect_warm(
            f"warm-only-meta-failopen[{meta_path}]", got_meta, warm_res,
            {"macos-arm64": True, "macos-smoke": True, "macos-native": True},
            {"macos-arm64": False, "macos-smoke": False, "macos-native": False},
        )

    # 11) macos-native with web-shaders still required (lane_web.run=True) never enters warm-only
    warm_res, lanes_res = {}, {}
    got_web_req = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-native"],
        fetcher=make_mock(
            pr_jobs=make_pr_jobs_full(
                native_steps=[
                    {"name": PARTIAL_APPLE_NATIVE_STEP, "status": "completed", "conclusion": "success"},
                ],
            ),
            compare={"status": "ahead", "files": [{"filename": "web/host.js"}]},
        ),
        now_epoch=now, macos_native_lanes=lanes_res, macos_cache_warm_only=warm_res,
    )
    expect_warm(
        "warm-only-native-requires-web-shaders", got_web_req, warm_res,
        {"macos-native": True},
        {"macos-native": False},
    )

    # 12) C1 -> C2 rolling freshness & Path B safety
    c1_sha = "5" * 40
    c1_main_runs = {
        "workflow_runs": [{
            "id": 301, "event": "push", "head_branch": "main", "status": "completed", "conclusion": "success",
            "created_at": iso_recent, "updated_at": iso_recent, "head_sha": c1_sha,
            "run_attempt": 1, "repository": {"full_name": repo},
        }]
    }
    # C1 arm64 warm-only WITH saved marker satisfies C2 Step 4
    c1_arm64_saved = {
        "jobs": [
            {
                "name": "macos-arm64", "status": "completed", "conclusion": "success",
                "completed_at": iso_recent, "run_id": 301, "head_sha": c1_sha, "run_attempt": 1,
                "steps": [
                    {"name": WARM_ONLY_ARM64_MODE_STEP, "status": "completed", "conclusion": "success"},
                    {"name": WARM_ONLY_ARM64_SAVED_STEP, "status": "completed", "conclusion": "success"},
                ],
            },
            {
                "name": "macos-native", "status": "completed", "conclusion": "success",
                "completed_at": iso_recent, "run_id": 301, "head_sha": c1_sha, "run_attempt": 1,
                "steps": [
                    {"name": WARM_ONLY_NATIVE_MODE_STEP, "status": "completed", "conclusion": "success"},
                    {"name": WARM_ONLY_APPLE_NATIVE_STEP, "status": "completed", "conclusion": "success"},
                ],
            },
        ],
        "total_count": 2,
    }
    expect(
        "c1-warm-saved-satisfies-c2-step4",
        evaluate_reuse(
            repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
            jobs=["macos-arm64", "macos-native"],
            fetcher=make_mock(main_runs=c1_main_runs, main_jobs_by_id={301: c1_arm64_saved}),
            now_epoch=now,
        ),
        {"macos-arm64": False, "macos-native": False},
    )
    # C1 arm64 & native warm-only WITHOUT saved marker force C2 Step 4 fail-open (run=True)
    c1_unsaved = {
        "jobs": [
            {
                "name": "macos-arm64", "status": "completed", "conclusion": "success",
                "completed_at": iso_recent, "run_id": 301, "head_sha": c1_sha, "run_attempt": 1,
                "steps": [
                    {"name": WARM_ONLY_ARM64_MODE_STEP, "status": "completed", "conclusion": "success"},
                ],
            },
            {
                "name": "macos-native", "status": "completed", "conclusion": "success",
                "completed_at": iso_recent, "run_id": 301, "head_sha": c1_sha, "run_attempt": 1,
                "steps": [
                    {"name": WARM_ONLY_NATIVE_MODE_STEP, "status": "completed", "conclusion": "success"},
                ],
            },
        ],
        "total_count": 2,
    }
    expect(
        "c1-warm-unsaved-fails-open-c2",
        evaluate_reuse(
            repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
            jobs=["macos-arm64", "macos-native"],
            fetcher=make_mock(main_runs=c1_main_runs, main_jobs_by_id={301: c1_unsaved}),
            now_epoch=now,
        ),
        {"macos-arm64": True, "macos-native": True},
    )
    # C1 smoke warm-only does NOT satisfy has_full_coverage
    scenarios += 1
    if has_full_coverage("macos-smoke", {"steps": [{"name": WARM_ONLY_SMOKE_STEP, "status": "completed", "conclusion": "success"}]}):
        errors.append("c1-smoke-warm-only must not satisfy has_full_coverage")
    # C1 native warm-only satisfies apple-native lane (not full coverage)
    scenarios += 1
    c1_nat_job = {"steps": [{"name": WARM_ONLY_NATIVE_MODE_STEP, "status": "completed", "conclusion": "success"},
                            {"name": WARM_ONLY_APPLE_NATIVE_STEP, "status": "completed", "conclusion": "success"}]}
    if has_full_coverage("macos-native", c1_nat_job) or not has_apple_native_coverage(c1_nat_job):
        errors.append("c1-native-warm-only must satisfy apple-native lane only, not full coverage")

    # (c1) push:main macos-smoke update_kill path gating + anti-2h-drift + static parity
    def expect_smoke_lane(name: str, got: dict[str, Decision], smoke_lanes: dict[str, Decision],
                          want_smoke: bool, want_uk: bool) -> None:
        expect(name, got, {"macos-smoke": want_smoke})
        scenarios_uk = smoke_lanes.get("update_kill")
        if scenarios_uk is None or scenarios_uk.run != want_uk:
            errors.append(f"{name} [macos-smoke:update_kill]: got {scenarios_uk}, expected run={want_uk}")

    if workflow_text:
        scenarios += 1
        gate_body = re.search(r"^  macos-gate:\n(.*?)(?=^  [\w-]+:|\Z)", workflow_text, re.M | re.S)
        smoke_body = re.search(r"^  macos-smoke:\n(.*?)(?=^  [\w-]+:|\Z)", workflow_text, re.M | re.S)
        if not smoke_body or f"- name: {UPDATE_KILL_STEP}\n" not in smoke_body.group(1):
            errors.append(f"ci.yml macos-smoke missing update_kill step {UPDATE_KILL_STEP!r}")
        if not gate_body or 'if [ "$(field run_update_kill)" = false ]; then update_kill=false; fi' not in gate_body.group(1):
            errors.append("ci.yml macos-gate missing push:main run_update_kill wiring")
        if os.path.isfile(os.path.join(repo_root, "scripts/ci-macos-relevant.py")):
            import runpy
            mac_mod = runpy.run_path(str(root / "scripts/ci-macos-relevant.py"))
            expected_uk = set(UPDATE_KILL_INVALIDATE) | {"pion.lock", "scripts/ci-main-reuse.py", ".github/workflows/ci.yml"}
            if expected_uk != set(mac_mod["UPDATE_KILL"]):
                errors.append(
                    f"UPDATE_KILL_INVALIDATE drift vs ci-macos-relevant.py: {expected_uk ^ set(mac_mod['UPDATE_KILL'])}"
                )
            uk_inputs = [p.replace("**", "src/a.pion").replace("*", "mac_a") for p in mac_mod["UPDATE_KILL"]]
            # Sparse checkouts can verify the patterns without the dependency walker or updater sources.
            if linux_gate.is_file() and (root / "packages/updater_cli/pion.toml").is_file():
                lin_mod = runpy.run_path(str(linux_gate))
                uk_files, uk_unresolved = lin_mod["include_closure"](
                    root, mac_mod["UPDATE_KILL"][:2], ("packages/host/compat", "packages/host/native")
                )
                uk_deps, uk_missing = lin_mod["pion_dep_closure"](root, ["packages/updater_cli"])
                if uk_unresolved or uk_missing:
                    errors.append(f"update_kill closure unresolved={uk_unresolved} missing={uk_missing}")
                uk_inputs.extend(uk_files)
                uk_inputs.extend(d + f for d in uk_deps for f in ("/pion.toml", "/src/a.pion"))
            for p in uk_inputs:
                if not path_invalidates_update_kill("ci.yml", p):
                    errors.append(f"path_invalidates_update_kill missed closure input: {p}")

    for uk_path, want_hit in (
        ("packages/host/tests/mac_update_kill_test.m", True),
        ("packages/host/tests/mac_kill_step.c", True),
        ("packages/host/tests/mac_app_stubs.h", True),
        ("packages/host/compat/moonbit.h", True),
        ("packages/host/native/mac_app.m", True),
        ("packages/host/native/apple.h", True),
        ("packages/updater_cli/src/main.pion", True),
        ("packages/updater_cli/pion.toml", True),
        ("packages/updater_sys/pion.toml", True),
        ("packages/updater_sys/src/updater_sys.pion", True),
        ("scripts/check-mac-update-kill.sh", True),
        ("scripts/ci-macos-relevant.py", True),
        ("scripts/ci-main-reuse.py", True),
        ("pion.lock", True),
        ("pion.toml", True),
        (".github/workflows/ci.yml", True),
        ("packages/host/native/gles_render.h", False),
        ("packages/host/native/linux_update.h", False),
        ("packages/host/native/linux_app.c", False),
        ("packages/ui/src/view_host.pion", False),
        ("examples/jsx_app/src/main.pion", False),
        ("README.md", False),
    ):
        scenarios += 1
        if path_invalidates_update_kill("ci.yml", uk_path) != want_hit:
            errors.append(f"path_invalidates_update_kill[{uk_path}] != {want_hit}")

    # 90649efd-like: packages/ui/src/view_host.pion invalidates host_remote (runs smoke),
    # but NOT update_kill -> fresh <2h update_kill baseline skips only update_kill.
    uk_base_sha = "7" * 40
    uk_mid_sha = "8" * 40
    iso_90m = datetime.fromtimestamp(now - 5400, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    smoke_lanes_out: dict[str, Decision] = {}
    got_90649 = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"],
        fetcher=make_mock(
            pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
            compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
            main_runs={"workflow_runs": [native_main_run(910, uk_base_sha, ts=iso_recent)]},
            main_jobs_by_id={910: {"jobs": [native_main_job("macos-smoke", completed_at=iso_recent)]}},
            compare_by_base={uk_base_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]}},
        ),
        now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("c1-ui-runs-smoke-skips-update-kill", got_90649, smoke_lanes_out, True, False)

    # Touching update_kill input forces update_kill=True even with fresh <2h baseline.
    for uk_trigger in (
        "packages/host/native/mac_app.m",
        "packages/updater_cli/src/main.pion",
        "packages/updater_sys/pion.toml",
        "packages/host/tests/mac_update_kill_test.m",
        "scripts/check-mac-update-kill.sh",
    ):
        smoke_lanes_out = {}
        got_uk_hit = evaluate_reuse(
            repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
            jobs=["macos-smoke"],
            fetcher=make_mock(
                pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
                compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": uk_trigger}]},
                main_runs={"workflow_runs": [native_main_run(910, uk_base_sha, ts=iso_recent)]},
                main_jobs_by_id={910: {"jobs": [native_main_job("macos-smoke", completed_at=iso_recent)]}},
                compare_by_base={uk_base_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": uk_trigger}]}},
            ),
            now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
        )
        expect_smoke_lane(f"c1-trigger[{uk_trigger}]", got_uk_hit, smoke_lanes_out, True, True)

    # Anti-2h-drift: recent update_kill=skipped run does NOT block an earlier <2h real run...
    smoke_lanes_out = {}
    got_skip_over = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"],
        fetcher=make_mock(
            pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
            compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
            main_runs={"workflow_runs": [
                native_main_run(911, uk_mid_sha, ts=iso_recent),
                native_main_run(910, uk_base_sha, ts=iso_90m),
            ]},
            main_jobs_by_id={
                911: {"jobs": [native_main_job("macos-smoke", completed_at=iso_recent, update_kill_conclusion="skipped")]},
                910: {"jobs": [native_main_job("macos-smoke", completed_at=iso_90m)]},
            },
            compare_by_base={
                uk_mid_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
                uk_base_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
            },
        ),
        now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("c1-partial-recent-does-not-mask-fresh-uk", got_skip_over, smoke_lanes_out, True, False)

    # ...and does NOT refresh an earlier >2h stale run (must fail-open update_kill=True)!
    smoke_lanes_out = {}
    got_anti_drift = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"],
        fetcher=make_mock(
            pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
            compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
            main_runs={"workflow_runs": [
                native_main_run(911, uk_mid_sha, ts=iso_recent),
                native_main_run(910, uk_base_sha, ts=iso_stale),
            ]},
            main_jobs_by_id={
                911: {"jobs": [native_main_job("macos-smoke", completed_at=iso_recent, update_kill_conclusion="skipped")]},
                910: {"jobs": [native_main_job("macos-smoke", completed_at=iso_stale)]},
            },
            compare_by_base={
                uk_mid_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
                uk_base_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
            },
        ),
        now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("c1-anti-2h-drift-stale-uk-reruns", got_anti_drift, smoke_lanes_out, True, True)

    # Stale update_kill step timestamp (even when job completed_at is recent) fails open.
    smoke_lanes_out = {}
    stale_step_job = {
        "name": "macos-smoke", "status": "completed", "conclusion": "success", "completed_at": iso_recent,
        "steps": [
            {"name": UPDATE_KILL_STEP, "status": "completed", "conclusion": "success", "completed_at": iso_stale},
            {"name": FULL_COVERAGE_STEPS["macos-smoke"], "status": "completed", "conclusion": "success", "completed_at": iso_recent},
        ],
    }
    got_stale_step = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"],
        fetcher=make_mock(
            pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
            compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
            main_runs={"workflow_runs": [native_main_run(910, uk_base_sha, ts=iso_recent)]},
            main_jobs_by_id={910: {"jobs": [stale_step_job]}},
            compare_by_base={uk_base_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]}},
        ),
        now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("c1-stale-uk-step-timestamp-reruns", got_stale_step, smoke_lanes_out, True, True)

    # Unrecognized smoke success (no uk, no full coverage, no warm-only) fails open.
    smoke_lanes_out = {}
    got_unrec = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"],
        fetcher=make_mock(
            pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
            compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
            main_runs={"workflow_runs": [native_main_run(911, uk_mid_sha, ts=iso_recent), native_main_run(910, uk_base_sha, ts=iso_90m)]},
            main_jobs_by_id={
                911: {"jobs": [{"name": "macos-smoke", "status": "completed", "conclusion": "success", "completed_at": iso_recent, "steps": []}]},
                910: {"jobs": [native_main_job("macos-smoke", completed_at=iso_90m)]},
            },
            compare_by_base={
                uk_mid_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
                uk_base_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
            },
        ),
        now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("c1-unrecognized-smoke-blocks-earlier-uk", got_unrec, smoke_lanes_out, True, True)

    # Failed smoke run blocks an earlier fresh update_kill baseline.
    smoke_lanes_out = {}
    got_uk_after_fail = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"],
        fetcher=make_mock(
            pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
            compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
            main_runs={"workflow_runs": [native_main_run(911, uk_mid_sha, ts=iso_recent), native_main_run(910, uk_base_sha, ts=iso_90m)]},
            main_jobs_by_id={
                911: {"jobs": [native_main_job("macos-smoke", conclusion="failure", completed_at=iso_recent)]},
                910: {"jobs": [native_main_job("macos-smoke", completed_at=iso_90m)]},
            },
        ),
        now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("c1-failed-smoke-blocks-earlier-uk", got_uk_after_fail, smoke_lanes_out, True, True)

    # Warm-only smoke run does NOT refresh update_kill baseline.
    smoke_lanes_out = {}
    warm_smoke_job = {
        "name": "macos-smoke", "status": "completed", "conclusion": "success", "completed_at": iso_recent,
        "steps": [
            {"name": WARM_ONLY_SMOKE_MODE_STEP, "status": "completed", "conclusion": "success"},
            {"name": WARM_ONLY_SMOKE_STEP, "status": "completed", "conclusion": "success"},
        ],
    }
    got_warm_no_uk = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"],
        fetcher=make_mock(
            pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
            compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
            main_runs={"workflow_runs": [native_main_run(911, uk_mid_sha, ts=iso_recent), native_main_run(910, uk_base_sha, ts=iso_stale)]},
            main_jobs_by_id={
                911: {"jobs": [warm_smoke_job]},
                910: {"jobs": [native_main_job("macos-smoke", completed_at=iso_stale)]},
            },
        ),
        now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("c1-warm-only-does-not-refresh-uk", got_warm_no_uk, smoke_lanes_out, True, True)

    # Intermediate update_kill=skipped commit touching mac_app.m is caught by comparing against older uk baseline.
    smoke_lanes_out = {}
    got_mid_dirty = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"],
        fetcher=make_mock(
            pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
            compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
            main_runs={"workflow_runs": [native_main_run(911, uk_mid_sha, ts=iso_recent), native_main_run(910, uk_base_sha, ts=iso_90m)]},
            main_jobs_by_id={
                911: {"jobs": [native_main_job("macos-smoke", completed_at=iso_recent, update_kill_conclusion="skipped")]},
                910: {"jobs": [native_main_job("macos-smoke", completed_at=iso_90m)]},
            },
            compare_by_base={
                uk_mid_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/ui/src/view_host.pion"}]},
                uk_base_sha: {"status": "ahead", "total_commits": 2, "commits": [{}, {}], "files": [{"filename": "packages/host/native/mac_app.m"}]},
            },
        ),
        now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("c1-mid-dirty-caught-by-older-uk-base", got_mid_dirty, smoke_lanes_out, True, True)

    # (c2) exact-tree partial-smoke PR hitting non-cstub-cdylib smoke path routes into partial_smoke_pr
    # only when host_remote AND update_kill BOTH have direct <2h real main baselines.
    jsx_file = "examples/jsx_app/src/main.pion"
    smoke_lanes_out = {}
    got_c2_skip = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"],
        fetcher=make_mock(
            pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
            compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": jsx_file}]},
            main_runs={"workflow_runs": [native_main_run(920, uk_base_sha, ts=iso_recent)]},
            main_jobs_by_id={920: {"jobs": [native_main_job("macos-smoke", completed_at=iso_recent)]}},
            compare_by_base={uk_base_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": jsx_file}]}},
        ),
        now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("c2-partial-non-cstub-both-fresh-skips", got_c2_skip, smoke_lanes_out, False, False)

    # (c2) host_remote fresh (<2h), update_kill skipped on recent run and fresh (<2h) on older run -> skips
    smoke_lanes_out = {}
    got_c2_split_fresh = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"],
        fetcher=make_mock(
            pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
            compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": jsx_file}]},
            main_runs={"workflow_runs": [
                native_main_run(921, uk_mid_sha, ts=iso_recent),
                native_main_run(920, uk_base_sha, ts=iso_90m),
            ]},
            main_jobs_by_id={
                921: {"jobs": [native_main_job("macos-smoke", completed_at=iso_recent, update_kill_conclusion="skipped")]},
                920: {"jobs": [native_main_job("macos-smoke", completed_at=iso_90m)]},
            },
            compare_by_base={
                uk_mid_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": jsx_file}]},
                uk_base_sha: {"status": "ahead", "total_commits": 2, "commits": [{}, {}], "files": [{"filename": jsx_file}]},
            },
        ),
        now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("c2-partial-non-cstub-split-fresh-skips", got_c2_split_fresh, smoke_lanes_out, False, False)

    # (c2) host_remote fresh (<2h) but update_kill >2h stale / missing -> MUST RUN smoke + update_kill
    smoke_lanes_out = {}
    got_c2_uk_stale = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"],
        fetcher=make_mock(
            pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
            compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": jsx_file}]},
            main_runs={"workflow_runs": [
                native_main_run(921, uk_mid_sha, ts=iso_recent),
                native_main_run(920, uk_base_sha, ts=iso_stale),
            ]},
            main_jobs_by_id={
                921: {"jobs": [native_main_job("macos-smoke", completed_at=iso_recent, update_kill_conclusion="skipped")]},
                920: {"jobs": [native_main_job("macos-smoke", completed_at=iso_stale)]},
            },
            compare_by_base={
                uk_mid_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": jsx_file}]},
            },
        ),
        now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("c2-partial-non-cstub-uk-stale-runs", got_c2_uk_stale, smoke_lanes_out, True, True)

    # (c2) update_kill fresh (<2h) but host_remote >2h stale / missing -> MUST RUN smoke (skips update_kill)
    smoke_lanes_out = {}
    got_c2_hr_stale = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"],
        fetcher=make_mock(
            pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
            compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": jsx_file}]},
            main_runs={"workflow_runs": [native_main_run(920, uk_base_sha, ts=iso_recent)]},
            main_jobs_by_id={920: {"jobs": [native_main_job("macos-smoke", completed_at=iso_recent, step_conclusion="skipped", update_kill_conclusion="success")]}},
        ),
        now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("c2-partial-non-cstub-hr-missing-runs", got_c2_hr_stale, smoke_lanes_out, True, False)

    # (c2) Blocked whenever diff touches cstub-cdylib, host_remote, update_kill, or WARM_ONLY_BLOCKING_PATHS
    for extra in (
        "packages/host/native/mac_app.m",
        "packages/host/remote/iv_gpu.h",
        "packages/ui/src/view_host.pion",
        "packages/updater_cli/src/main.pion",
        "scripts/test-invar-cli.sh",
    ):
        smoke_lanes_out = {}
        got_c2_blk = evaluate_reuse(
            repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
            jobs=["macos-smoke"],
            fetcher=make_mock(
                pr_jobs={"jobs": [make_gate_job("ci.yml"), native_main_job("macos-smoke", step_conclusion="skipped")]},
                compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": jsx_file}, {"filename": extra}]},
                main_runs={"workflow_runs": [native_main_run(920, uk_base_sha, ts=iso_recent)]},
                main_jobs_by_id={920: {"jobs": [native_main_job("macos-smoke", completed_at=iso_recent)]}},
                compare_by_base={uk_base_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": jsx_file}, {"filename": extra}]}},
            ),
            now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
        )
        expect(f"c2-blocked-by[{extra}]", got_c2_blk, {"macos-smoke": True})

    # (c2) Never chains via parent_smoke_run hop when parent main push skipped smoke.
    parent_tree_c2, parent_pr_c2 = "c" * 40, "9" * 40
    tip_c2 = dict(sha=head, parents=[dict(sha=before)], commit=dict(tree=dict(sha=tree)))
    base_c2 = dict(sha=before, parents=[dict(sha=base_sha)], commit=dict(tree=dict(sha=parent_tree_c2)))
    diff_c2 = dict(status="ahead", total_commits=1, commits=[tip_c2], base_commit=base_c2,
                   files=[dict(filename=jsx_file, status="modified")])
    parent_push_c2 = native_main_run(930, before)
    older_c2 = dict(status="ahead", total_commits=2, commits=[base_c2, tip_c2], files=[dict(filename=shared)])
    cur_c2 = dict(
        id=101, event="pull_request", status="completed", conclusion="success",
        created_at=iso_recent, run_attempt=2, head_sha=pr_head,
        head_commit=dict(tree_id=tree), head_repository=dict(full_name=repo),
        pull_requests=[dict(number=101, url=f"https://api.github.com/repos/{repo}/pulls/101",
                            base=dict(ref="main", repo=dict(url=f"https://api.github.com/repos/{repo}")),
                            head=dict(sha=pr_head, repo=dict(url=f"https://api.github.com/repos/{repo}")))],
    )
    prior_c2 = dict(
        id=102, event="pull_request", status="completed", conclusion="success",
        created_at=iso_recent, run_attempt=2, head_sha=parent_pr_c2,
        head_commit=dict(tree_id=parent_tree_c2), head_repository=dict(full_name=repo),
        pull_requests=[dict(number=102, url=f"https://api.github.com/repos/{repo}/pulls/102",
                            base=dict(ref="main", repo=dict(url=f"https://api.github.com/repos/{repo}")),
                            head=dict(sha=parent_pr_c2, repo=dict(url=f"https://api.github.com/repos/{repo}")))],
    )
    cur_job_c2 = native_main_job("macos-smoke", step_conclusion="skipped")
    cur_job_c2.update(run_id=101, head_sha=pr_head, run_attempt=2)
    prior_job_c2 = native_main_job("macos-smoke", step_conclusion="success")
    prior_job_c2.update(run_id=102, head_sha=parent_pr_c2, run_attempt=2)
    prior_job_c2["steps"][-1]["completed_at"] = iso_recent
    cur_gate_c2 = make_gate_job("ci.yml", run_id=101, head_sha=pr_head, run_attempt=1)
    prior_gate_c2 = make_gate_job("ci.yml", run_id=102, head_sha=parent_pr_c2, run_attempt=1)
    mock_c2_hop = make_mock(
        pr_runs={"workflow_runs": [cur_c2, prior_c2]},
        pr_pulls=[dict(number=101, url=f"https://api.github.com/repos/{repo}/pulls/101",
                       head=dict(sha=pr_head, repo=dict(full_name=repo)),
                       base=dict(sha=before, ref="main", repo=dict(full_name=repo)))],
        pr_jobs=dict(jobs=[cur_gate_c2, cur_job_c2], total_count=2),
        compare=diff_c2,
        compare_by_base={base_sha: older_c2},
        main_runs={"workflow_runs": [parent_push_c2, native_main_run(931, base_sha)]},
        main_jobs_by_id={
            930: {"jobs": [native_main_job("macos-smoke", conclusion="skipped")]},
            931: {"jobs": [native_main_job("macos-smoke")]},
        },
    )
    def fetch_c2_hop(path: str) -> object:
        if path.endswith(f"commits/{parent_pr_c2}/pulls"):
            return [dict(number=102, url=f"https://api.github.com/repos/{repo}/pulls/102",
                         head=dict(sha=parent_pr_c2, repo=dict(full_name=repo)),
                         base=dict(sha=base_sha, ref="main", repo=dict(full_name=repo)))]
        if path.endswith(f"compare/{base_sha}...{parent_pr_c2}"):
            return {"status": "ahead"}
        if "runs/102/jobs" in path:
            return dict(jobs=[prior_gate_c2, prior_job_c2], total_count=2)
        return mock_c2_hop(path)
    smoke_lanes_out = {}
    got_c2_no_hop = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"], now_epoch=now, fetcher=fetch_c2_hop, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("c2-no-parent-smoke-hop", got_c2_no_hop, smoke_lanes_out, True, False)

    # P1 regression: exact-tree PR with Full macOS smoke coverage=success AND update_kill=skipped
    # (host_remote=true, update_kill=false) must STILL verify a fresh (<2h) real update_kill baseline
    # on both the hit!=None non-cstub branch (examples/jsx_app/src/main.pion) and the hit==None
    # NO_ROLLING_CACHE_JOBS branch (packages/hostapi/src/a.pion / README.md).
    for branch_label, changed_file in (
        ("non-cstub", jsx_file),
        ("no-rolling-cache", "packages/hostapi/src/a.pion"),
    ):
        pr_hr_only_jobs = {
            "jobs": [
                make_gate_job("ci.yml"),
                native_main_job("macos-smoke", step_conclusion="success", update_kill_conclusion="skipped"),
            ]
        }
        # (a) fresh (<2h) real update_kill baseline on main -> skip (False, False)
        smoke_lanes_out = {}
        got_hr_fresh = evaluate_reuse(
            repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
            jobs=["macos-smoke"],
            fetcher=make_mock(
                pr_jobs=pr_hr_only_jobs,
                compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": changed_file}]},
                main_runs={"workflow_runs": [native_main_run(940, uk_base_sha, ts=iso_recent)]},
                main_jobs_by_id={940: {"jobs": [native_main_job("macos-smoke", completed_at=iso_recent)]}},
                compare_by_base={uk_base_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": changed_file}]}},
            ),
            now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
        )
        expect_smoke_lane(f"p1-pr-hr-only-{branch_label}-fresh-uk-skips", got_hr_fresh, smoke_lanes_out, False, False)

        # (b1) stale (>2h) update_kill baseline on main -> MUST RUN (True, True)
        smoke_lanes_out = {}
        got_hr_stale = evaluate_reuse(
            repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
            jobs=["macos-smoke"],
            fetcher=make_mock(
                pr_jobs=pr_hr_only_jobs,
                compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": changed_file}]},
                main_runs={"workflow_runs": [native_main_run(940, uk_base_sha, ts=iso_stale)]},
                main_jobs_by_id={940: {"jobs": [native_main_job("macos-smoke", completed_at=iso_stale)]}},
            ),
            now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
        )
        expect_smoke_lane(f"p1-pr-hr-only-{branch_label}-stale-uk-runs", got_hr_stale, smoke_lanes_out, True, True)

        # (b2) recent main run skipped update_kill and earlier run is >2h stale -> MUST RUN (True, True)
        smoke_lanes_out = {}
        got_hr_drift = evaluate_reuse(
            repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
            jobs=["macos-smoke"],
            fetcher=make_mock(
                pr_jobs=pr_hr_only_jobs,
                compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": changed_file}]},
                main_runs={"workflow_runs": [
                    native_main_run(941, uk_mid_sha, ts=iso_recent),
                    native_main_run(940, uk_base_sha, ts=iso_stale),
                ]},
                main_jobs_by_id={
                    941: {"jobs": [native_main_job("macos-smoke", completed_at=iso_recent, update_kill_conclusion="skipped")]},
                    940: {"jobs": [native_main_job("macos-smoke", completed_at=iso_stale)]},
                },
            ),
            now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
        )
        expect_smoke_lane(f"p1-pr-hr-only-{branch_label}-drift-uk-runs", got_hr_drift, smoke_lanes_out, True, True)

    # P1 edge: exact-tree PR with Full macOS smoke coverage=success + update_kill=skipped touching updater_cli
    # must fail open even when main has a fresh <2h update_kill baseline.
    smoke_lanes_out = {}
    got_hr_uk_input = evaluate_reuse(
        repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
        jobs=["macos-smoke"],
        fetcher=make_mock(
            pr_jobs={
                "jobs": [
                    make_gate_job("ci.yml"),
                    native_main_job("macos-smoke", step_conclusion="success", update_kill_conclusion="skipped"),
                ]
            },
            compare={"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/updater_cli/src/main.pion"}]},
            main_runs={"workflow_runs": [native_main_run(940, uk_base_sha, ts=iso_recent)]},
            main_jobs_by_id={940: {"jobs": [native_main_job("macos-smoke", completed_at=iso_recent)]}},
            compare_by_base={uk_base_sha: {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": "packages/updater_cli/src/main.pion"}]}},
        ),
        now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
    )
    expect_smoke_lane("p1-pr-hr-only-updater-input-runs", got_hr_uk_input, smoke_lanes_out, True, True)

    # A cache-only run disables both smoke checks in ci.yml. The decision must be
    # identical whether or not the caller collects the individual lane outputs.
    wire_and_jsx = ["packages/host/wire/iv_wire.c", jsx_file]
    for label, paths, pr_uk, main_result, ts, want_warm in (
        ("host-stale", ["packages/host/remote/iv_host.c"], "skipped", "success", iso_stale, False),
        ("text-failed", ["packages/host/native/apple_text.m"], "skipped", "failure", iso_recent, False),
        ("wire-stale", wire_and_jsx, "skipped", "success", iso_stale, False),
        ("wire-fresh", wire_and_jsx, "skipped", "success", iso_recent, True),
        ("app-tested", ["packages/host/native/mac_app.m"], "success", "success", iso_stale, True),
    ):
        diff = {"status": "ahead", "total_commits": 1, "commits": [{}], "files": [{"filename": p} for p in paths]}
        for collect in (True, False):
            warm_res, smoke_lanes_out = {}, {}
            name = f"smoke-warm-{label}-collect={collect}"
            got = evaluate_reuse(
                repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
                jobs=["macos-smoke"], now_epoch=now, macos_cache_warm_only=warm_res,
                fetcher=make_mock(
                    pr_jobs=make_pr_jobs_full(smoke_steps=full_steps("macos-smoke", update_kill_conclusion=pr_uk)),
                    compare=diff, main_runs={"workflow_runs": [native_main_run(950, uk_base_sha, ts=ts)]},
                    main_jobs_by_id={950: {"jobs": [
                        native_main_job("macos-smoke", conclusion=main_result, completed_at=ts),
                    ]}},
                ),
                **({"macos_smoke_lanes": smoke_lanes_out} if collect else {}),
            )
            expect_warm(name, got, warm_res, {"macos-smoke": True}, {"macos-smoke": want_warm})
            if collect and pr_uk == "skipped":
                lane = smoke_lanes_out.get("update_kill")
                if lane is None or lane.run != (not want_warm):
                    errors.append(f"{name} update_kill: got {lane}, expected run={not want_warm}")

    # With no matching PR, a recent host_remote-only run cannot reset the
    # update_kill clock, even when the next push only changes Android.
    def expect_android_after(name: str, latest: dict, ts: str, want_run: bool) -> None:
        smoke_lanes_out: dict[str, Decision] = {}
        got = evaluate_reuse(
            repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
            jobs=["macos-smoke"], now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
            fetcher=make_mock(
                pr_runs={"workflow_runs": []},
                compare={"status": "ahead", "total_commits": 1, "commits": [{}],
                         "files": [{"filename": "android/app/src/Main.java"}]},
                main_runs={"workflow_runs": [
                    native_main_run(952, uk_mid_sha, ts=iso_recent), native_main_run(951, uk_base_sha, ts=ts),
                ]},
                main_jobs_by_id={
                    952: {"jobs": [latest]},
                    951: {"jobs": [native_main_job("macos-smoke", completed_at=ts)]},
                },
            ),
        )
        expect_smoke_lane(name, got, smoke_lanes_out, want_run, want_run)

    iso_2h = datetime.fromtimestamp(now - 7200, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    host_only = native_main_job("macos-smoke", update_kill_conclusion="skipped")
    expect_android_after("android-after-partial-stale", host_only, iso_stale, True)
    expect_android_after("android-after-partial-at-limit", host_only, iso_2h, True)
    expect_android_after("android-after-partial-fresh", host_only, iso_90m, False)

    # A successful step with a duplicate name is ambiguous on PRs as well as main.
    for duplicate in ("success", "skipped"):
        ambiguous = native_main_job("macos-smoke")
        ambiguous["steps"].append({"name": UPDATE_KILL_STEP, "status": "completed", "conclusion": duplicate})
        scenarios += 1
        if has_update_kill_coverage(ambiguous) or update_kill_step_completed_at(ambiguous)[0]:
            errors.append(f"duplicate update_kill step accepted: {duplicate}")
        smoke_lanes_out = {}
        got = evaluate_reuse(
            repo=repo, workflow="ci.yml", before=before, head=head, head_tree=tree,
            jobs=["macos-smoke"], now_epoch=now, macos_smoke_lanes=smoke_lanes_out,
            fetcher=make_mock(
                pr_jobs={"jobs": [make_gate_job(), ambiguous]}, main_runs={"workflow_runs": []},
            ),
        )
        expect_smoke_lane(f"duplicate-pr-update-kill-{duplicate}", got, smoke_lanes_out, True, True)

        # A malformed main result cannot be treated as a skip to reach an older success.
        expect_android_after(f"duplicate-main-update-kill-{duplicate}", ambiguous, iso_90m, True)

    # Pure PION_SHA bumps in ci.yml waive only macos-native (apple_native + web_shaders),
    # while macos-arm64, macos-smoke, host_remote, and update_kill stay invalidated.
    old_pion = "3cb7c3430756d6d51a1ae7295fc5c5b1ada21c6f"
    new_pion = "a373670c584a6c49c6fd0844a981f9f375821387"

    def pion_ci_rec(
        old_line: str = f"  PION_SHA: {old_pion}",
        new_line: str = f"  PION_SHA: {new_pion}",
        **extra: object,
    ) -> dict:
        # Matches the exact 7/7-line GitHub API patch shape from PR #3308.
        rec: dict = {
            "filename": CI_WORKFLOW,
            "status": "modified",
            "changes": 2,
            "additions": 1,
            "deletions": 1,
            "patch": "\n".join([
                "@@ -14,7 +14,7 @@ permissions:",
                " ",
                " env:",
                "   CAS_LOCKS: packages/host_remote/tests/guest/pion.lock,packages/host_web/pion.lock,packages/lg_web/pion.lock,pion.lock,scripts/web_fail_stop_probe/pion.lock,website/app/pion.lock",
                f"-{old_line}",
                f"+{new_line}",
                '   GIT_HTTP_LOW_SPEED_LIMIT: "1000"',
                '   GIT_HTTP_LOW_SPEED_TIME: "15"',
                " ",
            ]),
        }
        rec.update(extra)
        return rec

    bump_files = [
        pion_ci_rec(),
        {"filename": ".github/workflows/ci-policy.yml", "status": "modified"},
        {"filename": ".github/workflows/win-shaders.yml", "status": "modified"},
        {"filename": "web/pion_wasm_rt_web.mjs", "status": "modified"},
        {"filename": "web/pion_wasm_rt_web.min.mjs", "status": "modified"},
    ]

    def make_pion_bump_cmp(
        files: list[dict],
        *,
        base_sha: str = before,
        total_commits: int = 1,
    ) -> dict:
        if total_commits == 1:
            commits = [{
                "sha": head,
                "commit": {"tree": {"sha": tree}},
                "parents": [{"sha": base_sha}],
            }]
        else:
            mid = "c" * 40
            commits = [
                {"sha": mid, "commit": {"tree": {"sha": "f" * 40}}, "parents": [{"sha": base_sha}]},
                {"sha": head, "commit": {"tree": {"sha": tree}}, "parents": [{"sha": mid}]},
            ]
        return {
            "status": "ahead",
            "total_commits": total_commits,
            "ahead_by": total_commits,
            "behind_by": 0,
            "base_commit": {
                "sha": base_sha,
                "commit": {"tree": {"sha": "b" * 40}},
                "parents": [{"sha": "0" * 39 + "1"}],
            },
            "commits": commits,
            "files": files,
        }

    if (root / "scripts/ci-macos-relevant.py").is_file():
        import runpy
        mac_mod = runpy.run_path(str(root / "scripts/ci-macos-relevant.py"))
        for rec, want in (
            (pion_ci_rec(), True),
            ({"filename": CI_WORKFLOW, "status": "modified"}, False),
            (pion_ci_rec(changes=4), False),
            (pion_ci_rec(additions=2, deletions=0), False),
            ({k: v for k, v in pion_ci_rec().items() if k != "additions"}, False),
            ({k: v for k, v in pion_ci_rec().items() if k != "deletions"}, False),
            (pion_ci_rec(patch="\n".join([
                "@@ -14,7 +14,7 @@ permissions:",
                " ",
                " env:",
                f"-  PION_SHA: {old_pion}",
                f"+  PION_SHA: {new_pion}",
            ])), False),
            (pion_ci_rec(patch="\n".join([
                "@@ -14,7 +14,7 @@ permissions:",
                " ",
                " env:",
                "   CAS_LOCKS: pion.lock",
                f"-  PION_SHA: {old_pion}",
                f"+  PION_SHA: {new_pion}",
                '   GIT_HTTP_LOW_SPEED_LIMIT: "1000"',
                '   GIT_HTTP_LOW_SPEED_TIME: "15"',
                " ",
                "\\ No newline at end of file",
            ])), False),
            (pion_ci_rec(new_line=f"  PION_SHA: {old_pion}"), False),
            (pion_ci_rec(new_line=f"  PION_SHA:  {new_pion}"), False),
            (pion_ci_rec(new_line="  PION_SHA: 3cb7c343"), False),
            (pion_ci_rec(new_line=f"  PION_SHA: {new_pion.upper()}"), False),
            (pion_ci_rec(new_line=f"  PION_SHA: {new_pion} # extra"), False),
            (pion_ci_rec(new_line=f"    PION_SHA: {new_pion}"), False),
            (pion_ci_rec(patch="\n".join([
                "@@ -200,5 +200,5 @@ jobs:",
                "   some-job:",
                "     env:",
                f"-      PION_SHA: {old_pion}",
                f"+      PION_SHA: {new_pion}",
                "     steps:",
            ])), False),
            (pion_ci_rec(patch="\n".join([
                "@@ -20,5 +20,5 @@",
                " jobs:",
                "   env:",
                f"-  PION_SHA: {old_pion}",
                f"+  PION_SHA: {new_pion}",
                "   steps:",
            ])), False),
            (pion_ci_rec(status="renamed", previous_filename=".github/workflows/old.yml"), False),
            (pion_ci_rec(patch="\n".join([
                "@@ -14,3 +14,3 @@",
                " env:",
                f"-  PION_SHA: {old_pion}",
                f"+  PION_SHA: {new_pion}",
                "-  X: 1",
                "+  X: 2",
            ]), changes=4, additions=2, deletions=2), False),
            (pion_ci_rec(patch="\n".join([
                "@@ -14,3 +14,3 @@",
                " env:",
                f"-  PION_SHA: {old_pion}",
                "   CAS_LOCKS: pion.lock",
                f"+  PION_SHA: {new_pion}",
            ])), False),
        ):
            scenarios += 1
            if only_pion_sha(rec) != want or mac_mod["only_pion_sha"](rec) != want:
                errors.append(f"only_pion_sha mismatch for {rec}: want {want}")

    # Default path checks remain strictly fail-open without the verified compare waiver.
    if (
        not path_invalidates_job("macos-native", "ci.yml", CI_WORKFLOW)
        or not path_invalidates_apple_native("ci.yml", CI_WORKFLOW)
        or not path_invalidates_web_shaders("ci.yml", CI_WORKFLOW)
        or not path_invalidates_job("macos-arm64", "ci.yml", CI_WORKFLOW, pion_sha_only_ci_workflow=True)
        or not path_invalidates_job("macos-smoke", "ci.yml", CI_WORKFLOW, pion_sha_only_ci_workflow=True)
        or not path_invalidates_update_kill("ci.yml", CI_WORKFLOW)
        or not path_invalidates_host_remote("ci.yml", CI_WORKFLOW)
    ):
        errors.append("default/non-native PION_SHA waiver failed open check")

    # End-to-end push:main Path B baseline reuse on #3308 shape and negative fail-open cases.
    main_runs_pion = {
        "workflow_runs": [{
            "id": 901,
            "event": "push",
            "head_branch": "main",
            "head_sha": before,
            "status": "completed",
            "conclusion": "success",
            "created_at": iso_recent,
            "updated_at": iso_recent,
            "run_attempt": 1,
            "repository": {"full_name": repo},
        }]
    }
    main_jobs_pion = {
        901: {
            "total_count": 3,
            "jobs": [
                {**native_main_job("macos-arm64"), "run_id": 901, "run_attempt": 1, "head_sha": before},
                {**native_main_job("macos-smoke"), "run_id": 901, "run_attempt": 1, "head_sha": before},
                {**native_main_job("macos-native"), "run_id": 901, "run_attempt": 1, "head_sha": before},
            ],
        }
    }
    for case_name, files, total_commits, want_native, want_apple, want_web in (
        ("pion-sha-bump-reuses-macos-native", bump_files, 1, False, False, False),
        ("pion-sha-bump-missing-patch", [{"filename": CI_WORKFLOW, "status": "modified"}], 1, True, True, True),
        ("pion-sha-bump-changes-not-2", [pion_ci_rec(changes=4)], 1, True, True, True),
        ("pion-sha-bump-extra-line", [pion_ci_rec(
            changes=4, additions=2, deletions=2,
            patch="\n".join([
                "@@ -14,7 +14,7 @@ permissions:",
                " ",
                " env:",
                "   CAS_LOCKS: pion.lock",
                f"-  PION_SHA: {old_pion}",
                f"+  PION_SHA: {new_pion}",
                '-  GIT_HTTP_LOW_SPEED_LIMIT: "1000"',
                '+  GIT_HTTP_LOW_SPEED_LIMIT: "2000"',
                '   GIT_HTTP_LOW_SPEED_TIME: "15"',
                " ",
            ]),
        )], 1, True, True, True),
        ("pion-sha-bump-bad-hex", [pion_ci_rec(new_line="  PION_SHA: xyz")], 1, True, True, True),
        ("pion-sha-bump-renamed-in", [pion_ci_rec(
            status="renamed", previous_filename=".github/workflows/old.yml")], 1, True, True, True),
        ("pion-sha-bump-renamed-out", [
            pion_ci_rec(),
            {"filename": ".github/workflows/old.yml", "status": "renamed", "previous_filename": CI_WORKFLOW},
        ], 1, True, True, True),
        ("pion-sha-bump-duplicate-valid", [pion_ci_rec(), pion_ci_rec()], 1, True, True, True),
        ("pion-sha-bump-with-web-host", [*bump_files, {"filename": "web/host.js", "status": "modified"}],
         1, True, False, True),
        ("pion-sha-bump-with-apple-render", [
            *bump_files, {"filename": "packages/host/native/apple_render.m", "status": "modified"}],
         1, True, True, False),
        ("pion-sha-bump-with-bake-apple-shaders", [
            *bump_files, {"filename": "packages/host/tools/bake_apple_shaders.py", "status": "modified"}],
         2, True, True, False),
        ("pion-sha-bump-with-macos-ready", [
            *bump_files, {"filename": ".github/workflows/macos-ready.yml", "status": "modified"}],
         2, True, True, True),
    ):
        lanes_out: dict[str, Decision] = {}
        smoke_out: dict[str, Decision] = {}
        got = evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-arm64", "macos-smoke", "macos-native"],
            now_epoch=now,
            macos_native_lanes=lanes_out,
            macos_smoke_lanes=smoke_out,
            fetcher=make_mock(
                pr_runs={"workflow_runs": []},
                main_runs=main_runs_pion,
                main_jobs_by_id=main_jobs_pion,
                compare=make_pion_bump_cmp(files, total_commits=total_commits),
            ),
        )
        expect(
            case_name,
            got,
            {"macos-arm64": True, "macos-smoke": True, "macos-native": want_native},
        )
        if smoke_out.get("update_kill", Decision(False, "")).run is not True:
            errors.append(f"{case_name}: update_kill must stay True, got {smoke_out.get('update_kill')}")
        if (lanes_out.get("apple_native", Decision(not want_apple, "")).run != want_apple
                or lanes_out.get("web_shaders", Decision(not want_web, "")).run != want_web):
            errors.append(
                f"{case_name}: lanes got {lanes_out}, want apple={want_apple} web={want_web}"
            )

    # Path A (exact-tree PR reuse) with pure PION_SHA bump: macos-native reuses while arm64/smoke stay invalidated.
    lanes_pa: dict[str, Decision] = {}
    smoke_pa: dict[str, Decision] = {}
    got_pa = evaluate_reuse(
        repo=repo,
        workflow="ci.yml",
        before=before,
        head=head,
        head_tree=tree,
        jobs=["macos-arm64", "macos-smoke", "macos-native"],
        now_epoch=now,
        macos_native_lanes=lanes_pa,
        macos_smoke_lanes=smoke_pa,
        fetcher=make_mock(
            main_runs=main_runs_pion,
            main_jobs_by_id=main_jobs_pion,
            compare=make_pion_bump_cmp(bump_files),
        ),
    )
    expect(
        "pion-sha-bump-path-a-exact-tree",
        got_pa,
        {"macos-arm64": True, "macos-smoke": True, "macos-native": False},
    )
    if (lanes_pa.get("apple_native", Decision(True, "")).run is not False
            or lanes_pa.get("web_shaders", Decision(True, "")).run is not False
            or smoke_pa.get("update_kill", Decision(False, "")).run is not True):
        errors.append(f"pion-sha-bump-path-a-exact-tree: lanes={lanes_pa} smoke={smoke_pa}")

    # Separated apple_base (<2h) and web_base (<6h) baselines with pure PION_SHA bumps.
    sha_apple = "5" * 40
    sha_web = "6" * 40
    main_runs_split = {
        "workflow_runs": [
            {
                "id": 910, "event": "push", "head_branch": "main", "head_sha": sha_apple,
                "status": "completed", "conclusion": "success",
                "created_at": iso_recent, "updated_at": iso_recent, "run_attempt": 1,
                "repository": {"full_name": repo},
            },
            {
                "id": 909, "event": "push", "head_branch": "main", "head_sha": sha_web,
                "status": "completed", "conclusion": "success",
                "created_at": iso_4h, "updated_at": iso_4h, "run_attempt": 1,
                "repository": {"full_name": repo},
            },
        ]
    }
    main_jobs_split = {
        910: {
            "total_count": 1,
            "jobs": [{
                "name": "macos-native", "status": "completed", "conclusion": "success",
                "completed_at": iso_recent, "run_id": 910, "run_attempt": 1, "head_sha": sha_apple,
                "steps": [
                    {"name": "Checkout invar", "status": "completed", "conclusion": "success"},
                    {"name": PARTIAL_APPLE_NATIVE_STEP, "status": "completed", "conclusion": "success",
                     "completed_at": iso_recent},
                ],
            }],
        },
        909: {
            "total_count": 1,
            "jobs": [{
                "name": "macos-native", "status": "completed", "conclusion": "success",
                "completed_at": iso_4h, "run_id": 909, "run_attempt": 1, "head_sha": sha_web,
                "steps": [
                    {"name": "Checkout invar", "status": "completed", "conclusion": "success"},
                    {"name": PARTIAL_WEB_SHADERS_STEP, "status": "completed", "conclusion": "success",
                     "completed_at": iso_4h},
                ],
            }],
        },
    }
    for split_name, web_extra, want_native, want_apple, want_web in (
        ("pion-sha-bump-split-baselines-clean", [], False, False, False),
        ("pion-sha-bump-split-baselines-web-dirty", [{"filename": "web/host.js", "status": "modified"}],
         True, False, True),
    ):
        lanes_sp: dict[str, Decision] = {}
        got_sp = evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=sha_apple,
            head=head,
            head_tree=tree,
            jobs=["macos-native"],
            now_epoch=now,
            macos_native_lanes=lanes_sp,
            fetcher=make_mock(
                pr_runs={"workflow_runs": []},
                main_runs=main_runs_split,
                main_jobs_by_id=main_jobs_split,
                compare_by_base={
                    sha_apple: make_pion_bump_cmp(bump_files, base_sha=sha_apple),
                    sha_web: make_pion_bump_cmp([*bump_files, *web_extra], base_sha=sha_web, total_commits=2),
                },
            ),
        )
        expect(split_name, got_sp, {"macos-native": want_native})
        if (lanes_sp.get("apple_native", Decision(not want_apple, "")).run != want_apple
                or lanes_sp.get("web_shaders", Decision(not want_web, "")).run != want_web):
            errors.append(f"{split_name}: lanes={lanes_sp}, want apple={want_apple} web={want_web}")

    # parent_web_shaders_run with a pure PION_SHA commit on top of a PR-covered parent.
    check_parent_web_shaders(
        "valid",
        head_files=bump_files,
        before_mode="skipped",
        older_mode="skipped",
        want_tuple=(True, True, False),
        expect_parent_id=True,
    )

    # High-velocity main (13+ or 20+ push runs within the 7h created>= window) must still allow
    # single-hop parent web-shaders-metal PR reuse when total_count matches a single complete page
    # (< 100), every row is a unique push:main run with valid non-future created_at, and every row
    # after web_base (in-list, overflow, and older) is strictly older than web_base.
    def check_parent_web_shaders_busy_main(
        name: str,
        case_mode: str,
        want_web_run: bool,
    ) -> None:
        nonlocal scenarios
        scenarios += 1
        hv_parent_tree = "d" * 40
        hv_parent_pr = "7" * 40
        hv_gp = "e" * 40
        iso_3h = datetime.fromtimestamp(now - 3 * 3600, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        iso_5h = datetime.fromtimestamp(now - 5 * 3600, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        iso_future = datetime.fromtimestamp(now + 600, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        pr_run = {
            "id": 202,
            "event": "pull_request",
            "status": "completed",
            "conclusion": "success",
            "created_at": iso_recent,
            "run_attempt": 1,
            "head_sha": hv_parent_pr,
            "repository": {"full_name": repo},
            "head_commit": {"id": hv_parent_pr, "tree_id": hv_parent_tree},
            "head_repository": {"full_name": repo},
            "pull_requests": [],
        }
        pr_pull = {
            "number": 202,
            "url": f"https://api.github.com/repos/{repo}/pulls/202",
            "head": {"sha": hv_parent_pr, "repo": {"full_name": repo}},
            "base": {"sha": hv_gp, "ref": "main", "repo": {"full_name": repo}},
        }
        pr_native = web_shaders_pr_job(full_conclusion="skipped", web_conclusion="success")
        pr_native.update(run_id=202, head_sha=hv_parent_pr, run_attempt=1, completed_at=iso_recent)
        pr_native["steps"].insert(-1, {
            "name": MACOS_NATIVE_EXEC_STEP,
            "status": "completed",
            "conclusion": "success",
            "completed_at": iso_recent,
        })
        pr_native["steps"][-1]["completed_at"] = iso_recent
        pr_gate = make_gate_job("ci.yml", run_id=202, head_sha=hv_parent_pr, run_attempt=1)
        h_files = [{"filename": "packages/host/native/apple_render.m", "status": "modified"}]
        p_files = [{"filename": "web/host.js", "status": "modified"}]
        tip = {"sha": head, "parents": [{"sha": before}], "commit": {"tree": {"sha": tree}}}
        base = {"sha": before, "parents": [{"sha": hv_gp}], "commit": {"tree": {"sha": hv_parent_tree}}}
        cmp_before = {
            "status": "ahead", "total_commits": 1, "ahead_by": 1, "behind_by": 0,
            "commits": [tip], "base_commit": base, "files": h_files,
        }
        cmp_older = {
            "status": "ahead", "total_commits": 2, "ahead_by": 2, "behind_by": 0,
            "commits": [base, tip], "base_commit": {"sha": hv_gp}, "files": p_files + h_files,
        }
        ancestry = {
            "status": "ahead", "total_commits": 1, "ahead_by": 1, "behind_by": 0,
            "commits": [{"sha": hv_parent_pr, "parents": [{"sha": hv_gp}], "commit": {"tree": {"sha": hv_parent_tree}}}],
            "base_commit": {"sha": hv_gp}, "files": list(p_files),
        }

        def make_main_row(eid: int, sha: str, ts: str, conclusion: str = "skipped") -> tuple[dict, dict]:
            r = native_main_run(eid, sha, ts=ts)
            r.update(repository={"full_name": repo}, run_attempt=1)
            j = native_main_job("macos-native", conclusion=conclusion, completed_at=ts if ts else iso_5h)
            j.update(run_id=eid, head_sha=sha, run_attempt=1)
            return r, {"jobs": [j], "total_count": 1}

        before_ts = iso_5h if case_mode == "prefix_older_than_base" else iso_recent
        before_push, before_jobs = make_main_row(1501, before, before_ts, conclusion="skipped")
        older_push, older_jobs = make_main_row(1502, hv_gp, iso_4h, conclusion="success")
        main_runs_list: list[object] = [before_push, older_push]
        main_jobs_map: dict[int, object] = {1501: before_jobs, 1502: older_jobs}

        def add_extra(idx: int, eid: int | None = None, ts: str = iso_5h, conclusion: str = "skipped") -> dict:
            rid = 1600 + idx if eid is None else eid
            sha = f"{0x1000 + idx:040x}"
            r, j = make_main_row(rid, sha, ts, conclusion=conclusion)
            main_runs_list.append(r)
            if rid not in main_jobs_map:
                main_jobs_map[rid] = j
            return r

        if case_mode == "web_base_at_index_11":
            main_runs_list = [before_push]
            for i in range(10):
                r, j = make_main_row(1550 + i, f"{0x2000 + i:040x}", iso_3h)
                main_runs_list.append(r)
                main_jobs_map[1550 + i] = j
            main_runs_list.append(older_push)
            for i in range(2):
                add_extra(i, ts=iso_5h)
        elif case_mode == "web_base_at_index_12":
            main_runs_list = [before_push]
            for i in range(11):
                r, j = make_main_row(1550 + i, f"{0x2000 + i:040x}", iso_3h)
                main_runs_list.append(r)
                main_jobs_map[1550 + i] = j
            main_runs_list.append(older_push)
            add_extra(0, ts=iso_5h)
        elif case_mode == "missing_head_branch_between":
            bad_r, bad_j = make_main_row(1550, f"{0x2000:040x}", iso_3h, conclusion="failure")
            del bad_r["head_branch"]
            main_runs_list = [before_push, bad_r, older_push]
            main_jobs_map[1550] = bad_j
            for i in range(11):
                add_extra(i, ts=iso_5h)
        elif case_mode == "non_push_event_between":
            bad_r, bad_j = make_main_row(1550, f"{0x2000:040x}", iso_3h, conclusion="failure")
            bad_r["event"] = "pull_request"
            main_runs_list = [before_push, bad_r, older_push]
            main_jobs_map[1550] = bad_j
            for i in range(11):
                add_extra(i, ts=iso_5h)
        else:
            if case_mode == "20_older":
                extra_count = 18
            elif case_mode == "len_100_page":
                extra_count = 98
            else:
                extra_count = 12
            for i in range(extra_count):
                ts = iso_5h
                eid = 1600 + i
                conclusion = "skipped"
                if case_mode == "dup_run_id" and i == 1:
                    eid = 1600
                elif case_mode == "suffix_tie" and i == 0:
                    ts = iso_4h
                    conclusion = "failure"
                elif case_mode == "overflow_tie" and i == extra_count - 1:
                    ts = iso_4h
                elif case_mode == "suffix_newer_than_base" and i == 0:
                    ts = iso_3h
                elif case_mode == "overflow_newer_than_base" and i == extra_count - 1:
                    ts = iso_3h
                row = add_extra(i, eid=eid, ts=ts, conclusion=conclusion)
                if case_mode == "absent_created_at_only_updated" and i == extra_count - 1:
                    row["created_at"] = None
                    row["updated_at"] = iso_5h
            if case_mode == "future_created_at":
                add_extra(extra_count, eid=1599, ts=iso_future, conclusion="skipped")
            if case_mode == "nondict_row":
                main_runs_list.append("bad-row")

        main_runs_payload: dict[str, object] = {"workflow_runs": main_runs_list}
        if case_mode == "missing_total_count":
            pass
        elif case_mode == "total_count_greater":
            main_runs_payload["total_count"] = len(main_runs_list) + 1
        else:
            main_runs_payload["total_count"] = len(main_runs_list)

        calls: list[str] = []
        base_mock = make_mock(
            pr_runs={"workflow_runs": [pr_run]},
            main_runs=main_runs_payload,
            main_jobs_by_id=main_jobs_map,
            compare_by_base={before: cmp_before, hv_gp: cmp_older},
            calls_out=calls,
        )

        def fetch(path: str) -> object:
            if path.endswith(f"commits/{hv_parent_pr}/pulls"):
                calls.append(path)
                return [pr_pull]
            if path.endswith(f"compare/{hv_gp}...{hv_parent_pr}"):
                calls.append(path)
                return ancestry
            if "runs/202/jobs" in path:
                calls.append(path)
                return {"jobs": [pr_gate, pr_native], "total_count": 2}
            return base_mock(path)

        lanes: dict[str, Decision] = {}
        got = evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-native"],
            now_epoch=now,
            current_run_id=1599 if case_mode == "future_created_at" else None,
            macos_native_lanes=lanes,
            fetcher=fetch,
        )
        got_tuple = (got["macos-native"].run, lanes["apple_native"].run, lanes["web_shaders"].run)
        want_tuple = (True, True, want_web_run)
        if got_tuple != want_tuple:
            errors.append(f"busy-main {name}: got {got_tuple} ({got['macos-native']}, {lanes}), want {want_tuple}")
        elif not want_web_run and "202" not in lanes["web_shaders"].reason:
            errors.append(f"busy-main {name}: missing parent PR id in {lanes['web_shaders'].reason!r}")
        if want_web_run:
            parent_calls = [
                c for c in calls
                if f"commits/{hv_parent_pr}/pulls" in c
                or f"compare/{hv_gp}...{hv_parent_pr}" in c
                or "runs/202/jobs" in c
            ]
            if parent_calls:
                errors.append(f"busy-main {name}: unexpectedly queried parent PR endpoints {parent_calls}")

    check_parent_web_shaders_busy_main("14 in-window strictly older", "14_older", False)
    check_parent_web_shaders_busy_main("20 in-window strictly older", "20_older", False)
    check_parent_web_shaders_busy_main("web_base at index 11 strictly older tail", "web_base_at_index_11", False)
    check_parent_web_shaders_busy_main("duplicate run_id across suffix rows", "dup_run_id", True)
    check_parent_web_shaders_busy_main("suffix same-second tie", "suffix_tie", True)
    check_parent_web_shaders_busy_main("overflow same-second tie", "overflow_tie", True)
    check_parent_web_shaders_busy_main("missing head_branch between 1501 and 1502", "missing_head_branch_between", True)
    check_parent_web_shaders_busy_main("non-push event between 1501 and 1502", "non_push_event_between", True)
    check_parent_web_shaders_busy_main("missing total_count", "missing_total_count", True)
    check_parent_web_shaders_busy_main("total_count greater than rows", "total_count_greater", True)
    check_parent_web_shaders_busy_main("len 100 full page", "len_100_page", True)
    check_parent_web_shaders_busy_main("future created_at on current_run_id", "future_created_at", True)
    check_parent_web_shaders_busy_main("absent created_at only updated_at row", "absent_created_at_only_updated", True)
    check_parent_web_shaders_busy_main("prefix older than web_base", "prefix_older_than_base", True)
    check_parent_web_shaders_busy_main("suffix newer than web_base", "suffix_newer_than_base", True)
    check_parent_web_shaders_busy_main("overflow newer than web_base", "overflow_newer_than_base", True)
    check_parent_web_shaders_busy_main("web_base at index 12 overflow", "web_base_at_index_12", True)
    check_parent_web_shaders_busy_main("14 older with non-dict row", "nondict_row", True)

    # Direct-reuse regression: a duplicate run_id whose first row is stale (>6h) or has
    # invalid created_at must NOT cause the second newer failure row to be swallowed.
    def check_direct_dup_id_failure(name: str, first_ts: str) -> None:
        nonlocal scenarios
        scenarios += 1
        dd_sha_fail = f"{0x3001:040x}"
        dd_sha_ok = f"{0x3002:040x}"
        iso_6h30 = datetime.fromtimestamp(now - int(6.5 * 3600), tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        iso_3h = datetime.fromtimestamp(now - 3 * 3600, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        r_first = native_main_run(1550, dd_sha_fail, ts=iso_6h30 if first_ts == "stale" else "invalid")
        r_first.update(repository={"full_name": repo}, run_attempt=1, conclusion="success")
        r_fail = native_main_run(1550, dd_sha_fail, ts=iso_3h)
        r_fail.update(repository={"full_name": repo}, run_attempt=1, conclusion="failure")
        r_ok = native_main_run(1502, dd_sha_ok, ts=iso_4h)
        r_ok.update(repository={"full_name": repo}, run_attempt=1, conclusion="success")
        j_fail = native_main_job("macos-native", conclusion="failure", completed_at=iso_3h)
        j_fail.update(run_id=1550, head_sha=dd_sha_fail, run_attempt=1)
        j_ok = native_main_job("macos-native", conclusion="success", completed_at=iso_4h)
        j_ok.update(run_id=1502, head_sha=dd_sha_ok, run_attempt=1)
        dd_calls: list[str] = []
        dd_lanes: dict[str, Decision] = {}
        dd_got = evaluate_reuse(
            repo=repo,
            workflow="ci.yml",
            before=before,
            head=head,
            head_tree=tree,
            jobs=["macos-native"],
            now_epoch=now,
            macos_native_lanes=dd_lanes,
            fetcher=make_mock(
                pr_runs={"workflow_runs": []},
                main_runs={"workflow_runs": [r_first, r_fail, r_ok], "total_count": 3},
                main_jobs_by_id={
                    1550: {"jobs": [j_fail], "total_count": 1},
                    1502: {"jobs": [j_ok], "total_count": 1},
                },
                compare_by_base={
                    dd_sha_ok: {"status": "ahead", "files": [{"filename": "packages/host/native/apple_render.m"}]},
                },
                calls_out=dd_calls,
            ),
        )
        got_tuple = (dd_got["macos-native"].run, dd_lanes["apple_native"].run, dd_lanes["web_shaders"].run)
        if got_tuple != (True, True, True):
            errors.append(f"direct-dup-id {name}: got {got_tuple} ({dd_got['macos-native']}, {dd_lanes}), want (True, True, True)")
        if not any("runs/1550/jobs" in c for c in dd_calls):
            errors.append(f"direct-dup-id {name}: expected runs/1550/jobs query in {dd_calls}")

    check_direct_dup_id_failure("stale first row then 3h failure", "stale")
    check_direct_dup_id_failure("invalid created_at first row then 3h failure", "invalid")

    if errors:
        for err in errors:
            print(f"FAIL: {err}", file=sys.stderr)
        return 1
    print(f"OK: ci-main-reuse.py self-test passed ({scenarios} scenarios)")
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

    macos_native_lanes: dict[str, Decision] = {}
    macos_smoke_lanes: dict[str, Decision] = {}
    macos_cache_warm_only: dict[str, Decision] = {}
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
            macos_native_lanes=macos_native_lanes,
            macos_smoke_lanes=macos_smoke_lanes,
            macos_cache_warm_only=macos_cache_warm_only,
        )

    for job, key in specs:
        dec = decisions.get(job, Decision(True, "missing decision"))
        val = "true" if dec.run else "false"
        print(f"{key}={val}")
        print(f"ci-main-reuse: {job} -> {val} ({dec.reason})", file=sys.stderr)
    if args.workflow == "ci.yml" and "macos-smoke" in job_names:
        udec = macos_smoke_lanes.get("update_kill", Decision(True, "missing lane decision"))
        uval = "true" if (decisions.get("macos-smoke", Decision(True, "")).run and udec.run) else "false"
        print(f"run_update_kill={uval}")
        print(f"ci-main-reuse: macos-smoke:update_kill -> {uval} ({udec.reason})", file=sys.stderr)
    if args.workflow == "ci.yml" and "macos-native" in job_names:
        for lane, key in (("apple_native", "run_apple_native"), ("web_shaders", "run_web_shaders")):
            ldec = macos_native_lanes.get(lane, Decision(True, "missing lane decision"))
            lval = "true" if ldec.run else "false"
            print(f"{key}={lval}")
            print(f"ci-main-reuse: macos-native:{lane} -> {lval} ({ldec.reason})", file=sys.stderr)
    if args.workflow == "ci.yml":
        for job, key in (
            ("macos-arm64", "arm64_cache_warm_only"),
            ("macos-smoke", "smoke_cache_warm_only"),
            ("macos-native", "native_cache_warm_only"),
        ):
            if job not in job_names:
                continue
            wdec = macos_cache_warm_only.get(job, Decision(False, "not evaluated"))
            wval = "true" if (decisions.get(job, Decision(True, "")).run and wdec.run) else "false"
            print(f"{key}={wval}")
            print(f"ci-main-reuse: {job}:warm_only -> {wval} ({wdec.reason})", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
