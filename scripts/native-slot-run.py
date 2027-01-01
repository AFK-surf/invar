#!/usr/bin/env python3
"""Kernel-managed fcntl.flock slot runner for native macOS host tests.

Uses persistent lock files under <slot-dir>/locks/ (never unlinked until the
top-level caller deletes <slot-dir>) so SIGTERM, SIGINT, SIGHUP, repeated
signals, and SIGKILL all release every slot lock atomically in the kernel.
"""

import os
import signal
import sys

_GOT_SIGNAL = 0


def _on_signal(signum: int, _frame: object) -> None:
    # Record the signal only; _run_child performs the single os.killpg forward
    # so signal handlers stay reentrancy-safe and never double-signal or hit a recycled PID.
    global _GOT_SIGNAL
    if _GOT_SIGNAL == 0:
        _GOT_SIGNAL = signum


for _sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
    signal.signal(_sig, _on_signal)

import argparse  # noqa: E402
import errno  # noqa: E402
import fcntl  # noqa: E402
from pathlib import Path  # noqa: E402
import secrets  # noqa: E402
import shutil  # noqa: E402
import subprocess  # noqa: E402
import time  # noqa: E402
from typing import List, Optional, Tuple  # noqa: E402


POLL_INTERVAL = 0.02


def _try_flock(fd: int) -> bool:
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return True
    except OSError as exc:
        if exc.errno in (errno.EAGAIN, errno.EACCES, errno.EWOULDBLOCK):
            return False
        raise


def _open_lock(path: Path) -> int:
    return os.open(str(path), os.O_RDWR | os.O_CREAT, 0o644)


def _create_ticket(prio_dir: Path) -> Tuple[int, str]:
    prio_dir.mkdir(parents=True, exist_ok=True)
    name = f"p.{os.getpid()}.{secrets.token_hex(6)}"
    path = str(prio_dir / name)
    # Lock it under a name no reader looks for: between open and flock a reader would take it for a dead one.
    new = str(prio_dir / f"new.{name}")
    fd = os.open(new, os.O_RDWR | os.O_CREAT | os.O_EXCL, 0o644)
    fcntl.flock(fd, fcntl.LOCK_EX)
    os.rename(new, path)
    return fd, path


def _remove_ticket(fd: int, path: str) -> None:
    try:
        fd_st = os.fstat(fd)
        try:
            p_st = os.stat(path)
        except FileNotFoundError:
            return
        if fd_st.st_ino == p_st.st_ino and fd_st.st_dev == p_st.st_dev:
            try:
                os.unlink(path)
            except FileNotFoundError:
                pass
    finally:
        os.close(fd)


def _has_live_waiter(locks_dir: Path, prio_dir: Path) -> bool:
    # Reverse-order read barrier: check big3.*.wait locks BEFORE prio/p.* tickets.
    # big3-check-or-run acquires and locks its priority ticket while still holding
    # big3.<key>.wait, so once a reader sees big3.<key>.wait unlocked, the ticket
    # is already visible in prio/.
    if locks_dir.is_dir():
        for entry in locks_dir.glob("big3.*.wait"):
            try:
                fd = os.open(str(entry), os.O_RDWR)
            except FileNotFoundError:
                continue
            try:
                if not _try_flock(fd):
                    return True
            finally:
                os.close(fd)

    if prio_dir.is_dir():
        for entry in prio_dir.glob("p.*"):
            pstr = str(entry)
            try:
                fd = os.open(pstr, os.O_RDWR)
            except FileNotFoundError:
                continue
            if not _try_flock(fd):
                os.close(fd)
                return True
            _remove_ticket(fd, pstr)
    return False


def _now_ts() -> int:
    epoch_raw = os.environ.get("INVAR_STEP_START_EPOCH", "")
    if epoch_raw.isdigit():
        return int(time.time()) - int(epoch_raw)
    return 0


def _name(cmd: List[str]) -> str:
    # The program and its arguments without folders, as check-ios-host.sh names it: a log has to say which --part it was.
    return " ".join(a.rsplit("/", 1)[-1] for a in cmd)


def _warn(msg: str) -> None:
    sys.stderr.write(f"  WARN   {msg}\n")
    sys.stderr.flush()


