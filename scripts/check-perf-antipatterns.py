#!/usr/bin/env python3
"""Static detector for high-confidence Invar performance antipatterns.

Checks:
  1. `unconditional_before_frame_draw`: `on_before_frame` callback bodies calling
     `draw_mesh_batch`, `shader_run`, or `request_frame` unconditionally at top level
     of the closure (outside `if`/`match`/`guard` branches).
  2. `untracked_overlay_layout`: overlay/floating modifier calls (`over`, `over_xy`,
     `over_at`, `beside`, `beside_slide`) passing `signals::untracked(...)` to layout
     or corner-radius arguments (`radius`, `width`, `height`, `x`, `y`, `edges`).

Usage:
  python3 scripts/check-perf-antipatterns.py [--root <dir>] [--json] [--self-test]
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
import tempfile
from dataclasses import dataclass, asdict
from typing import List, Optional, Tuple


@dataclass
class Finding:
    rule: str
    file: str
    line: int
    snippet: str
    fix: str


def strip_comments_and_strings(src: str) -> str:
    """Replace comments and string literal contents with spaces, preserving newlines and offsets."""
    out = list(src)
    n = len(src)
    i = 0
    while i < n:
        ch = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            out[i] = " "
            out[i + 1] = " "
            i += 2
            while i < n and src[i] != "\n":
                out[i] = " "
                i += 1
            continue
        if ch == "/" and nxt == "*":
            out[i] = " "
            out[i + 1] = " "
            i += 2
            while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                if src[i] != "\n":
                    out[i] = " "
                i += 1
            if i + 1 < n:
                out[i] = " "
                out[i + 1] = " "
                i += 2
            continue
        if ch == '"':
            out[i] = " "
            i += 1
            while i < n:
                c = src[i]
                if c == "\\":
                    out[i] = " "
                    if i + 1 < n and src[i + 1] != "\n":
                        out[i + 1] = " "
                    i += 2
                    continue
                if c == '"':
                    out[i] = " "
                    i += 1
                    break
                if c != "\n":
                    out[i] = " "
                i += 1
            continue
        i += 1
    return "".join(out)


def find_matching_delim(text: str, start: int, open_ch: str, close_ch: str) -> int:
    depth = 0
    i = start
    n = len(text)
    while i < n:
        if text[i] == open_ch:
            depth += 1
        elif text[i] == close_ch:
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def line_of(src: str, pos: int) -> int:
    return src.count("\n", 0, pos) + 1


def snippet_at(src: str, line: int) -> str:
    lines = src.splitlines()
    if 1 <= line <= len(lines):
        return lines[line - 1].strip()[:160]
    return ""


BEFORE_FRAME_RE = re.compile(r"\bon_before_frame\s*\(")
BEFORE_FRAME_CALL_RE = re.compile(r"\b(?:draw_mesh_batch|shader_run|h_request_frame(?:_here|_on|_for)?|request_frame(?:_here|_on|_for)?)\s*\(")
COND_PREFIX_RE = re.compile(r"\b(?:if|else|match|while|for|guard)\b[^{;\n]*$")
GUARD_EARLY_RE = re.compile(r"\bguard\b")
OVERLAY_UNTRACKED_RE = re.compile(
    r"\b(?:over|over_xy|over_at|beside|beside_slide)\s*\("
)
UNTRACKED_LAYOUT_ARG_RE = re.compile(
    r"\b(?:radius|corners|width|height|x|y|edges)\s*=\s*(?:signals::)?untracked\s*\("
)


def scan_top_level_unconditional_calls(cleaned_body: str, body_start: int) -> List[Tuple[int, str]]:
    """Find offending calls at brace depth 0 of a closure body, ignoring guarded/conditional blocks."""
    hits: List[Tuple[int, str]] = []
    # Skip bodies with an early return/guard clause before the call; those are gated hooks.
    depth = 0
    paren_depth = 0
    seen_guard_exit = False
    i = 0
    n = len(cleaned_body)
    stmt_start = 0
    while i < n:
        ch = cleaned_body[i]
        if ch == "{":
            if depth == 0 and paren_depth == 0:
                prefix = cleaned_body[stmt_start:i]
                block_end = find_matching_delim(cleaned_body, i, "{", "}")
                block_body = cleaned_body[i + 1 : block_end] if block_end > i else ""
                if GUARD_EARLY_RE.search(prefix) or re.search(r"\breturn\b", block_body):
                    seen_guard_exit = True
            depth += 1
        elif ch == "}":
            depth = max(0, depth - 1)
            if depth == 0:
                stmt_start = i + 1
        elif ch == "(":
            paren_depth += 1
        elif ch == ")":
            paren_depth = max(0, paren_depth - 1)
        elif ch == "\n" and depth == 0 and paren_depth == 0:
            stmt_start = i + 1
        if depth == 0 and paren_depth == 0 and not seen_guard_exit:
            m = BEFORE_FRAME_CALL_RE.match(cleaned_body, i)
            if m:
                prefix = cleaned_body[stmt_start:i]
                if not COND_PREFIX_RE.search(prefix):
                    hits.append((body_start + i, m.group(0).rstrip("( ")))
        i += 1
    return hits


def scan_file(path: str, rel: str) -> List[Finding]:
    try:
        with open(path, "r", encoding="utf-8") as f:
            src = f.read()
    except OSError:
        return []
    cleaned = strip_comments_and_strings(src)
    findings: List[Finding] = []

    for m in BEFORE_FRAME_RE.finditer(cleaned):
        paren_open = m.end() - 1
        paren_close = find_matching_delim(cleaned, paren_open, "(", ")")
        if paren_close < 0:
            continue
        args = cleaned[paren_open + 1 : paren_close]
        fn_match = re.search(r"\bfn\b", args)
        if fn_match is None:
            continue
        fn_pos = fn_match.start()
        brace_rel = args.find("{", fn_pos)
        if brace_rel < 0:
            continue
        body_open = paren_open + 1 + brace_rel
        body_close = find_matching_delim(cleaned, body_open, "{", "}")
        if body_close < 0:
            continue
        body = cleaned[body_open + 1 : body_close]
        for abs_pos, callee in scan_top_level_unconditional_calls(body, body_open + 1):
            ln = line_of(src, abs_pos)
            findings.append(
                Finding(
                    rule="unconditional_before_frame_draw",
                    file=rel,
                    line=ln,
                    snippet=snippet_at(src, ln),
                    fix=f"Gate `{callee}` behind a dirty/state/clock check instead of calling unconditionally inside on_before_frame",
                )
            )

    for m in OVERLAY_UNTRACKED_RE.finditer(cleaned):
        paren_open = m.end() - 1
        paren_close = find_matching_delim(cleaned, paren_open, "(", ")")
        if paren_close < 0:
            continue
        args = cleaned[paren_open + 1 : paren_close]
        for um in UNTRACKED_LAYOUT_ARG_RE.finditer(args):
            ln = line_of(src, paren_open + 1 + um.start())
            findings.append(
                Finding(
                    rule="untracked_overlay_layout",
                    file=rel,
                    line=ln,
                    snippet=snippet_at(src, ln),
                    fix="Pass a reactive signal/closure instead of signals::untracked(...) for overlay layout or corner radius",
                )
            )

    return findings


def scan_repo(root: str) -> List[Finding]:
    findings: List[Finding] = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in (".git", ".pion", "out", "build", "target", "node_modules")]
        for fn in sorted(filenames):
            if not fn.endswith(".pion") or fn.endswith("_test.pion"):
                continue
            full = os.path.join(dirpath, fn)
            rel = os.path.relpath(full, root)
            findings.extend(scan_file(full, rel))
    return findings


def run_self_test() -> int:
    with tempfile.TemporaryDirectory() as td:
        bad_path = os.path.join(td, "bad.pion")
        good_path = os.path.join(td, "good.pion")
        with open(bad_path, "w", encoding="utf-8") as f:
            f.write(
                """
