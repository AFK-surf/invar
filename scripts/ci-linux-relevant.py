#!/usr/bin/env python3
"""Which parts of linux-native's native host check a pull request's changed files can reach.

  ci-linux-relevant.py --pr-files < gh-output
                                            reads `gh api --paginate repos/R/pulls/N/files` (one JSON array per
                                            page) and prints, for linux-native's scope step:
                                              count=N             the files listed
                                              failopen=REASON     non-empty when nothing may be skipped
                                              linux_native=true|false
                                                                  whether an input of the Linux native host check
                                                                  (scripts/check-linux-host.sh) is touched
                                              gles_render=true|false
                                                                  whether an input of gles_render_test is touched
                                              hits=P1 P2 P3[ ...] the first linux_native inputs touched
                                            A renamed file counts under its old name too. An empty list, one of 3000
                                            files or more (GitHub's cap: it may be cut) or a malformed record fails
                                            open: failopen is set and every value is true.
  ci-linux-relevant.py --self-test          checks the rules on fixed examples and that every file gles_render_test
                                            compiles (its local #include closure) is on GLES_RENDER

linux-native skips the Linux native host check on a pull request only when linux_native is false AND main's native
host cache holds this exact NATIVE_HASH (main built all the test binaries); it passes --skip-gles when
gles_render is false. push:main never skips anything. The lists err wide, as ci-macos-relevant.py's do.
"""
import json
import os
import re
import sys

# ci.yml's Linux NATIVE_HASH (the native host cache key), pattern for pattern and in order: as in GitHub's hashFiles,
# the last pattern a path matches decides (a later pattern puts back what a `!` pattern left out). The self-test
# requires ci.yml to carry exactly this list.
LINUX_NATIVE_HASH = (
    "packages/host/native/**",
    "packages/host/compat/**",
    "packages/host/tests/**",
    "packages/hostapi/native/**",
    "scripts/check-linux-host.sh",
    "scripts/ci-install-linux-deps.sh",
    "!packages/host/native/apple.h",
    "!packages/host/native/apple_*",
    "!packages/host/native/ios_*",
    "!packages/host/native/mac_*",
    "!packages/host/native/win.h",
    "!packages/host/native/win_*",
    "!packages/host/native/android_*",
    "!packages/host/native/android/**",
    "!packages/host/tests/apple_*",
    "!packages/host/tests/ios_*",
    "!packages/host/tests/mac_*",
    "!packages/host/tests/win_*",
    # Windows headers the Linux native tests compile (hotkey_and_single_instance_test.c, browser_settings_test.c):
    # the self-test walks every source check-linux-host.sh compiles and requires each file it reads to be hashed.
    "packages/host/native/win_backdrop.h",
    "packages/host/native/win_chain_wait.h",
    "packages/host/native/win_closing.h",
    "packages/host/native/win_cookie_buf.h",
    "packages/host/native/win_fg_take.h",
    "packages/host/native/win_flight.h",
    "packages/host/native/win_key_trace.h",
    "packages/host/native/win_reveal.h",
)
# The other inputs of scripts/check-linux-host.sh as linux-native runs it (--skip-workspace-pion-tests
# --skip-damage-parity): the manifest the script greps, and the CI that decides the skip.
LINUX_NATIVE_EXTRA = (
    "packages/host/pion.toml",
    "scripts/ci-linux-mesa-env.sh",
    "scripts/ci-linux-relevant.py",
    ".github/workflows/ci.yml",
)
# The inputs of gles_render_test (a standalone C program: it links no libinvar_host_linux.a): its source, the GLES
# renderer and every local header they include (the self-test proves the closure is covered), linux_render.c (which
# drives the same renderer and shares MESA_SHADER_HASH with it), corner.sl (corner_sl.h is made from it), the compat
# headers on its include path, the script that builds and runs it and the CI that decides the skip.
GLES_RENDER = (
    "packages/host/tests/gles_*",
    "packages/host/native/gles_*",
    "packages/host/native/linux_render.c",
    "packages/host/native/linux.h",
    "packages/host/native/corner.sl",
    "packages/host/native/corner_sl.h",
    "packages/host/native/frame_mail.h",
    "packages/host/native/contained.h",
    "packages/host/native/bands.h",
    "packages/host/native/groups.h",
    "packages/host/native/head_way.h",
    "packages/host/native/atlas_pages.h",
    "packages/host/native/glass_damage.h",
    "packages/host/native/frame_snap_ids.h",
    "packages/host/compat/**",
    "scripts/check-linux-host.sh",
    "scripts/ci-install-linux-deps.sh",
    "scripts/ci-linux-mesa-env.sh",
    "scripts/ci-linux-relevant.py",
    ".github/workflows/ci.yml",
)
# Where gles_render_test's local includes resolve (check-linux-host.sh: -Ipackages/host/compat -Ipackages/host/native),
# and the roots of its include closure.
GLES_INCLUDE_DIRS = ("packages/host/compat", "packages/host/native")
GLES_ROOTS = (
    "packages/host/tests/gles_render_test.c",
    "packages/host/native/gles_render.h",
    "packages/host/native/linux_render.c",
)