class Runner:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.slot_dir = Path(args.slot_dir)
        self.locks_dir = self.slot_dir / "locks"
        self.prio_dir = self.slot_dir / "prio"
        self.held_fds: List[int] = []
        self.ticket: Optional[Tuple[int, str]] = None
        self.wait_fd: Optional[int] = None
        self.slot_touched = False
        self.wait_timeout = float(os.environ.get("INVAR_GPU_WAIT_TIMEOUT", "150") or "150")
        self.prio_timeout = float(os.environ.get("INVAR_PRIO_WAIT_TIMEOUT", "60") or "60")

    def _release_ticket(self) -> None:
        if self.ticket is not None:
            fd, path = self.ticket
            self.ticket = None
            _remove_ticket(fd, path)

    def _release_wait_lock(self) -> None:
        if self.wait_fd is not None:
            fd = self.wait_fd
            self.wait_fd = None
            os.close(fd)

    def _release_locks(self) -> None:
        while self.held_fds:
            os.close(self.held_fds.pop())

    def cleanup(self) -> None:
        self._release_ticket()
        self._release_wait_lock()
        self._release_locks()
        if not self.slot_touched:
            for path in self.args.on_slot_touch:
                try:
                    Path(path).touch()
                except OSError:
                    pass
        for path in self.args.on_exit_touch:
            try:
                Path(path).touch()
            except OSError:
                pass

    def _sleep(self, secs: float = POLL_INTERVAL) -> bool:
        if _GOT_SIGNAL:
            return False
        time.sleep(secs)
        return _GOT_SIGNAL == 0

    def _wait_for_files(self, label: str, files: List[str]) -> bool:
        ok, _timed_out = self._wait_for_files_ex(label, files)
        return ok

    def _wait_for_files_ex(self, label: str, files: List[str]) -> Tuple[bool, bool]:
        timed_out = False
        for gate in files:
            if not gate:
                continue
            start = time.monotonic()
            while not os.path.exists(gate):
                if _GOT_SIGNAL:
                    return False, timed_out
                if time.monotonic() - start >= self.wait_timeout:
                    timed_out = True
                    ts = _now_ts()
                    suffix = f" (at +{ts}s)" if os.environ.get("INVAR_STEP_START_EPOCH", "").isdigit() else ""
                    _warn(f"{label}: timed out after {int(self.wait_timeout)}s waiting for {gate}{suffix}; proceeding")
                    break
                if not self._sleep():
                    return False, timed_out
        return _GOT_SIGNAL == 0, timed_out

    def _wait_for_any_file(self, label: str, files: List[str]) -> bool:
        gates = [g for g in files if g]
        if not gates:
            return True
        start = time.monotonic()
        while not any(os.path.exists(g) for g in gates):
            if _GOT_SIGNAL:
                return False
            if time.monotonic() - start >= self.wait_timeout:
                ts = _now_ts()
                suffix = f" (at +{ts}s)" if os.environ.get("INVAR_STEP_START_EPOCH", "").isdigit() else ""
                _warn(f"{label}: timed out after {int(self.wait_timeout)}s waiting for any of {' '.join(gates)}{suffix}; proceeding")
                break
            if not self._sleep():
                return False
        return _GOT_SIGNAL == 0

    def _acquire_any(
        self,
        prefix: str,
        count: int,
        expand_when_exists: str = "",
        full_count: int = 0,
    ) -> Optional[int]:
        if count <= 0:
            return None
        while not _GOT_SIGNAL:
            eff_count = count
            if expand_when_exists and full_count > count and os.path.exists(expand_when_exists):
                eff_count = full_count
            for i in range(eff_count):
                fd = _open_lock(self.locks_dir / f"{prefix}.{i}")
                if _try_flock(fd):
                    return fd
                os.close(fd)
            if not self._sleep():
                return None
        return None

    def _acquire_exact(self, path: Path) -> bool:
        while not _GOT_SIGNAL:
            fd = _open_lock(path)
            if _try_flock(fd):
                self.held_fds.append(fd)
                return True
            os.close(fd)
            if not self._sleep():
                return False
        return False

    def _acquire_run_with_priority_yield(self, label: str) -> Optional[int]:
        start = time.monotonic()
        warned = False
        while not _GOT_SIGNAL:
            fd = self._acquire_any("run", self.args.run_jobs)
            if fd is None:
                return None
            if not warned and _has_live_waiter(self.locks_dir, self.prio_dir):
                if time.monotonic() - start >= self.prio_timeout:
                    ts = _now_ts()
                    suffix = f" (at +{ts}s)" if os.environ.get("INVAR_STEP_START_EPOCH", "").isdigit() else ""
                    _warn(f"{label}: timed out after {int(self.prio_timeout)}s waiting for priority slot{suffix}; proceeding")
                    warned = True
                    return fd
                os.close(fd)
                if not self._sleep():
                    return None
                continue
            return fd
        return None

    def _stop_group(self, proc: subprocess.Popen, sig: int) -> None:
        if proc.poll() is None:
            try:
                os.killpg(proc.pid, sig)
            except (ProcessLookupError, PermissionError):
                pass
        deadline = time.monotonic() + 2.0
        while proc.poll() is None and time.monotonic() < deadline:
            time.sleep(0.05)
        if proc.poll() is None:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                pass
        try:
            proc.wait(timeout=2.0)
        except subprocess.TimeoutExpired:
            pass

    def _run_child(self, cmd: List[str], limit: int = 0, deadline_epoch: int = 0) -> int:
        label = os.path.basename(cmd[0]) if cmd else "cmd"
        eff_limit = limit
        if deadline_epoch > 0:
            rem = deadline_epoch - int(time.time())
            if rem <= 0:
                sys.stderr.write(f"TIMEOUT {label} deadline exhausted\n")
                sys.stderr.flush()
                return 124
            if eff_limit == 0 or rem < eff_limit:
                eff_limit = rem

        start = time.monotonic()
        proc = subprocess.Popen(cmd, start_new_session=True, close_fds=True)
        try:
            if _GOT_SIGNAL != 0:
                self._stop_group(proc, _GOT_SIGNAL)
                return 128 + _GOT_SIGNAL
            while True:
                if _GOT_SIGNAL != 0:
                    self._stop_group(proc, _GOT_SIGNAL)
                    return 128 + _GOT_SIGNAL
                if eff_limit > 0 and time.monotonic() - start >= eff_limit:
                    sys.stderr.write(f"TIMEOUT {label} after {eff_limit}s (pid={proc.pid})\n")
                    sys.stderr.flush()
                    if os.environ.get("INVAR_GPU_TIMEOUT_SAMPLE", "1") != "0" and shutil.which("sample"):
                        try:
                            sample = subprocess.run(
                                ["sample", str(proc.pid), "1", "-mayDie"],
                                stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT,
                                text=True,
                                errors="replace",
                                check=False,
                                timeout=5,
                            )
                            lines = sample.stdout.splitlines()[:60]
                            if lines:
                                sys.stderr.write("\n".join(lines) + "\n")
                                sys.stderr.flush()
                        except subprocess.TimeoutExpired:
                            sys.stderr.write(f"  WARN   sample timed out after 5s (pid={proc.pid})\n")
                            sys.stderr.flush()
                    self._stop_group(proc, signal.SIGTERM)
                    return 124
                try:
                    rc = proc.wait(timeout=POLL_INTERVAL)
                    break
                except subprocess.TimeoutExpired:
                    continue
        finally:
            if proc.poll() is None:
                try:
                    proc.wait(timeout=0.5)
                except subprocess.TimeoutExpired:
                    pass

        if _GOT_SIGNAL != 0:
            return 128 + _GOT_SIGNAL
        if rc < 0:
            what = (signal.strsignal(-rc) or "signal").split(":")[0]  # (macOS writes the number behind a colon)
            sys.stderr.write(f"  CRASH  {_name(cmd)}: {what} ({-rc})\n")
            sys.stderr.flush()
            return 128 - rc
        return rc

    def _maybe_print_timing(self, label: str, start: float) -> None:
        if not self.args.print_run_timing:
            return
        took = int(time.monotonic() - start)
        if took >= 3:
            ts = _now_ts() if os.environ.get("INVAR_STEP_START_EPOCH", "").isdigit() else took
            sys.stderr.write(f"  RUN    {label} ({took}s, done at +{ts}s)\n")
            sys.stderr.flush()

    def _run_big3_check_or_run(self, cc_cmd: List[str]) -> int:
        if not self.args.key or not self.args.run_bin:
            sys.stderr.write("ERROR: big3-check-or-run requires --key and --run-bin\n")
            return 2
        wait_path = self.locks_dir / f"big3.{self.args.key}.wait"
        while not _GOT_SIGNAL:
            fd = _open_lock(wait_path)
            if _try_flock(fd):
                self.wait_fd = fd
                break
            os.close(fd)
            if not self._sleep():
                return 128 + _GOT_SIGNAL

        label = self.args.name or os.path.basename(self.args.run_bin)
        if not self._wait_for_files(label, self.args.gate_file):
            return 128 + _GOT_SIGNAL

        out_path = self.args.out or self.args.run_bin
        has_out = out_path == "-" or (os.path.isfile(out_path) and os.path.getsize(out_path) > 0)
        fresh = False
        if self.args.reuse_archive and has_out:
            fresh = True
        elif self.args.incremental and has_out:
            fp_cmd = [
                sys.executable,
                self.args.fingerprint_script,
                "check",
                self.args.stamp,
                self.args.compiler_id,
                *cc_cmd,
            ]
            fp_rc = self._run_child(fp_cmd)
            if _GOT_SIGNAL:
                return 128 + _GOT_SIGNAL
            if fp_rc == 0:
                print(f"  FRESH   {label}", flush=True)
                fresh = True

        if not fresh:
            if self.args.reserve_slot_gate:
                if not self._wait_for_files(label, [self.args.reserve_slot_gate]):
                    return 128 + _GOT_SIGNAL
            if self.args.miss_file:
                miss_path = Path(self.args.miss_file)
                miss_path.parent.mkdir(parents=True, exist_ok=True)
                miss_path.touch()
            self._release_wait_lock()
            return 0

        # Publish the priority ticket while still holding big3.<key>.wait so no
        # short reader can slip between releasing the wait lock and locking the ticket.
        self.ticket = _create_ticket(self.prio_dir)
        self._release_wait_lock()

        reserve_gate = self.args.reserve_slot_gate
        init_jobs = self.args.run_jobs
        if reserve_gate and not os.path.exists(reserve_gate):
            # Keep one run slot open for crit (mac_page_keys_test) until its build finishes.
            init_jobs = max(1, self.args.run_jobs - 1)
        run_fd = self._acquire_any(
            "run",
            init_jobs,
            expand_when_exists=reserve_gate,
            full_count=self.args.run_jobs,
        )
        if run_fd is None:
            return 128 + _GOT_SIGNAL
        self.held_fds.append(run_fd)
        self._release_ticket()

        start = time.monotonic()
        rc = self._run_child([self.args.run_bin])
        self._maybe_print_timing(os.path.basename(self.args.run_bin), start)
        return rc

    def run(self) -> int:
        try:
            if _GOT_SIGNAL:
                return 128 + _GOT_SIGNAL
            if self.args.miss_file:
                try:
                    os.unlink(self.args.miss_file)
                except FileNotFoundError:
                    pass
            self.locks_dir.mkdir(parents=True, exist_ok=True)
            self.prio_dir.mkdir(parents=True, exist_ok=True)
            ready_file = os.environ.get("INVAR_SLOT_READY_FILE", "")
            if ready_file:
                Path(ready_file).touch()
            mode = self.args.mode
            cmd = self.args.cmd
            if cmd and cmd[0] == "--":
                cmd = cmd[1:]

            if mode == "big3-check-or-run":
                return self._run_big3_check_or_run(cmd)

            if not cmd:
                sys.stderr.write("ERROR: missing command after --\n")
                return 2

            label = os.path.basename(cmd[0])

            if self.args.require_file:
                if self.args.gate_file:
                    ok, timed_out = self._wait_for_files_ex(label, [self.args.gate_file[0]])
                    if not ok:
                        return 128 + _GOT_SIGNAL
                    if not os.path.exists(self.args.require_file):
                        if timed_out:
                            sys.stderr.write(
                                f"ERROR: {label}: timed out waiting for {self.args.gate_file[0]} before {self.args.require_file} appeared\n"
                            )
                            sys.stderr.flush()
                            return 1
                        return 0
                    remaining_gates = self.args.gate_file[1:]
                elif not os.path.exists(self.args.require_file):
                    return 0
                else:
                    remaining_gates = []
            else:
                remaining_gates = self.args.gate_file
            if remaining_gates:
                if not self._wait_for_files(label, remaining_gates):
                    return 128 + _GOT_SIGNAL
            if self.args.gate_any_file:
                if not self._wait_for_any_file(label, self.args.gate_any_file):
                    return 128 + _GOT_SIGNAL
            if mode in ("gpu", "gpu_excl") and self.args.gpu_wait_file:
                if not self._wait_for_files(label, [self.args.gpu_wait_file]):
                    return 128 + _GOT_SIGNAL

            if mode == "short":
                run_fd = self._acquire_run_with_priority_yield(label)
                if run_fd is None:
                    return 128 + _GOT_SIGNAL
                self.held_fds.append(run_fd)
            elif mode == "crit":
                run_fd = self._acquire_any("run", self.args.run_jobs)
                if run_fd is None:
                    return 128 + _GOT_SIGNAL
                self.held_fds.append(run_fd)
                for path in self.args.on_slot_touch:
                    Path(path).touch()
                self.slot_touched = True
            elif mode == "big3":
                self.ticket = _create_ticket(self.prio_dir)
                run_fd = self._acquire_any("run", self.args.run_jobs)
                if run_fd is None:
                    return 128 + _GOT_SIGNAL
                self.held_fds.append(run_fd)
                self._release_ticket()
            elif mode == "gpu":
                gpu_fd = self._acquire_any("gpu", self.args.gpu_jobs)
                if gpu_fd is None:
                    return 128 + _GOT_SIGNAL
                self.held_fds.append(gpu_fd)
                if not self.args.no_run_slot:
                    self.ticket = _create_ticket(self.prio_dir)
                    run_fd = self._acquire_any("run", self.args.run_jobs)
                    if run_fd is None:
                        return 128 + _GOT_SIGNAL
                    self.held_fds.append(run_fd)
                    self._release_ticket()
            elif mode == "gpu_excl":
                if self.args.gpu_jobs <= 0:
                    return 1
                if not self._acquire_exact(self.locks_dir / "gpu_excl.lock"):
                    return 128 + _GOT_SIGNAL
                for i in range(self.args.gpu_jobs):
                    if not self._acquire_exact(self.locks_dir / f"gpu.{i}"):
                        return 128 + _GOT_SIGNAL
                if not self.args.no_run_slot:
                    self.ticket = _create_ticket(self.prio_dir)
                    run_fd = self._acquire_any("run", self.args.run_jobs)
                    if run_fd is None:
                        return 128 + _GOT_SIGNAL
                    self.held_fds.append(run_fd)
                    self._release_ticket()
            else:
                sys.stderr.write(f"ERROR: unknown mode '{mode}'\n")
                return 2

            run_start = time.monotonic()
            rc = self._run_child(
                cmd,
                limit=self.args.gpu_timeout if mode in ("gpu", "gpu_excl") else 0,
                deadline_epoch=self.args.gpu_deadline if mode in ("gpu", "gpu_excl") else 0,
            )
            self._maybe_print_timing(_name(cmd), run_start)
            return rc
        finally:
            self.cleanup()