fn setup() -> Unit {
  let _ = on_before_frame(fn() {
    h_request_frame()
  }, owner="bad", loc="bad.pion:3")
  let _ = ui::on_before_frame(fn() {
    tgt.draw_mesh_batch(true, v, 0, idx, 0, cmds, 0)
  })
  let _ = on_before_frame(fn() {
    if x { foo() }; h_request_frame(); return
  }, owner="early_ret_after", loc="bad.pion:10")
  let _ = box.over(true, radius=signals::untracked(fn() { 12.0 }))
}
"""
            )
        with open(good_path, "w", encoding="utf-8") as f:
            f.write(
                """
fn setup() -> Unit {
  let _ = on_before_frame(fn() {
    if dirty.v {
      dirty.v = false
      h_request_frame()
    }
  })
  let _ = on_before_frame(fn() {
    if !active.v { return }
    let _ = sh.run(tgt)
  })
  let _ = on_before_frame(fn() {
    guard active.v else { return }
    let _ = sh.run(tgt)
  })
  let _ = on_before_frame(my_fn_helper, owner="fn_cb")
  // Comment mentioning on_before_frame(fn() { request_frame() })
  let _ = box.over(true, edges=(Some(16.0), None, Some(16.0), Some(12.0)))
}
"""
            )
        bad_hits = scan_file(bad_path, "bad.pion")
        good_hits = scan_file(good_path, "good.pion")
        bad_rules = sorted(h.rule for h in bad_hits)
        if bad_rules != [
            "unconditional_before_frame_draw",
            "unconditional_before_frame_draw",
            "unconditional_before_frame_draw",
            "untracked_overlay_layout",
        ]:
            print(f"FAIL: unexpected bad_rules={bad_rules}", file=sys.stderr)
            return 1
        if good_hits:
            print(f"FAIL: unexpected good_hits={good_hits}", file=sys.stderr)
            return 1
    print("OK: check-perf-antipatterns self-test passed (4 positive, 0 false positives)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=".")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return run_self_test()
    findings = scan_repo(args.root)
    if args.json:
        print(json.dumps({"ok": len(findings) == 0, "findings": [asdict(f) for f in findings]}, indent=2))
    else:
        for f in findings:
            print(f'[PERF_LINT] rule={f.rule} loc="{f.file}:{f.line}" fix="{f.fix}"')
    return 0 if not findings else 1


if __name__ == "__main__":
    raise SystemExit(main())
