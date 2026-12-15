#!/usr/bin/env python3
"""Auto-generate and drift-check Invar's root `llms.txt` directly from Pion source.

Modes:
  python3 scripts/gen_llms.py             Generate repo-root `llms.txt` from source.
  python3 scripts/gen_llms.py --check     Verify `llms.txt` matches source, structure, and <= 35 KB budget.
  python3 scripts/gen_llms.py --self-test Run hermetic parser, drift, recipe, and budget tests in a temp dir.
"""

from __future__ import annotations

import argparse
import difflib
import os
import re
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

MAX_BYTES = 35 * 1024  # 35840 bytes hard budget

EXPECTED_SECTIONS = (
    "## Pion-JSX & Primitives Quick Rules",
    "## 1. ui JSX Core Primitives",
    "## 2. ui_svg Declarative SVG Primitives",
    "## 3. paint Vector & Surface Primitives",
    "## 4. view Core Types & Builder Methods",
    "## 5. signals Core Reactive API",
    "## 6. Verified Pion-JSX Recipes",
)

VIEW_CORE_TYPES = (
    "Edge",
    "Live",
    "Lies",
    "Along",
    "Cursor",
    "DragIs",
    "Drag",
    "Room",
)

ROOM_METHODS = (
    "Room::width",
    "Room::height",
    "Room::tall",
)

VIEW_METHOD_GROUPS: Tuple[Tuple[str, Tuple[str, ...]], ...] = (
    (
        "Layout & Sizing",
        (
            "View::box",
            "View::row",
            "View::fill",
            "View::center",
            "View::rigid",
            "View::width",
            "View::width_share",
            "View::height",
            "View::height_share",
            "View::min_width",
            "View::min_height",
            "View::max_width",
            "View::max_height",
            "View::aspect",
            "View::grow",
            "View::shrink",
            "View::basis",
            "View::pad",
            "View::padding",
            "View::gap",
            "View::wraps",
            "View::lies_along",
            "View::lines_up",
            "View::fills_across",
            "View::lined_up",
            "View::order",
            "View::margin_auto",
        ),
    ),
    (
        "Overlay & Positioning",
        (
            "View::over",
            "View::over_at",
            "View::over_edges",
            "View::offset",
            "View::beside",
        ),
    ),
    (
        "Visuals, Shapes & Clip",
        (
            "View::ground",
            "View::gradient",
            "View::inset_shadows",
            "View::edge",
            "View::radius",
            "View::circular_corners",
            "View::shapes",
            "View::alpha",
            "View::group_alpha",
            "View::blur",
            "View::clip",
            "View::cut",
            "View::laid_nowhere",
            "View::cursor",
        ),
    ),
    (
        "Interaction & Scrub",
        (
            "View::on_press",
            "View::on_drag",
            "View::on_scrub",
            "View::on_wheel",
            "View::on_key",
            "View::on_focused_key",
        ),
    ),
    (
        "Reactivity & Lifecycle",
        (
            "View::show",
            "View::pick",
            "View::each",
            "View::by_room",
            "View::reacts",
            "View::owns",
            "View::memo",
        ),
    ),
)

SIGNALS_CORE_FNS: Tuple[str, ...] = (
    "signal",
    "signal_ref",
    "signal_by",
    "Signal::get",
    "Signal::set",
    "Signal::update",
    "Signal::untracked",
    "Signal::toggle",
    "Signal::read",
    "Signal::watched",
    "ReadSignal::get",
    "ReadSignal::untracked",
    "ReadSignal::map",
    "computed",
    "computed_ref",
    "computed_by",
    "Computed::get",
    "Computed::peek",
    "Computed::untracked",
    "Computed::read",
    "Computed::dispose",
    "memo",
    "memo_by",
    "derived_signal",
    "optimistic",
    "action",
    "effect",
    "effect_cleanup",
    "batch",
    "untracked",
    "on_cleanup",
    "ref_new",
)


class GenError(RuntimeError):
    """Raised when source parsing, recipe extraction, or validation fails."""


@dataclass(frozen=True)
class Param:
    name: str
    kind: str  # "!" required, "~" defaulted, "?" optional
    type_str: str
    default: Optional[str]
    is_into: bool
    is_labeled: bool

    def format_compact(self) -> str:
        prefix = "into " if self.is_into else ""
        if self.kind == "?":
            return f"{prefix}{self.name}?: {self.type_str}"
        if self.kind == "~":
            if self.default is not None:
                return f"{prefix}{self.name}~: {self.type_str} = {self.default}"
            return f"{prefix}{self.name}~: {self.type_str}"
        if self.is_labeled:
            return f"{prefix}{self.name}!: {self.type_str}"
        return f"{prefix}{self.name}: {self.type_str}"

    def format_jsx_prop(self) -> str:
        if self.kind == "?":
            return f"`{self.name}?`: `{self.type_str}`"
        if self.kind == "~":
            return f"`{self.name}~`: `{self.type_str}`"
        return f"`{self.name}!`: `{self.type_str}`"


