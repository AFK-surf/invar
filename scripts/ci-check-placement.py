#!/usr/bin/env python3
"""Fail unless every check that moved between CI jobs runs in exactly one of them.

The wasm32 checks (the lg_web web check, the website E2E, and steps 7, 8, 8b, 8c of the CLI suite) and the
reactive audit tests run in one job and are left out of the other. The CLI steps are split by two switches:
`--only-web` on one invocation of scripts/test-invar-cli.sh, `--skip-web` on another. Drop the first and those steps run nowhere; drop the second
and they run twice. Nothing else would notice, so this reads the workflows and says where each check runs:

  * the web check, the website E2E and the reactive audit tests: the jobs whose run text (comments left out)
    calls them;
  * the CLI steps: for each call of scripts/test-invar-cli.sh, the steps that the script itself reports for
    those arguments (`--plan`), so the answer comes from the switch the script runs on, not from a copy of it.

It also checks that in scripts/test-invar-cli.sh the four web steps sit inside the block gated on
`cli_runs web` and that no other step does, so what `--plan` reports is what a run does.

And it checks that .github/workflows/preseed-pion.yml seeds exactly the toolchain and CAS keys ci.yml looks up (the
key steps copied byte for byte), so changing a key in one fails until the other follows.

  python3 scripts/ci-check-placement.py              # check the repository
  python3 scripts/ci-check-placement.py --self-test  # also break the workflows two ways and require a failure
"""

from __future__ import annotations

import functools
import re
import shlex
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CLI = "scripts/test-invar-cli.sh"
STAGE1_WARMUP = 'test --filter __invar_cas_warm__ --jobs 2 "${STAGE1_ARGS[@]}"'
LINUX_WARMUP = "test --filter __invar_cas_warm__ --jobs 2 --pkg lg_shots"
# check -> pattern of the command that runs it
COMMANDS = {
    "main-reuse": re.compile(r"^\s*python3 scripts/ci-main-reuse\.py --self-test\b"),
    "macos-relevant": re.compile(r"^\s*python3 scripts/ci-macos-relevant\.py --self-test\b"),
    "linux-relevant": re.compile(r"^\s*python3 scripts/ci-linux-relevant\.py --self-test\b"),
    "linux-pkgs": re.compile(r"^\s*python3 scripts/ci-linux-pkgs\.py --self-test\b"),
    "win_bake_pass1": re.compile(r"\bwin_bake_pass1\.exe\b", re.I),
    "bake_win_shaders": re.compile(r"\bbake_win_shaders\.exe\b", re.I),
    "win-run-host": re.compile(r"scripts/ci-win-run\.ps1\s+-Suite\s+host\b", re.I),
    "win-build-host": re.compile(r"scripts/ci-win-build\.ps1\s+-Suite\s+host\b", re.I),
    "win-run-shaders-bake": re.compile(r"scripts/ci-win-run\.ps1\s+-Suite\s+shaders-bake\b", re.I),
    "win-build-shaders-bake": re.compile(r"scripts/ci-win-build\.ps1\s+-Suite\s+shaders-bake\b", re.I),
    "win-run-shaders": re.compile(r"scripts/ci-win-run\.ps1\s+-Suite\s+shaders(?!-)\b", re.I),
    "win-build-shaders": re.compile(r"scripts/ci-win-build\.ps1\s+-Suite\s+shaders(?!-)\b", re.I),
    "web-check": re.compile(r"scripts/invar web check\b"),
    "site-e2e": re.compile(r"website/run_e2e\.sh\b"),
    "reactive-audit": re.compile(r"scripts/test-reactive-audit\.sh\b"),
    "web-fail-stop": re.compile(r"scripts/test-web-fail-stop\.mjs\b"),
    # Exclude the quoted hashFiles input and count the main-only build separately.
    "apple-native": re.compile(r"bash scripts/check-ios-host\.sh\b(?!.*--build-only)"),
    "apple-native-build": re.compile(r"bash scripts/check-ios-host\.sh\b.*--build-only"),
    "linux-host": re.compile(r"bash scripts/check-linux-host\.sh\b(?!.*--build-only)"),
    "web-shaders": re.compile(r"scripts/check-web-shaders\.mjs\b"),
    "linux-update-kill": re.compile(r"scripts/check-linux-update-kill\.sh\b"),
    "mac-update-kill": re.compile(r"scripts/check-mac-update-kill\.sh --run\b"),
    "android-static": re.compile(r"scripts/check-android-host\.sh\b"),
    # linux-x86_64's workspace unit tests: disjoint slices (scripts/ci-linux-pkgs.py) and the check of their union.
    "ws-test-linux-pure": re.compile(r"scripts/ci-linux-pkgs\.py --pure\b"),
    "ws-test-linux-stage1": re.compile(r"scripts/ci-linux-pkgs\.py --stage1(?![-\w])"),
    "ws-test-linux-stage2": re.compile(r"scripts/ci-linux-pkgs\.py --rest\b"),
    "ws-test-linux-verify": re.compile(r"scripts/ci-linux-pkgs\.py --verify-json\b"),
    "ws-test-linux-run-pure": re.compile(r'PION_NO_FAST_LD=1 python3 scripts/invar test "\$\{PURE_ARGS\[@\]\}" --json\b'),
    "ws-test-full-json": re.compile(r"scripts/test-invar-cli\.sh --only-ws-test-json\b"),
    "damage-parity-release": re.compile(r"\btest --release packages/damage/parity\b"),
    "mt-stress-macos": re.compile(r"examples/worker_app/scripts/verify-mt\.sh\b"),
    "jsx-build-macos": re.compile(r"\bbuild\b.* examples/jsx_app\b"),
    "embed-host-macos": re.compile(r"examples/embed_host/run_smoke\.sh\b"),
    "cli-macos-native": re.compile(r"scripts/test-invar-cli\.sh --only-macos-native\b"),
    "ws-test-macos-verify": re.compile(r"scripts/ci-macos-pkgs\.py --verify-json\b"),
    "warm-smoke-cas": re.compile(r"scripts/ci-warm-smoke-cas\.py\b"),
}
EXPECTED_JOB: dict[str, str | tuple[str, ...]] = {
    # linux-gate (PR) and main-gate (push) run the full-checkout self-tests before job selection.
    "main-reuse": ("ci.yml:macos-gate", "ci.yml:main-gate", "win-shaders.yml:win-gate", "ci.yml:linux-gate"),
    "macos-relevant": ("ci.yml:macos-gate", "ci.yml:linux-gate", "ci.yml:main-gate"),
    "linux-relevant": ("ci.yml:linux-gate", "ci.yml:main-gate", "ci.yml:linux-native"),
    "linux-pkgs": ("ci.yml:linux-gate", "ci.yml:main-gate"),
    "win-build-shaders-bake": "win-shaders.yml:win-shaders-bake",
    "win-run-shaders-bake": "win-shaders.yml:win-shaders-bake",
    "win-build-shaders": "win-shaders.yml:win-shaders",
    "win-run-shaders": "win-shaders.yml:win-shaders",
    "win-build-host": "win-shaders.yml:win-host-tests",
    "win-run-host": "win-shaders.yml:win-host-tests",
    "win_bake_pass1": "win-shaders.yml:win-shaders-bake",
    "bake_win_shaders": "win-shaders.yml:win-shaders-bake",
    "web-check": "ci.yml:linux-web-android",
    "site-e2e": "ci.yml:linux-web-android",
    "reactive-audit": "ci.yml:linux-web-android",
    "web-fail-stop": "ci.yml:linux-web-android",
    "web-shaders": ("ci.yml:linux-static-js-java", "ci.yml:macos-native"),
    "apple-native": "ci.yml:macos-native",
    "apple-native-build": "ci.yml:macos-native",
    "linux-host": "ci.yml:linux-native",
    "linux-update-kill": "ci.yml:linux-update-kill",
    "mac-update-kill": "ci.yml:macos-smoke",
    "android-static": "ci.yml:linux-static-js-java",
    "ws-test-linux-pure": "ci.yml:linux-x86_64",
    "ws-test-linux-stage1": "ci.yml:linux-x86_64",
    "ws-test-linux-stage2": "ci.yml:linux-x86_64",
    "ws-test-linux-verify": "ci.yml:linux-x86_64",
    "ws-test-linux-run-pure": "ci.yml:linux-x86_64",
    "ws-test-full-json": "ci.yml:linux-x86_64",
    "ws-test-macos-verify": "ci.yml:macos-arm64",
    "warm-smoke-cas": "ci.yml:macos-arm64",
    "damage-parity-release": "ci.yml:linux-x86_64",
    "mt-stress-macos": ("ci.yml:macos-smoke", "ci.yml:linux-x86_64"),
    "jsx-build-macos": "ci.yml:macos-smoke",
    "embed-host-macos": "ci.yml:macos-smoke",
    "cli-macos-native": "ci.yml:macos-smoke",
}
CLI_WEB_STEPS = ["7", "8", "8b", "8c"]
JOB_RE = re.compile(r"^  ([A-Za-z0-9_-]+):[ \t\r]*$")
CLI_CALL_RE = re.compile(re.escape(CLI) + r"([^\n]*)")


def _cas_locks(text: str) -> tuple[str, ...]:
    if "  CAS_LOCKS:" not in text:
        return ()
    out: list[str] = []
    pos = 0
    while True:
        idx = text.find("  CAS_LOCKS:", pos)
        if idx < 0:
            break
        if idx == 0 or text[idx - 1] == "\n":
            end = text.find("\n", idx)
            line = text[idx:] if end < 0 else text[idx:end]
            out.append(line[:-1] if line.endswith("\r") else line)
        pos = idx + 12
    return tuple(out)


@functools.lru_cache(maxsize=16)
def _jobs_of(text: str) -> tuple[tuple[str, tuple[str, ...]], ...]:
    """Job id -> its lines, comment lines left out (top-level `jobs:` map, two-space job keys)."""
    jobs: dict[str, list[str]] = {}
    in_jobs = False
    cur = None
    for line in text.splitlines():
        if not line:
            continue
        c0 = line[0]
        if c0 != " ":
            if not line.strip():
                continue
            in_jobs = line.rstrip() == "jobs:"
            cur = None
            continue
        if not in_jobs:
            continue
        if len(line) > 2 and line[1] == " " and line[2] != " ":
            s = line.rstrip()
            if s.endswith(":"):
                m = JOB_RE.match(s)
                if m:
                    cur = m.group(1)
                    jobs[cur] = []
                    continue
        if cur is not None:
            s = line.lstrip()
            if s and s[0] != "#":
                jobs[cur].append(line)
    return tuple((name, tuple(lines)) for name, lines in jobs.items())


