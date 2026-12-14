#!/usr/bin/env python3
"""Ratchet on how instance clip slots are written and read in `packages/ui` and `packages/damage`.

An instance is 64 floats. What cuts it lives in three places that must move together:
its square cut (16-19), its first rounded shape (radii 24-27, smoothness 28-31, rect 60-63)
and a second one (rect 40-43, radii 44-47, smoothness 48-51; negative radii a cut-out).
The square cut is grown by clip_aa_room round a rounded shape, so code that writes or reads
16-19 alone has left the rounded shapes behind more than once. This script holds the line:

1. Bare subscript writes `x[b + N] =` (also `+=`, `-=`, ... and `x[b + N + j] =`) with N in
   16-19, 40-51 or 60-63, counted per non-test file, may not grow past the reviewed baseline
   in `scripts/inst-slots-baseline.json`. Lowering a count is fine (tighten the baseline with
   `--write-baseline`); raising one means a reviewer looked at the new writes and updated it.
2. No copy (`blit_to`, `arr_unsafe_blit_fixed`) whose length, by `len=` or by position, is a
   literal 36 or 60 or one of them times something (`len=n * 60`): an instance copied as its old
   36 or 60 floats drops its rounded shapes (copy `inst_size` floats).
3. The Tester, the audit gates and native views read what an instance can show through
   `inst_seen_clip`, never 16-19 alone: bare reads there are allowed only in the functions
   listed in READ_ALLOWED (a raw export of the numbers, a check that no clip was set at all).

Zero dependencies (Python 3 standard library). Exit status 0 when clean, 1 otherwise.

  python3 scripts/check-inst-slots.py [--json] [--write-baseline] [--self-test] [repo_root]
"""

import argparse
import glob
import json
import os
import re
import sys
import tempfile

SCAN_DIRS = ("packages/ui/src", "packages/damage/src")
BASELINE = "scripts/inst-slots-baseline.json"
SLOTS = set(range(16, 20)) | set(range(40, 52)) | set(range(60, 64))

# `name[<any base> + N]` or `name[<any base> + N + more]` followed by an assignment (not `==`): the base may be an
# expression (`self.inst[k * inst_size + 16]`), N the first literal added to it.
ASSIGN = r"[ \t]*(?:=(?!=)|\+=|-=|\*=|/=)"
WRITE = re.compile(r"\[[^\]\[\n]*?\+[ \t]*(\d+)\b(?:[ \t]*\+[ \t]*[^\]\[\n]+)?\]" + ASSIGN)
SQUARE_READ = re.compile(r"\[[^\]\[\n]*?\+[ \t]*(1[6-9])\b(?:[ \t]*\+[ \t]*[^\]\[\n]+)?\](?!" + ASSIGN + ")")
# copies and where their length is: `len=` or the n-th argument (counted from 0, the receiver of a method not counted)
BLITS = {"blit_to": 3, "arr_unsafe_blit_fixed": 4}
BLIT_CALL = re.compile(r"\b(blit_to|arr_unsafe_blit_fixed)\s*\(")
SHORT_LEN = re.compile(r"(?<![\w.])(36|60)(?![\w.])")


def call_args(code, at):
    """The top-level arguments of the call whose `(` is at `at` (parentheses and brackets balanced), and where it ends."""
    depth = 0
    args = []
    cur = []
    i = at
    while i < len(code):
        ch = code[i]
        if ch in "([{":
            depth += 1
            if depth > 1:
                cur.append(ch)
        elif ch in ")]}":
            depth -= 1
            if depth == 0:
                args.append("".join(cur).strip())
                return args, i
            cur.append(ch)
        elif ch == "," and depth == 1:
            args.append("".join(cur).strip())
            cur = []
        else:
            cur.append(ch)
        i += 1
    return args, i


def short_blits_in(code):
    """Offsets of copies whose length is a literal 36 or 60, or one of them times something."""
    out = []
    for m in BLIT_CALL.finditer(code):
        args, _ = call_args(code, m.end() - 1)
        length = None
        for a in args:
            kw = re.match(r"len\s*=\s*(.+)$", a, re.S)
            if kw:
                length = kw.group(1)
        if length is None:
            n = BLITS[m.group(1)]
            positional = [a for a in args if not re.match(r"\w+\s*[=~]", a)]
            if len(positional) > n:
                length = positional[n]
        if length is not None and SHORT_LEN.search(length):
            out.append(m.start())
    return out


FN = re.compile(r"^(?:pub\s+)?fn\s+([A-Za-z_][\w:]*)")

READ_FILES = ("packages/ui/src/tester*.pion", "packages/ui/src/audit_gates.pion", "packages/ui/src/native.pion")
# (file, function): what reads 16-19 bare there, and why that is not what an instance can show.
READ_ALLOWED = {
    # every number of each instance written out as it is (a raw dump, as drawn_instances)
    ("packages/ui/src/tester_export.pion", "Tester::frame_export"),
    # 16-19 all 0 is "no clip set at all"; what is seen is then read through inst_seen_clip
    ("packages/ui/src/tester.pion", "Tester::drawn_glass_cut"),
}


def code_of(line):
    """The line without its `//` comment (a `//` inside a string literal is rare enough here to ignore)."""
    at = line.find("//")
    return line if at < 0 else line[:at]


def source_files(root):
    out = []
    for d in SCAN_DIRS:
        for f in sorted(glob.glob(os.path.join(root, d, "*.pion"))):
            if not f.endswith("_test.pion"):
                out.append(f)
    return out


def rel(root, f):
    return os.path.relpath(f, root).replace(os.sep, "/")