@dataclass(frozen=True)
class FnDecl:
    name: str
    generics: str
    params: Tuple[Param, ...]
    ret_type: str
    doc: str
    source: str

    def format_signature(self) -> str:
        gen = f"[{self.generics}]" if self.generics else ""
        parts = []
        for p in self.params:
            if p.name == "self":
                continue
            if p.name == "loc" and p.kind == "~":
                continue
            parts.append(p.format_compact())
        args = ", ".join(parts)
        ret = f" -> {self.ret_type}" if self.ret_type else ""
        return f"{self.name}{gen}({args}){ret}"


@dataclass(frozen=True)
class TypeDecl:
    kind: str  # "enum" or "struct"
    name: str
    generics: str
    members: Tuple[str, ...]
    doc: str
    source: str

    def format_compact(self) -> str:
        gen = f"[{self.generics}]" if self.generics else ""
        if self.kind == "enum":
            body = " | ".join(self.members)
            return f"enum {self.name}{gen} {{ {body} }}"
        if self.members:
            body = ", ".join(self.members)
            return f"struct {self.name}{gen} {{ {body} }}"
        return f"struct {self.name}{gen} (opaque)"


@dataclass(frozen=True)
class Recipe:
    title: str
    code: str


def _skip_string(text: str, i: int) -> int:
    """Advance past a double-quoted or single-quoted literal starting at index i."""
    quote = text[i]
    n = len(text)
    i += 1
    while i < n:
        ch = text[i]
        if ch == "\\":
            i += 2
            continue
        if ch == quote:
            return i + 1
        i += 1
    return n


def _skip_ws_and_comments(text: str, i: int) -> int:
    n = len(text)
    while i < n:
        ch = text[i]
        if ch in " \t\r\n":
            i += 1
        elif ch == "/" and i + 1 < n and text[i + 1] == "/":
            nl = text.find("\n", i + 2)
            i = n if nl == -1 else nl + 1
        elif ch == "/" and i + 1 < n and text[i + 1] == "*":
            end = text.find("*/", i + 2)
            i = n if end == -1 else end + 2
        else:
            break
    return i


def _find_matching(text: str, start: int, open_ch: str, close_ch: str) -> int:
    """Find the matching close_ch for open_ch at `start`, aware of strings and comments."""
    if start >= len(text) or text[start] != open_ch:
        raise GenError(f"Expected '{open_ch}' at offset {start}")
    depth = 0
    i = start
    n = len(text)
    while i < n:
        ch = text[i]
        if ch in ('"', "'"):
            i = _skip_string(text, i)
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            nl = text.find("\n", i + 2)
            i = n if nl == -1 else nl + 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            end = text.find("*/", i + 2)
            i = n if end == -1 else end + 2
            continue
        if ch == open_ch:
            depth += 1
        elif ch == close_ch:
            depth -= 1
            if depth == 0:
                return i
        i += 1
    raise GenError(f"Unclosed '{open_ch}' starting at offset {start}")


def _strip_comments(text: str) -> str:
    """Remove // and /* */ comments while preserving string/char literals."""
    out: List[str] = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        if ch in ('"', "'"):
            end = _skip_string(text, i)
            out.append(text[i:end])
            i = end
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            nl = text.find("\n", i + 2)
            if nl == -1:
                break
            out.append("\n")
            i = nl + 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            end = text.find("*/", i + 2)
            if end == -1:
                break
            out.append(" ")
            i = end + 2
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def _split_top_level(text: str, sep: str = ",") -> List[str]:
    """Split `text` by `sep` at bracket depth 0, respecting strings and comments."""
    cleaned = _strip_comments(text)
    parts: List[str] = []
    buf: List[str] = []
    depth_paren = 0
    depth_brack = 0
    depth_brace = 0
    i = 0
    n = len(cleaned)
    while i < n:
        ch = cleaned[i]
        if ch in ('"', "'"):
            end = _skip_string(cleaned, i)
            buf.append(cleaned[i:end])
            i = end
            continue
        if ch == "(":
            depth_paren += 1
        elif ch == ")":
            depth_paren -= 1
        elif ch == "[":
            depth_brack += 1
        elif ch == "]":
            depth_brack -= 1
        elif ch == "{":
            depth_brace += 1
        elif ch == "}":
            depth_brace -= 1
        elif ch == sep and depth_paren == 0 and depth_brack == 0 and depth_brace == 0:
            part = "".join(buf).strip()
            if part:
                parts.append(part)
            buf = []
            i += 1
            continue
        buf.append(ch)
        i += 1
    tail = "".join(buf).strip()
    if tail:
        parts.append(tail)
    return parts


def _find_top_level_char(text: str, target: str) -> int:
    """Find first occurrence of `target` at bracket depth 0 (outside strings)."""
    depth_paren = 0
    depth_brack = 0
    depth_brace = 0
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        if ch in ('"', "'"):
            i = _skip_string(text, i)
            continue
        if ch == "(":
            depth_paren += 1
        elif ch == ")":
            depth_paren -= 1
        elif ch == "[":
            depth_brack += 1
        elif ch == "]":
            depth_brack -= 1
        elif ch == "{":
            depth_brace += 1
        elif ch == "}":
            depth_brace -= 1
        elif ch == target and depth_paren == 0 and depth_brack == 0 and depth_brace == 0:
            # Avoid matching '::' when searching for ':'
            if target == ":" and ((i + 1 < n and text[i + 1] == ":") or (i > 0 and text[i - 1] == ":")):
                i += 1
                continue
            # Avoid matching '==' or '=>' or '!=' or '<=' or '>=' when searching for '='
            if target == "=":
                prev_ch = text[i - 1] if i > 0 else ""
                next_ch = text[i + 1] if i + 1 < n else ""
                if prev_ch in ("=", "!", "<", ">") or next_ch in ("=", ">"):
                    i += 1
                    continue
            return i
        i += 1
    return -1