@functools.lru_cache(maxsize=16)
def _jobs_map(text: str) -> dict[str, tuple[str, ...]]:
    return dict(_jobs_of(text))


def jobs_of(text: str) -> dict[str, list[str]]:
    # Keep mutable job maps and line lists private to each check.
    return {name: list(lines) for name, lines in _jobs_of(text)}


def cli_args(rest: str) -> list[str]:
    """The arguments after scripts/test-invar-cli.sh on its line, up to a redirect or the end of the command."""
    rest = re.split(r"\s(?:>|2>|&>|\|\||&&|\||;)|\)\s*>|\\$", rest)[0]
    return shlex.split(rest)


_PLAN_CACHE: dict[tuple[tuple[str, ...], str], list[str]] = {}


def plan(args: list[str], root: Path) -> list[str]:
    key = (tuple(args), str(root.resolve()))
    cached = _PLAN_CACHE.get(key)
    if cached is not None:
        return list(cached)
    p = subprocess.run(["bash", str(root / CLI), *args, "--plan"], capture_output=True, text=True, cwd=root)
    if p.returncode != 0:
        raise SystemExit(f"FAIL: `{CLI} {' '.join(args)} --plan` exited {p.returncode}: {p.stderr.strip()}")
    res = p.stdout.split()
    _PLAN_CACHE[key] = res
    return list(res)


_JOB_PLACEMENTS_CACHE: dict[tuple[str, tuple[str, ...], str], list[tuple[str, str]]] = {}
_COMMAND_ITEMS = tuple(COMMANDS.items())


@functools.lru_cache(maxsize=8192)
def _line_command_hits(line: str) -> tuple[str, ...]:
    return tuple(check for check, pat in _COMMAND_ITEMS if pat.search(line))


def _job_placements(at: str, lines: tuple[str, ...], root: Path) -> list[tuple[str, str]]:
    key = (at, lines, str(root.resolve()))
    cached = _JOB_PLACEMENTS_CACHE.get(key)
    if cached is not None:
        return cached
    hits: list[tuple[str, str]] = []
    for line in lines:
        for check in _line_command_hits(line):
            hits.append((check, at))
        if CLI in line:
            m = CLI_CALL_RE.search(line)
            if m:
                args = cli_args(m.group(1))
                if args[:1] != ["--only-ws-test-json"]:
                    steps = plan(args, root)
                    for s in CLI_WEB_STEPS:
                        if s in steps:
                            hits.append((f"cli-{s}", f"{at} (" + " ".join([CLI, *args]) + ")"))
    _JOB_PLACEMENTS_CACHE[key] = hits
    return hits


def placements(workflows: dict[str, str], root: Path) -> dict[str, list[str]]:
    """Check (web-check, site-e2e, cli-7, ...) -> the `workflow:job` of each place it runs (one per run)."""
    where: dict[str, list[str]] = {k: [] for k in COMMANDS}
    for s in CLI_WEB_STEPS:
        where[f"cli-{s}"] = []
    for wf, text in sorted(workflows.items()):
        for job, lines in _jobs_of(text):
            for check, place in _job_placements(f"{wf}:{job}", lines, root):
                where[check].append(place)
    return where


@functools.lru_cache(maxsize=8)
def _script_gate_errors(script: str) -> tuple[str, ...]:
    """The web steps' headers must sit in the `cli_runs web` block of the CLI suite, and no other step's."""
    lines = script.splitlines()
    try:
        start = lines.index("if cli_runs web; then")
    except ValueError:
        return (f"{CLI}: no `if cli_runs web; then` block",)
    end = next((i for i in range(start + 1, len(lines)) if lines[i].startswith("if cli_runs ") or lines[i] == "CLI_PAR_FAIL=0"),
               len(lines))
    head = re.compile(r'echo "=== ([0-9]+[a-z]?)\. ')
    errors = []
    for i, line in enumerate(lines):
        if "=== " not in line:
            continue
        m = head.search(line)
        if not m:
            continue
        inside = start < i < end
        if m.group(1) in CLI_WEB_STEPS and not inside:
            errors.append(f"{CLI}:{i + 1}: web step {m.group(1)} is outside the `cli_runs web` block")
        if m.group(1) not in CLI_WEB_STEPS and inside:
            errors.append(f"{CLI}:{i + 1}: step {m.group(1)} is inside the `cli_runs web` block")
    found = {head.search(l).group(1) for l in lines[start:end] if "=== " in l and head.search(l)}
    for s in CLI_WEB_STEPS:
        if s not in found:
            errors.append(f"{CLI}: web step {s} has no header in the `cli_runs web` block")
    return tuple(errors)


def script_gate_errors(script: str) -> list[str]:
    return list(_script_gate_errors(script))


@functools.lru_cache(maxsize=32)
def _macos_pkgs_errors(arm64: tuple[str, ...], seed: tuple[str, ...]) -> tuple[str, ...]:
    """Require both macOS Pion jobs to use native workspace exclusions for both stages."""
    errors: list[str] = []
    for job_name, raw_lines in (("macos-arm64", arm64), ("macos-cas-seed", seed)):
        job_text = "\n".join(raw_lines)
        is_seed = job_name == "macos-cas-seed"
        lines = [line.strip() for line in raw_lines]

        def position(prefix: str, seq: list[str] = lines, start_at: int = 0) -> int:
            return next((i for i in range(start_at, len(seq)) if seq[i].startswith(prefix)), -1)

        if is_seed:
            if '(cd packages/host_remote/tests && CC=clang "$PIONC" build ' not in job_text:
                errors.append(f"ci.yml:{job_name} must use the same guest compiler as host_remote/tests/check.sh")
            warmup = 'python3 scripts/invar test --no-run --jobs 2 "${STAGE1_ARGS[@]}" --json'
            start = position(warmup + " >")
            ready = position('wait "$CHILD"')
            if start < 0 or not lines[start].endswith(" &") or position("CHILD=$!") != start + 1 or ready <= start:
                errors.append(f"ci.yml:{job_name} must prewarm Stage 1 with --no-run and wait for it")
            slices = {"film": "--pkg film --pkg updater_cli", "rest": '"${REST_ARGS[@]}"'}
            launches = []
            for part, args in slices.items():
                index = position(f"python3 scripts/invar test --no-run --jobs 1 {args} --json >")
                pid = "CHILD" if part == "rest" else f"{part.upper()}_PID"
                if (index <= ready or index < 0 or not lines[index].endswith(" &")
                        or lines[index + 1:index + 2] != [f"{pid}=$!"]
                        or position(f'wait "${pid}" || RC=$?') <= index):
                    errors.append(f"ci.yml:{job_name} must launch and wait for {part} with one worker")
                launches.append(index)
            if launches and any(line.startswith("wait ") for line in lines[min(launches):max(launches)]):
                errors.append(f"ci.yml:{job_name} must launch all test slices in parallel")
        else:
            if "native_cas.ready" in job_text:
                errors.append("ci.yml:macos-arm64 must not touch native_cas.ready")
            if "CAS_EXACT_HIT:" not in job_text or "steps.cas-cache.outputs.cache-matched-key" not in job_text:
                errors.append("ci.yml:macos-arm64 must pass CAS_EXACT_HIT from steps.cas-cache.outputs.cache-matched-key")
            if_idx = position('if [ "${CAS_EXACT_HIT:-}" = "true" ]; then')
            else_idx = -1
            fi_idx = -1
            if if_idx >= 0:
                depth = 0
                for idx in range(if_idx, len(lines)):
                    ln = lines[idx]
                    if ln.startswith("if ") and ln.endswith("; then"):
                        depth += 1
                    elif ln == "else" and depth == 1 and else_idx < 0:
                        else_idx = idx
                    elif ln == "fi":
                        depth -= 1
                        if depth == 0:
                            fi_idx = idx
                            break
            updater = position("timed_test updater python3 scripts/invar test --jobs 2 --pkg updater_cli --json >")
            if (not 0 <= updater < if_idx or not lines[updater].endswith(" &")
                    or lines[updater + 1:updater + 2] != ["UPDATER_PID=$!"]
                    or position('wait "$UPDATER_PID" || RC=$?') <= fi_idx):
                errors.append("ci.yml:macos-arm64 must launch updater_cli before the CAS branch and wait for it after")
            if if_idx < 0 or else_idx <= if_idx or fi_idx <= else_idx:
                errors.append("ci.yml:macos-arm64 must branch on CAS_EXACT_HIT for exact vs partial/cold CAS")
            else:
                exact_lines = lines[if_idx + 1:else_idx]
                cold_lines = lines[else_idx + 1:fi_idx]
                if any("--no-run" in line or "__invar_cas_warm__" in line for line in exact_lines):
                    errors.append("ci.yml:macos-arm64 exact-CAS branch must not run a warmup")
                test_slices = (
                    ("stage1", '"${STAGE1_ARGS[@]}"', "1 --run-jobs 2"),
                    ("film", "--pkg film", "2 --run-jobs 1"),
                    ("rest", '"${REST_ARGS[@]}"', "1 --run-jobs 2"),
                )
                exact_launches = []
                for part, args, jobs in test_slices:
                    index = position(f"timed_test {part} python3 scripts/invar test --jobs {jobs} {args} --json >", exact_lines)
                    pid = f"{part.upper()}_PID"
                    if (index < 0 or not exact_lines[index].endswith(" &")
                            or exact_lines[index + 1:index + 2] != [f"{pid}=$!"]
                            or position(f'wait "${pid}" || RC=$?', exact_lines) <= index):
                        errors.append(f"ci.yml:macos-arm64 exact-CAS branch must launch and wait for {part} with --jobs {jobs}")
                    exact_launches.append(index)
                if exact_launches and any(line.startswith("wait ") for line in exact_lines[min(exact_launches):max(exact_launches)]):
                    errors.append("ci.yml:macos-arm64 exact-CAS branch must launch all three slices in parallel")

                s1_build_idx = position(f"timed_test stage1-build python3 scripts/invar {STAGE1_WARMUP} >", cold_lines)
                s1_build_wait = position('wait "$STAGE1_PID" || RC=$?', cold_lines, start_at=max(0, s1_build_idx + 1)) if s1_build_idx >= 0 else -1
                if (s1_build_idx < 0 or not cold_lines[s1_build_idx].endswith(" &")
                        or cold_lines[s1_build_idx + 1:s1_build_idx + 2] != ["STAGE1_PID=$!"]
                        or s1_build_wait <= s1_build_idx):
                    errors.append("ci.yml:macos-arm64 cold-CAS branch must prebuild stage1 with the zero-match filter and two workers and wait before test slices")
                cold_launches = []
                for part, args, jobs in test_slices:
                    index = position(f"timed_test {part} python3 scripts/invar test --jobs {jobs} {args} --json >", cold_lines, start_at=max(0, s1_build_wait + 1))
                    pid = f"{part.upper()}_PID"
                    if (index <= s1_build_wait or index < 0 or not cold_lines[index].endswith(" &")
                            or cold_lines[index + 1:index + 2] != [f"{pid}=$!"]
                            or position(f'wait "${pid}" || RC=$?', cold_lines, start_at=index + 1) <= index):
                        errors.append(f"ci.yml:macos-arm64 cold-CAS branch must launch and wait for {part} with --jobs {jobs} after stage1-build")
                    cold_launches.append(index)
                if cold_launches and any(line.startswith("wait ") for line in cold_lines[min(cold_launches):max(cold_launches)]):
                    errors.append("ci.yml:macos-arm64 cold-CAS branch must launch stage1, film and rest in parallel after stage1-build")

            verify = next((line for line in raw_lines if "ci-macos-pkgs.py --verify-json" in line), "")
            for part in ("stage1", "film", "rest", "updater"):
                if f'"$CI_JSON_DIR/ws_test_{part}.json"' not in verify:
                    errors.append(f"ci.yml:{job_name} must verify ws_test_{part}.json")
        for stage in ("stage1", "rest"):
            for flag in (f"--{stage}", f"--exclude-for-{stage}"):
                if not re.search(rf"scripts/ci-macos-pkgs\.py {flag}\b", job_text):
                    errors.append(f"ci.yml:{job_name} does not invoke `scripts/ci-macos-pkgs.py {flag}`")
            if f'{stage.upper()}_ARGS+=(--exclude "$pkg")' not in job_text:
                errors.append(f"ci.yml:{job_name} must pass --exclude for {stage}")
    return tuple(errors)