def scan(root):
    writes = {}
    short_blits = []
    for f in source_files(root):
        r = rel(root, f)
        with open(f, encoding="utf-8") as fh:
            lines = fh.read().split("\n")
        # (one pass over the file's code, comments cut: a pattern run line by line costs ten times as much)
        code = "\n".join(code_of(line) for line in lines)
        n = sum(1 for m in WRITE.finditer(code) if int(m.group(1)) in SLOTS)
        if "blit" in code:
            for at in short_blits_in(code):
                no = code.count("\n", 0, at) + 1
                short_blits.append({"file": r, "line": no, "text": lines[no - 1].strip()})
        if n:
            writes[r] = n
    reads = []
    seen = set()
    for pat in READ_FILES:
        for f in sorted(glob.glob(os.path.join(root, pat))):
            if f.endswith("_test.pion") or f in seen:
                continue
            seen.add(f)
            r = rel(root, f)
            fn = ""
            with open(f, encoding="utf-8") as fh:
                for no, line in enumerate(fh, 1):
                    m = FN.match(line)
                    if m:
                        fn = m.group(1)
                    code = code_of(line)
                    if SQUARE_READ.search(code) and (r, fn) not in READ_ALLOWED:
                        reads.append({"file": r, "line": no, "fn": fn, "text": line.strip()[:160]})
    return writes, short_blits, reads


# (what the patterns must catch and must not: --self-test)
SELF_TEST_UI = """fn f() {
  self.inst[k * inst_size + 16] = 1.0f
  a[b + 60 + j] = 0.0f
  a[b + 41] += dy
  a[b + 16] == 0.0f
  // a[b + 17] = 2.0f in a comment
  a[b + 20] = 0.0f
  c.inst.blit_to(d, len=n * 60)
  c.inst.blit_to(d, len=60 * n)
  c.inst.blit_to(d, 0, 0, 36)
  collections::arr_unsafe_blit_fixed(s, 0, d, f(1, 2), 60)
  c.inst.blit_to(d, len=inst_size * n)
  c.inst.blit_to(d, 0, 60, n)
}
"""
SELF_TEST_NATIVE = """fn g() {
  let x = a[b + 16 + j]
  let y = self.inst[k * inst_size + 19].to_double()
  let (x0, y0, x1, y1) = inst_seen_clip(a, b)
  let z = a[b + 20]
}
"""


def self_test():
    with tempfile.TemporaryDirectory() as root:
        os.makedirs(os.path.join(root, "packages/ui/src"))
        with open(os.path.join(root, "packages/ui/src/x.pion"), "w", encoding="utf-8") as fh:
            fh.write(SELF_TEST_UI)
        with open(os.path.join(root, "packages/ui/src/native.pion"), "w", encoding="utf-8") as fh:
            fh.write(SELF_TEST_NATIVE)
        writes, short_blits, reads = scan(root)
    want = ({"packages/ui/src/x.pion": 3}, [8, 9, 10, 11], [2, 3])
    got = (writes, [b["line"] for b in short_blits], [r["line"] for r in reads])
    print("check-inst-slots self-test: " + ("ok" if got == want else "FAILED: got %r, want %r" % (got, want)))
    return 0 if got == want else 1


def main():
    ap = argparse.ArgumentParser(description="Ratchet on instance clip slot writes and reads")
    ap.add_argument("root", nargs="?", default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    ap.add_argument("--json", action="store_true", help="print a JSON report")
    ap.add_argument("--write-baseline", action="store_true", help="write the current counts as the baseline")
    ap.add_argument("--self-test", action="store_true", help="check the patterns against known lines")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    root = os.path.abspath(args.root)
    writes, short_blits, reads = scan(root)
    base_path = os.path.join(root, BASELINE)

    if args.write_baseline:
        with open(base_path, "w", encoding="utf-8") as fh:
            json.dump({"total": sum(writes.values()), "files": dict(sorted(writes.items()))}, fh, indent=2)
            fh.write("\n")
        print("check-inst-slots: wrote %s (%d writes in %d files)" % (BASELINE, sum(writes.values()), len(writes)))
        return 0

    try:
        with open(base_path, encoding="utf-8") as fh:
            baseline = json.load(fh).get("files", {})
    except FileNotFoundError:
        baseline = {}
    grown = []
    lower = []
    for f in sorted(set(writes) | set(baseline)):
        now, was = writes.get(f, 0), baseline.get(f, 0)
        if now > was:
            grown.append({"file": f, "baseline": was, "now": now})
        elif now < was:
            lower.append({"file": f, "baseline": was, "now": now})
    ok = not grown and not short_blits and not reads
    report = {
        "ok": ok,
        "writes_total": sum(writes.values()),
        "baseline_total": sum(baseline.values()),
        "writes_grown": grown,
        "writes_lower": lower,
        "short_blits": short_blits,
        "square_reads": reads,
    }
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(
            "check-inst-slots: %d bare clip-slot writes (baseline %d) in %d files; %d short blits; %d bare square-cut reads"
            % (report["writes_total"], report["baseline_total"], len(writes), len(short_blits), len(reads))
        )
        for g in grown:
            print("  writes grown: %s %d > %d (review the new writes, then --write-baseline)" % (g["file"], g["now"], g["baseline"]))
        for l in lower:
            print("  writes lower: %s %d < %d (tighten with --write-baseline)" % (l["file"], l["now"], l["baseline"]))
        for b in short_blits:
            print("  short blit (copy inst_size floats): %s:%d: %s" % (b["file"], b["line"], b["text"]))
        for r in reads:
            print("  bare 16-19 read (use inst_seen_clip): %s:%d in %s: %s" % (r["file"], r["line"], r["fn"] or "?", r["text"]))
        print("check-inst-slots: " + ("ok" if ok else "FAILED"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
