#!/usr/bin/env python3
"""Build, for the pion CAS main saves, what macos-smoke and the external preview look up there.

macos-arm64 starts this beside its tests on main. It waits until the `film` lane has passed so warmup builds do not
compete for CPU or memory while Metal offscreen tests run on the 3-core 7 GB runner. Once `film` has passed, each
passed lane frees one slot: as many targets build at a time as lanes have passed. Each lane says how it ended in
`$RUNNER_TEMP/ws-test-<lane>.rc`.

Best effort: a build that fails, or is stopped at the deadline, costs the next run some time and nothing else, so the
caller ignores the exit code. A lane that fails, a signal, or the caller's end stops the builds, each with all of its
processes.

Usage:
  python3 scripts/ci-warm-smoke-cas.py              # needs RUNNER_TEMP, JOB_START_EPOCH and PIONC
  python3 scripts/ci-warm-smoke-cas.py --self-test
"""

from __future__ import annotations

import os
import signal
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LANES = ("stage1", "film", "rest")
# Seconds from the job's start: no build starts past the first, and none runs past the second (10 s before the CAS
# save's own 135 s budget). No warmup takes more than MAX_SECONDS either.
START_CUTOFF = 115
HARD_DEADLINE = 125
MAX_SECONDS = 50
POLL = 0.1


class Stopped(Exception):
    """A signal asked for the end."""


def lane_rc(lane_dir: Path, lane: str) -> int | None:
    """How a lane ended, or None while it runs."""
    try:
        return int((lane_dir / f"ws-test-{lane}.rc").read_text().strip())
    except (OSError, ValueError):
        return None


def kill_groups(active: list) -> None:
    """Stop builds with everything they started (each leads its own process group)."""
    for _label, proc, _t0 in active:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass
    end = time.time() + 5.0
    for label, proc, t0 in active:
        try:
            proc.wait(timeout=max(0.0, end - time.time()))
            print(f"smoke-cas-warm[{label}]: {time.time() - t0:.2f}s stopped", flush=True)
        except subprocess.TimeoutExpired:
            print(f"::notice title=Smoke CAS warmup::{label} did not exit within 5s of SIGKILL", flush=True)


def warm(targets: list, lane_dir: Path, start_cutoff: float, hard_deadline: float, max_seconds: float = MAX_SECONDS) -> tuple[int, float]:
    """Build `targets` ((label, argv, cwd, env)) on the cores the lanes leave: (exit code, seconds it built for)."""
    parent = os.getppid()
    active: list = []
    pending = list(targets)
    started = None
    rc = 0
    try:
        while True:
            now = time.time()
            ended = {lane: lane_rc(lane_dir, lane) for lane in LANES}
            if any(ended.values()) or os.getppid() != parent:
                print("smoke-cas-warm: the tests failed or were stopped, nothing to warm for", flush=True)
                return 1, now - (started or now)
            if started is None:
                if now >= start_cutoff:
                    print("::notice title=Skip smoke CAS warmup::the tests ran past its start cutoff", flush=True)
                    return 0, 0.0
                if ended["film"] is None:
                    time.sleep(POLL)
                    continue
                started = now
                hard_deadline = min(hard_deadline, now + max_seconds)
            for item in list(active):
                label, proc, t0 = item
                sub_rc = proc.poll()
                if sub_rc is None:
                    continue
                active.remove(item)
                print(f"smoke-cas-warm[{label}]: {now - t0:.2f}s rc={sub_rc}", flush=True)
                if sub_rc != 0:
                    print(f"::notice title=Smoke CAS warmup failed::{label} exited rc={sub_rc}", flush=True)
                    rc = rc or sub_rc
            if now >= hard_deadline and (active or pending):
                left = ", ".join([label for label, _p, _t in active] + [t[0] for t in pending])
                print(f"::notice title=Smoke CAS warmup timed out::not built by its deadline: {left}", flush=True)
                return 124, now - started
            slots = sum(lane is not None for lane in ended.values()) if ended["film"] is not None else 0
            while pending and len(active) < slots:
                label, argv, cwd, env = pending.pop(0)
                active.append((label, subprocess.Popen(argv, cwd=cwd, env=env, stdin=subprocess.DEVNULL, start_new_session=True), time.time()))
            if not active and not pending:
                return rc, now - started
            time.sleep(POLL)
    finally:
        kill_groups(active)


def smoke_targets(runner_temp: str, pionc: str) -> list:
    """The longest first. Each with one worker."""
    def cdylib(out: str, guest: str) -> list:
        return [pionc, "build", "--jobs", "1", "--no-main", "--emit-cdylib", os.path.join(runner_temp, out), guest]

    preview_env = {**os.environ, "INVAR_CLI_TEST_TMP_DIR": os.path.join(runner_temp, "invar-cli-e2e"), "INVAR_SHOT_BUILD_JOBS": "1"}
    return [
        ("embed_host/guest", cdylib("warm_embed_guest.dylib", str(ROOT / "examples" / "embed_host" / "guest")), str(ROOT), None),
        ("host_remote/tests/guest", cdylib("warm_guest.dylib", "guest"), str(ROOT / "packages" / "host_remote" / "tests"), None),
        ("shot-preview", [sys.executable, "scripts/test-invar-shot-preview.py", "--build-only"], str(ROOT), preview_env),
    ]