def macos_pkgs_errors(workflows: dict[str, str]) -> list[str]:
    ci_jobs = _jobs_map(workflows.get("ci.yml", ""))
    return list(_macos_pkgs_errors(ci_jobs.get("macos-arm64", ()), ci_jobs.get("macos-cas-seed", ())))


LINUX_EXACT_CAS = (
    "CAS_EXACT_HIT: ${{ startsWith(steps.cas-cache.outputs.cache-matched-key, "
    "format('{0}-full-', steps.pion-env.outputs.cas_base)) }}"
)
LINUX_CAS_RESTORED = (
    "CAS_RESTORED: ${{ steps.cas-cache.outcome == 'success' && "
    "steps.cas-cache.outputs.cache-matched-key != '' }}"
)
LINUX_CAS_FULL_RESTORED = (
    "CAS_FULL_RESTORED: ${{ steps.cas-cache.outcome == 'success' && "
    "contains(steps.cas-cache.outputs.cache-matched-key, '-full-') }}"
)
LINUX_TESTRES_PROBE = (
    'if [ "${CAS_RESTORED:-}" = "true" ] && [ -d "$PION_CACHE_DIR/testres" ] && '
    '[ -n "$(find "$PION_CACHE_DIR/testres" -maxdepth 1 -type f -print -quit 2>/dev/null || true)" ]; then'
)
LINUX_TEST_CACHE_GUARD = (
    'if [ "${CAS_RESTORED:-}" != "true" ] || { [ "${CAS_HAS_TESTRES:-}" != "true" ] && '
    '{ [ "${CAS_FULL_RESTORED:-}" != "true" ] || [ "${GITHUB_REF:-}" != "refs/heads/main" ]; }; }; then'
)


@functools.lru_cache(maxsize=32)
def _linux_pkgs_errors(raw_lines: tuple[str, ...]) -> tuple[str, ...]:
    """Require linux-x86_64 to run three-stage workspace tests with apt overlap and CAS_EXACT_HIT dual path."""
    errors: list[str] = []
    job_text = "\n".join(raw_lines)
    lines = [line.strip() for line in raw_lines]

    def position(prefix: str, seq: list[str] = lines, start_at: int = 0) -> int:
        return next((i for i in range(start_at, len(seq)) if seq[i].startswith(prefix)), -1)

    if LINUX_EXACT_CAS not in lines:
        errors.append("ci.yml:linux-x86_64 must match the current cas_base and full suffix for CAS_EXACT_HIT")

    for stage, var in (("pure", "PURE"), ("stage1", "STAGE1"), ("rest", "REST")):
        for suffix, flag in (("OUT", f"--{stage}"), ("EXCL", f"--exclude-for-{stage}")):
            if f'{var}_{suffix}="$(python3 scripts/ci-linux-pkgs.py {flag})"' not in lines:
                errors.append(f"ci.yml:linux-x86_64 must set {var}_{suffix} from `scripts/ci-linux-pkgs.py {flag}`")
        if f'{var}_ARGS+=(--exclude "$pkg"); done <<< "${var}_EXCL"' not in job_text:
            errors.append(f"ci.yml:linux-x86_64 must pass the exclusions for {stage} to its test command")

    pure_run = position('PION_NO_FAST_LD=1 python3 scripts/invar test "${PURE_ARGS[@]}" --json >')
    apt_wait = position('while [ ! -f "${{ runner.temp }}/apt.rc" ]; do')
    if not 0 <= position("export PION_JOBS=2") < pure_run:
        errors.append("ci.yml:linux-x86_64 must limit concurrent builds")
    pure_start = next((i for i, line in enumerate(lines)
                       if line.startswith("SECONDS=0; trap ") and '"$CI_JSON_DIR/ws_test_pure.ready"' in line), -1)
    probe_init = position("CAS_HAS_TESTRES=false")
    probe_if = position(LINUX_TESTRES_PROBE)
    if (LINUX_CAS_RESTORED not in lines or LINUX_CAS_FULL_RESTORED not in lines
            or not 0 <= probe_init < probe_if < pure_start
            or lines[probe_init:probe_init + 4] != ["CAS_HAS_TESTRES=false", LINUX_TESTRES_PROBE, "CAS_HAS_TESTRES=true", "fi"]
            or job_text.count("CAS_HAS_TESTRES=true") != 1
            or job_text.count("CAS_HAS_TESTRES=false") != 1):
        errors.append("ci.yml:linux-x86_64 must probe restored CAS testres/ regular files before starting ws-test-pure")
    gate = position(LINUX_TEST_CACHE_GUARD)
    if (not 0 <= pure_start < gate < pure_run
            or lines[gate:gate + 3] != [LINUX_TEST_CACHE_GUARD, "export PION_NO_TEST_CACHE=1", "fi"]
            or job_text.count("PION_NO_TEST_CACHE") != 1):
        errors.append("ci.yml:linux-x86_64 must gate PION_NO_TEST_CACHE on restored CAS, testres/, or main full restore")
    if pure_run < 0 or apt_wait < 0 or pure_run >= apt_wait:
        errors.append("ci.yml:linux-x86_64 must start ws-test-pure (with PION_NO_FAST_LD=1) before waiting on apt.rc")

    producer = position('INVAR_MT_RELEASE_CAS_FILE="$CI_JSON_DIR/release_cas.ready"')
    waiter = position('while [ ! -f "$CI_JSON_DIR/release_cas.ready" ] && [ "$SECONDS" -lt 160 ]; do')
    parity = position('nice -n 10 "$PIONC" test --release packages/damage/parity')
    if not 0 <= producer < waiter < parity:
        errors.append("linux-x86_64 must wait for mt_stress release CAS before release parity")

    # T=0 early native_cas.ready & pure_cas.ready release on CAS_EXACT_HIT=true
    t0_if = position('if [ "${CAS_EXACT_HIT:-}" = "true" ]; then')
    t0_fi = position("fi", start_at=t0_if + 1) if t0_if >= 0 else -1
    if t0_if < 0 or t0_fi <= t0_if or apt_wait < 0 or t0_if >= apt_wait:
        errors.append("ci.yml:linux-x86_64 must release native_cas.ready at T=0 when CAS_EXACT_HIT=true")
    elif 'touch "$CI_JSON_DIR/native_cas.ready" "$CI_JSON_DIR/pure_cas.ready"' not in lines[t0_if + 1:t0_fi]:
        errors.append("ci.yml:linux-x86_64 T=0 CAS_EXACT_HIT branch must touch native_cas.ready and pure_cas.ready")

    # All non-exact cache restores need a build before the shared test launches.
    ws_if = position('if [ "${CAS_EXACT_HIT:-}" != "true" ]; then', start_at=max(0, apt_wait))
    ws_else = -1
    ws_fi = -1
    if ws_if >= 0:
        depth = 0
        for idx in range(ws_if, len(lines)):
            ln = lines[idx]
            if ln.startswith("if ") and ln.endswith("; then"):
                depth += 1
            elif (ln == "else" or ln.startswith("elif ")) and depth == 1 and ws_else < 0:
                ws_else = idx
            elif ln == "fi":
                depth -= 1
                if depth == 0:
                    ws_fi = idx
                    break
    if ws_if < 0 or ws_else >= 0 or ws_fi <= ws_if:
        errors.append("ci.yml:linux-x86_64 must guard only the non-exact CAS warmup with CAS_EXACT_HIT != true")
    else:
        cold = lines[ws_if + 1:ws_fi]
        build = position(f"python3 scripts/invar {LINUX_WARMUP} >", cold)
        release = position('touch "$CI_JSON_DIR/native_cas.ready"', cold)
        if not (0 <= build < release):
            errors.append("ci.yml:linux-x86_64 must warm lg_shots dependencies with the zero-match filter and two workers, then release native CAS")
        if any("ws_test_pure.ready" in ln for ln in cold):
            errors.append("ci.yml:linux-x86_64 must not block stage1-build on ws_test_pure.ready")

        # Bound the shared commands by the outer ws-test subshell, not any nested launch.
        end = position("PID_WS_TEST=$!", start_at=ws_fi + 1)
        shared = lines[ws_fi + 1:end] if end >= 0 else []
        lanes = [
            ("stage1", 'python3 scripts/invar test --jobs 2 --run-jobs 4 "${STAGE1_ARGS[@]}" --json > "$CI_JSON_DIR/ws_test_stage1.json"', "STAGE1_PID"),
            ("rest", 'python3 scripts/invar test --jobs 2 "${REST_ARGS[@]}" --json > "$CI_JSON_DIR/ws_test_rest.json"', "REST_PID"),
        ]
        rc_pos = position("RC=0", shared)
        exit_pos = position('exit "$RC"', shared)
        cmds, pids, waits = [], [], []
        for _, cmd_prefix, pid_var in lanes:
            c = position(cmd_prefix, shared)
            p = position(f"{pid_var}=$!", shared)
            w = position(f'wait "${pid_var}" || RC=$?', shared)
            cmds.append(c)
            pids.append(p)
            waits.append(w)
        if not (0 <= rc_pos < min(cmds)
                and all(c < p for c, p in zip(cmds, pids))
                and max(pids) < min(waits)
                and max(waits) < exit_pos
                and all(p > 0 and shared[p - 1] == ") &" for p in pids)):
            errors.append("ci.yml:linux-x86_64 must launch stage1 and rest in parallel with two build workers each, four Stage 1 runners and propagate all failures")
        elif any(re.search(r"(?:^|[;&]\s*)wait(?:\s|$)", line) for line in shared[min(cmds):max(pids) + 1]):
            errors.append("ci.yml:linux-x86_64 must not wait between stage1/rest lane launches")

    verify = next((line for line in raw_lines if "ci-linux-pkgs.py --verify-json" in line), "")
    for part in ("pure", "stage1", "rest"):
        if f'"$CI_JSON_DIR/ws_test_{part}.json"' not in verify:
            errors.append(f"ci.yml:linux-x86_64 must verify ws_test_{part}.json")
    return tuple(errors)


