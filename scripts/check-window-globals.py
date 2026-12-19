#!/usr/bin/env python3
"""Static multi-window global state gate for packages/ui/src/*.pion.

Every top-level mutable global in packages/ui/src/*.pion (excluding *_test.pion)
must be one of:
  1. Registered in window_kept.pion (or window_kept_tester / window_kept_* helpers);
  2. Typed as WindowSlot[...] or HostSaid[...];
  3. Annotated with `// invar-process-global: <reason>` on the same line or
     immediately preceding comment block (only for genuine process-wide state).
"""

from __future__ import annotations

import json
import os
import re
import sys
import tempfile
from dataclasses import dataclass
from typing import Iterable


MUTABLE_TYPE_RE = re.compile(
    r"(?:\b(?:signals::)?(?:Ref|Signal|Computed|Keyed)\s*\["
    r"|\b(?:collections::)?(?:OrderedMap|OrderedSet)\s*\["
    r"|\b(?:Map|Array|FixedArray|ByNode)\s*\[)"
)

ALLOWED_TYPE_RE = re.compile(r"\b(?:WindowSlot|HostSaid)\s*\[")

MUTABLE_INIT_RE = re.compile(
    r"\b(?:signals::ref_new|signals::signal|signals::signal_by|signals::signal_ref"
    r"|signals::computed|signals::keyed|collections::ordered_map_new"
    r"|collections::ordered_set_from_array|collections::ordered_set_new|Map::new|ByNode::new|FixedArray::make)\s*\("
)

TOP_STRUCT_RE = re.compile(r"^(?:pub\s+)?struct\s+([A-Za-z_][A-Za-z0-9_]*)\b")
TOP_LET_RE = re.compile(r"^(?:pub\s+)?let\s+([A-Za-z_][A-Za-z0-9_]*)\b")
PROCESS_GLOBAL_RE = re.compile(r"//\s*invar-process-global:\s*(\S.+)")