_GLOB_CACHE = {}


def _glob_re(pattern):
    """hashFiles / @actions/glob semantics: `**` spans directories, `*` and `?` stay within one."""
    rx = _GLOB_CACHE.get(pattern)
    if rx is None:
        out, i = [], 0
        while i < len(pattern):
            if pattern.startswith("**/", i):
                out.append("(?:.*/)?")
                i += 3
            elif pattern.startswith("**", i):
                out.append(".*")
                i += 2
            elif pattern[i] == "*":
                out.append("[^/]*")
                i += 1
            elif pattern[i] == "?":
                out.append("[^/]")
                i += 1
            else:
                out.append(re.escape(pattern[i]))
                i += 1
        rx = _GLOB_CACHE[pattern] = re.compile("".join(out) + r"\Z")
    return rx


def match(path, patterns):
    return any(_glob_re(p).match(path) for p in patterns)


def hashed(path, patterns):
    """Whether hashFiles(patterns) reads path: the last pattern that matches it decides."""
    inside = False
    for p in patterns:
        neg = p.startswith("!")
        if _glob_re(p[1:] if neg else p).match(path):
            inside = not neg
    return inside


def needs_linux_native(path):
    return (hashed(path, LINUX_NATIVE_HASH) or match(path, LINUX_NATIVE_EXTRA)) and not match(path, ("**/*.md",))


def needs_gles_render(path):
    return match(path, GLES_RENDER) and not match(path, ("**/*.md",))


PR_FILES_CAP = 3000


def parse_pr_files(text):
    """Every page of `gh api --paginate`, concatenated: returns (record count, paths incl. previous names)."""
    dec = json.JSONDecoder()
    i, n = 0, len(text)
    count = 0
    paths = []
    while True:
        while i < n and text[i].isspace():
            i += 1
        if i >= n:
            break
        page, i = dec.raw_decode(text, i)
        if not isinstance(page, list):
            raise ValueError("a page is not a JSON array")
        for rec in page:
            if not isinstance(rec, dict):
                raise ValueError("a record is not an object")
            fn = rec.get("filename")
            if not isinstance(fn, str) or not fn.strip():
                raise ValueError("a record has no filename")
            count += 1
            paths.append(fn.strip())
            prev = rec.get("previous_filename")
            if rec.get("status") == "renamed" and (not isinstance(prev, str) or not prev.strip()):
                raise ValueError("a renamed record has no previous_filename")
            if prev is not None:
                if not isinstance(prev, str):
                    raise ValueError("a previous_filename is not a string")
                if prev.strip():
                    paths.append(prev.strip())
    return count, paths


def decide(paths):
    hits = [p for p in paths if needs_linux_native(p)]
    return {"linux_native": bool(hits), "gles_render": any(needs_gles_render(p) for p in paths), "hits": hits}


