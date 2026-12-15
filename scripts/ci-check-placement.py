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

  python3 scripts/ci-check-placement.py              # check the repository
  python3 scripts/ci-check-placement.py --self-test  # also break the workflows two ways and require a failure
"""

from __future__ import annotations

import re
import shlex
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CLI = "scripts/test-invar-cli.sh"
# check -> pattern of the command that runs it
COMMANDS = {
    "web-check": re.compile(r"scripts/invar web check\b"),
    "site-e2e": re.compile(r"website/run_e2e\.sh\b"),
    "reactive-audit": re.compile(r"scripts/test-reactive-audit\.sh\b"),
    "web-fail-stop": re.compile(r"scripts/test-web-fail-stop\.mjs\b"),
    "web-shaders": re.compile(r"scripts/check-web-shaders\.mjs\b"),
    "android-static": re.compile(r"scripts/check-android-host\.sh\b"),
    # linux-x86_64's workspace unit tests: two stages (scripts/ci-linux-pkgs.py) and the check of their union.
    "ws-test-linux-stage1": re.compile(r"scripts/ci-linux-pkgs\.py --stage1\b"),
    "ws-test-linux-stage2": re.compile(r"scripts/ci-linux-pkgs\.py --rest\b"),
    "ws-test-linux-verify": re.compile(r"scripts/ci-linux-pkgs\.py --verify-json\b"),
    "ws-test-linux-run-stage1": re.compile(r'scripts/invar test "\$\{STAGE1_ARGS\[@\]\}" --json\b'),
    "ws-test-linux-run-stage2": re.compile(r'scripts/invar test "\$\{REST_ARGS\[@\]\}" --json\b'),
    "ws-test-full-json": re.compile(r"scripts/test-invar-cli\.sh --only-ws-test-json\b"),
    "ws-test-macos-verify": re.compile(r"scripts/ci-macos-pkgs\.py --verify-json\b"),
}
EXPECTED_JOB: dict[str, str | tuple[str, ...]] = {
    "web-check": "ci.yml:linux-web-android",
    "site-e2e": "ci.yml:linux-web-android",
    "reactive-audit": "ci.yml:linux-web-android",
    "web-fail-stop": "ci.yml:linux-web-android",
    "web-shaders": ("ci.yml:linux-static-js-java", "ci.yml:macos-arm64"),
    "android-static": "ci.yml:linux-static-js-java",
    "ws-test-linux-stage1": "ci.yml:linux-x86_64",
    "ws-test-linux-stage2": "ci.yml:linux-x86_64",
    "ws-test-linux-verify": "ci.yml:linux-x86_64",
    "ws-test-linux-run-stage1": "ci.yml:linux-x86_64",
    "ws-test-linux-run-stage2": "ci.yml:linux-x86_64",
    "ws-test-full-json": "ci.yml:linux-x86_64",
    "ws-test-macos-verify": "ci.yml:macos-arm64",
}
CLI_WEB_STEPS = ["7", "8", "8b", "8c"]
JOB_RE = re.compile(r"^  ([A-Za-z0-9_-]+):\s*$")
CLI_CALL_RE = re.compile(re.escape(CLI) + r"([^\n]*)")


def jobs_of(text: str) -> dict[str, list[str]]:
    """Job id -> its lines, comment lines left out (top-level `jobs:` map, two-space job keys)."""
    jobs: dict[str, list[str]] = {}
    in_jobs = False
    cur = None
    for line in text.splitlines():
        if not line.strip():
            continue
        if not line.startswith(" "):
            in_jobs = line.rstrip() == "jobs:"
            cur = None
            continue
        if not in_jobs:
            continue
        m = JOB_RE.match(line)
        if m:
            cur = m.group(1)
            jobs[cur] = []
            continue
        if cur is not None and not line.lstrip().startswith("#"):
            jobs[cur].append(line)
    return jobs


def cli_args(rest: str) -> list[str]:
    """The arguments after scripts/test-invar-cli.sh on its line, up to a redirect or the end of the command."""
    rest = re.split(r"\s(?:>|2>|&>|\|\||&&|\||;)|\)\s*>|\\$", rest)[0]
    return shlex.split(rest)


def plan(args: list[str], root: Path) -> list[str]:
    p = subprocess.run(["bash", str(root / CLI), *args, "--plan"], capture_output=True, text=True, cwd=root)
    if p.returncode != 0:
        raise SystemExit(f"FAIL: `{CLI} {' '.join(args)} --plan` exited {p.returncode}: {p.stderr.strip()}")
    return p.stdout.split()


def placements(workflows: dict[str, str], root: Path) -> dict[str, list[str]]:
    """Check (web-check, site-e2e, cli-7, ...) -> the `workflow:job` of each place it runs (one per run)."""
    where: dict[str, list[str]] = {k: [] for k in COMMANDS}
    for s in CLI_WEB_STEPS:
        where[f"cli-{s}"] = []
    for wf, text in sorted(workflows.items()):
        for job, lines in jobs_of(text).items():
            at = f"{wf}:{job}"
            for line in lines:
                for check, pat in COMMANDS.items():
                    if pat.search(line):
                        where[check].append(at)
                m = CLI_CALL_RE.search(line)
                if not m:
                    continue
                args = cli_args(m.group(1))
                if args[:1] == ["--only-ws-test-json"]:
                    continue  # validates a saved JSON, runs no step
                steps = plan(args, root)
                for s in CLI_WEB_STEPS:
                    if s in steps:
                        where[f"cli-{s}"].append(f"{at} (" + " ".join([CLI, *args]) + ")")
    return where


def script_gate_errors(script: str) -> list[str]:
    """The web steps' headers must sit in the `cli_runs web` block of the CLI suite, and no other step's."""
    lines = script.splitlines()
    try:
        start = lines.index("if cli_runs web; then")
    except ValueError:
        return [f"{CLI}: no `if cli_runs web; then` block"]
    end = next((i for i in range(start + 1, len(lines)) if lines[i].startswith("if cli_runs ") or lines[i] == "CLI_PAR_FAIL=0"),
               len(lines))
    head = re.compile(r'echo "=== ([0-9]+[a-z]?)\. ')
    errors = []
    for i, line in enumerate(lines):
        m = head.search(line)
        if not m:
            continue
        inside = start < i < end
        if m.group(1) in CLI_WEB_STEPS and not inside:
            errors.append(f"{CLI}:{i + 1}: web step {m.group(1)} is outside the `cli_runs web` block")
        if m.group(1) not in CLI_WEB_STEPS and inside:
            errors.append(f"{CLI}:{i + 1}: step {m.group(1)} is inside the `cli_runs web` block")
    found = {head.search(l).group(1) for l in lines[start:end] if head.search(l)}
    for s in CLI_WEB_STEPS:
        if s not in found:
            errors.append(f"{CLI}: web step {s} has no header in the `cli_runs web` block")
    return errors


def macos_pkgs_errors(workflows: dict[str, str]) -> list[str]:
    """Ensure macos-arm64 and macos-cas-seed invoke scripts/ci-macos-pkgs.py (--stage1 and --rest)."""
    errors: list[str] = []
    ci_jobs = jobs_of(workflows.get("ci.yml", ""))
    for job_name in ("macos-arm64", "macos-cas-seed"):
        job_text = "\n".join(ci_jobs.get(job_name, []))
        if not re.search(r"scripts/ci-macos-pkgs\.py --stage1\b", job_text):
            errors.append(f"ci.yml:{job_name} does not invoke `scripts/ci-macos-pkgs.py --stage1`")
        if not re.search(r"scripts/ci-macos-pkgs\.py --rest\b", job_text):
            errors.append(f"ci.yml:{job_name} does not invoke `scripts/ci-macos-pkgs.py --rest`")
    return errors


def macos_pkgs_self_test_errors(root: Path) -> list[str]:
    """Run scripts/ci-macos-pkgs.py --self-test once (kept out of workflow mutation loops)."""
    p = subprocess.run([sys.executable, str(root / "scripts" / "ci-macos-pkgs.py"), "--self-test"],
                       capture_output=True, text=True, cwd=root)
    if p.returncode != 0:
        detail = (p.stderr or p.stdout).strip()
        return [f"scripts/ci-macos-pkgs.py --self-test failed (rc={p.returncode}): {detail}"]
    return []


def check(workflows: dict[str, str], script: str, root: Path) -> tuple[list[str], dict[str, list[str]]]:
    where = placements(workflows, root)
    errors: list[str] = []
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
    return errors + script_gate_errors(script) + macos_pkgs_errors(workflows), where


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
    ci_text = workflows.get("ci.yml", "")
    # Negative mutations for --stage1 / --rest in macos-arm64 and macos-cas-seed, plus EXPECTED_JOB mismatch.
    stage1_lines = [l for l in ci_text.splitlines() if "scripts/ci-macos-pkgs.py --stage1" in l and not l.lstrip().startswith("#")]
    rest_lines = [l for l in ci_text.splitlines() if "scripts/ci-macos-pkgs.py --rest" in l and not l.lstrip().startswith("#")]
    if len(stage1_lines) >= 2:
        cases.append(("macos-arm64 `--stage1` removed", {**workflows, "ci.yml": ci_text.replace(stage1_lines[0] + "\n", "", 1)}))
        # Remove the second occurrence (macos-cas-seed).
        idx = ci_text.find(stage1_lines[0])
        idx2 = ci_text.find(stage1_lines[1], idx + len(stage1_lines[0]))
        if idx2 != -1:
            broken_seed_s1 = ci_text[:idx2] + ci_text[idx2 + len(stage1_lines[1]) + 1:]
            cases.append(("macos-cas-seed `--stage1` removed", {**workflows, "ci.yml": broken_seed_s1}))
    else:
        problems.append(f"self-test: expected >=2 `--stage1` calls in ci.yml, found {len(stage1_lines)}")
    if len(rest_lines) >= 2:
        cases.append(("macos-arm64 `--rest` removed", {**workflows, "ci.yml": ci_text.replace(rest_lines[0] + "\n", "", 1)}))
        idx = ci_text.find(rest_lines[0])
        idx2 = ci_text.find(rest_lines[1], idx + len(rest_lines[0]))
        if idx2 != -1:
            broken_seed_r = ci_text[:idx2] + ci_text[idx2 + len(rest_lines[1]) + 1:]
            cases.append(("macos-cas-seed `--rest` removed", {**workflows, "ci.yml": broken_seed_r}))
    else:
        problems.append(f"self-test: expected >=2 `--rest` calls in ci.yml, found {len(rest_lines)}")
    verify_lines = [l for l in ci_text.splitlines() if "scripts/ci-macos-pkgs.py --verify-json" in l and not l.lstrip().startswith("#")]
    linux_marker = "  linux-x86_64:\n"
    if len(verify_lines) == 1 and linux_marker in ci_text:
        moved_verify = ci_text.replace(verify_lines[0] + "\n", "", 1).replace(
            linux_marker, linux_marker + "    # injected\n" + verify_lines[0] + "\n", 1
        )
        cases.append(("ws-test-macos-verify misplaced in linux-x86_64", {**workflows, "ci.yml": moved_verify}))
    else:
        problems.append("self-test: could not construct EXPECTED_JOB misplacement case for ws-test-macos-verify")

    misplace_specs = [
        ("android-static", "scripts/check-android-host.sh", "  linux-web-android:\n", "linux-web-android"),
        ("reactive-audit", "scripts/test-reactive-audit.sh", "  linux-static-js-java:\n", "linux-static-js-java"),
        ("web-fail-stop", "scripts/test-web-fail-stop.mjs", "  linux-static-js-java:\n", "linux-static-js-java"),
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