def _normalize_ws(text: str) -> str:
    return re.sub(r"\s+", " ", text.strip())


def _parse_param(raw: str) -> Param:
    s = _normalize_ws(raw)
    is_into = False
    if s.startswith("into "):
        is_into = True
        s = s[len("into ") :].strip()
    colon_idx = _find_top_level_char(s, ":")
    if colon_idx == -1:
        raise GenError(f"Parameter missing type annotation: {raw!r}")
    lhs = s[:colon_idx].strip()
    rhs = s[colon_idx + 1 :].strip()

    eq_idx = _find_top_level_char(rhs, "=")
    if eq_idx != -1:
        type_str = _normalize_ws(rhs[:eq_idx])
        default: Optional[str] = _normalize_ws(rhs[eq_idx + 1 :])
    else:
        type_str = _normalize_ws(rhs)
        default = None

    if lhs.endswith("?"):
        name = lhs[:-1].strip()
        kind = "?"
        is_labeled = True
    elif lhs.endswith("~"):
        name = lhs[:-1].strip()
        kind = "~" if default is not None else "!"
        is_labeled = True
    else:
        name = lhs
        kind = "~" if default is not None else "!"
        is_labeled = False

    return Param(
        name=name,
        kind=kind,
        type_str=type_str,
        default=default,
        is_into=is_into,
        is_labeled=is_labeled,
    )


def _extract_doc_before(text: str, decl_offset: int) -> str:
    """Extract the first sentence of the `///` doc block immediately preceding `decl_offset`."""
    prefix = text[:decl_offset]
    lines = prefix.splitlines()
    doc_lines: List[str] = []
    idx = len(lines) - 1
    # Skip blank lines and `#...` attributes immediately above the declaration
    while idx >= 0:
        stripped = lines[idx].strip()
        if stripped == "" or stripped.startswith("#"):
            idx -= 1
            continue
        break
    while idx >= 0:
        stripped = lines[idx].strip()
        if stripped == "///|":
            break
        if stripped.startswith("///"):
            doc_lines.append(stripped[3:].strip())
            idx -= 1
            continue
        break
    doc_lines.reverse()
    if not doc_lines:
        return ""
    joined = _normalize_ws(" ".join(line for line in doc_lines if line))
    if not joined:
        return ""
    # Extract first sentence without splitting inside backticks or parentheses
    in_tick = False
    depth_paren = 0
    for i, ch in enumerate(joined):
        if ch == "`":
            in_tick = not in_tick
        elif not in_tick:
            if ch == "(":
                depth_paren += 1
            elif ch == ")" and depth_paren > 0:
                depth_paren -= 1
            elif ch == "." and depth_paren == 0:
                if i + 1 == len(joined) or joined[i + 1] == " ":
                    return joined[: i + 1].strip()
    return joined