def pr_files_decision(text):
    try:
        count, paths = parse_pr_files(text)
    except ValueError as exc:  # json.JSONDecodeError is a ValueError
        count, paths, failopen = 0, [], f"changed files unparsable: {exc}"
    else:
        if count == 0:
            failopen = "changed file list empty"
        elif count >= PR_FILES_CAP:
            failopen = f"{count} changed files (GitHub lists at most {PR_FILES_CAP})"
        else:
            failopen = ""
    if failopen:
        return {"count": count, "failopen": " ".join(failopen.split()), "linux_native": True, "gles_render": True,
                "hits": []}
    return {"count": count, "failopen": "", **decide(paths)}


def format_decision(d):
    b = lambda v: "true" if v else "false"
    hits = " ".join(d["hits"][:3]) + (" ..." if len(d["hits"]) > 3 else "")
    return "\n".join([
        f"count={d['count']}",
        f"failopen={d['failopen']}",
        f"linux_native={b(d['linux_native'])}",
        f"gles_render={b(d['gles_render'])}",
        f"hits={hits}",
    ]) + "\n"


_INCLUDE_RE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"]+)"', re.M)


def include_closure(root, roots, inc_dirs):
    """Every repository file a build of `roots` reads through local `#include "..."` (repo-relative paths, resolved
    against the includer's directory, then `inc_dirs`), and the includes that resolve to no file
    (each `(includer, name)`)."""
    seen, unresolved = set(), []
    todo = list(roots)
    while todo:
        rel = todo.pop()
        if rel in seen:
            continue
        seen.add(rel)
        with open(os.path.join(root, rel), encoding="utf-8", errors="replace") as f:
            text = f.read()
        for name in _INCLUDE_RE.findall(text):
            for d in (os.path.dirname(rel), *inc_dirs):
                cand = os.path.normpath(os.path.join(d, name)).replace(os.sep, "/")
                if os.path.isfile(os.path.join(root, cand)):
                    todo.append(cand)
                    break
            else:
                unresolved.append((rel, name))
    return sorted(seen), unresolved


def gles_include_closure(root):
    return include_closure(root, GLES_ROOTS, GLES_INCLUDE_DIRS)


_SRC_RE = re.compile(r"packages/[A-Za-z0-9_/.-]+\.(?:c|cc|cpp)\b")
_INC_FLAG_RE = re.compile(r"-I(packages/[A-Za-z0-9_/.-]+)")


def linux_host_closure(root):
    """Every source scripts/check-linux-host.sh names and every local header they include, with its own -I paths."""
    with open(os.path.join(root, "scripts", "check-linux-host.sh"), encoding="utf-8") as f:
        text = f.read()
    roots = sorted({m for m in _SRC_RE.findall(text) if os.path.isfile(os.path.join(root, m))})
    inc_dirs = sorted(set(_INC_FLAG_RE.findall(text)))
    closure, unresolved = include_closure(root, roots, inc_dirs)
    return roots, closure, unresolved


_LINUX_LINK_SECTION_RE = re.compile(r"^link(?:\.test)?(?:\.(?:linux|amd64_linux|arm64_linux))?$")


def linux_cstub_closure(root):
    """Every file the Linux C stubs of the workspace manifests read: each `[link]`/`[link.linux]`/`[link.test]`/
    `[link.test.linux]` section's c_sources and the local headers they include through its relative -I flags."""
    files, unresolved, n = set(), [], 0
    for base in ("packages", "examples"):
        for dirpath, dirnames, filenames in os.walk(os.path.join(root, base)):
            dirnames[:] = [d for d in dirnames if not d.startswith(".") and d not in ("target", "node_modules")]
            if "pion.toml" not in filenames:
                continue
            pkg = os.path.relpath(dirpath, root).replace(os.sep, "/")
            section, key, srcs, incs = None, None, [], []
            with open(os.path.join(dirpath, "pion.toml"), encoding="utf-8") as f:
                for raw in f:
                    line = raw.split("#", 1)[0].strip()
                    m = re.match(r"^\[([^\]]+)\]$", line)
                    if m:
                        section, key = m.group(1).strip(), None
                        continue
                    if not section or not _LINUX_LINK_SECTION_RE.match(section):
                        continue
                    km = re.match(r"^([A-Za-z0-9_]+)\s*=", line)
                    if km:
                        key = km.group(1)
                    for v in re.findall(r'"([^"]*)"', line):
                        if key == "c_sources":
                            srcs.append(os.path.normpath(os.path.join(pkg, v)).replace(os.sep, "/"))
                        elif key == "cc_flags" and v.startswith("-I") and not v.startswith("-I/"):
                            incs.append(os.path.normpath(os.path.join(pkg, v[2:])).replace(os.sep, "/"))
            if srcs:
                n += 1
                c, u = include_closure(root, [x for x in srcs if os.path.isfile(os.path.join(root, x))], incs)
                files.update(c)
                unresolved += u
                unresolved += [(f"{pkg}/pion.toml", x) for x in srcs if not os.path.isfile(os.path.join(root, x))]
    return n, sorted(files), unresolved


