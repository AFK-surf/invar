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


def check(workflows: dict[str, str], script: str, root: Path) -> tuple[list[str], dict[str, list[str]]]:
    where = placements(workflows, root)
    errors = [f"{check}: runs {len(at)} times, must run exactly once" + (f" ({'; '.join(at)})" if at else "")
              for check, at in where.items() if len(at) != 1]
    return errors + script_gate_errors(script), where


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
        hits = [(wf, l) for wf, t in workflows.items() for l in t.splitlines()
                if pat.search(l) and not l.lstrip().startswith("#")]
        if len(hits) != 1:
            return problems + [f"self-test: expected one call of {moved}, found {len(hits)}"]
        wf, line = hits[0]
        cases.append((f"the {moved} call removed", {**workflows, wf: workflows[wf].replace(line + "\n", "", 1)}))
        cases.append((f"the {moved} call twice", {**workflows, wf: workflows[wf].replace(line + "\n", line + "\n" + line + "\n", 1)}))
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