KEPT_CALL_RE = re.compile(
    r"\b(?:kept_ref|kept_int|kept_bool|kept_str|kept_double|kept_i64|kept_map|kept_set|kept_array|kept_fixed|kept_by_node"
    r"|kept_sig_int|kept_sig_bool|kept_sig_str|kept_sig_double"
    r"|window_kept_ref|window_kept_sref|window_kept_array|window_kept_map"
    r"|window_kept_set|window_kept_std_map)\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\b"
)
KEPT_STRUCT_SPREAD_RE = re.compile(r"\.\.\s*([A-Za-z_][A-Za-z0-9_]*)\s*\}")
KEPT_WINDOW_TAKE_RE = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\.window_take\s*\(")
KEPT_WINDOW_PUT_RE = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\.window_put\s*\(")


@dataclass
class Violation:
    file: str
    line: int
    name: str
    reason: str


def _iter_ui_source_files(ui_src_dir: str) -> list[str]:
    out: list[str] = []
    if not os.path.isdir(ui_src_dir):
        return out
    for name in sorted(os.listdir(ui_src_dir)):
        if not name.endswith(".pion") or name.endswith("_test.pion"):
            continue
        out.append(os.path.join(ui_src_dir, name))
    return out


def _find_mutable_structs(files: Iterable[str]) -> set[str]:
    """Return struct names defined in ui/src that have any `mut` field."""
    mut_structs: set[str] = set()
    for path in files:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            lines = f.readlines()
        i = 0
        n = len(lines)
        while i < n:
            line = lines[i]
            m = TOP_STRUCT_RE.match(line)
            if not m:
                i += 1
                continue
            sname = m.group(1)
            depth = line.count("{") - line.count("}")
            body_lines = [line]
            i += 1
            while i < n and depth > 0:
                cur = lines[i]
                body_lines.append(cur)
                depth += cur.count("{") - cur.count("}")
                i += 1
            for bl in body_lines[1:]:
                code = bl.split("//", 1)[0]
                if re.search(r"\bmut\s+[A-Za-z_]", code):
                    mut_structs.add(sname)
                    break
    return mut_structs


def _find_window_kept_names(files: Iterable[str]) -> set[str]:
    kept: set[str] = set()
    for path in files:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            text = f.read()
        for m in KEPT_CALL_RE.finditer(text):
            kept.add(m.group(1))
        if os.path.basename(path) in ("window_kept.pion", "tester.pion"):
            for m in KEPT_STRUCT_SPREAD_RE.finditer(text):
                kept.add(m.group(1))
            for m in KEPT_WINDOW_TAKE_RE.finditer(text):
                kept.add(m.group(1))
            for m in KEPT_WINDOW_PUT_RE.finditer(text):
                kept.add(m.group(1))
    return kept


def _has_process_global_annotation(lines: list[str], decl_idx: int) -> bool:
    """Check inline comment on decl_idx or contiguous comment lines immediately above."""
    if PROCESS_GLOBAL_RE.search(lines[decl_idx]):
        return True
    j = decl_idx - 1
    while j >= 0:
        stripped = lines[j].strip()
        if stripped.startswith("//"):
            if PROCESS_GLOBAL_RE.search(stripped):
                return True
            j -= 1
            continue
        break
    return False


def _extract_decl_header(lines: list[str], start_idx: int) -> tuple[str, str]:
    """Return (type_annotation, rhs_snippet) for a top-level `let` starting at start_idx."""
    buf: list[str] = []
    n = len(lines)
    depth = 0
    for k in range(start_idx, min(n, start_idx + 12)):
        code = lines[k].split("//", 1)[0]
        buf.append(code)
        depth += code.count("(") + code.count("[") + code.count("{")
        depth -= code.count(")") + code.count("]") + code.count("}")
        if "=" in "".join(buf) and depth <= 0 and k >= start_idx:
            break
    joined = " ".join(s.strip() for s in buf)
    eq_pos = joined.find("=")
    if eq_pos < 0:
        return joined, ""
    lhs = joined[:eq_pos]
    rhs = joined[eq_pos + 1 :]
    colon_pos = lhs.find(":")
    type_part = lhs[colon_pos + 1 :].strip() if colon_pos >= 0 else ""
    return type_part, rhs.strip()


def _compile_mut_struct_res(mut_structs: set[str]) -> tuple[re.Pattern[str] | None, re.Pattern[str] | None]:
    if not mut_structs:
        return None, None
    alt = "|".join(re.escape(s) for s in sorted(mut_structs, key=len, reverse=True))
    return re.compile(rf"\b({alt})\b"), re.compile(rf"\b({alt})\s*::")


def _is_mutable_decl(
    type_part: str,
    rhs: str,
    mut_structs: set[str],
    mut_type_re: re.Pattern[str] | None = None,
    mut_init_re: re.Pattern[str] | None = None,
) -> str | None:
    if ALLOWED_TYPE_RE.search(type_part):
        return None
    if type_part:
        if MUTABLE_TYPE_RE.search(type_part):
            return f"mutable type `{type_part}`"
        if mut_type_re is not None:
            m = mut_type_re.search(type_part)
            if m:
                return f"mutable struct `{m.group(1)}`"
        else:
            for sname in mut_structs:
                if re.search(rf"\b{re.escape(sname)}\b", type_part):
                    return f"mutable struct `{sname}`"
        return None
    if MUTABLE_INIT_RE.search(rhs):
        return "mutable container/ref initializer"
    if rhs.startswith("["):
        return "mutable array literal"
    if mut_init_re is not None:
        m = mut_init_re.search(rhs)
        if m:
            return f"mutable struct `{m.group(1)}` initializer"
    else:
        for sname in mut_structs:
            if re.search(rf"\b{re.escape(sname)}\s*::", rhs):
                return f"mutable struct `{sname}` initializer"
    return None


def check_ui_dir(ui_src_dir: str, repo_root: str | None = None) -> list[Violation]:
    files = _iter_ui_source_files(ui_src_dir)
    mut_structs = _find_mutable_structs(files)
    mut_type_re, mut_init_re = _compile_mut_struct_res(mut_structs)
    kept_names = _find_window_kept_names(files)
    violations: list[Violation] = []

    for path in files:
        rel = os.path.relpath(path, repo_root) if repo_root else path
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            lines = f.readlines()
        brace_depth = 0
        for idx, raw in enumerate(lines):
            code = raw.split("//", 1)[0]
            if brace_depth == 0:
                m = TOP_LET_RE.match(raw)
                if m:
                    name = m.group(1)
                    if not name.startswith("_") and name not in kept_names:
                        type_part, rhs = _extract_decl_header(lines, idx)
                        mut_reason = _is_mutable_decl(type_part, rhs, mut_structs, mut_type_re, mut_init_re)
                        if mut_reason is not None and not _has_process_global_annotation(lines, idx):
                            violations.append(
                                Violation(
                                    file=rel,
                                    line=idx + 1,
                                    name=name,
                                    reason=(
                                        f"top-level mutable state `{name}` ({mut_reason}) is neither registered in "
                                        "window_kept.pion, typed as WindowSlot/HostSaid, nor annotated with "
                                        "`// invar-process-global: <reason>`"
                                    ),
                                )
                            )
            brace_depth += code.count("{") - code.count("}")
            if brace_depth < 0:
                brace_depth = 0
    return violations


def run_self_test() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "src")
        os.makedirs(src)
        with open(os.path.join(src, "window_kept.pion"), "w", encoding="utf-8") as f:
            f.write(
                """
fn window_kept_ui() -> Array[WindowKept] {
  [kept_ref(good_ref, fn() { 0 }), kept_sig_int(good_sig, 0), kept_sig_double(good_sig_d, 1.0), kept_int(good_int, 0), kept_str(good_str, ""), kept_struct(fn() { let h = MutBox::{ ..good_struct }; fn() { good_struct.window_put(h) } }, fn() { () })]
}
"""
            )
        with open(os.path.join(src, "sample.pion"), "w", encoding="utf-8") as f:
            f.write(
                """
struct MutBox {
  mut n : Int
}

struct PureBox {
  n : Int
}

let good_ref : signals::Ref[Int] = signals::ref_new(0)
let good_sig : signals::Ref[signals::Signal[Int]] = signals::ref_new(signals::signal(0))
let good_sig_d : signals::Ref[signals::Signal[Double]] = signals::ref_new(signals::signal(0.0))
let good_int : signals::Ref[Int] = signals::ref_new(0)
let good_str : signals::Ref[String] = signals::ref_new("")
let good_struct : MutBox = MutBox::{ n: 0 }
let good_slot : WindowSlot[Int] = WindowSlot::new(fn() { 0 })
let good_host_said : HostSaid[Bool] = HostSaid::new()
let pure_const : Int = 42
let pure_struct : PureBox = PureBox::{ n: 1 }
// invar-process-global: shared cache across windows
let shared_cache : Map[Int, Int] = Map::new()

let bad_ref : signals::Ref[Int] = signals::ref_new(0)
let bad_map : Map[Int, Int] = Map::new()
let bad_arr : Array[Int] = []
let bad_set = collections::ordered_set_new()
let bad_struct : MutBox = MutBox::{ n: 1 }
// invar-process-global:
let bad_empty_reason : signals::Ref[Int] = signals::ref_new(0)

fn helper() -> Unit {
  let local_ref : signals::Ref[Int] = signals::ref_new(0)
  ignore(local_ref)
}
"""
            )
        with open(os.path.join(src, "ignored_test.pion"), "w", encoding="utf-8") as f:
            f.write("let test_only_ref : signals::Ref[Int] = signals::ref_new(0)\n")

        got = check_ui_dir(src, tmp)
        got_names = sorted(v.name for v in got)
        want_names = ["bad_arr", "bad_empty_reason", "bad_map", "bad_ref", "bad_set", "bad_struct"]
        if got_names != want_names:
            sys.stderr.write(f"self-test failed: got {got_names}, want {want_names}\n")
            return 1
    return 0


def main(argv: list[str]) -> int:
    if "--self-test" in argv:
        rc = run_self_test()
        if rc == 0:
            print("check-window-globals.py self-test OK")
        return rc

    as_json = "--json" in argv
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ui_src_dir = os.path.join(repo_root, "packages", "ui", "src")
    violations = check_ui_dir(ui_src_dir, repo_root)

    if as_json:
        print(
            json.dumps(
                {
                    "ok": len(violations) == 0,
                    "count": len(violations),
                    "violations": [
                        {"file": v.file, "line": v.line, "name": v.name, "reason": v.reason}
                        for v in violations
                    ],
                },
                indent=2,
            )
        )
    else:
        for v in violations:
            print(f"{v.file}:{v.line}: {v.reason}")
        if not violations:
            print("check-window-globals.py: OK (0 unregistered mutable globals)")
    return 0 if not violations else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