def workflow_hash_patterns(root, job, var):
    """The hashFiles(...) patterns of `var:` in ci.yml's `job` (in order), or None."""
    with open(os.path.join(root, ".github", "workflows", "ci.yml"), encoding="utf-8") as f:
        text = f.read()
    m = re.search(r"^  " + re.escape(job) + r":\n(.*?)(?=^  [A-Za-z0-9_-]+:\n|\Z)", text, re.M | re.S)
    if not m:
        return None
    v = re.search(r"^\s+" + re.escape(var) + r": \$\{\{ hashFiles\((.*)\) \}\}\s*$", m.group(1), re.M)
    return tuple(re.findall(r"'([^']*)'", v.group(1))) if v else None


def _rec(fn, prev=None):
    r = {"filename": fn, "status": "renamed" if prev else "modified"}
    if prev:
        r["previous_filename"] = prev
    return r


# path: (linux_native, gles_render)
SELF_TEST = {
    "packages/ui/src/view_host.pion": (False, False),
    "packages/lg/src/page_shell.pion": (False, False),
    "packages/host/src/host.pion": (False, False),
    "packages/hostapi/src/host.pion": (False, False),
    "web/host.js": (False, False),
    "README.md": (False, False),
    "packages/host/native/linux_app.c": (True, False),
    "packages/host/native/linux_text.c": (True, False),
    "packages/host/native/linux_image.c": (True, False),
    "packages/host/native/wire_codec.c": (True, False),
    "packages/host/native/egl_age.h": (True, False),
    "packages/host/tests/linux_idle_test.c": (True, False),
    "packages/host/tests/groups_test.c": (True, False),
    "packages/hostapi/native/wake_bridge.c": (True, False),
    "packages/host/pion.toml": (True, False),
    "packages/host/native/gles_render.h": (True, True),
    "packages/host/native/groups.h": (True, True),
    "packages/host/native/head_way.h": (True, True),
    "packages/host/native/corner_sl.h": (True, True),
    "packages/host/native/corner.sl": (True, True),
    "packages/host/native/linux_render.c": (True, True),
    "packages/host/native/linux.h": (True, True),
    "packages/host/tests/gles_render_test.c": (True, True),
    "packages/host/compat/moonbit.h": (True, True),
    "packages/host/compat/pion_mb_compat.c": (True, True),
    "scripts/check-linux-host.sh": (True, True),
    "scripts/ci-linux-mesa-env.sh": (True, True),
    "scripts/ci-linux-relevant.py": (True, True),
    ".github/workflows/ci.yml": (True, True),
    "packages/host/native/README.md": (False, False),
    "packages/host/native/apple_render.m": (False, False),
    "packages/host/native/apple.h": (False, False),
    "packages/host/native/mac_app.m": (False, False),
    "packages/host/native/ios_app.m": (False, False),
    "packages/host/native/win_render.cpp": (False, False),
    "packages/host/native/win_backdrop.h": (True, False),
    "packages/host/native/win_cookie_buf.h": (True, False),
    "packages/host/native/win_app.c": (False, False),
    "scripts/ci-install-linux-deps.sh": (True, True),
    "packages/host/native/win.h": (False, False),
    "packages/host/native/android_host.c": (False, False),
    "packages/host/native/android/Foo.java": (False, False),
    "packages/host/tests/apple_idle_test.m": (False, False),
    "packages/host/tests/win_idle_test.c": (False, False),
    "scripts/check-ios-host.sh": (False, False),
    "scripts/ci-macos-relevant.py": (False, False),
    ".github/workflows/win-shaders.yml": (False, False),
}