def parse_pion_file(path: Path) -> Tuple[List[FnDecl], List[TypeDecl]]:
    """Parse all top-level `pub fn`, `pub enum`, and `pub [val] struct` declarations in a Pion file."""
    text = path.read_text(encoding="utf-8")
    fns: List[FnDecl] = []
    types: List[TypeDecl] = []

    i = 0
    n = len(text)
    depth_brace = 0
    while i < n:
        ch = text[i]
        if ch in ('"', "'"):
            i = _skip_string(text, i)
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            nl = text.find("\n", i + 2)
            i = n if nl == -1 else nl + 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            end = text.find("*/", i + 2)
            i = n if end == -1 else end + 2
            continue
        if ch == "{":
            depth_brace += 1
            i += 1
            continue
        if ch == "}":
            depth_brace = max(0, depth_brace - 1)
            i += 1
            continue

        if depth_brace == 0 and text.startswith("pub ", i) and (i == 0 or text[i - 1] in "\n\r"):
            decl_start = i
            j = i + 4
            j = _skip_ws_and_comments(text, j)

            # pub fn ...
            if text.startswith("fn ", j):
                j += 3
                j = _skip_ws_and_comments(text, j)
                m = re.match(r"[A-Za-z_][A-Za-z0-9_]*(?:::[A-Za-z_][A-Za-z0-9_]*)?", text[j:])
                if not m:
                    i += 4
                    continue
                name = m.group(0)
                j += len(name)
                j = _skip_ws_and_comments(text, j)
                generics = ""
                if j < n and text[j] == "[":
                    end_g = _find_matching(text, j, "[", "]")
                    generics = _normalize_ws(_strip_comments(text[j + 1 : end_g]))
                    j = _skip_ws_and_comments(text, end_g + 1)
                if j >= n or text[j] != "(":
                    i = j
                    continue
                end_p = _find_matching(text, j, "(", ")")
                raw_params = text[j + 1 : end_p]
                params = tuple(_parse_param(p) for p in _split_top_level(raw_params, ","))
                j = _skip_ws_and_comments(text, end_p + 1)
                ret_type = ""
                if text.startswith("->", j):
                    j = _skip_ws_and_comments(text, j + 2)
                    # Scan until top-level '{'
                    ret_start = j
                    dp = db = 0
                    while j < n:
                        c = text[j]
                        if c in ('"', "'"):
                            j = _skip_string(text, j)
                            continue
                        if c == "/" and j + 1 < n and text[j + 1] == "/":
                            nl = text.find("\n", j + 2)
                            j = n if nl == -1 else nl + 1
                            continue
                        if c == "/" and j + 1 < n and text[j + 1] == "*":
                            end = text.find("*/", j + 2)
                            j = n if end == -1 else end + 2
                            continue
                        if c == "(":
                            dp += 1
                        elif c == ")":
                            dp -= 1
                        elif c == "[":
                            db += 1
                        elif c == "]":
                            db -= 1
                        elif c == "{" and dp == 0 and db == 0:
                            break
                        j += 1
                    ret_type = _normalize_ws(_strip_comments(text[ret_start:j]))
                doc = _extract_doc_before(text, decl_start)
                fns.append(
                    FnDecl(
                        name=name,
                        generics=generics,
                        params=params,
                        ret_type=ret_type,
                        doc=doc,
                        source=str(path),
                    )
                )
                if j < n and text[j] == "{":
                    end_body = _find_matching(text, j, "{", "}")
                    i = end_body + 1
                else:
                    i = j
                continue

            # pub [val] struct ... or pub enum ...
            if text.startswith("val ", j):
                j = _skip_ws_and_comments(text, j + 4)
            kind = ""
            if text.startswith("enum ", j):
                kind = "enum"
                j = _skip_ws_and_comments(text, j + 5)
            elif text.startswith("struct ", j):
                kind = "struct"
                j = _skip_ws_and_comments(text, j + 7)

            if kind:
                m = re.match(r"[A-Za-z_][A-Za-z0-9_]*", text[j:])
                if not m:
                    i += 4
                    continue
                name = m.group(0)
                j += len(name)
                j = _skip_ws_and_comments(text, j)
                generics = ""
                if j < n and text[j] == "[":
                    end_g = _find_matching(text, j, "[", "]")
                    generics = _normalize_ws(_strip_comments(text[j + 1 : end_g]))
                    j = _skip_ws_and_comments(text, end_g + 1)
                if j >= n or text[j] != "{":
                    i = j
                    continue
                end_body = _find_matching(text, j, "{", "}")
                body = _strip_comments(text[j + 1 : end_body])
                members: List[str] = []
                for raw_line in body.splitlines():
                    line = _normalize_ws(raw_line).rstrip(",")
                    if not line:
                        continue
                    if kind == "enum":
                        members.append(line)
                    else:
                        if line.startswith("pub "):
                            members.append(line[4:].strip())
                doc = _extract_doc_before(text, decl_start)
                types.append(
                    TypeDecl(
                        kind=kind,
                        name=name,
                        generics=generics,
                        members=tuple(members),
                        doc=doc,
                        source=str(path),
                    )
                )
                i = end_body + 1
                continue

        i += 1

    return fns, types


def extract_recipes(path: Path) -> List[Recipe]:
    """Extract `// @recipe <Title>` ... `// @end` blocks from a Pion test file."""
    if not path.is_file():
        raise GenError(f"Recipe file not found: {path}")
    lines = path.read_text(encoding="utf-8").splitlines()
    recipes: List[Recipe] = []
    in_recipe = False
    title = ""
    buf: List[str] = []
    start_line = 0

    for idx, line in enumerate(lines, start=1):
        stripped = line.strip()
        if stripped.startswith("// @recipe"):
            if in_recipe:
                raise GenError(f"{path}:{idx}: nested // @recipe before // @end (opened at line {start_line})")
            title = stripped[len("// @recipe") :].strip()
            if not title:
                raise GenError(f"{path}:{idx}: // @recipe missing title")
            in_recipe = True
            start_line = idx
            buf = []
            continue
        if stripped == "// @end":
            if not in_recipe:
                raise GenError(f"{path}:{idx}: stray // @end without matching // @recipe")
            code = "\n".join(buf).strip("\n")
            if not code.strip():
                raise GenError(f"{path}:{start_line}: empty @recipe {title!r}")
            recipes.append(Recipe(title=title, code=code))
            in_recipe = False
            title = ""
            buf = []
            continue
        if in_recipe:
            buf.append(line)

    if in_recipe:
        raise GenError(f"{path}:{start_line}: unclosed // @recipe {title!r} (missing // @end)")
    if not recipes:
        raise GenError(f"{path}: no // @recipe blocks found")
    return recipes


def _scan_dir_pion(dir_path: Path) -> Tuple[Dict[str, FnDecl], Dict[str, TypeDecl]]:
    if not dir_path.is_dir():
        raise GenError(f"Source directory not found: {dir_path}")
    fn_map: Dict[str, FnDecl] = {}
    type_map: Dict[str, TypeDecl] = {}
    for p in sorted(dir_path.glob("*.pion")):
        if p.name.endswith("_test.pion") or p.name.endswith("_wbtest.pion") or p.name.endswith("_bench.pion"):
            continue
        fns, types = parse_pion_file(p)
        for fn in fns:
            fn_map[fn.name] = fn
        for ty in types:
            type_map[ty.name] = ty
    return fn_map, type_map