def on_signal(signum, _frame) -> None:
    raise Stopped(signum)


def main() -> int:
    runner_temp = os.environ["RUNNER_TEMP"]
    job_start = int(os.environ["JOB_START_EPOCH"])
    signal.signal(signal.SIGTERM, on_signal)
    signal.signal(signal.SIGINT, on_signal)
    rc, seconds = 1, 0.0
    try:
        rc, seconds = warm(smoke_targets(runner_temp, os.environ["PIONC"]), Path(runner_temp), job_start + START_CUTOFF, job_start + HARD_DEADLINE)
    except Stopped as stop:
        rc = 128 + stop.args[0]
        print(f"smoke-cas-warm: stopped, rc={rc}", flush=True)
    finally:
        for name in ("warm_guest.dylib", "warm_embed_guest.dylib"):
            Path(runner_temp, name).unlink(missing_ok=True)
        with open(os.path.join(runner_temp, "timings.txt"), "a", encoding="utf-8") as f:
            f.write(f"smoke-cas-warm {round(seconds)}s rc={rc}\n")
    return rc


def self_test() -> list[str]:
    problems: list[str] = []

    def case(name: str, lanes: dict, want_rc: int, want_built: set, seconds: float = 20.0, sleep: str = "0.2", late: dict | None = None,
             most: int | None = None) -> None:
        with tempfile.TemporaryDirectory(prefix="ci-warm-") as td:
            d = Path(td)
            for lane, rc in lanes.items():
                (d / f"ws-test-{lane}.rc").write_text(f"{rc}\n")
            # Each build notes how many run beside it, starts a child of its own, and notes its end.
            script = (f'touch "$1.on"; ls *.on | wc -l >> beside; sleep {sleep} & echo $! >> children; wait $!; rm "$1.on"; touch "$1.built"')
            targets = [(n, ["bash", "-c", script, "_", n], td, None) for n in ("a", "b", "c")]
            writer = None
            if late:
                text = "; ".join(f"echo {rc} > ws-test-{lane}.rc" for lane, rc in late.items())
                writer = subprocess.Popen(["bash", "-c", f"sleep 0.4; {text}"], cwd=td)
            now = time.time()
            rc, _ = warm(targets, d, now + seconds, now + seconds)
            if writer:
                writer.wait()
            built = {p.stem for p in d.glob("*.built")}
            if rc != want_rc or built != want_built:
                problems.append(f"{name}: rc={rc} built={sorted(built)}, want rc={want_rc} built={sorted(want_built)}")
            beside = [int(n) for n in (d / "beside").read_text().split()] if (d / "beside").exists() else []
            if most is not None and max(beside, default=0) != most:
                problems.append(f"{name}: at most {max(beside, default=0)} builds at once, want {most}")
            for pid in (d / "children").read_text().split() if (d / "children").exists() else []:
                # A killed child is gone once init has reaped it.
                for _ in range(40):
                    if subprocess.run(["ps", "-p", pid, "-o", "stat="], capture_output=True, text=True).stdout.strip()[:1] in ("", "Z"):
                        break
                    time.sleep(0.05)
                else:
                    problems.append(f"{name}: a build's child outlived it")

    every = {"a", "b", "c"}
    passed = {"film": 0, "rest": 0}
    with ThreadPoolExecutor() as pool:
        for done in [
            pool.submit(case, "waits while film runs even after other lanes pass", {"stage1": 0, "rest": 0}, 0, set(), seconds=0.4),
            pool.submit(case, "starts once film passes after other lanes", {"stage1": 0, "rest": 0}, 0, every, late={"film": 0}, sleep="0.6", most=3),
            pool.submit(case, "one at a time once film passes beside two lanes", {"film": 0}, 0, every, most=1),
            pool.submit(case, "two at a time beside one lane", passed, 0, every, most=2),
            pool.submit(case, "three once all lanes are over", {**passed, "stage1": 0}, 0, every, sleep="0.6", most=3),
            pool.submit(case, "waits for film", {}, 0, set(), seconds=0.4),
            pool.submit(case, "takes the core a second lane frees after film passes", {"film": 0}, 0, every, sleep="1.2", late={"rest": 0}, most=2),
            pool.submit(case, "a lane failed", {"film": 0, "rest": 1}, 1, set()),
            pool.submit(case, "stage1 fails under way", passed, 1, set(), sleep="30", late={"stage1": 1}),
            pool.submit(case, "deadline", passed, 124, set(), seconds=1.0, sleep="30"),
        ]:
            done.result()
    return problems


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        found = self_test()
        for problem in found:
            print(f"FAIL: {problem}", file=sys.stderr)
        print("OK: ci-warm-smoke-cas.py self-test" if not found else f"{len(found)} problem(s)")
        sys.exit(1 if found else 0)
    sys.exit(main())