def linux_pkgs_errors(workflows: dict[str, str]) -> list[str]:
    return list(_linux_pkgs_errors(_jobs_map(workflows.get("ci.yml", "")).get("linux-x86_64", ())))


PRESEED = "preseed-pion.yml"
# preseed-pion.yml job -> (the ci.yml job whose caches it seeds, the CAS prune prefix, or None for a toolchain job)
PRESEED_JOBS: dict[str, tuple[str, str | None]] = {
    "preseed-toolchain-linux": ("linux-x86_64", None),
    "preseed-toolchain-macos": ("macos-arm64", None),
    "preseed-cas-linux": ("linux-x86_64", "pion-cas-v6-linux-x86_64-"),
    "preseed-cas-linux-web": ("linux-web-android", "pion-cas-v6-linux-web-"),
    "preseed-cas-macos": ("macos-arm64", "pion-cas-v6-macos-arm64-"),
}
PRESEED_SAVE_KEY = (
    "key: ${{ steps.pion-env.outputs.cas_base }}-${{ steps.seed.outputs.kind }}-seed-preseed-"
    "${{ github.run_id }}-${{ github.run_attempt }}"
)
STEP_RE = re.compile(r"^      - ")
ANCHOR_RE = re.compile(r"^(\s*[\w-]+:) &[\w-]+")


@functools.lru_cache(maxsize=256)
def _steps_of(lines: tuple[str, ...]) -> tuple[tuple[str, ...], ...]:
    """A job's lines (from _jobs_of) split into immutable steps."""
    steps: list[list[str]] = []
    for line in lines:
        if line.startswith("      - "):
            steps.append([])
        if steps:
            steps[-1].append(line)
    return tuple(tuple(s) for s in steps)


def steps_of(lines: list[str] | tuple[str, ...]) -> list[list[str]]:
    """A job's lines (from jobs_of) split into its steps."""
    return [list(s) for s in _steps_of(tuple(lines))]


def sub_block(step: list[str] | tuple[str, ...], key: str) -> list[str]:
    """`key:` of a step (its line, YAML anchor left out, and every deeper line after it)."""
    p8 = " " * 8 + key + ":"
    pm = "      - " + key + ":"
    for i, line in enumerate(step):
        if line.startswith(p8) or line.startswith(pm):
            first = ANCHOR_RE.sub(r"\1", line).rstrip() if "&" in line else line.rstrip()
            out = [first]
            for more in step[i + 1:]:
                if len(more) - len(more.lstrip()) <= 8:
                    break
                out.append(more.rstrip())
            return out
    return []


@functools.lru_cache(maxsize=1024)
def _step_with_id(lines: tuple[str, ...], step_id: str) -> tuple[str, ...]:
    target = f"id: {step_id}"
    for s in _steps_of(lines):
        if any(l.strip() == target for l in s):
            return s
    return ()


def step_with_id(lines: list[str] | tuple[str, ...], step_id: str) -> list[str]:
    return list(_step_with_id(tuple(lines), step_id))


@functools.lru_cache(maxsize=1024)
def _norm_step(step: tuple[str, ...]) -> tuple[str, ...]:
    return tuple(ANCHOR_RE.sub(r"\1", l).rstrip() if "&" in l else l.rstrip() for l in step)


def norm(step: list[str] | tuple[str, ...]) -> list[str]:
    return list(_norm_step(tuple(step)))


def step_span(lines: list[str] | tuple[str, ...], first_id: str, last_name: str) -> list[list[str]]:
    """The steps from the one with `id: first_id` through the one named `last_name`, normalized."""
    steps = [_norm_step(s) for s in _steps_of(tuple(lines))]
    a = next((i for i, s in enumerate(steps) if f"        id: {first_id}" in s), -1)
    b = next((i for i, s in enumerate(steps) if s[0] == f"      - name: {last_name}"), -1)
    return [list(s) for s in steps[a:b + 1]] if 0 <= a <= b else []


def toolchain_restore_errors(lines: list[str] | tuple[str, ...], ci_lines: list[str] | tuple[str, ...], where: str, flag: str) -> list[str]:
    """The job's `id: pion-cache` step must be ci.yml's (if, uses, paths, key) plus `flag` and nothing else."""
    mine = _norm_step(_step_with_id(tuple(lines), "pion-cache"))
    ci = _norm_step(_step_with_id(tuple(ci_lines), "pion-cache"))
    want_flag = " " * 10 + flag
    if not ci:
        return [f"{where}: ci.yml has no toolchain restore (id: pion-cache) to compare with"]
    if mine.count(want_flag) != 1 or tuple(l for l in mine[1:] if l != want_flag) != ci[1:]:
        return [f"{where}: its pion-v7 toolchain restore (uses, paths, key, `{flag}`) differs from ci.yml's"]
    return []


VALIDATE_ENV = ["env:", "PION_SHA_INPUT: ${{ inputs.pion_sha }}"]
VALIDATE_RUN = [
    'if [[ ! "$PION_SHA_INPUT" =~ ^[0-9a-f]{40}$ ]]; then',
    'if [ "$GITHUB_REF" != refs/heads/main ]; then',
]


def validate_errors(text: str, pre_jobs: dict[str, list[str]]) -> list[str]:
    """Every job validates pion_sha (40 lowercase hex) and the ref (main) in its second step, before any other use."""
    errors = []
    first = next(iter(PRESEED_JOBS))
    for job in PRESEED_JOBS:
        steps = steps_of(pre_jobs.get(job, []))
        step = steps[1] if len(steps) > 1 else []
        if not step or step[0] != "      - name: Validate inputs":
            errors.append(f"{PRESEED}:{job} must validate pion_sha and the ref right after recording the job start")
            continue
        fields = [l.split(":", 1)[0].strip() for l in step if len(l) - len(l.lstrip()) == 8 or l.startswith("      - ")]
        if fields != ["- name", "env", "run"]:
            errors.append(f"{PRESEED}:{job} Validate inputs may hold only name, env and run (no if, continue-on-error, ...)")
        if [l.strip() for l in sub_block(step, "env")] != VALIDATE_ENV:
            errors.append(f"{PRESEED}:{job} Validate inputs must bind only PION_SHA_INPUT: ${{{{ inputs.pion_sha }}}}")
        run = [l.rstrip() for l in step if l.startswith("        run:")]
        if job == first:
            body = [l.strip() for l in sub_block(step, "run")]
            if run != ["        run: &validate-inputs |"] or any(
                    body.count(c) != 1 or body[body.index(c) + 2:body.index(c) + 3] != ["exit 1"] for c in VALIDATE_RUN):
                errors.append(f"{PRESEED}:{job} Validate inputs (&validate-inputs) must reject a non-40-hex pion_sha "
                              "and any ref but refs/heads/main with exit 1")
        elif run != ["        run: *validate-inputs"]:
            errors.append(f"{PRESEED}:{job} Validate inputs must run *validate-inputs")
    return errors


@functools.lru_cache(maxsize=32)
def _web_cache_errors(web: tuple[str, ...], seed: tuple[str, ...]) -> tuple[str, ...]:
    budget = _step_with_id(web, "cas-save-budget")
    save = _step_with_id(web, "cas-save")
    errors = []
    if ("        if: ${{ github.ref == 'refs/heads/main' && !startsWith(steps.cas-cache.outputs.cache-matched-key, "
            "format('{0}-full-run-', steps.pion-env.outputs.cas_base)) }}" not in budget):
        errors.append("linux-web-android: only main without a tested hit may budget a CAS save")
    body = [line.strip() for line in sub_block(budget, "run")[1:]]
    if [line for line in body if not line.startswith('echo "::notice ')] != [
        'ELAPSED=$(( $(date +%s) - JOB_START_EPOCH ))',
        'if [ "$ELAPSED" -le 100 ]; then',
        'echo "allow=true" >> "$GITHUB_OUTPUT"',
        'else',
        'echo "allow=false" >> "$GITHUB_OUTPUT"',
        'fi',
    ]:
        errors.append("linux-web-android: allow CAS saves through 100s only")
    if ("        if: ${{ github.ref == 'refs/heads/main' && steps.cas-save-budget.outputs.allow == 'true' "
            "&& steps.trim-cas.outputs.ok == 'true' }}" not in save):
        errors.append("linux-web-android: CAS save must honor main, budget and trim")
    if ("      cas_owed: ${{ github.ref == 'refs/heads/main' && steps.cas-save-budget.conclusion == 'success' "
            "&& steps.cas-save.outcome != 'success' }}" not in web):
        errors.append("linux-web-android: report skipped or failed main CAS saves")
    if ("    needs: linux-web-android" not in seed or
            "    if: ${{ always() && github.ref == 'refs/heads/main' && (needs.linux-web-android.outputs.cas_owed "
            "== 'true' || needs.linux-web-android.result == 'cancelled') }}" not in seed):
        errors.append("linux-web-cas-seed: seed owed or cancelled main runs")
    if '        run: bash scripts/ci-prune-caches.sh "$(( JOB_START_EPOCH + 131 ))" 2 pion-cas-v6-linux-web-' not in web:
        errors.append("linux-web-android: stop pruning by 131s")
    return tuple(errors)


def web_cache_errors(jobs: dict[str, list[str]] | dict[str, tuple[str, ...]]) -> list[str]:
    return list(_web_cache_errors(tuple(jobs.get("linux-web-android", ())), tuple(jobs.get("linux-web-cas-seed", ()))))


