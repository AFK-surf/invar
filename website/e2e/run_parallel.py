#!/usr/bin/env python3
"""Runs named commands at once (with optional DAG dependencies), each in a process group of its own, its output in
<log dir>/<name>.log.

A task name may append `@dep1,dep2` to start only once every named dependency has exited 0; tasks without `@` start
as soon as their pool has a free slot. The first to fail (or not start) stops the rest at once (each whole group: SIGTERM, SIGKILL 2 s later),
as does a SIGTERM or SIGINT to this one (then 143 or 130); once every one is gone, each log is shown in the order given
(a failed or stopped one's on stderr, marked) and the first failure's exit code returned.
Prefix a task with pool/ to share a concurrency limit. Ready tasks take slots in declaration order.
  python3 website/e2e/run_parallel.py <log dir> [--pool name=limit]... <name[@dep,...]> <command...> [:: <name[@dep,...]> <command...>]...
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


def parse_specs(args):
    limits, pools = {}, {}
    while args[:1] == ['--pool']:
        if len(args) < 2:
            raise ValueError('expected --pool name=limit')
        pool, _, limit = args[1].partition('=')
        if not pool or pool in limits or not limit.isdecimal() or int(limit) < 1:
            raise ValueError(f'invalid pool {args[1]!r}')
        limits[pool] = int(limit)
        args = args[2:]
    if not args:
        raise ValueError('no tasks')
    specs, cur = [], []
    for a in args + ['::']:
        if a != '::':
            cur.append(a)
        elif cur:
            raw_name, cmd = cur[0], cur[1:]
            if not cmd:
                raise ValueError(f'task {raw_name!r} has no command')
            if '@' in raw_name:
                name, dep_str = raw_name.split('@', 1)
                deps = [d for d in dep_str.split(',') if d]
            else:
                name, deps = raw_name, []
            if '/' in name:
                pool, name = name.split('/', 1)
                if pool not in limits:
                    raise ValueError(f'unknown pool {pool!r}')
                pools[name] = pool
            if not name:
                raise ValueError(f'empty task name in {raw_name!r}')
            specs.append((name, deps, cmd))
            cur = []
    names = [name for name, _, _ in specs]
    if len(names) != len(set(names)):
        raise ValueError('duplicate task name in run_parallel.py')
    dep_map = {name: deps for name, deps, _ in specs}
    for name, deps in dep_map.items():
        for dep in deps:
            if dep not in dep_map:
                raise ValueError(f'task {name!r} depends on unknown task {dep!r}')
    # Cycle check (DFS 3-colouring)
    state = {}
    def visit(n):
        st = state.get(n, 0)
        if st == 1:
            raise ValueError(f'dependency cycle involving {n!r}')
        if st == 2:
            return
        state[n] = 1
        for dep in dep_map[n]:
            visit(dep)
        state[n] = 2
    for name in names:
        visit(name)
    return specs, pools, limits


def main(argv):
    if len(argv) < 3:
        print('usage: run_parallel.py <log dir> [--pool name=limit]... <[pool/]name[@dep,...]> <cmd...> [:: ...]', file=sys.stderr)
        return 2
    logs = argv[0]
    try:
        specs, pools, slots = parse_specs(argv[1:])
    except ValueError as e:
        print(f'FAIL: {e}', file=sys.stderr)
        return 2
    for sig in (signal.SIGTERM, signal.SIGINT):
        signal.signal(sig, on_signal)
    pending = list(specs)
    running = []  # list of (name, Popen, start_monotonic)
    started = []  # list of (name, Popen)
    succeeded = set()
    said, dur, code = {}, {}, 0
    try:
        while not code and not stop_code:
            progressed = False
            still_pending = []
            for name, deps, cmd in pending:
                pool = pools.get(name)
                if stop_code or code or (pool and not slots[pool]):
                    still_pending.append((name, deps, cmd))
                    continue
                if all(d in succeeded for d in deps):
                    with open(os.path.join(logs, name + '.log'), 'wb') as log:
                        try:
                            p = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
                            running.append((name, p, time.monotonic()))
                            started.append((name, p))
                            if pool:
                                slots[pool] -= 1
                            progressed = True
                        except OSError as e:
                            log.write(f'could not start {cmd[0]}: {e}\n'.encode())
                            said[name], code = 127, 127
                            break
                else:
                    still_pending.append((name, deps, cmd))
            pending = still_pending
            if code or stop_code:
                break
            next_running = []
            for name, p, t0 in running:
                rc = p.poll()
                if rc is None:
                    next_running.append((name, p, t0))
                else:
                    progressed = True
                    said[name] = rc
                    if name in pools:
                        slots[pools[name]] += 1
                    dur[name] = time.monotonic() - t0
                    if rc == 0:
                        succeeded.add(name)
                    elif not code:
                        code = rc
            running = next_running
            if not running and not pending:
                break
            if not progressed:
                if not running and pending and not code and not stop_code:
                    code = 2
                    break
                time.sleep(0.05)
    finally:
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        signal.signal(signal.SIGINT, signal.SIG_IGN)
        code = code or stop_code
        live = [p for _, p, _ in running if p.poll() is None]
        for name, p, t0 in running:
            if name not in said:
                rc = p.poll()
                if rc is None:
                    said[name] = 'stopped'
                else:
                    said[name] = rc
                dur[name] = time.monotonic() - t0
        # (the stopped, and what a failed one left in its group: SIGTERM first, so a browser check takes its browser along)
        kill_groups(live, signal.SIGTERM)
        end = time.monotonic() + 2
        while any(p.poll() is None for p in live) and time.monotonic() < end:
            time.sleep(0.05)
        kill_groups([p for name, p in started if said.get(name) != 0], signal.SIGKILL)
        for _, p in started:
            p.wait()
        for name, _, _ in specs:
            if name not in said:
                continue
            out = sys.stdout if said[name] == 0 else sys.stderr
            if said[name] != 0:
                print(f"FAIL: {name} ({'stopped' if said[name] == 'stopped' else f'rc={said[name]}'})", file=out)
            out.flush()
            log_path = os.path.join(logs, name + '.log')
            if os.path.exists(log_path):
                with open(log_path, 'rb') as f:
                    out.buffer.write(f.read())
                out.flush()
        if dur:
            summary = ' '.join(f'{name}={dur[name]:.1f}s' for name, _, _ in specs if name in dur)
            print(f'[run_parallel] {summary}', file=sys.stdout if code == 0 else sys.stderr)
    return code if code >= 0 else 128 - code


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