def _shorten_jsx_type(t: str) -> str:
    return t.replace("view::Live[", "Live[").replace("Option[view::Edge]", "Option[Edge]")


def _format_jsx_component(fn: FnDecl, box_params: Optional[Dict[str, Param]] = None) -> List[str]:
    props = [p for p in fn.params if p.name not in ("parent", "loc")]
    summary = f" — {fn.doc}" if fn.doc else ""
    lines = [f"### `<ui::{fn.name}>`{summary}"]
    if box_params is not None and fn.name in ("Row", "Col"):
        prop_map = {p.name: p for p in props}
        expected = {k: v for k, v in box_params.items() if k != "row"}
        if prop_map == expected:
            direction = "row=true" if fn.name == "Row" else "row=false"
            lines.append(f"- Same props as `<ui::Box>` (without `row`; sets `{direction}`).")
            return lines
    if not props:
        lines.append("- Props: *(none)*")
        return lines
    rendered = []
    for p in props:
        short_p = Param(
            name=p.name,
            kind=p.kind,
            type_str=_shorten_jsx_type(p.type_str),
            default=p.default,
            is_into=p.is_into,
            is_labeled=p.is_labeled,
        )
        rendered.append(short_p.format_jsx_prop())
    lines.append("- Props: " + ", ".join(rendered))
    return lines