@functools.lru_cache(maxsize=32)
def _macos_seed_keys_errors(arm64: tuple[str, ...], seed: tuple[str, ...]) -> tuple[str, ...]:
    """Ensure macos-arm64 exports CAS/cstub keys and macos-cas-seed's fallback matches pion-env verbatim."""
    errors: list[str] = []
    outputs: set[str] = set()
    in_outputs = False
    for line in arm64:
        if line == "    outputs:":
            in_outputs = True
            continue
        if in_outputs:
            if line and not line.startswith("      "):
                break
            stripped = line.strip()
            if stripped and not stripped.startswith("#"):
                outputs.add(stripped)
    for key in ("cas_base", "cas_prefix", "cstub_key"):
        want = f"{key}: ${{{{ steps.pion-env.outputs.{key} }}}}"
        if want not in outputs:
            errors.append(f"ci.yml:macos-arm64 outputs must export `{want}`")

    env_step = _step_with_id(arm64, "pion-env")
    fb_step = _step_with_id(seed, "keys-fallback")
    if not fb_step:
        errors.append("ci.yml:macos-cas-seed must define `id: keys-fallback` to recompute keys when macos-arm64 was cancelled")
        return tuple(errors)
    if not env_step:
        errors.append("ci.yml:macos-arm64 has no `id: pion-env` step to compare with keys-fallback")
        return tuple(errors)

    def pick_lines(step: tuple[str, ...], section: str, prefix: str) -> list[str]:
        return [l.strip() for l in sub_block(step, section) if l.strip().startswith(prefix)]

    for section, prefix in (
        ("env", "CAS_HASH:"),
        ("env", "CSTUB_HASH:"),
        ("run", "PION_ID=$("),
        ("run", "CSTUB_PREFIX="),
        ("run", "CAS_PREFIX="),
        ("run", 'echo "cstub_key='),
        ("run", 'echo "cas_prefix='),
        ("run", 'echo "cas_base='),
    ):
        want = pick_lines(env_step, section, prefix)
        got = pick_lines(fb_step, section, prefix)
        if not want or got != want:
            errors.append(f"ci.yml:macos-cas-seed keys-fallback `{prefix}` differs from macos-arm64 pion-env")
    return tuple(errors)


def macos_seed_keys_errors(jobs: dict[str, list[str]] | dict[str, tuple[str, ...]]) -> list[str]:
    return list(_macos_seed_keys_errors(tuple(jobs.get("macos-arm64", ())), tuple(jobs.get("macos-cas-seed", ()))))


@functools.lru_cache(maxsize=512)
def _cas_restore_errors(job: str, lines: tuple[str, ...]) -> tuple[str, ...]:
    errors: list[str] = []
    for step in _steps_of(lines):
        if not any("cas_base }}" in line for line in step):
            continue
        keys = [line.strip() for line in step if "cas_base }}" in line]
        if not any("restore-keys:" in line for line in step):
            continue
        if (len(keys) < 3 or not keys[0].endswith("}-full-run")
                or not keys[1].endswith("}-full-run-") or not keys[2].endswith("}-full-")):
            errors.append(f"{job}: restore tested CAS before seed fallback")
    return tuple(errors)


@functools.lru_cache(maxsize=64)
def _preseed_errors_cached(
    ci_locks: tuple[str, ...],
    pre_locks: tuple[str, ...],
    ci_relevant: tuple[tuple[str, tuple[str, ...]], ...],
    pre_items: tuple[tuple[str, tuple[str, ...]], ...],
) -> tuple[str, ...]:
    errors: list[str] = []
    ci_jobs = dict(ci_relevant)
    pre_jobs = dict(pre_items)
    # A successful seed can accelerate the next test but must never suppress
    # that job's upload. Prefer a tested entry even if a newer seed exists.
    for job in ("linux-x86_64", "linux-web-android", "macos-arm64"):
        lines = ci_jobs.get(job, ())
        budget = "\n".join(_step_with_id(lines, "cas-save-budget"))
        save = "\n".join(_step_with_id(lines, "cas-save"))
        if "!startsWith(steps.cas-cache.outputs.cache-matched-key, format('{0}-full-run-', steps.pion-env.outputs.cas_base))" not in budget:
            errors.append(f"{job}: only tested CAS entries may suppress a full save")
        if "key: ${{ steps.pion-env.outputs.cas_base }}-full-run-${{ github.run_id }}-${{ github.run_attempt }}" not in save:
            errors.append(f"{job}: tested CAS key must use -full-run-")
    for job, jobs in (("linux-cas-seed", ci_jobs), ("preseed-cas-linux", pre_jobs)):
        seed = "\n".join(_step_with_id(jobs.get(job, ()), "seed"))
        if "exec bash scripts/ci-linux-seed.sh" not in seed or "JOB_START_EPOCH + 120" not in seed:
            errors.append(f"{job}: use the bounded Linux seed builder")
    if not ci_locks or ci_locks != pre_locks:
        errors.append(f"{PRESEED}: CAS_LOCKS differs from ci.yml's")
    errors += validate_errors("", pre_jobs)
    for job, (ci_job, prune) in PRESEED_JOBS.items():
        lines = pre_jobs.get(job)
        if lines is None:
            errors.append(f"{PRESEED}: no job {job}")
            continue
        ci_lines = ci_jobs.get(ci_job, ())
        if prune is None:
            # Stage 1: ci.yml's toolchain steps verbatim, from the prebuilt fetch through the pion-v7 save.
            span = step_span(ci_lines, "pion-prebuilt", "Save pion toolchain cache")
            if not span or step_span(lines, "pion-prebuilt", "Save pion toolchain cache") != span:
                errors.append(f"{PRESEED}:{job} toolchain steps (prebuilt fetch, tree/QBE keys and caches, bootstrap, "
                              f"saves) differ from ci.yml:{ci_job}'s")
            errors += toolchain_restore_errors(lines, ci_lines, f"{PRESEED}:{job}", "lookup-only: true")
            continue
        errors += toolchain_restore_errors(lines, ci_lines, f"{PRESEED}:{job}", "fail-on-cache-miss: true")
        env_step, ci_env_step = _step_with_id(lines, "pion-env"), _step_with_id(ci_lines, "pion-env")
        for key in ("env", "run"):
            got, want = sub_block(env_step, key), sub_block(ci_env_step, key)
            if not want or got != want:
                errors.append(f"{PRESEED}:{job} pion-env `{key}` differs from ci.yml:{ci_job}'s (CAS key inputs drifted)")
        if not any(l.strip().startswith(f'CAS_PREFIX="{prune}') for l in ci_lines):
            errors.append(f"{PRESEED}:{job} prunes {prune} but ci.yml:{ci_job} keys its CAS otherwise")
        if not any(l.strip().endswith(f'2 {prune}') and "ci-prune-caches.sh" in l for l in lines):
            errors.append(f"{PRESEED}:{job} must prune {prune}")
        if [l.strip() for l in sub_block(_step_with_id(lines, "cas-save"), "with")[1:]].count(PRESEED_SAVE_KEY) != 1:
            errors.append(f"{PRESEED}:{job} must save its CAS under <cas_base>-<kind>-seed-preseed-<run>-<attempt>")
    return tuple(errors)


def preseed_errors(workflows: dict[str, str]) -> list[str]:
    """preseed-pion.yml must seed exactly the keys ci.yml looks up, so a key change in one fails until the other follows.

    Compared: the CAS key step ("Configure pion toolchain env": its key inputs and script, byte for byte), the toolchain
    jobs' steps from the prebuilt fetch through the pion-v7 save (byte for byte), each job's pion-v7 restore (lookup-only
    in Stage 1, fail-on-cache-miss in Stage 2), the input validation, CAS_LOCKS, and the prune prefix. Its CAS saves
    keep -seed- in the key: ci.yml's jobs then also restore the native cstub cache, which a --no-run seed may lack.
    """
    text = workflows.get(PRESEED)
    if text is None:
        return [f"{PRESEED}: missing (it pre-seeds ci.yml's toolchain and CAS caches for a PION_SHA bump)"]
    ci_text = workflows.get("ci.yml", "")
    ci_items = _jobs_of(ci_text)
    pre_items = _jobs_of(text)
    ci_jobs = dict(ci_items)
    errors = list(_preseed_errors_cached(
        _cas_locks(ci_text),
        _cas_locks(text),
        tuple((j, ci_jobs.get(j, ())) for j in ("linux-x86_64", "linux-web-android", "macos-arm64", "linux-cas-seed")),
        pre_items,
    ))
    restore_errs: list[str] = []
    for items in (ci_items, pre_items):
        for job, lines in items:
            restore_errs.extend(_cas_restore_errors(job, lines))
    if not restore_errs:
        return errors
    # Re-insert right after the tested-CAS checks if present (rare failure path in self_test).
    insert_at = 0
    for i, e in enumerate(errors):
        if e.endswith("only tested CAS entries may suppress a full save") or e.endswith("tested CAS key must use -full-run-"):
            insert_at = i + 1
    return errors[:insert_at] + restore_errs + errors[insert_at:]


def macos_pkgs_self_test_errors(root: Path) -> list[str]:
    """Run scripts/ci-macos-pkgs.py --self-test once (kept out of workflow mutation loops)."""
    p = subprocess.run([sys.executable, str(root / "scripts" / "ci-macos-pkgs.py"), "--self-test"],
                       capture_output=True, text=True, cwd=root)
    if p.returncode != 0:
        detail = (p.stderr or p.stdout).strip()
        return [f"scripts/ci-macos-pkgs.py --self-test failed (rc={p.returncode}): {detail}"]
    return []


def warm_smoke_cas_self_test_errors(root: Path) -> list[str]:
    """Run scripts/ci-warm-smoke-cas.py --self-test once (kept out of workflow mutation loops)."""
    p = subprocess.run([sys.executable, str(root / "scripts" / "ci-warm-smoke-cas.py"), "--self-test"],
                       capture_output=True, text=True, cwd=root)
    if p.returncode != 0:
        detail = (p.stderr or p.stdout).strip()
        return [f"scripts/ci-warm-smoke-cas.py --self-test failed (rc={p.returncode}): {detail}"]
    return []


def linux_pkgs_self_test_errors(root: Path) -> list[str]:
    """Run scripts/ci-linux-pkgs.py --self-test once (kept out of workflow mutation loops)."""
    p = subprocess.run([sys.executable, str(root / "scripts" / "ci-linux-pkgs.py"), "--self-test"],
                       capture_output=True, text=True, cwd=root)
    if p.returncode != 0:
        detail = (p.stderr or p.stdout).strip()
        return [f"scripts/ci-linux-pkgs.py --self-test failed (rc={p.returncode}): {detail}"]
    return []