# name: (gh output, want linux_native, want gles_render, want failopen set)
PR_FILES_SELF_TEST = {
    "pion only": (json.dumps([_rec("packages/ui/src/view_host.pion"), _rec("packages/lg/src/a.pion")]),
                  False, False, False),
    "linux_app.c": (json.dumps([_rec("packages/host/native/linux_app.c")]), True, False, False),
    "linux_text.c": (json.dumps([_rec("packages/host/native/linux_text.c")]), True, False, False),
    "gles_render.h": (json.dumps([_rec("packages/host/native/gles_render.h")]), True, True, False),
    "groups.h": (json.dumps([_rec("packages/host/native/groups.h")]), True, True, False),
    "corner_sl.h": (json.dumps([_rec("packages/host/native/corner_sl.h")]), True, True, False),
    "check-linux-host.sh": (json.dumps([_rec("scripts/check-linux-host.sh")]), True, True, False),
    "ci.yml": (json.dumps([_rec(".github/workflows/ci.yml")]), True, True, False),
    "apple only": (json.dumps([_rec("packages/host/native/mac_app.m"), _rec("packages/host/native/apple_text.m")]),
                   False, False, False),
    "gles header renamed away": (
        json.dumps([_rec("old/groups.h", "packages/host/native/groups.h")]), True, True, False),
    "native file renamed in": (
        json.dumps([_rec("packages/host/native/linux_new.c", "tmp/x.c")]), True, False, False),
    "two pages": (
        json.dumps([_rec("docs/a.md")]) + "\n" + json.dumps([_rec("packages/host/native/linux_views.c")]),
        True, False, False),
    "empty list": ("[]", True, True, True),
    "empty output": ("", True, True, True),
    "3000 docs": (json.dumps([_rec(f"docs/{i}.md") for i in range(PR_FILES_CAP)]), True, True, True),
    "not json": ("<html>rate limited</html>", True, True, True),
    "object not array": (json.dumps({"message": "Not Found"}), True, True, True),
    "record without filename": (json.dumps([{"status": "added"}]), True, True, True),
    "empty filename": (json.dumps([_rec("")]), True, True, True),
    "blank filename": (json.dumps([{"filename": "   "}]), True, True, True),
    "renamed without previous_filename": (json.dumps([{"filename": "a.md", "status": "renamed"}]), True, True, True),
    "renamed with null previous_filename": (
        json.dumps([{"filename": "a.md", "status": "renamed", "previous_filename": None}]), True, True, True),
    "renamed with blank previous_filename": (
        json.dumps([{"filename": "a.md", "status": "renamed", "previous_filename": "  "}]), True, True, True),
    "non-string previous_filename": (json.dumps([{"filename": "a.md", "previous_filename": 7}]), True, True, True),
}