def generate_llms(root: Path) -> Tuple[str, Dict[str, int]]:
    """Parse Invar source tree under `root` and render `llms.txt` content + section counts."""
    stats: Dict[str, int] = {}

    # 1. ui JSX core primitives
    jsx_files = [
        root / "packages/ui/src/jsx.pion",
        root / "packages/ui/src/canvas.pion",
    ]
    jsx_components: List[FnDecl] = []
    for jf in jsx_files:
        if not jf.is_file():
            raise GenError(f"Missing UI JSX source file: {jf}")
        fns, _ = parse_pion_file(jf)
        for fn in fns:
            if "::" not in fn.name and fn.name[0].isupper():
                jsx_components.append(fn)
    if not jsx_components:
        raise GenError("No PascalCase JSX components found in packages/ui/src/{jsx,canvas}.pion")
    stats["ui_jsx"] = len(jsx_components)

    box_fn = next((f for f in jsx_components if f.name == "Box"), None)
    box_params = {p.name: p for p in box_fn.params if p.name not in ("parent", "loc")} if box_fn else None

    # 2. ui_svg declarative SVG primitives
    svg_file = root / "packages/ui_svg/src/ui_svg.pion"
    if not svg_file.is_file():
        raise GenError(f"Missing ui_svg source file: {svg_file}")
    svg_fns, svg_types = parse_pion_file(svg_file)
    stats["ui_svg_types"] = len(svg_types)
    stats["ui_svg_fns"] = len(svg_fns)

    # 3. paint vector & surface primitives
    pen_file = root / "packages/paint/src/pen.pion"
    shape_file = root / "packages/paint/src/shape.pion"
    surface_file = root / "packages/paint/src/zz_invar_surface.pion"
    for pf in (pen_file, shape_file, surface_file):
        if not pf.is_file():
            raise GenError(f"Missing paint source file: {pf}")
    pen_fns_all, pen_types = parse_pion_file(pen_file)
    pen_methods = [f for f in pen_fns_all if f.name.startswith("Pen::")]
    if not pen_methods:
        raise GenError("No Pen::* methods found in packages/paint/src/pen.pion")
    shape_fns, shape_types = parse_pion_file(shape_file)
    surface_fns, surface_types = parse_pion_file(surface_file)
    stats["paint_pen_methods"] = len(pen_methods)
    stats["paint_surface_types"] = len(pen_types) + len(shape_types) + len(surface_types)
    stats["paint_surface_fns"] = len(shape_fns) + len(surface_fns)

    # 4. view core types & builder methods
    view_fns, view_types = _scan_dir_pion(root / "packages/view/src")
    resolved_view_types: List[TypeDecl] = []
    for tname in VIEW_CORE_TYPES:
        if tname not in view_types:
            raise GenError(f"Expected core view type `{tname}` not found in packages/view/src")
        resolved_view_types.append(view_types[tname])
    resolved_room_fns: List[FnDecl] = []
    for mname in ROOM_METHODS:
        if mname not in view_fns:
            raise GenError(f"Expected Room method `{mname}` not found in packages/view/src")
        resolved_room_fns.append(view_fns[mname])
    resolved_view_groups: List[Tuple[str, List[FnDecl]]] = []
    view_method_count = 0
    for gname, mnames in VIEW_METHOD_GROUPS:
        g_fns: List[FnDecl] = []
        for mname in mnames:
            if mname not in view_fns:
                raise GenError(f"Expected view builder method `{mname}` not found in packages/view/src")
            g_fns.append(view_fns[mname])
        resolved_view_groups.append((gname, g_fns))
        view_method_count += len(g_fns)
    stats["view_types"] = len(resolved_view_types)
    stats["view_methods"] = view_method_count + len(resolved_room_fns)

    # 5. signals core reactive API
    sig_fns, sig_types = _scan_dir_pion(root / "packages/signals/src")
    if "Ref" not in sig_types:
        raise GenError("Expected `Ref` struct not found in packages/signals/src")
    resolved_sig_fns: List[FnDecl] = []
    for sname in SIGNALS_CORE_FNS:
        if sname not in sig_fns:
            raise GenError(f"Expected signals API `{sname}` not found in packages/signals/src")
        resolved_sig_fns.append(sig_fns[sname])
    stats["signals_fns"] = len(resolved_sig_fns)

    # 6. Verified recipes
    recipes = extract_recipes(root / "packages/ui/src/llms_recipes_test.pion")
    stats["recipes"] = len(recipes)

    # Render Markdown
    out: List[str] = [
        "# Invar Primitives — `llms.txt`",
        "",
        "Pure-Pion fine-grained Signals + retained-mode cross-platform GPU UI primitives (`ui`, `ui_svg`, `paint`, `view`, `signals`).",
        "Auto-generated from source. Style-agnostic: pair with a standalone style library's `llms.txt` (e.g. `invar-shadcn`, `invar-arc`) or `packages/lg`.",
        "",
        "## Pion-JSX & Primitives Quick Rules",
        "- **`in={parent}`**: pass `in={parent}` only on the root JSX node of a render function or callback (`children`, `show`, `each`); nested child tags receive their parent automatically. In downstream packages, qualify `ui` tags as `<ui::Box>`, `<ui::Canvas>`, etc.",
        "- **Leading-dot enums**: omit enum prefixes when the expected type is known: `.Start`, `.Middle`, `.End`, `.Between`, `.Contain`, `.Cover`, `.Pt(8.0)`, `.Share(0.5)`, `.Down`, `.Moved`, `.Up`.",
        "- **Static vs reactive props**: pass static values directly (`bg={0x1E293BFFL}`, `width={320.0}`) — **never** wrap static values in `view::Live::Is(...)`. Use `prop_by=>{ expr }` (or `fn() { ... }`) for derived reactive expressions; `into` parameters also accept `Signal` / `ReadSignal` / `Computed` directly.",
        "- **Shared slot precedence (`Box` / `Row` / `Col`)**:",
        "  - `width_share_by > width_share > width_by > width` (and identically for `height_*`)",
        "  - `over_edges_by > over_edges > left/top/right/bottom > over/x/y`",
        "  - `on_scrub > on_drag`",
        "- **Zero blocking IO on render thread**: run network, disk, subprocesses, and heavy compute on a background thread via `ui::Worker::pair()` + `ui::wake_now()` (use `ui::Worker::inline()` in tests and wasm32).",
        "- **Prop markers below**: `name!` required, `name~` defaulted, `name?` optional (`loc~` omitted for brevity).",
        "",
        "## 1. ui JSX Core Primitives (`packages/ui`)",
        "",
    ]

    for comp in jsx_components:
        out.extend(_format_jsx_component(comp, box_params=box_params))
        out.append("")

    out.extend(
        [
            "## 2. ui_svg Declarative SVG Primitives (`packages/ui_svg`)",
            "",
        ]
    )
    for ty in svg_types:
        out.append(f"- `{ty.format_compact()}`")
    for fn in svg_fns:
        if fn.name[0].isupper():
            props = [p for p in fn.params if p.name not in ("parent", "loc")]
            plist = ", ".join(
                Param(p.name, p.kind, _shorten_jsx_type(p.type_str), p.default, p.is_into, p.is_labeled).format_jsx_prop()
                for p in props
            )
            doc = f" — {fn.doc}" if fn.doc else ""
            out.append(f"- `<ui_svg::{fn.name}>`{doc}")
            out.append(f"  - Props: {plist}")
        else:
            doc = f" — {fn.doc}" if fn.doc else ""
            out.append(f"- `{fn.format_signature()}`{doc}")
    out.append("")

    out.extend(
        [
            "## 3. paint Vector & Surface Primitives (`packages/paint`)",
            "",
            "### `paint::Pen` (Canvas2D-style path & transform builder -> `Array[Shape]`)",
        ]
    )
    for m in pen_methods:
        doc = f" — {m.doc}" if m.doc else ""
        out.append(f"- `{m.format_signature()}`{doc}")
    out.append("")
    out.append("### Shapes, Gradients & Inset Shadows")
    for ty in shape_types + surface_types:
        out.append(f"- `{ty.format_compact()}`")
    for fn in shape_fns + surface_fns:
        doc = f" — {fn.doc}" if fn.doc else ""
        out.append(f"- `{fn.format_signature()}`{doc}")
    out.append("")

    out.extend(
        [
            "## 4. view Core Types & Builder Methods (`packages/view`)",
            "",
            "### Core Types & `Room`",
        ]
    )
    for ty in resolved_view_types:
        out.append(f"- `{ty.format_compact()}`")
    for rf in resolved_room_fns:
        out.append(f"- `{rf.format_signature()}`")
    out.append("")
    for gname, g_fns in resolved_view_groups:
        out.append(f"### {gname}")
        for fn in g_fns:
            out.append(f"- `{fn.format_signature()}`")
        out.append("")

    out.extend(
        [
            "## 5. signals Core Reactive API (`packages/signals`)",
            "",
            f"- `{sig_types['Ref'].format_compact()}`",
        ]
    )
    for fn in resolved_sig_fns:
        out.append(f"- `{fn.format_signature()}`")
    out.append("")

    out.extend(
        [
            "## 6. Verified Pion-JSX Recipes (`packages/ui/src/llms_recipes_test.pion`)",
            "",
        ]
    )
    for idx, rec in enumerate(recipes, start=1):
        out.append(f"### Recipe {idx}: {rec.title}")
        out.append("```pion")
        out.append(rec.code)
        out.append("```")
        out.append("")

    out.append("---")
    out.append("Generated from source by `python3 scripts/gen_llms.py`. Verify with `python3 scripts/gen_llms.py --check`.")
    out.append("")

    content = "\n".join(out)
    return content, stats