def check(workflows: dict[str, str], script: str, root: Path) -> tuple[list[str], dict[str, list[str]]]:
    where = placements(workflows, root)
    errors: list[str] = []
    ci_jobs = _jobs_map(workflows.get("ci.yml", ""))
    for gate in ("linux-gate", "main-gate"):
        if any(line.strip().startswith("sparse-checkout:") for line in ci_jobs.get(gate, [])):
            errors.append(f"ci.yml:{gate} needs a full checkout for repository self-tests")
    for check_name, at in where.items():
        want = EXPECTED_JOB.get(check_name)
        if isinstance(want, tuple):
            if len(at) != len(want):
                errors.append(
                    f"{check_name}: runs {len(at)} times, must run {len(want)} times"
                    + (f" ({'; '.join(at)})" if at else "")
                )
            elif sorted(at) != sorted(want):
                errors.append(f"{check_name}: runs in {sorted(at)}, must run in {sorted(want)}")
        else:
            if len(at) != 1:
                errors.append(
                    f"{check_name}: runs {len(at)} times, must run exactly once"
                    + (f" ({'; '.join(at)})" if at else "")
                )
            elif want is not None and at != [want]:
                errors.append(f"{check_name}: runs in {at}, must run in [{want!r}]")
    return (errors + script_gate_errors(script) + macos_pkgs_errors(workflows) + linux_pkgs_errors(workflows)
            + preseed_errors(workflows) + web_cache_errors(ci_jobs) + macos_seed_keys_errors(ci_jobs)), where


def load(root: Path) -> tuple[dict[str, str], str]:
    wfs = {p.name: p.read_text(encoding="utf-8") for p in sorted((root / ".github" / "workflows").glob("*.yml"))}
    return wfs, (root / CLI).read_text(encoding="utf-8")


def report(errors: list[str], where: dict[str, list[str]], tag: str = "FAIL") -> None:
    for check, at in where.items():
        print(f"  {check:<14} {'; '.join(at) if at else '(nowhere)'}")
    for e in errors:
        print(f"{tag}: {e}")


