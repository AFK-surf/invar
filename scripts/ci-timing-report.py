#!/usr/bin/env python3
"""Print how long each CI sub-task took and how many cores were busy, from what the job wrote to RUNNER_TEMP."""
import os

tmp = os.environ.get("RUNNER_TEMP", "/tmp")
start = int(os.environ.get("JOB_START_EPOCH", "0") or 0)

timings = os.path.join(tmp, "timings.txt")
if os.path.exists(timings):
    rows = [ln.split() for ln in open(timings) if ln.strip()]
    rows.sort(key=lambda r: -int(r[1].rstrip("s")))
    print("== sub-task wall time ==")
    for r in rows:
        print("  %-18s %6s  %s" % (r[0], r[1], " ".join(r[2:])))

cache_stats = os.path.join(tmp, "ccache-stats.txt")
if os.path.exists(cache_stats):
    print("== compiler cache (ccache) ==")
    for ln in open(cache_stats):
        if ln.strip():
            print("  " + ln.strip())

cpu = os.path.join(tmp, "cpu.log")
if os.path.exists(cpu):
    ncpu = os.cpu_count() or 1
    samples = []
    prev = None
    # macOS only (the sampler's top rows): per-process %CPU and the PhysMem line of each sample.
    procs = {}
    proc_ts = set()
    sys_pct = []
    mem_lines = []
    for ln in open(cpu, errors="replace"):
        parts = ln.split()
        if len(parts) < 3 or not parts[0].isdigit():
            continue
        ts = int(parts[0])
        if parts[1] == "proc":
            try:
                pct = float(parts[2])
            except ValueError:
                continue
            name = " ".join(parts[3:]) or "?"
            procs[name] = procs.get(name, 0.0) + pct
            proc_ts.add(ts)
            continue
        if parts[1] == "mem":
            mem_lines.append(" ".join(parts[2:]))
            continue
        if parts[1] == "cpu":
            v = [int(x) for x in parts[2:10]]
            idle, total = v[3] + v[4], sum(v)
            if prev and total > prev[0]:
                samples.append((ts, ncpu * (1.0 - (idle - prev[1]) / (total - prev[0]))))
            prev = (total, idle)
        elif "idle" in ln and "sys," in ln:
            idle = float(ln.split("sys,")[1].split("%")[0])
            samples.append((ts, ncpu * (100.0 - idle) / 100.0))
            try:
                sys_pct.append(float(ln.split("user,")[1].split("%")[0]))
            except (IndexError, ValueError):
                pass
    buckets = {}
    for ts, busy in samples:
        buckets.setdefault((ts - start) // 10, []).append(busy)
    print("== busy cores of %d, by 10 s from the job's start ==" % ncpu)
    for k in sorted(buckets):
        avg = sum(buckets[k]) / len(buckets[k])
        print("  %4d-%4d s  %4.1f  %s" % (k * 10, k * 10 + 10, avg, "#" * int(round(avg * 10))))
    if procs:
        # Each row is one sample's %CPU of one process (100 = a core), so core-seconds = sum(%) / 100 * the interval.
        stamps = sorted({ts for ts, _ in samples}) or sorted(proc_ts)
        gaps = sorted(b - a for a, b in zip(stamps, stamps[1:]) if b > a)
        step = gaps[len(gaps) // 2] if gaps else 2
        busy_total = sum(b for _, b in samples) * step
        print("== busiest processes, core-seconds (top's 8 busiest per %d s sample; busy cores total %.0f) ==" % (step, busy_total))
        for name, pct in sorted(procs.items(), key=lambda kv: -kv[1])[:15]:
            print("  %-18s %7.1f" % (name, pct / 100.0 * step))
        if sys_pct:
            print("  (kernel: %.0f%% sys of all cores on average)" % (sum(sys_pct) / len(sys_pct)))
    if mem_lines:
        def _mb(tok):
            tok = tok.strip().rstrip(",.)")
            mult = {"B": 1.0 / (1024 * 1024), "K": 1.0 / 1024, "M": 1.0, "G": 1024.0, "T": 1024.0 * 1024}.get(tok[-1:], None)
            try:
                return float(tok[:-1]) * mult if mult else float(tok) / (1024 * 1024)
            except ValueError:
                return None
        peak_comp, least_unused = None, None
        for m in mem_lines:
            toks = m.replace("(", " ").split()
            for i, t in enumerate(toks):
                if t.startswith("compressor") and i > 0:
                    v = _mb(toks[i - 1])
                    if v is not None:
                        peak_comp = v if peak_comp is None else max(peak_comp, v)
                if t.startswith("unused") and i > 0:
                    v = _mb(toks[i - 1])
                    if v is not None:
                        least_unused = v if least_unused is None else min(least_unused, v)
        print("== memory (top PhysMem) ==")
        if peak_comp is not None:
            print("  peak compressor %.0f MB" % peak_comp)
        if least_unused is not None:
            print("  least unused    %.0f MB" % least_unused)
        print("  last sample: " + mem_lines[-1])