def validate_content(content: str, stats: Dict[str, int]) -> List[str]:
    errors: List[str] = []
    byte_len = len(content.encode("utf-8"))
    if byte_len > MAX_BYTES:
        errors.append(f"llms.txt exceeds budget: {byte_len} bytes > {MAX_BYTES} bytes (35 KB)")
    for heading in EXPECTED_SECTIONS:
        if heading not in content:
            errors.append(f"Missing expected section heading: {heading}")
    if stats.get("ui_jsx", 0) < 10:
        errors.append(f"Expected at least 10 ui JSX primitives, found {stats.get('ui_jsx', 0)}")
    if stats.get("paint_pen_methods", 0) < 21:
        errors.append(f"Expected at least 21 Pen::* methods, found {stats.get('paint_pen_methods', 0)}")
    if stats.get("recipes", 0) < 3:
        errors.append(f"Expected at least 3 verified recipes, found {stats.get('recipes', 0)}")
    return errors


def check_repo(root: Path) -> Tuple[bool, str, Dict[str, int]]:
    content, stats = generate_llms(root)
    errors = validate_content(content, stats)
    target = root / "llms.txt"
    if not target.is_file():
        errors.append(f"Missing generated file: {target}")
        return False, "\n".join(errors), stats
    actual = target.read_text(encoding="utf-8")
    if actual != content:
        diff = list(
            difflib.unified_diff(
                actual.splitlines(keepends=True),
                content.splitlines(keepends=True),
                fromfile="llms.txt (on disk)",
                tofile="llms.txt (generated)",
                n=2,
            )
        )
        preview = "".join(diff[:40])
        errors.append(
            "llms.txt is out of date with source. Run `python3 scripts/gen_llms.py`.\n" + preview
        )
    if errors:
        return False, "\n".join(errors), stats
    return True, f"ok ({len(content.encode('utf-8'))} bytes <= {MAX_BYTES})", stats


