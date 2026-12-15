#!/usr/bin/env python3
"""Runs named commands at once, each in a process group of its own, its output in <log dir>/<name>.log.

The first to fail (or not start) stops the rest at once (each whole group: SIGTERM, SIGKILL 2 s later), as does a
SIGTERM or SIGINT to this one (then 143 or 130); once every one is gone, each log is shown in the order given (a failed
or stopped one's on stderr, marked) and the first failure's exit code returned.
  python3 website/e2e/run_parallel.py <log dir> <name> <command...> [:: <name> <command...>]...
"""
import os
import signal
import subprocess
import sys
import time

stop_code = 0


def on_signal(sig, _frame):
    # (only noted: the loop below stops at its next look, never between a start and its bookkeeping)
    global stop_code
    stop_code = stop_code or 128 + sig


def kill_groups(procs, sig):
    for p in procs:
        try:
            os.killpg(p.pid, sig)
        except (ProcessLookupError, PermissionError):
            pass


def main(argv):
    logs, specs, cur = argv[0], [], []
    for a in argv[1:] + ['::']:
        if a != '::':
            cur.append(a)
        elif cur:
            specs.append((cur[0], cur[1:]))
            cur = []
    for sig in (signal.SIGTERM, signal.SIGINT):
        signal.signal(sig, on_signal)
    tasks, said, code = [], {}, 0
    try:
        for name, cmd in specs:
            if stop_code:
                break
            with open(os.path.join(logs, name + '.log'), 'wb') as log:
                try:
                    tasks.append((name, subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)))
                except OSError as e:
                    log.write(f'could not start {cmd[0]}: {e}\n'.encode())
                    said[name], code = 127, 127
                    break
        while not code and not stop_code:
            done = [p.poll() for _, p in tasks]
            code = next((rc for rc in done if rc), 0)
            if None not in done:
                break
            time.sleep(0.05)
    finally:
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        signal.signal(signal.SIGINT, signal.SIG_IGN)
        code = code or stop_code
        live = [p for _, p in tasks if p.poll() is None]
        for name, p in tasks:
            said[name] = 'stopped' if p in live else p.returncode
        # (the stopped, and what a failed one left in its group: SIGTERM first, so a browser check takes its browser along)
        kill_groups(live, signal.SIGTERM)
        end = time.monotonic() + 2
        while any(p.poll() is None for p in live) and time.monotonic() < end:
            time.sleep(0.05)
        kill_groups([p for name, p in tasks if said[name] != 0], signal.SIGKILL)
        for _, p in tasks:
            p.wait()
        for name, _ in specs:
            if name not in said:
                continue
            out = sys.stdout if said[name] == 0 else sys.stderr
            if said[name] != 0:
                print(f"FAIL: {name} ({'stopped' if said[name] == 'stopped' else f'rc={said[name]}'})", file=out)
            out.flush()
            with open(os.path.join(logs, name + '.log'), 'rb') as f:
                out.buffer.write(f.read())
            out.flush()
    return code if code >= 0 else 128 - code


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