def parse_args(argv: List[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Kernel-managed flock slot runner")
    parser.add_argument("--slot-dir", required=True)
    parser.add_argument("--run-jobs", required=True, type=int)
    parser.add_argument("--gpu-jobs", required=True, type=int)
    parser.add_argument(
        "--mode",
        required=True,
        choices=["short", "crit", "big3", "gpu", "gpu_excl", "big3-check-or-run"],
    )
    parser.add_argument("--gpu-wait-file", default="")
    parser.add_argument("--gpu-timeout", type=int, default=0)
    parser.add_argument("--gpu-deadline", type=int, default=0)
    parser.add_argument(
        "--no-run-slot",
        action="store_true",
        help="gpu/gpu_excl: hold only GPU_JOBS locks without acquiring a RUN_JOBS slot or creating a priority ticket",
    )
    parser.add_argument("--on-exit-touch", action="append", default=[])
    parser.add_argument("--on-slot-touch", action="append", default=[], help="crit: touched once its slot is held")
    parser.add_argument("--print-run-timing", action="store_true")
    parser.add_argument("--key", default="")
    parser.add_argument("--name", default="")
    parser.add_argument("--out", default="")
    parser.add_argument("--gate-file", action="append", default=[])
    parser.add_argument("--gate-any-file", action="append", default=[])
    parser.add_argument("--require-file", default="")
    parser.add_argument(
        "--reserve-slot-gate",
        default="",
        help="big3-check-or-run: wait before miss; when fresh, run immediately while leaving 1 run slot until this file exists",
    )
    parser.add_argument("--reuse-archive", action="store_true")
    parser.add_argument("--incremental", action="store_true")
    parser.add_argument("--fingerprint-script", default="scripts/native-fingerprint.py")
    parser.add_argument("--stamp", default="")
    parser.add_argument("--compiler-id", default="")
    parser.add_argument("--run-bin", default="")
    parser.add_argument("--miss-file", default="")
    parser.add_argument("cmd", nargs=argparse.REMAINDER)
    return parser.parse_args(argv)


def main(argv: List[str]) -> int:
    runner = Runner(parse_args(argv))
    rc = runner.run()
    if _GOT_SIGNAL != 0:
        # Bypass _PySignal_Fini so a second signal during shutdown cannot replace
        # the exit status with -15.
        exit_rc = 128 + _GOT_SIGNAL if rc < 128 else rc
        try:
            sys.stdout.flush()
            sys.stderr.flush()
        except OSError:
            pass
        os._exit(exit_rc)
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