def run_self_test() -> None:
    with tempfile.TemporaryDirectory(prefix="gen_llms_selftest_") as td:
        tmp = Path(td)

        # 1. Bracket/comment/string-aware parser test
        sample = tmp / "sample.pion"
        sample.write_text(
            """// file comment
///|
/// First sentence with `a.b` and (parens. here). Second sentence ignored.
#derive(Eq)
pub enum SampleEnum {
  // comment inside enum
  Alpha(Int)
  Beta((Double, Double) -> Unit)
}

///|
/// Sample struct doc.
pub val struct SampleStruct[T] {
  pub x : Double
  pub mut label : String
  priv hidden : Int
}

///|
/// Complex multi-line signature.
pub fn Demo::complex[T : Eq](
  self : Demo,
  /* block comment with , and ) */
  into items~ : view::Live[Array[paint::Shape]] = view::Live::Is([]),
  cb? : (Double, Double, DragIs) -> Unit,
  req~ : String,
  tag~ : String = "a,b)c",
) -> /* block comment with { */ Option[(Int, String)] {
  None
}
""",
            encoding="utf-8",
        )
        fns, types = parse_pion_file(sample)
        assert len(types) == 2, f"expected 2 types, got {len(types)}"
        assert types[0].name == "SampleEnum" and types[0].members == (
            "Alpha(Int)",
            "Beta((Double, Double) -> Unit)",
        ), f"unexpected enum parse: {types[0]}"
        assert types[0].doc == "First sentence with `a.b` and (parens. here).", f"unexpected doc: {types[0].doc!r}"
        assert types[1].name == "SampleStruct" and types[1].generics == "T"
        assert types[1].members == ("x : Double", "mut label : String"), f"unexpected struct fields: {types[1]}"

        assert len(fns) == 1, f"expected 1 fn, got {len(fns)}"
        fn = fns[0]
        assert fn.name == "Demo::complex" and fn.generics == "T : Eq"
        assert fn.ret_type == "Option[(Int, String)]", f"unexpected ret_type: {fn.ret_type!r}"
        assert len(fn.params) == 5, f"expected 5 params, got {fn.params}"
        assert fn.params[1] == Param(
            name="items",
            kind="~",
            type_str="view::Live[Array[paint::Shape]]",
            default="view::Live::Is([])",
            is_into=True,
            is_labeled=True,
        ), f"unexpected param[1]: {fn.params[1]}"
        assert fn.params[2] == Param(
            name="cb",
            kind="?",
            type_str="(Double, Double, DragIs) -> Unit",
            default=None,
            is_into=False,
            is_labeled=True,
        ), f"unexpected param[2]: {fn.params[2]}"
        assert fn.params[3].kind == "!" and fn.params[3].is_labeled
        assert fn.params[4].default == '"a,b)c"'

        # 2. Recipe extraction error paths
        bad_unclosed = tmp / "unclosed.pion"
        bad_unclosed.write_text("// @recipe Unclosed\nfn a() {}\n", encoding="utf-8")
        try:
            extract_recipes(bad_unclosed)
            raise AssertionError("expected GenError for unclosed @recipe")
        except GenError as e:
            assert "missing // @end" in str(e)

        bad_empty = tmp / "empty.pion"
        bad_empty.write_text("// @recipe Empty\n\n// @end\n", encoding="utf-8")
        try:
            extract_recipes(bad_empty)
            raise AssertionError("expected GenError for empty @recipe")
        except GenError as e:
            assert "empty @recipe" in str(e)

        # 3. Synthetic drift detection & determinism against a mini copy of the repo
        real_root = Path(__file__).resolve().parent.parent
        mini_root = tmp / "repo"
        rel_files = [
            "packages/ui/src/jsx.pion",
            "packages/ui/src/canvas.pion",
            "packages/ui/src/llms_recipes_test.pion",
            "packages/ui_svg/src/ui_svg.pion",
            "packages/paint/src/pen.pion",
            "packages/paint/src/shape.pion",
            "packages/paint/src/zz_invar_surface.pion",
        ]
        for rel in rel_files:
            dst = mini_root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text((real_root / rel).read_text(encoding="utf-8"), encoding="utf-8")
        for pkg_dir in ("packages/view/src", "packages/signals/src"):
            dst_dir = mini_root / pkg_dir
            dst_dir.mkdir(parents=True, exist_ok=True)
            for src_p in sorted((real_root / pkg_dir).glob("*.pion")):
                if (
                    src_p.name.endswith("_test.pion")
                    or src_p.name.endswith("_wbtest.pion")
                    or src_p.name.endswith("_bench.pion")
                ):
                    continue
                (dst_dir / src_p.name).write_text(src_p.read_text(encoding="utf-8"), encoding="utf-8")

        gen1, stats1 = generate_llms(mini_root)
        gen2, _ = generate_llms(mini_root)
        assert gen1 == gen2, "generation must be deterministic"
        (mini_root / "llms.txt").write_text(gen1, encoding="utf-8")
        ok, msg, _ = check_repo(mini_root)
        assert ok, f"mini repo check should pass: {msg}"

        # 3a. Drift on llms.txt edit
        (mini_root / "llms.txt").write_text(gen1 + "\n<!-- drift -->\n", encoding="utf-8")
        ok, _, _ = check_repo(mini_root)
        assert not ok, "check_repo must fail when llms.txt is mutated"

        # 3b. Drift on source signature edit
        (mini_root / "llms.txt").write_text(gen1, encoding="utf-8")
        pen_p = mini_root / "packages/paint/src/pen.pion"
        pen_txt = pen_p.read_text(encoding="utf-8")
        assert "pub fn Pen::circle(self : Pen, cx : Double, cy : Double, r : Double)" in pen_txt
        pen_p.write_text(
            pen_txt.replace(
                "pub fn Pen::circle(self : Pen, cx : Double, cy : Double, r : Double)",
                "pub fn Pen::circle(self : Pen, cx : Double, cy : Double, radius : Double)",
                1,
            ),
            encoding="utf-8",
        )
        ok, msg, _ = check_repo(mini_root)
        assert not ok and "out of date" in msg, f"check_repo must fail on source signature drift: {msg}"

        # 4. Budget check
        oversized = gen1 + ("x" * (MAX_BYTES + 100))
        errs = validate_content(oversized, stats1)
        assert any("exceeds budget" in e for e in errs), f"expected budget error, got {errs}"

    print("gen_llms.py --self-test: all checks passed")


def main(argv: Sequence[str]) -> int:
    ap = argparse.ArgumentParser(description="Generate or drift-check Invar's root llms.txt.")
    ap.add_argument("--check", action="store_true", help="Verify llms.txt matches source and budget.")
    ap.add_argument("--self-test", action="store_true", help="Run internal self-tests in a temp dir.")
    args = ap.parse_args(argv)

    if args.self_test:
        run_self_test()
        if not args.check:
            return 0

    root = Path(__file__).resolve().parent.parent
    try:
        if args.check:
            ok, msg, stats = check_repo(root)
            if not ok:
                print(f"ERROR: {msg}", file=sys.stderr)
                return 1
            print(f"llms.txt --check: {msg} | stats={stats}")
            return 0

        content, stats = generate_llms(root)
        errs = validate_content(content, stats)
        if errs:
            print("ERROR:\n" + "\n".join(errs), file=sys.stderr)
            return 1
        target = root / "llms.txt"
        target.write_text(content, encoding="utf-8")
        byte_len = len(content.encode("utf-8"))
        print(f"Generated {target} ({byte_len} bytes / {MAX_BYTES} max) | stats={stats}")
        return 0
    except GenError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