def self_test(workflows: dict[str, str], script: str, root: Path) -> list[str]:
    """Break the workflows the likely ways (each moved check dropped or run twice, the CLI split undone); each must fail."""
    problems = []
    cases = []
    only = [(wf, l) for wf, t in workflows.items() for l in t.splitlines() if CLI in l and "--only-web" in l]
    skip = [(wf, l) for wf, t in workflows.items() for l in t.splitlines() if CLI in l and "--skip-web" in l]
    if len(only) != 1 or len(skip) != 1:
        return [f"self-test: expected one `--only-web` and one `--skip-web` call, found {len(only)} and {len(skip)}"]
    wf, line = only[0]
    cases.append(("the `--only-web` call removed", {**workflows, wf: workflows[wf].replace(line + "\n", "", 1)}))
    wf, line = skip[0]
    cases.append(("neither side skipping (`--skip-web` dropped)",
                  {**workflows, wf: workflows[wf].replace(line, line.replace(" --skip-web", ""), 1)}))
    for moved, pat in COMMANDS.items():
        want = EXPECTED_JOB.get(moved)
        want_n = len(want) if isinstance(want, tuple) else 1
        hits = [(wf, l) for wf, t in workflows.items() for l in t.splitlines()
                if pat.search(l) and not l.lstrip().startswith("#")]
        if len(hits) != want_n:
            return problems + [f"self-test: expected {want_n} call(s) of {moved}, found {len(hits)}"]
        for i, (wf, line) in enumerate(hits):
            suffix = f" #{i + 1}" if want_n > 1 else ""
            cases.append((f"the {moved}{suffix} call removed", {**workflows, wf: workflows[wf].replace(line + "\n", "", 1)}))
            cases.append((f"the {moved}{suffix} call twice", {**workflows, wf: workflows[wf].replace(line + "\n", line + "\n" + line + "\n", 1)}))
            if wf == "win-shaders.yml" and want_n == 1:
                other = "win-shaders" if want == f"{wf}:win-host-tests" else "win-host-tests"
                marker = f"  {other}:\n"
                broken = workflows[wf].replace(line + "\n", "", 1).replace(marker, marker + line + "\n", 1)
                cases.append((f"{moved} misplaced in {other}", {**workflows, wf: broken}))
    ci_text = workflows.get("ci.yml", "")
    for gate in ("linux-gate", "main-gate"):
        marker = f"  {gate}:\n"
        before, sep, after = ci_text.partition(marker)
        broken = after.replace("          persist-credentials: false\n",
                               "          persist-credentials: false\n          sparse-checkout: scripts\n", 1)
        cases.append((f"{gate} sparse checkout", {**workflows, "ci.yml": before + sep + broken}))
    # Mutate each job independently even when the two shell blocks are identical.
    for job_name in ("macos-arm64", "macos-cas-seed"):
        start = ci_text.find(f"  {job_name}:\n")
        if start < 0:
            problems.append(f"self-test: missing {job_name} job")
            continue
        if job_name == "macos-cas-seed":
            broken = ci_text[:start] + ci_text[start:].replace('CC=clang "$PIONC" build', '"$PIONC" build', 1)
            cases.append((f"{job_name} guest compiler changed", {**workflows, "ci.yml": broken}))
            for jobs in ("2", "1 --pkg film", '1 "${REST_ARGS[@]}"'):
                broken = ci_text[:start] + ci_text[start:].replace(f"--no-run --jobs {jobs}", f"--jobs {jobs}", 1)
                cases.append((f"{job_name} --no-run --jobs {jobs} removed", {**workflows, "ci.yml": broken}))
        else:
            updater = 'UPDATER_PID=$!\n'
            broken = ci_text[:start] + ci_text[start:].replace(updater, updater + '            wait "$UPDATER_PID" || RC=$?\n', 1)
            cases.append(("macOS updater_cli awaited before the other slices", {**workflows, "ci.yml": broken}))
            broken = ci_text[:start] + ci_text[start:].replace('            wait "$UPDATER_PID" || RC=$?\n', "", 1)
            cases.append(("macOS updater_cli result dropped", {**workflows, "ci.yml": broken}))
            film = "timed_test film python3 scripts/invar test --jobs 2 --run-jobs 1 --pkg film"
            for branch, pos in (("exact", ci_text.find(film, start)), ("cold", ci_text.rfind(film, start))):
                broken = ci_text[:pos] + ci_text[pos:].replace(film, film.replace("--jobs 2", "--jobs 1"), 1)
                cases.append((f"macOS {branch}-CAS film serialized", {**workflows, "ci.yml": broken}))
                broken = ci_text[:pos] + ci_text[pos:].replace(" --run-jobs 1", "", 1)
                cases.append((f"macOS {branch}-CAS film tests in two processes", {**workflows, "ci.yml": broken}))
            broken = ci_text[:start] + ci_text[start:].replace('test --jobs 1 --run-jobs 2 "${STAGE1_ARGS[@]}"', 'test --no-run --jobs 1 "${STAGE1_ARGS[@]}"', 1)
            cases.append(("macos-arm64 exact-CAS branch --no-run reintroduced", {**workflows, "ci.yml": broken}))
            for part in ("stage1", "rest"):
                runs = f'test --jobs 1 --run-jobs 2 "${{{part.upper()}_ARGS[@]}}"'
                for branch, pos in (("exact", ci_text.find(runs, start)), ("cold", ci_text.rfind(runs, start))):
                    broken = ci_text[:pos] + ci_text[pos:].replace(" --run-jobs 2", "", 1)
                    cases.append((f"macOS {branch}-CAS {part} tests in one process", {**workflows, "ci.yml": broken}))
            broken = ci_text[:start] + ci_text[start:].replace("STAGE1_PID=$!", 'STAGE1_PID=$!\n              wait "$STAGE1_PID"', 1)
            cases.append(("macOS Stage 1 serialized in exact-CAS branch", {**workflows, "ci.yml": broken}))
            broken = ci_text[:start] + ci_text[start:].replace('ws-test-stage1.err" &', 'ws-test-stage1.err"', 1)
            cases.append(("macOS Stage 1 in foreground in exact-CAS branch", {**workflows, "ci.yml": broken}))
            broken = ci_text[:start] + ci_text[start:].replace(STAGE1_WARMUP, 'test --no-run --jobs 2 "${STAGE1_ARGS[@]}"', 1)
            cases.append(("macOS cold-CAS stage1-build warmup filter dropped", {**workflows, "ci.yml": broken}))
            broken = ci_text[:start] + ci_text[start:].replace(STAGE1_WARMUP, STAGE1_WARMUP.replace("--jobs 2", "--jobs 1"), 1)
            cases.append(("macOS cold-CAS stage1-build --jobs 2 downgraded", {**workflows, "ci.yml": broken}))
            else_pos = ci_text.find("            else\n", start)
            if else_pos >= 0:
                broken = ci_text[:else_pos] + ci_text[else_pos:].replace('ws-test-stage1.err" &\n              STAGE1_PID=$!', 'ws-test-stage1.err" &\n              STAGE1_PID=$!\n              wait "$STAGE1_PID"', 1)
                cases.append(("macOS cold-CAS stage1 serialized before film/rest", {**workflows, "ci.yml": broken}))
                broken = ci_text[:else_pos] + ci_text[else_pos:].replace('test --jobs 1 --run-jobs 2 "${REST_ARGS[@]}"', 'test --jobs 2 "${REST_ARGS[@]}"', 1)
                cases.append(("macOS cold-CAS rest --jobs 1 changed", {**workflows, "ci.yml": broken}))
        broken = ci_text[:start] + ci_text[start:].replace("--pkg film", "", 1)
        cases.append((f"{job_name} film removed", {**workflows, "ci.yml": broken}))
        for stage in ("stage1", "rest"):
            for flag in (f"--{stage}", f"--exclude-for-{stage}"):
                call = f"scripts/ci-macos-pkgs.py {flag}"
                broken = ci_text[:start] + ci_text[start:].replace(call, "", 1)
                cases.append((f"{job_name} {flag} removed", {**workflows, "ci.yml": broken}))
            arg = f"{stage.upper()}_ARGS+=(--exclude"
            broken = ci_text[:start] + ci_text[start:].replace(arg, f"{stage.upper()}_ARGS+=(--pkg", 1)
            cases.append((f"{job_name} {stage} using --pkg", {**workflows, "ci.yml": broken}))
    verify_lines = [l for l in ci_text.splitlines() if "scripts/ci-macos-pkgs.py --verify-json" in l and not l.lstrip().startswith("#")]
    linux_marker = "  linux-x86_64:\n"
    if len(verify_lines) == 1 and linux_marker in ci_text:
        for part in ("stage1", "film", "rest", "updater"):
            missing = verify_lines[0].replace(f' "$CI_JSON_DIR/ws_test_{part}.json"', "")
            broken = ci_text.replace(verify_lines[0], missing, 1)
            cases.append((f"macOS {part} JSON unchecked", {**workflows, "ci.yml": broken}))
        moved_verify = ci_text.replace(verify_lines[0] + "\n", "", 1).replace(
            linux_marker, linux_marker + "    # injected\n" + verify_lines[0] + "\n", 1
        )
        cases.append(("ws-test-macos-verify misplaced in linux-x86_64", {**workflows, "ci.yml": moved_verify}))
    else:
        problems.append("self-test: could not construct EXPECTED_JOB misplacement case for ws-test-macos-verify")

    linux_verify_lines = [l for l in ci_text.splitlines() if "scripts/ci-linux-pkgs.py --verify-json" in l and not l.lstrip().startswith("#")]
    linux_start = ci_text.find(linux_marker)
    if len(linux_verify_lines) == 1 and linux_start >= 0:
        for part in ("pure", "stage1", "rest"):
            missing = linux_verify_lines[0].replace(f' "$CI_JSON_DIR/ws_test_{part}.json"', "")
            broken = ci_text.replace(linux_verify_lines[0], missing, 1)
            cases.append((f"Linux {part} JSON unchecked", {**workflows, "ci.yml": broken}))
        for stage in ("pure", "stage1", "rest"):
            call = f"scripts/ci-linux-pkgs.py --exclude-for-{stage}"
            broken = ci_text[:linux_start] + ci_text[linux_start:].replace(call, "", 1)
            cases.append((f"linux-x86_64 --exclude-for-{stage} removed", {**workflows, "ci.yml": broken}))
        for name, old, new in [
            ("apt wait before pure", "PURE_ARGS=()", 'while [ ! -f "${{ runner.temp }}/apt.rc" ]; do\n            :\n          done\n          PURE_ARGS=()'),
            ("stage1 lane foreground", ") &\n              STAGE1_PID=$!", ")\n              STAGE1_PID=$!"),
            ("pure uses rest exclusions", 'done <<< "$PURE_EXCL"', 'done <<< "$REST_EXCL"'),
            ("rest exclusions assigned to pure", 'REST_EXCL="$(python3', 'PURE_EXCL="$(python3'),
            ("pure deprioritized", "PION_NO_FAST_LD=1 python3", "PION_NO_FAST_LD=1 nice -n 5 python3"),
            ("CAS_EXACT_HIT env removed", "CAS_EXACT_HIT:", "CAS_DISABLED:"),
            ("cross-tree full CAS treated as exact", LINUX_EXACT_CAS,
             "CAS_EXACT_HIT: ${{ contains(steps.cas-cache.outputs.cache-matched-key, '-full-') }}"),
            ("partial CAS treated as exact", LINUX_EXACT_CAS, LINUX_EXACT_CAS.replace("-full-", "-partial-")),
            ("release CAS signal dropped", "INVAR_MT_RELEASE_CAS_FILE=", "UNUSED="),
            ("release CAS wait dropped", 'while [ ! -f "$CI_JSON_DIR/release_cas.ready" ]', 'while false'),
            ("warmup condition inverted", 'if [ "${CAS_EXACT_HIT:-}" != "true" ]; then', "if false; then"),
            ("pure wait reintroduced", "BUILD_T0=$SECONDS", 'while [ ! -f "$CI_JSON_DIR/ws_test_pure.ready" ]; do sleep 0.1; done\n                BUILD_T0=$SECONDS'),
            ("stage1 build warmup filter dropped", LINUX_WARMUP, "test --no-run --jobs 2 --pkg lg_shots"),
            ("stage1 build --jobs 2 dropped", LINUX_WARMUP, LINUX_WARMUP.replace(" --jobs 2", "")),
            ("stage1 build warms only ui", LINUX_WARMUP, LINUX_WARMUP.replace("lg_shots", "ui")),
            ("CAS released early", "BUILD_T0=$SECONDS", 'touch "$CI_JSON_DIR/native_cas.ready"\n                BUILD_T0=$SECONDS'),
            ("stage1 lane serialized", "STAGE1_PID=$!", 'STAGE1_PID=$!\n              wait "$STAGE1_PID"'),
            ("default build cap removed", "export PION_JOBS=2", "export PION_JOBS=4"),
            ("CAS_RESTORED missing outcome check", LINUX_CAS_RESTORED,
             "CAS_RESTORED: ${{ steps.cas-cache.outputs.cache-matched-key != '' }}"),
            ("CAS_RESTORED missing non-empty key check", LINUX_CAS_RESTORED,
             "CAS_RESTORED: ${{ steps.cas-cache.outcome == 'success' }}"),
            ("CAS_FULL_RESTORED loosened to partial", LINUX_CAS_FULL_RESTORED,
             LINUX_CAS_FULL_RESTORED.replace("-full-", "-partial-")),
            ("CAS_FULL_RESTORED missing full marker", LINUX_CAS_FULL_RESTORED,
             LINUX_CAS_FULL_RESTORED.replace("-full-", "-")),
            ("CAS_HAS_TESTRES probe drops CAS_RESTORED", LINUX_TESTRES_PROBE,
             LINUX_TESTRES_PROBE.replace('[ "${CAS_RESTORED:-}" = "true" ] && ', "")),
            ("CAS_HAS_TESTRES probe drops -type f", LINUX_TESTRES_PROBE,
             LINUX_TESTRES_PROBE.replace(" -type f", "")),
            ("pure test cache guard drops GITHUB_REF", LINUX_TEST_CACHE_GUARD,
             'if [ "${CAS_RESTORED:-}" != "true" ] || { [ "${CAS_HAS_TESTRES:-}" != "true" ] && [ "${CAS_FULL_RESTORED:-}" != "true" ]; }; then'),
            ("pure test cache guard drops CAS_HAS_TESTRES", LINUX_TEST_CACHE_GUARD,
             'if [ "${CAS_RESTORED:-}" != "true" ] || [ "${CAS_FULL_RESTORED:-}" != "true" ] || [ "${GITHUB_REF:-}" != "refs/heads/main" ]; then'),
            ("pure result lookup unconditional", "export PION_NO_TEST_CACHE=1", "export PION_NO_TEST_CACHE=0"),
            ("pure result lookup suppressed", LINUX_TEST_CACHE_GUARD, "if true; then"),
            ("pure result lookup inverted", LINUX_TEST_CACHE_GUARD,
             LINUX_TEST_CACHE_GUARD.replace('[ "${CAS_RESTORED:-}" != "true" ]', '[ "${CAS_RESTORED:-}" = "true" ]')),
            ("stage1 --run-jobs 4 dropped", 'test --jobs 2 --run-jobs 4 "${STAGE1_ARGS[@]}"', 'test --jobs 2 "${STAGE1_ARGS[@]}"'),
            ("stage1 --jobs 2 dropped", 'test --jobs 2 --run-jobs 4 "${STAGE1_ARGS[@]}"', 'test "${STAGE1_ARGS[@]}"'),
            ("rest --jobs 2 dropped", 'test --jobs 2 "${REST_ARGS[@]}"', 'test "${REST_ARGS[@]}"'),
            ("rest back to one worker", 'test --jobs 2 "${REST_ARGS[@]}"', 'test --jobs 1 "${REST_ARGS[@]}"'),
            ("stage1 failure ignored", 'wait "$STAGE1_PID" || RC=$?', 'wait "$STAGE1_PID" || true'),
            ("rest failure ignored", 'wait "$REST_PID" || RC=$?', 'wait "$REST_PID" || true'),
        ]:
            broken = ci_text[:linux_start] + ci_text[linux_start:].replace(old, new, 1)
            cases.append((f"linux-x86_64 {name}", {**workflows, "ci.yml": broken}))
        probe_block = (
            "          CAS_HAS_TESTRES=false\n"
            f"          {LINUX_TESTRES_PROBE}\n"
            "            CAS_HAS_TESTRES=true\n"
            "          fi\n"
        )
        guard_line = f"            {LINUX_TEST_CACHE_GUARD}\n"
        linux_tail = ci_text[linux_start:]
        if linux_tail.count(probe_block) == 1 and linux_tail.count(guard_line) == 1:
            moved = linux_tail.replace(probe_block, "", 1).replace(
                guard_line,
                probe_block.replace("          ", "            ") + guard_line,
                1,
            )
            cases.append(("linux-x86_64 CAS_HAS_TESTRES probe moved after ws-test-pure",
                          {**workflows, "ci.yml": ci_text[:linux_start] + moved}))
        else:
            problems.append("self-test: could not construct CAS_HAS_TESTRES move negative case")
    else:
        problems.append("self-test: could not construct linux-x86_64 negative cases")

    misplace_specs = [
        ("damage-parity-release", "test --release packages/damage/parity", "  macos-arm64:\n", "macos-arm64"),
        ("mt-stress-macos", "INVAR_MT_SKIP_RELEASE=1", "  macos-arm64:\n", "macos-arm64"),
        ("jsx-build-macos", " examples/jsx_app", "  macos-arm64:\n", "macos-arm64"),
        ("embed-host-macos", "examples/embed_host/run_smoke.sh", "  macos-arm64:\n", "macos-arm64"),
        ("cli-macos-native", "scripts/test-invar-cli.sh --only-macos-native", "  macos-arm64:\n", "macos-arm64"),
        ("android-static", "scripts/check-android-host.sh", "  linux-web-android:\n", "linux-web-android"),
        ("reactive-audit", "scripts/test-reactive-audit.sh", "  linux-static-js-java:\n", "linux-static-js-java"),
        ("web-fail-stop", "scripts/test-web-fail-stop.mjs", "  linux-static-js-java:\n", "linux-static-js-java"),
        ("linux-host", 'bash scripts/check-linux-host.sh "$', linux_marker, "linux-x86_64"),
        ("apple-native", 'bash scripts/check-ios-host.sh "$', "  macos-arm64:\n", "macos-arm64"),
        ("web-shaders", "node scripts/check-web-shaders.mjs &", "  linux-web-android:\n", "linux-web-android"),
    ]
    for check_name, needle, target_marker, target_job in misplace_specs:
        match_lines = [l for l in ci_text.splitlines() if needle in l and not l.lstrip().startswith("#")]
        if len(match_lines) == 1 and target_marker in ci_text:
            moved_ci = ci_text.replace(match_lines[0] + "\n", "", 1).replace(
                target_marker, target_marker + "    # injected\n" + match_lines[0] + "\n", 1
            )
            cases.append((f"{check_name} misplaced in {target_job}", {**workflows, "ci.yml": moved_ci}))
        else:
            problems.append(f"self-test: could not construct EXPECTED_JOB misplacement case for {check_name}")

    pre_text = workflows.get(PRESEED, "")
    linux_start = ci_text.find(linux_marker)
    web_start = ci_text.find("  linux-web-android:\n")
    mac_start = ci_text.find("  macos-arm64:\n")
    lock_line = next((l for l in ci_text.splitlines() if l.startswith("  CAS_LOCKS:")), "")
    if pre_text and min(linux_start, web_start, mac_start) >= 0 and lock_line:
        pre_cases = [
            ("seed blocks upgrade", "ci.yml", linux_start,
             "!startsWith(steps.cas-cache.outputs.cache-matched-key, format('{0}-full-run-'",
             "!startsWith(steps.cas-cache.outputs.cache-matched-key, format('{0}-full-'"),
            ("seed before tested CAS", "ci.yml", linux_start,
             "cas_base }}-full-run-\n", "cas_base }}-full-seed-\n"),
            ("incomplete seed builder", "ci.yml", linux_start,
             "exec bash scripts/ci-linux-seed.sh", "exec python3 scripts/invar test --no-run --jobs 4"),
            ("ci.yml linux-x86_64 CAS_HASH input added", "ci.yml", linux_start,
             "'examples/**/*.pion') }}", "'examples/**/*.pion', 'web/**/*.js') }}"),
            ("ci.yml linux-web-android CAS prefix bumped", "ci.yml", web_start,
             'CAS_PREFIX="pion-cas-v6-linux-web-', 'CAS_PREFIX="pion-cas-v7-linux-web-'),
            ("ci.yml macos-arm64 PION_ID inputs changed", "ci.yml", mac_start,
             '${WASM_RT:+"$WASM_RT"} | awk', '${WASM_RT:+"$WASM_RT"} .pion/std/VERSION | awk'),
            ("ci.yml CAS_LOCKS changed", "ci.yml", 0, lock_line, lock_line + ",extra/pion.lock"),
            ("preseed macOS CAS prefix changed", PRESEED, 0,
             'CAS_PREFIX="pion-cas-v6-macos-arm64-', 'CAS_PREFIX="pion-cas-v6-macos-'),
            ("preseed Linux web CAS_HASH dropped website", PRESEED, 0, ", 'website/**/*.pion') }}", ") }}"),
            ("preseed CAS save without -seed-", PRESEED, 0, "outputs.kind }}-seed-preseed-", "outputs.kind }}-preseed-"),
            ("preseed prune prefix changed", PRESEED, 0, "2 pion-cas-v6-linux-x86_64-", "2 pion-cas-v6-linux-"),
            ("preseed toolchain path dropped", PRESEED, 0, "            .pion/runtime/pion_wasm_rt_web.mjs\n", ""),
            ("preseed input validation dropped", PRESEED, 0, "      - name: Validate inputs\n", "      - name: Check inputs\n"),
            ("preseed Linux tree key version changed", PRESEED, 0,
             "pion_tree_key=pion-tree-v3-linux-x86_64-", "pion_tree_key=pion-tree-v4-linux-x86_64-"),
            ("preseed Linux prebuilt platform wrong", PRESEED, 0,
             "ci-fetch-pion-prebuilt.sh linux-x86_64", "ci-fetch-pion-prebuilt.sh darwin-arm64"),
            ("preseed macOS prebuilt platform wrong", PRESEED, 0,
             "ci-fetch-pion-prebuilt.sh darwin-arm64", "ci-fetch-pion-prebuilt.sh linux-x86_64"),
            ("preseed toolchain lookup made a full restore", PRESEED, 0, "          lookup-only: true\n", ""),
            ("preseed Stage 2 toolchain restore may miss", PRESEED, 0, "          fail-on-cache-miss: true\n", ""),
            ("preseed Stage 2 macOS toolchain key changed", PRESEED, 0,
             "key: pion-v7-macos-arm64-${{ env.PION_SHA }}\n          fail-on-cache-miss",
             "key: pion-v7-macos-${{ env.PION_SHA }}\n          fail-on-cache-miss"),
            ("preseed pion_sha regex loosened", PRESEED, 0, "=~ ^[0-9a-f]{40}$ ]]", "=~ ^[0-9a-fA-F]{7,40}$ ]]"),
            ("preseed main-only check dropped", PRESEED, 0,
             'if [ "$GITHUB_REF" != refs/heads/main ]; then', "if false; then"),
            ("preseed PION_SHA_INPUT bound to another value", PRESEED, 0,
             "PION_SHA_INPUT: ${{ inputs.pion_sha }}", "PION_SHA_INPUT: ${{ github.sha }}", 3),
            ("preseed Stage 2 validation replaced", PRESEED, 0, "run: *validate-inputs", "run: echo ok", -1),
            ("preseed validation allowed to fail", PRESEED, 0, "      - name: Validate inputs\n",
             "      - name: Validate inputs\n        continue-on-error: true\n", 2),
        ]
        for name, wf, start, old, new, *nth in pre_cases:
            src = workflows[wf]
            at = [m.start() + start for m in re.finditer(re.escape(old), src[start:])]
            if not at or len(at) < abs(nth[0] if nth else 1):
                problems.append(f"self-test: could not construct case {name!r}")
                continue
            i = at[(nth[0] - 1 if nth[0] > 0 else nth[0]) if nth else 0]
            cases.append((name, {**workflows, wf: src[:i] + new + src[i + len(old):]}))
        # The Linux toolchain job's final pion-v7 save step removed.
        save = re.search(r"      - name: Save pion toolchain cache\n(?:(?!\n\n).)*\n\n", pre_text, re.S)
        if save:
            cases.append(("preseed Linux pion-v7 save removed",
                          {**workflows, PRESEED: pre_text[:save.start()] + pre_text[save.end():]}))
        else:
            problems.append("self-test: could not construct case 'preseed Linux pion-v7 save removed'")
        # A toolchain key bump in ci.yml (every pion-v7-linux-x86_64 key at once).
        cases.append(("ci.yml Linux toolchain key bumped",
                      {**workflows, "ci.yml": ci_text.replace("pion-v7-linux-x86_64-", "pion-v8-linux-x86_64-")}))
        cases.append((f"{PRESEED} removed", {k: v for k, v in workflows.items() if k != PRESEED}))
    else:
        problems.append(f"self-test: could not construct {PRESEED} drift cases")

    if web_start >= 0:
        web_cases = [
            ("late save", '"$ELAPSED" -le 100', '"$ELAPSED" -le 101'),
            ("lost boundary", '"$ELAPSED" -le 100', '"$ELAPSED" -lt 100'),
            ("allow over budget", 'echo "allow=false"', 'echo "allow=true"'),
            ("budget outside main", "github.ref == 'refs/heads/main' && !startsWith", "!startsWith"),
            ("save outside main", "github.ref == 'refs/heads/main' && steps.cas-save-budget.outputs.allow",
             "steps.cas-save-budget.outputs.allow"),
            ("ignored budget", "steps.cas-save-budget.outputs.allow == 'true'", "true"),
            ("lost debt", "steps.cas-save.outcome != 'success'", "steps.cas-save.outcome == 'success'"),
            ("missing dependency", "needs: linux-web-android", "needs: linux-x86_64"),
            ("ignored debt", "needs.linux-web-android.outputs.cas_owed", "false"),
            ("seed outside main", "always() && github.ref == 'refs/heads/main' && (needs.linux-web-android",
             "always() && (needs.linux-web-android"),
            ("late prune", "JOB_START_EPOCH + 131", "JOB_START_EPOCH + 174"),
        ]
        for name, old, new in web_cases:
            broken = ci_text[:web_start] + ci_text[web_start:].replace(old, new, 1)
            cases.append((f"Web CAS {name}", {**workflows, "ci.yml": broken}))

    seed_start = ci_text.find("  macos-cas-seed:\n")
    if mac_start >= 0 and seed_start > mac_start:
        for key in ("cas_base", "cas_prefix", "cstub_key"):
            line = f"      {key}: ${{{{ steps.pion-env.outputs.{key} }}}}\n"
            if line in ci_text[mac_start:seed_start]:
                broken = ci_text[:mac_start] + ci_text[mac_start:seed_start].replace(line, "", 1) + ci_text[seed_start:]
                cases.append((f"macos-arm64 outputs dropped {key}", {**workflows, "ci.yml": broken}))
            else:
                problems.append(f"self-test: could not construct macos-arm64 output drop case for {key}")
        fb_cases = [
            ("CAS_HASH drifted", "'examples/**/*.pion') }}", "'examples/**/*.pion', 'web/**/*.js') }}"),
            ("CSTUB_HASH drifted", "bench_hair/**') }}", "bench_hair/**', 'web/**/*.js') }}"),
            ("PION_ID drifted", '${WASM_RT:+"$WASM_RT"} | awk', '${WASM_RT:+"$WASM_RT"} .pion/std/VERSION | awk'),
            ("CSTUB_PREFIX drifted", 'CSTUB_PREFIX="pion-cstub-v1-macos-arm64-', 'CSTUB_PREFIX="pion-cstub-v2-macos-arm64-'),
            ("CAS_PREFIX drifted", 'CAS_PREFIX="pion-cas-v6-macos-arm64-', 'CAS_PREFIX="pion-cas-v7-macos-arm64-'),
            ("keys-fallback step removed", "        id: keys-fallback\n", "        id: keys-other\n"),
        ]
        for name, old, new in fb_cases:
            if old in ci_text[seed_start:linux_start]:
                broken = ci_text[:seed_start] + ci_text[seed_start:linux_start].replace(old, new, 1) + ci_text[linux_start:]
                cases.append((f"macos-cas-seed {name}", {**workflows, "ci.yml": broken}))
            else:
                problems.append(f"self-test: could not construct macos-cas-seed case {name!r}")
    else:
        problems.append("self-test: could not locate macos-arm64/macos-cas-seed for key drift cases")

    for name, broken in cases:
        errors, where = check(broken, script, root)
        print(f"self-test, {name} (must fail):")
        report(errors, where, tag="  caught")
        if not errors:
            problems.append(f"self-test: {name} passed the check")
    return problems


def main() -> int:
    workflows, script = load(ROOT)
    errors, where = check(workflows, script, ROOT)
    errors += macos_pkgs_self_test_errors(ROOT)
    errors += warm_smoke_cas_self_test_errors(ROOT)
    errors += linux_pkgs_self_test_errors(ROOT)
    print("Where each moved check runs:")
    report(errors, where)
    if "--self-test" in sys.argv[1:]:
        errors += self_test(workflows, script, ROOT)
    if errors:
        return 1
    print("OK: every moved check runs in exactly one job")
    return 0


if __name__ == "__main__":
    sys.exit(main())