def self_test(root):
    bad = []
    for p, want in SELF_TEST.items():
        got = (needs_linux_native(p), needs_gles_render(p))
        if got != want:
            bad.append(f"{p}: {got} (want {want})")
    for name, (text, native, gles, failopen) in PR_FILES_SELF_TEST.items():
        d = pr_files_decision(text)
        got = (d["linux_native"], d["gles_render"], bool(d["failopen"]))
        if got != (native, gles, failopen):
            bad.append(f"pr-files {name}: {got} (want {(native, gles, failopen)})")
        if "\n" in d["failopen"]:
            bad.append(f"pr-files {name}: failopen spans lines")
    # Every GLES_RENDER file is a Linux native input too (gles_render=true never comes with linux_native=false).
    for p in SELF_TEST:
        if needs_gles_render(p) and not needs_linux_native(p):
            bad.append(f"{p}: gles_render without linux_native")
    # The structural drift guard: every file gles_render_test's build reads through a local include is on both lists,
    # and every local include resolves (a new header is caught here, not by a skipped test).
    closure, unresolved = gles_include_closure(root)
    for rel, name in unresolved:
        bad.append(f"gles include closure: {rel} includes \"{name}\", found in none of {GLES_INCLUDE_DIRS}")
    for p in closure:
        if not needs_gles_render(p):
            bad.append(f"gles include closure: {p} is not on GLES_RENDER")
        if not needs_linux_native(p):
            bad.append(f"gles include closure: {p} is not on LINUX_NATIVE")
    if len(closure) < len(GLES_ROOTS) + 5:
        bad.append(f"gles include closure suspiciously small: {closure}")
    # ci.yml's Linux NATIVE_HASH is exactly LINUX_NATIVE_HASH (the skip trusts main's cache under that key).
    if workflow_hash_patterns(root, "linux-x86_64", "NATIVE_HASH") is not None:
        bad.append("ci.yml linux-x86_64 still computes NATIVE_HASH")
    got = workflow_hash_patterns(root, "linux-native", "NATIVE_HASH")
    if got != LINUX_NATIVE_HASH:
        bad.append(f"ci.yml linux-native NATIVE_HASH differs from LINUX_NATIVE_HASH: {got}")
    # Every file check-linux-host.sh compiles (and every local header those include) is a Linux native input and is
    # in NATIVE_HASH: a skipped linux-host or a reused cached test program can then never hide a change to it.
    roots, host_files, unresolved = linux_host_closure(root)
    if len(roots) < 30:
        bad.append(f"check-linux-host.sh names only {len(roots)} sources: the source scan broke")
    for rel, name in unresolved:
        bad.append(f"linux-host include closure: {rel} includes \"{name}\", which resolves to no file")
    for p in host_files:
        if not hashed(p, LINUX_NATIVE_HASH):
            bad.append(f"linux-host include closure: {p} is not in NATIVE_HASH")
        if not needs_linux_native(p):
            bad.append(f"linux-host include closure: {p} is not a Linux native input")
    # Every file the Linux C stubs read is in ci.yml's Linux CSTUB_HASH (whose `!` patterns leave other platforms out).
    cstub = workflow_hash_patterns(root, "linux-x86_64", "CSTUB_HASH")
    n_pkgs, cstub_files, unresolved = linux_cstub_closure(root)
    if not cstub:
        bad.append("ci.yml linux-x86_64 has no CSTUB_HASH")
    elif n_pkgs == 0:
        bad.append("no Linux c_sources found in any pion.toml: the manifest scan broke")
    else:
        for rel, name in unresolved:
            bad.append(f"linux cstub closure: {rel} reads \"{name}\", which resolves to no file")
        for p in cstub_files:
            if not hashed(p, cstub):
                bad.append(f"linux cstub closure: {p} is not in CSTUB_HASH")
    # Each named file on GLES_RENDER still exists (a rename must move the rule with it).
    for p in GLES_RENDER:
        if not any(c in p for c in "*?[") and not os.path.isfile(os.path.join(root, p)):
            bad.append(f"GLES_RENDER names a missing file: {p}")
    return bad, (len(closure), len(host_files), len(cstub_files))


def main(argv):
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    if argv[1:] == ["--self-test"]:
        bad, n = self_test(root)
        for b in bad:
            print(f"FAIL: {b}", file=sys.stderr)
        if not bad:
            print(f"OK: ci-linux-relevant.py rules ({len(SELF_TEST)} paths, {len(PR_FILES_SELF_TEST)} pr-files cases;"
                  f" include closures: gles_render_test {n[0]}, check-linux-host.sh {n[1]}, Linux cstubs {n[2]} files)")
        return 1 if bad else 0
    if argv[1:] == ["--pr-files"]:
        sys.stdout.write(format_decision(pr_files_decision(sys.stdin.read())))
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
