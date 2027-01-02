#!/usr/bin/env python3
"""Select macos-arm64 + macos-smoke and their scoped checks independently from pull request files.

  ci-macos-relevant.py < changed-paths      prints paths requiring both macos-arm64 and macos-smoke, exit 1 when none
  ci-macos-relevant.py --pr-files < gh-output
                                            reads `gh api --paginate repos/R/pulls/N/files` (one JSON array per
                                            page) and prints, for macos-gate:
                                              count=N             the files listed
                                              failopen=REASON     non-empty when nothing may be skipped
                                              macos=true|false    whether files call for both macos-arm64 and macos-smoke
                                              hits=P1 P2 P3[ ...] the first of those
                                              apple_native=true|false, web_shaders=true|false
                                                                  whether macos-native must run apple-native
                                                                  (check-ios-host.sh) and web-shaders-metal
                                                                  (check-web-shaders.mjs)
                                              host_remote=true|false  whether macos-smoke must run host_remote tests
                                              update_kill=true|false  whether macos-smoke must kill a
                                                                  macOS update at each step (check-mac-update-kill.sh)
                                            A renamed file counts under its old name too. An empty list, one of 3000
                                            files or more (GitHub's cap: it may be cut) or a malformed record fails
                                            open: failopen is set and every value is true.
  ci-macos-relevant.py --self-test          checks the rules on fixed examples

Drafts defer all three macOS jobs. Once ready for review, ci:macos requires macos-arm64 and macos-smoke on every
head regardless of NEED. The inputs of macos-native are independent of that label (MERGING.md).
"""
import fnmatch
import os
from pathlib import Path
import runpy
import json
import re
import subprocess
import sys
import tempfile
import time

# What calls for macos-arm64 and macos-smoke together: the Apple native host and its tests (everything under the
# native directories but what only another platform reads), shader_source's GLSL-to-MSL translation (Metal compiles
# its MSL on macOS, Linux compiles the GLSL), film's offscreen pictures, the host packages' Pion side (a missing
# hostapi implementation in mac_app.m fails to link on macOS alone), the apps and templates linked with
# [link.macos], and the scripts and workflow of those jobs. glass and paint are not on it: what they change reaches
# the GPU as instances that the Linux job's GLES film tests draw too, and over the two weeks to 2026-12-11 no pull
# request was red on macOS alone through them (of 9 runs red on macOS alone, 8 touched a file on this list, the 9th
# was a flaky tray-panel test).
NEED = (
    "scripts/invar",
    "pion.toml",
    "pion.lock",
    "packages/lg_shots/**",
    "packages/host/**",
    "packages/host_remote/**",
    "packages/hostapi/**",
    "packages/film/**",
    "packages/shader_source/**",
    "examples/embed_host/**",
    "examples/jsx_app/**",
    "examples/worker_app/**",
    "examples/templates/**",
    "scripts/check-ios-host.sh",
    "scripts/native-fingerprint.py",
    "scripts/native-build-one.sh",
    "scripts/native-slot-run.py",
    "scripts/test-native-incremental.sh",
    "scripts/test-invar-cli.sh",
    "scripts/test-invar-shot-preview.py",
    "scripts/ci-*",
    "scripts/build-*",
    "scripts/ci-macos-relevant.py",
    "scripts/test-ci-caches.mjs",
    ".github/workflows/ci.yml",
    ".github/workflows/macos-ready.yml",
)
# Files under those that only another platform builds, and documents. The other renderers (gles_render.h,
# win_render.cpp) are among them: a shader change is made in all four in lockstep (AGENTS.md 1.5), so it touches
# apple_render.m, which is on the list, and web/host.js, whose shaders only macOS compiles under Metal.
WINDOWS_TESTS = (
    "packages/host/tests/iv_d3d11_test.cpp",
    "packages/host/tests/iv_d3d11_e2e_test.cpp",
    "packages/host/tests/iv_win_text_remote_test.cpp",
)
WINDOWS_DEVICE = "packages/host/remote/iv_d3d11.cpp"
OTHER_PLATFORM = (
    WINDOWS_DEVICE,
    "packages/host/native/linux.h",
    "packages/host/native/linux_*",
    "packages/host/native/gles_*",
    "packages/host/native/win.h",
    "packages/host/native/win_*",
    "packages/host/native/android_*",
    "packages/host/native/android/**",
    "packages/host/native/frame_pace.h",
    "packages/host/native/layer_op_queue.h",
    "packages/host/native/webview2/**",
    "packages/host/tests/linux_*",
    "packages/host/tests/gles_*",
    "packages/host/tests/win_*",
    *WINDOWS_TESTS,
    "packages/host/tests/android_*",
    "packages/host/tests/frame_pace_test.c",
    "packages/host/tests/layer_op_queue_test.c",
    "packages/host/tools/bake_win_shaders.c",
    "packages/host/tools/fetch-webview2.sh",
    "examples/embed_host/host_win.c",
    "examples/embed_host/host_linux.c",
    "**/*.md",
    "scripts/ci-bootstrap-pion-linux.sh",
    "scripts/ci-install-linux-deps.sh",
    "scripts/ci-ccache-stats.sh",
    "scripts/ci-win-*",
)
# The inputs of apple-native (scripts/check-ios-host.sh): ci.yml's macOS NATIVE_HASH (the native host cache key) plus
# the host's pion.toml and the film files the script reads and compiles outside it, the scripts that drive it and the CI
# that decides the skip.
# PRs touching neither set skip macos-native entirely. A web-only PR also runs apple-native if the probe
# misses main's native host cache for its exact NATIVE_HASH, compiler and SDKs.
APPLE_HASH_INPUTS = (
    "packages/host/native/**",
    "packages/host/compat/**",
    "packages/host/tests/**",
    "packages/hostapi/native/**",
    "packages/host_gpu3d/pion.toml",
    "scripts/check-ios-host.sh",
    "scripts/native-fingerprint.py",
    "scripts/native-build-one.sh",
)
APPLE_NATIVE = APPLE_HASH_INPUTS + (
    "packages/host/pion.toml",
    "packages/film/native/**",
    "packages/film/pion.toml",
    "packages/film/src/film_native.pion",
    "scripts/native-slot-run.py",
    "scripts/test-native-incremental.sh",
    "scripts/test-ios-edit-menu.sh",
    "packages/host/tools/bake_apple_shaders.py",
    "scripts/ci-macos-relevant.py",
    ".github/workflows/ci.yml",
    ".github/workflows/macos-ready.yml",
)
# Native files only another platform compiles: ci.yml's NATIVE_HASH excludes the same ones.
APPLE_HASH_EXCLUDES = (
    "packages/host/native/linux.h",
    "packages/host/native/linux_*",
    "packages/host/native/gles_*",
    "packages/host/native/win.h",
    "packages/host/native/win_*",
    "packages/host/native/android_*",
    "packages/host/native/android/**",
    "packages/host/native/frame_pace.h",
    "packages/host/native/layer_op_queue.h",
    "packages/host/tests/linux_*",
    "packages/host/tests/gles_*",
    "packages/host/tests/win_*",
    "packages/host/tests/frame_pace_test.c",
    "packages/host/tests/layer_op_queue_test.c",
    *WINDOWS_TESTS,
)
APPLE_NATIVE_OTHER = APPLE_HASH_EXCLUDES + (
    "packages/host/tests/android_*",
    "**/*.md",
)
# Dual-process Metal tests in macos-smoke.
HOST_REMOTE = (
    "packages/host_remote/**",
    "packages/host/remote/**",
    "packages/host/wire/**",
    "packages/host/compat/**",
    "packages/host/native/*.h",
    "packages/host/native/apple_text.m",
    "packages/hostapi/**",
    ".github/workflows/ci.yml",
    "scripts/ci-macos-relevant.py",
)
# Only macos-native runs the Web shader check on macOS. The workspace's doctor checks that both hosts exist.
# The inputs of web-shaders-metal (scripts/check-web-shaders.mjs reads and serves web/host.js and web/host_webgpu.js;
# pure JS bridge/runtime files it never reads or imports are exempted below, while the rest of web/ stays fail-open so
# a new import is never missed).
WEB_SHADERS = (
    "web/**",
    "web/host_webgpu.js",
    "scripts/check-web-shaders.mjs",
    "scripts/test-web-shaders-retry.mjs",
    "scripts/check-ios-host.sh",
    "scripts/native-build-one.sh",
    "scripts/native-slot-run.py",
    "scripts/ci-macos-relevant.py",
    ".github/workflows/ci.yml",
    ".github/workflows/macos-ready.yml",
)
WEB_SHADERS_OTHER = (
    "web/pion_host_bridge.mjs",
    "web/pion_wasm_rt_web.mjs",
    "web/pion_wasm_rt_web.min.mjs",
    "**/*.md",
)
CI_WORKFLOW = ".github/workflows/ci.yml"
HUNK_HEADER_RE = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@(?: .*)?$")
PION_SHA_LINE = re.compile(r"(  PION_SHA:[ \t]+)([0-9a-f]{40})([ \t]*)")
# check-ios-host.sh is on that list for what it runs on the GPU while Chrome does: that alone has turned the Web check
# red with apple-native green (#2930, #3080). A pull request that only adds registrations there (no deletions, a required
# symbol, a build_one with its flags and no system framework or -F, a run_t, a comment) leaves the Web check out. Any
# other line, any deletion, or no patch to read, runs both.
IOS_HOST_SCRIPT = "scripts/check-ios-host.sh"
IOS_HOST_REGISTERS = re.compile(
    r'\s*(#.*|_\w+|build_one \w+ "\$OUT_DIR/[\w.]+" \\|run_t "\$OUT_DIR/\w+"'
    r'|((cc|-[\w=.,/+-]+|packages/host/(native|tests|compat)/[\w./-]+)( |$))*(-o "\$OUT_DIR/[\w.]+")? ?\\?)\s*')

# The inputs of scripts/check-mac-update-kill.sh, a step of macos-smoke: its test program, which includes mac_app.m, with
# every header a macOS host may read, and the updater it builds with its path dependencies and toolchain.
UPDATE_KILL = (
    "packages/host/tests/mac_update_kill_test.m",
    "packages/host/tests/mac_kill_step.c",
    "packages/host/tests/mac_app_stubs.h",
    "packages/host/compat/**",
    "packages/host/native/mac_app.m",
    "packages/host/native/*.h",
    "packages/updater_cli/**",
    "packages/updater_sys/pion.toml",
    "packages/updater_sys/src/**",
    "pion.lock",
    "scripts/check-mac-update-kill.sh",
    "scripts/ci-macos-relevant.py",
    "scripts/ci-main-reuse.py",
    ".github/workflows/ci.yml",
)


def match(path, patterns):
    return any(fnmatch.fnmatchcase(path, p) for p in patterns)


def needs_macos(path):
    # The film suite reads this fixture at runtime and renders it on Metal.
    if path.lower() == "packages/host/tests/win_v19_portable_hlsl.h":
        return True
    return match(path, NEED) and not match(path, OTHER_PLATFORM)


def needs_apple_native(path):
    return match(path, APPLE_NATIVE) and not match(path, APPLE_NATIVE_OTHER)


def needs_web_shaders(path):
    return match(path, WEB_SHADERS) and not match(path, WEB_SHADERS_OTHER)


def needs_host_remote(path):
    return match(path, HOST_REMOTE) and not match(path, OTHER_PLATFORM)


def needs_update_kill(path):
    return match(path, UPDATE_KILL) and not match(path, OTHER_PLATFORM)


def scopes(paths):
    return {
        "apple_native": any(needs_apple_native(p) for p in paths),
        "host_remote": any(needs_host_remote(p) for p in paths),
        "web_shaders": any(needs_web_shaders(p) for p in paths),
        "update_kill": any(needs_update_kill(p) for p in paths),
    }


PR_FILES_CAP = 3000


def only_registers(rec):
    """Does this record's patch, whole, hold nothing but added registrations? GitHub leaves out a large one."""
    raw = [line for line in str(rec.get("patch") or "").split("\n") if line[:1] in ("+", "-")]
    if (rec.get("status") != "modified" or not raw or len(raw) != rec.get("changes")
            or not all(line[:1] == "+" for line in raw)):
        return False
    lines = [line[1:] for line in raw]
    return all(
        IOS_HOST_REGISTERS.fullmatch(line)
        and (line.lstrip().startswith("#")
             or ("framework" not in line.lower() and not re.search(r"(?:^|[\s,])-F", line)))
        for line in lines
    )


def only_pion_sha(rec):
    """Does this record's complete single-hunk patch replace only a top-level env PION_SHA 40-hex value?"""
    if not isinstance(rec, dict) or rec.get("status") != "modified" or rec.get("previous_filename") is not None:
        return False
    if (
        type(rec.get("changes")) is not int or rec["changes"] != 2
        or type(rec.get("additions")) is not int or rec["additions"] != 1
        or type(rec.get("deletions")) is not int or rec["deletions"] != 1
    ):
        return False
    patch = rec.get("patch")
    if not isinstance(patch, str) or not patch:
        return False
    lines = patch.split("\n")
    hm = HUNK_HEADER_RE.fullmatch(lines[0])
    if hm is None:
        return False
    old_count = int(hm.group(2)) if hm.group(2) is not None else 1
    new_count = int(hm.group(4)) if hm.group(4) is not None else 1
    body = lines[1:]
    if not body or any(line[:1] not in (" ", "-", "+") for line in body):
        return False
    if sum(1 for line in body if line[:1] in (" ", "-")) != old_count:
        return False
    if sum(1 for line in body if line[:1] in (" ", "+")) != new_count:
        return False
    changed = [(idx, line) for idx, line in enumerate(body) if line[:1] in ("+", "-")]
    if len(changed) != 2:
        return False
    (i0, l0), (i1, l1) = changed
    if i1 != i0 + 1 or l0[:1] != "-" or l1[:1] != "+":
        return False
    # Prove the changed line sits directly inside the top-level YAML env: mapping.
    in_top_env = False
    for k in range(i0 - 1, -1, -1):
        ctx = body[k][1:]
        if ctx == "env:":
            in_top_env = True
            break
        if ctx == "" or ctx.startswith("#"):
            continue
        if ctx.startswith("  ") and not ctx.startswith(("   ", "  \t")):
            continue
        return False
    if not in_top_env:
        return False
    m_old = PION_SHA_LINE.fullmatch(l0[1:])
    m_new = PION_SHA_LINE.fullmatch(l1[1:])
    if not (m_old and m_new):
        return False
    return (
        m_old.group(1) == m_new.group(1)
        and m_old.group(3) == m_new.group(3)
        and m_old.group(2) != m_new.group(2)
    )


def parse_pr_files(text):
    """Every page of `gh api --paginate`, concatenated: returns (record count, paths incl. previous names, whether
    check-ios-host.sh only registers programs, whether ci.yml appears once and only replaces top-level PION_SHA)."""
    dec = json.JSONDecoder()
    i, n = 0, len(text)
    count = 0
    paths = []
    registers = False
    ci_workflow_count = 0
    ci_workflow_only_pion_sha = True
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
            fn_stripped = fn.strip()
            count += 1
            paths.append(fn_stripped)
            registers = registers or (fn_stripped == IOS_HOST_SCRIPT and only_registers(rec))
            if fn_stripped == CI_WORKFLOW:
                ci_workflow_count += 1
                if not only_pion_sha(rec):
                    ci_workflow_only_pion_sha = False
            prev = rec.get("previous_filename")
            if rec.get("status") == "renamed" and (not isinstance(prev, str) or not prev.strip()):
                raise ValueError("a renamed record has no previous_filename")
            if prev is not None:
                if not isinstance(prev, str):
                    raise ValueError("a previous_filename is not a string")
                if prev.strip():
                    prev_stripped = prev.strip()
                    paths.append(prev_stripped)
                    if prev_stripped == CI_WORKFLOW:
                        ci_workflow_count += 1
                        ci_workflow_only_pion_sha = False
    return count, paths, registers, (ci_workflow_count == 1 and ci_workflow_only_pion_sha)


def pr_files_decision(text):
    try:
        count, paths, registers, pion_sha_only = parse_pr_files(text)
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
        return {"count": count, "failopen": failopen, "macos": True, "hits": [],
                "apple_native": True, "web_shaders": True, "host_remote": True, "update_kill": True}
    sc = scopes(paths)
    skip_apple = set()
    skip_web = set()
    if registers:
        skip_web.add(IOS_HOST_SCRIPT)
    if pion_sha_only:
        skip_apple.add(CI_WORKFLOW)
        skip_web.add(CI_WORKFLOW)
    if skip_apple:
        sc["apple_native"] = any(needs_apple_native(p) for p in paths if p not in skip_apple)
    if skip_web:
        sc["web_shaders"] = any(needs_web_shaders(p) for p in paths if p not in skip_web)
    hits = [p for p in paths if needs_macos(p)]
    return {"count": count, "failopen": "", "macos": bool(hits), "hits": hits, **sc}


def format_decision(d):
    b = lambda v: "true" if v else "false"
    hits = " ".join(d["hits"][:3]) + (" ..." if len(d["hits"]) > 3 else "")
    return "\n".join([
        f"count={d['count']}",
        f"failopen={d['failopen']}",
        f"macos={b(d['macos'])}",
        f"hits={hits}",
        f"apple_native={b(d['apple_native'])}",
        f"host_remote={b(d['host_remote'])}",
        f"web_shaders={b(d['web_shaders'])}",
        f"update_kill={b(d['update_kill'])}",
    ]) + "\n"


def _rec(fn, prev=None):
    r = {"filename": fn, "status": "renamed" if prev else "modified"}
    if prev:
        r["previous_filename"] = prev
    return r


def _ios_host(*lines):
    return {**_rec(IOS_HOST_SCRIPT), "changes": len(lines), "patch": "\n".join(["@@ -1 +1 @@", " (", *lines])}


_OLD_PION_SHA = "3cb7c3430756d6d51a1ae7295fc5c5b1ada21c6f"
_NEW_PION_SHA = "a373670c584a6c49c6fd0844a981f9f375821387"


def _ci_yml_pion_sha(old=f"  PION_SHA: {_OLD_PION_SHA}", new=f"  PION_SHA: {_NEW_PION_SHA}", **extra):
    # Matches the exact 7/7-line GitHub API patch shape from PR #3308.
    rec = {
        **_rec(CI_WORKFLOW),
        "changes": 2,
        "additions": 1,
        "deletions": 1,
        "patch": "\n".join([
            "@@ -14,7 +14,7 @@ permissions:",
            " ",
            " env:",
            "   CAS_LOCKS: packages/host_remote/tests/guest/pion.lock,packages/host_web/pion.lock,packages/lg_web/pion.lock,pion.lock,scripts/web_fail_stop_probe/pion.lock,website/app/pion.lock",
            f"-{old}",
            f"+{new}",
            '   GIT_HTTP_LOW_SPEED_LIMIT: "1000"',
            '   GIT_HTTP_LOW_SPEED_TIME: "15"',
            " ",
        ]),
    }
    rec.update(extra)
    return rec


_PION_SHA_BUMP_FILES = [
    _ci_yml_pion_sha(),
    _rec(".github/workflows/ci-policy.yml"),
    _rec(".github/workflows/win-shaders.yml"),
    _rec("web/pion_wasm_rt_web.mjs"),
    _rec("web/pion_wasm_rt_web.min.mjs"),
]


REGISTERS = (
    "+  _mb_host_a",
    "+    # what it holds",
    '+    build_one a_test "$OUT_DIR/a_test" \\',
    "+      cc -std=c11 -O2 -pthread -Ipackages/host/native packages/host/tests/a_test.c \\",
    '+      -o "$OUT_DIR/a_test"',
    '+    run_t "$OUT_DIR/a_test"',
)

# name: (gh output, want macos, want apple_native, want web_shaders, want failopen set)
PR_FILES_SELF_TEST = {
    "pion only": (json.dumps([_rec("packages/ui/src/view_host.pion")]), False, False, False, False),
    "web shader edit": (json.dumps([_rec("web/host.js")]), False, False, True, False),
    "web webgpu companion edit": (json.dumps([_rec("web/host_webgpu.js")]), False, False, True, False),
    "web host.js renamed out of web/": (json.dumps([_rec("old/host.js", "web/host.js")]), False, False, True, False),
    "web pion_host_bridge.mjs": (json.dumps([_rec("web/pion_host_bridge.mjs")]), False, False, False, False),
    "web pion_wasm_rt_web.mjs": (json.dumps([_rec("web/pion_wasm_rt_web.mjs")]), False, False, False, False),
    "web pion_wasm_rt_web.min.mjs": (json.dumps([_rec("web/pion_wasm_rt_web.min.mjs")]), False, False, False, False),
    "pion sha bump (#3308 shape)": (json.dumps(_PION_SHA_BUMP_FILES), True, False, False, False),
    "ci.yml pure pion sha beside ios host register": (
        json.dumps([_ci_yml_pion_sha(), _ios_host(*REGISTERS)]), True, True, False, False),
    "ci.yml pure pion sha beside web/host.js": (
        json.dumps([_ci_yml_pion_sha(), _rec("web/host.js")]), True, False, True, False),
    "ci.yml pure pion sha beside apple_render.m": (
        json.dumps([_ci_yml_pion_sha(), _rec("packages/host/native/apple_render.m")]), True, True, False, False),
    "ci.yml pure pion sha beside bake_apple_shaders.py": (
        json.dumps([_ci_yml_pion_sha(), _rec("packages/host/tools/bake_apple_shaders.py")]), True, True, False, False),
    "ci.yml pure pion sha beside macos-ready.yml": (
        json.dumps([_ci_yml_pion_sha(), _rec(".github/workflows/macos-ready.yml")]), True, True, True, False),
    "ci.yml without patch": (json.dumps([_rec(CI_WORKFLOW)]), True, True, True, False),
    "ci.yml with changes != 2": (json.dumps([_ci_yml_pion_sha(changes=4)]), True, True, True, False),
    "ci.yml missing additions/deletions": (
        json.dumps([{k: v for k, v in _ci_yml_pion_sha().items() if k not in ("additions", "deletions")}]),
        True, True, True, False),
    "ci.yml truncated hunk": (
        json.dumps([_ci_yml_pion_sha(
            patch="\n".join([
                "@@ -14,7 +14,7 @@ permissions:",
                " ",
                " env:",
                f"-  PION_SHA: {_OLD_PION_SHA}",
                f"+  PION_SHA: {_NEW_PION_SHA}",
            ]),
        )]), True, True, True, False),
    "ci.yml no-newline marker": (
        json.dumps([_ci_yml_pion_sha(
            patch="\n".join([
                "@@ -14,7 +14,7 @@ permissions:",
                " ",
                " env:",
                "   CAS_LOCKS: pion.lock",
                f"-  PION_SHA: {_OLD_PION_SHA}",
                f"+  PION_SHA: {_NEW_PION_SHA}",
                '   GIT_HTTP_LOW_SPEED_LIMIT: "1000"',
                '   GIT_HTTP_LOW_SPEED_TIME: "15"',
                " ",
                "\\ No newline at end of file",
            ]),
        )]), True, True, True, False),
    "ci.yml same sha replacement": (
        json.dumps([_ci_yml_pion_sha(new=f"  PION_SHA: {_OLD_PION_SHA}")]), True, True, True, False),
    "ci.yml whitespace-only change after colon": (
        json.dumps([_ci_yml_pion_sha(new=f"  PION_SHA:  {_NEW_PION_SHA}")]), True, True, True, False),
    "ci.yml non-top-level env": (
        json.dumps([_ci_yml_pion_sha(
            patch="\n".join([
                "@@ -200,5 +200,5 @@ jobs:",
                "   some-job:",
                "     env:",
                f"-      PION_SHA: {_OLD_PION_SHA}",
                f"+      PION_SHA: {_NEW_PION_SHA}",
                "     steps:",
            ]),
        )]), True, True, True, False),
    "ci.yml two-space env under jobs": (
        json.dumps([_ci_yml_pion_sha(
            patch="\n".join([
                "@@ -20,5 +20,5 @@",
                " jobs:",
                "   env:",
                f"-  PION_SHA: {_OLD_PION_SHA}",
                f"+  PION_SHA: {_NEW_PION_SHA}",
                "   steps:",
            ]),
        )]), True, True, True, False),
    "ci.yml with extra line changed": (
        json.dumps([_ci_yml_pion_sha(
            changes=4, additions=2, deletions=2,
            patch="\n".join([
                "@@ -14,7 +14,7 @@ permissions:",
                " ",
                " env:",
                "   CAS_LOCKS: pion.lock",
                f"-  PION_SHA: {_OLD_PION_SHA}",
                f"+  PION_SHA: {_NEW_PION_SHA}",
                '-  GIT_HTTP_LOW_SPEED_LIMIT: "1000"',
                '+  GIT_HTTP_LOW_SPEED_LIMIT: "2000"',
                '   GIT_HTTP_LOW_SPEED_TIME: "15"',
                " ",
            ]),
        )]), True, True, True, False),
    "ci.yml with non-40-hex pion sha": (
        json.dumps([_ci_yml_pion_sha(new="  PION_SHA: 3cb7c343")]), True, True, True, False),
    "ci.yml with uppercase hex pion sha": (
        json.dumps([_ci_yml_pion_sha(new=f"  PION_SHA: {_NEW_PION_SHA.upper()}")]), True, True, True, False),
    "ci.yml with trailing comment on pion sha": (
        json.dumps([_ci_yml_pion_sha(new=f"  PION_SHA: {_NEW_PION_SHA} # bump")]), True, True, True, False),
    "ci.yml with changed indent on pion sha": (
        json.dumps([_ci_yml_pion_sha(new=f"    PION_SHA: {_NEW_PION_SHA}")]), True, True, True, False),
    "ci.yml with two hunks": (
        json.dumps([_ci_yml_pion_sha(
            patch="\n".join([
                "@@ -14,3 +14,3 @@ permissions:",
                " env:",
                f"-  PION_SHA: {_OLD_PION_SHA}",
                f"+  PION_SHA: {_NEW_PION_SHA}",
                " ",
                "@@ -20,2 +20,2 @@",
                " env:",
            ]),
        )]), True, True, True, False),
    "ci.yml with non-adjacent minus and plus": (
        json.dumps([_ci_yml_pion_sha(
            patch="\n".join([
                "@@ -14,4 +14,4 @@ permissions:",
                " env:",
                f"-  PION_SHA: {_OLD_PION_SHA}",
                "   CAS_LOCKS: pion.lock",
                f"+  PION_SHA: {_NEW_PION_SHA}",
            ]),
        )]), True, True, True, False),
    "ci.yml renamed in": (
        json.dumps([{**_ci_yml_pion_sha(), "status": "renamed", "previous_filename": ".github/workflows/old.yml"}]),
        True, True, True, False),
    "ci.yml renamed out beside valid edit": (
        json.dumps([_ci_yml_pion_sha(), _rec(".github/workflows/old.yml", CI_WORKFLOW)]),
        True, True, True, False),
    "ci.yml duplicate record with one invalid": (
        json.dumps([_ci_yml_pion_sha(), _rec(CI_WORKFLOW)]),
        True, True, True, False),
    "ci.yml duplicate valid records": (
        json.dumps([_ci_yml_pion_sha(), _ci_yml_pion_sha()]),
        True, True, True, False),
    "web unknown shader helper": (json.dumps([_rec("web/new_shader_helper.js")]), False, False, True, False),
    "ios host script registers a program": (json.dumps([_ios_host(*REGISTERS)]), True, True, False, False),
    "ios host script registers a program beside web/host.js": (
        json.dumps([_ios_host(*REGISTERS), _rec("web/host.js")]), True, True, True, False),
    "ios host script stops waiting for Chrome": (
        json.dumps([_ios_host('-        wait_for_gate_files apple_views_test "$INVAR_GPU_WAIT_FILE"')]),
        True, True, True, False),
    "ios host script registers a WebKit program": (
        json.dumps([_ios_host('+      -framework WebKit -o "$OUT_DIR/a_test"')]), True, True, True, False),
    "ios host script moves an existing run_t": (
        json.dumps([_ios_host('-    run_t "$OUT_DIR/mac_page_keys_test"', '+    run_t "$OUT_DIR/mac_page_keys_test"')]),
        True, True, True, False),
    "ios host script passes -Wl,-framework,Metal": (
        json.dumps([_ios_host('+      -Wl,-framework,Metal -o "$OUT_DIR/a_test"')]), True, True, True, False),
    "ios host script renamed in": (
        json.dumps([{**_ios_host(*REGISTERS), "status": "renamed", "previous_filename": "scripts/x.sh"}]),
        True, True, True, False),
    "ios host script without a patch": (json.dumps([_rec(IOS_HOST_SCRIPT)]), True, True, True, False),
    "ios host script with a cut patch": (json.dumps([{**_ios_host(*REGISTERS), "changes": 9}]), True, True, True, False),
    "film externs renamed away": (
        json.dumps([_rec("old/film.pion", "packages/film/src/film_native.pion")]), True, True, False, False),
    "native file renamed in": (json.dumps([_rec("packages/host/native/apple_x.m", "tmp/x.m")]), True, True, False, False),
    "two pages": (
        json.dumps([_rec("docs/a.md")]) + "\n" + json.dumps([_rec("packages/host/native/ios_app.m")]),
        True, True, False, False),
    "empty list": ("[]", True, True, True, True),
    "empty output": ("", True, True, True, True),
    "3000 docs, no macOS file": (json.dumps([_rec(f"docs/{i}.md") for i in range(PR_FILES_CAP)]), True, True, True, True),
    "not json": ("<html>rate limited</html>", True, True, True, True),
    "object not array": (json.dumps({"message": "Not Found"}), True, True, True, True),
    "record without filename": (json.dumps([{"status": "added"}]), True, True, True, True),
    "empty filename": (json.dumps([_rec("")]), True, True, True, True),
    "renamed without previous_filename": (json.dumps([{"filename": "a.md", "status": "renamed"}]), True, True, True, True),
    "renamed with null previous_filename": (
        json.dumps([{"filename": "a.md", "status": "renamed", "previous_filename": None}]), True, True, True, True),
    "renamed with empty previous_filename": (
        json.dumps([{"filename": "a.md", "status": "renamed", "previous_filename": ""}]), True, True, True, True),
    "renamed with blank previous_filename": (
        json.dumps([{"filename": "a.md", "status": "renamed", "previous_filename": "  "}]), True, True, True, True),
    "blank filename": (json.dumps([{"filename": "   "}]), True, True, True, True),
    "non-string previous_filename": (json.dumps([{"filename": "a.md", "previous_filename": 7}]), True, True, True, True),
}


SELF_TEST = {
    "packages/host/native/mac_app.m": True,
    "packages/host/native/apple_render.m": True,
    "packages/host/native/pointer_kinds.h": True,
    "packages/host/native/gles_render.h": False,
    "packages/host/native/win_render.cpp": False,
    "packages/host/native/win_d3d_core.h": False,
    "packages/host/native/win_d3d_passes.h": False,
    "packages/host/DESKTOP.md": False,
    "examples/embed_host/host_win.c": False,
    "packages/host/tests/hotkey_and_single_instance_test.c": True,
    "packages/host/native/win_app.c": False,
    "packages/host/native/linux_idle.h": False,
    "packages/host/native/android/Foo.java": False,
    "packages/host/native/frame_pace.h": False,
    "packages/host/tests/frame_pace_test.c": False,
    "packages/host/native/layer_op_queue.h": False,
    "packages/host/tests/layer_op_queue_test.c": False,
    "packages/host/tests/apple_idle_test.m": True,
    "packages/host/tests/win_idle_test.c": False,
    "packages/host/tests/win_v19_portable_hlsl.h": True,
    "packages/host/tests/win_other.h": False,
    "packages/host/compat/pion_mb_compat.c": True,
    "packages/hostapi/native/wake_bridge.c": True,
    "packages/hostapi/src/host.pion": True,
    "packages/film/src/film.pion": True,
    "web/host.js": False,
    "web/host_webgpu.js": False,
    "scripts/check-web-shaders.mjs": False,
    "packages/shader_source/src/shader_source.pion": True,
    "packages/glass/src/liquid_lens.pion": False,
    "packages/paint/src/clip_depth.pion": False,
    "packages/view/src/view.pion": False,
    "packages/ui/src/a11y.pion": False,
    "packages/lg/pion.toml": False,
    "packages/host/pion.toml": True,
    "scripts/invar": True,
    "pion.toml": True,
    "pion.lock": True,
    "packages/lg_shots/src/main.pion": True,
    "scripts/test-invar-cli.sh": True,
    "scripts/test-invar-shot-preview.py": True,
    "examples/jsx_app/pion.toml": True,
    "examples/worker_app/scripts/verify-mt.sh": True,
    "examples/templates/jsx_app/pion.toml": True,
    "examples/embed_host/run_smoke.sh": True,
    "scripts/ci-trim-cas.py": True,
    "scripts/ci-main-reuse.py": True,
    "scripts/ci-warm-smoke-cas.py": True,
    "scripts/ci-caches/restore/index.js": True,
    "scripts/test-ci-caches.mjs": True,
    "scripts/ci-install-linux-deps.sh": False,
    "scripts/ci-win-embed.cmd": False,
    "scripts/ci-win-vcvars.py": False,
    ".github/workflows/ci.yml": True,
    ".github/workflows/win-shaders.yml": False,
    "MERGING.md": False,
}


# path: (apple_native, web_shaders)
SCOPE_SELF_TEST = {
    "packages/ui/src/view_host.pion": (False, False),
    "packages/lg/src/page_shell.pion": (False, False),
    "packages/host/src/host.pion": (False, False),
    "packages/hostapi/src/host.pion": (False, False),
    "packages/host/native/mac_app.m": (True, False),
    "packages/host/native/apple_render.m": (True, False),
    "packages/host/tools/bake_apple_shaders.py": (True, False),
    "packages/host/native/pointer_kinds.h": (True, False),
    "packages/host/native/egl_age.h": (True, False),
    "packages/host/native/gles_render.h": (False, False),
    "packages/host/native/win_render.cpp": (False, False),
    "packages/host/native/win_d3d_core.h": (False, False),
    "packages/host/native/win_d3d_passes.h": (False, False),
    "packages/host/native/android/Foo.java": (False, False),
    "packages/host/native/frame_pace.h": (False, False),
    "packages/host/tests/frame_pace_test.c": (False, False),
    "packages/host/native/layer_op_queue.h": (False, False),
    "packages/host/tests/layer_op_queue_test.c": (False, False),
    "packages/host/native/README.md": (False, False),
    "packages/host/tests/apple_idle_test.m": (True, False),
    "packages/host/tests/win_idle_test.c": (False, False),
    "packages/host/compat/pion_mb_compat.c": (True, False),
    "packages/hostapi/native/wake_bridge.c": (True, False),
    "packages/host/pion.toml": (True, False),
    "packages/film/native/film_bridge.c": (True, False),
    "packages/film/src/film_native.pion": (True, False),
    "packages/film/src/film.pion": (False, False),
    "scripts/check-ios-host.sh": (True, True),
    "scripts/native-build-one.sh": (True, True),
    "scripts/native-slot-run.py": (True, True),
    "scripts/test-ios-edit-menu.sh": (True, False),
    "web/host.js": (False, True),
    "web/host_webgpu.js": (False, True),
    "web/pion_host_bridge.mjs": (False, False),
    "web/pion_wasm_rt_web.mjs": (False, False),
    "web/pion_wasm_rt_web.min.mjs": (False, False),
    "web/new_shader_helper.js": (False, True),
    "web/README.md": (False, False),
    "scripts/check-web-shaders.mjs": (False, True),
    "scripts/test-web-shaders-retry.mjs": (False, True),
    "scripts/ci-macos-relevant.py": (True, True),
    ".github/workflows/ci.yml": (True, True),
    ".github/workflows/macos-ready.yml": (True, True),
    ".github/workflows/win-shaders.yml": (False, False),
    "scripts/ci-main-reuse.py": (False, False),
}


_JS_REGEX_KEYWORDS = frozenset({
    "return", "case", "throw", "typeof", "void", "delete",
    "in", "of", "new", "yield", "await", "else", "do",
})
_JS_REGEX_PREV_CHARS = frozenset("(,=:[!&|?{};~^+-*%<>")


def strip_js_comments(src):
    """Strip // and /* */ comments from JS while preserving quotes, templates, regex literals, and newlines."""
    out = []
    i, n = 0, len(src)
    prev_allows_regex = True
    prev_non_ws = ""
    brace_depth = 0
    template_expr_depths = []
    in_template = False

    def read_template():
        nonlocal i, in_template, prev_allows_regex, prev_non_ws
        while i < n:
            ch = src[i]
            if ch == "\\" and i + 1 < n:
                out.append(src[i:i + 2])
                i += 2
                continue
            if ch == "`":
                out.append(ch)
                i += 1
                in_template = False
                prev_allows_regex = False
                prev_non_ws = "`"
                return
            if ch == "$" and i + 1 < n and src[i + 1] == "{":
                out.append("${")
                i += 2
                brace_depth_push = brace_depth
                template_expr_depths.append(brace_depth_push)
                in_template = False
                prev_allows_regex = True
                prev_non_ws = "{"
                return
            out.append(ch)
            i += 1
        raise ValueError("unterminated template literal")

    while i < n:
        if in_template:
            read_template()
            continue
        ch = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            i += 2
            while i < n and src[i] != "\n":
                i += 1
            continue
        if ch == "/" and nxt == "*":
            end = src.find("*/", i + 2)
            if end < 0:
                raise ValueError("unterminated block comment")
            out.append(" " + "\n" * src.count("\n", i + 2, end))
            i = end + 2
            continue
        if ch in ("'", '"'):
            quote = ch
            out.append(ch)
            i += 1
            while i < n:
                c = src[i]
                if c == "\\" and i + 1 < n:
                    out.append(src[i:i + 2])
                    i += 2
                    continue
                out.append(c)
                i += 1
                if c == quote:
                    break
            else:
                raise ValueError(f"unterminated string literal {quote}")
            prev_allows_regex = False
            prev_non_ws = quote
            continue
        if ch == "`":
            out.append(ch)
            i += 1
            in_template = True
            read_template()
            continue
        if ch == "/" and prev_allows_regex:
            out.append(ch)
            i += 1
            in_class = False
            while i < n:
                c = src[i]
                if c == "\\" and i + 1 < n:
                    out.append(src[i:i + 2])
                    i += 2
                    continue
                if c == "[":
                    in_class = True
                elif c == "]":
                    in_class = False
                elif c == "\n":
                    raise ValueError("unterminated regex literal")
                out.append(c)
                i += 1
                if c == "/" and not in_class:
                    break
            else:
                raise ValueError("unterminated regex literal")
            prev_allows_regex = False
            prev_non_ws = "/"
            continue
        if ch.isalpha() or ch in ("_", "$"):
            start = i
            i += 1
            while i < n and (src[i].isalnum() or src[i] in ("_", "$")):
                i += 1
            ident = src[start:i]
            out.append(ident)
            prev_allows_regex = (prev_non_ws != "." and ident in _JS_REGEX_KEYWORDS)
            prev_non_ws = ident[-1]
            continue
        if ch.isdigit():
            start = i
            i += 1
            while i < n and (src[i].isalnum() or src[i] in (".", "_")):
                i += 1
            out.append(src[start:i])
            prev_allows_regex = False
            prev_non_ws = src[i - 1]
            continue
        if ch == "{":
            brace_depth += 1
        elif ch == "}":
            if template_expr_depths and brace_depth == template_expr_depths[-1]:
                template_expr_depths.pop()
                out.append(ch)
                i += 1
                in_template = True
                read_template()
                continue
            brace_depth -= 1
        out.append(ch)
        i += 1
        if not ch.isspace():
            prev_non_ws = ch
            prev_allows_regex = ch in _JS_REGEX_PREV_CHARS
    return "".join(out)


def _extract_js_paren_block(src, open_idx):
    """Extract the balanced (...) slice starting at open_idx, skipping JS strings, templates, and regexes."""
    if open_idx < 0 or open_idx >= len(src) or src[open_idx] != "(":
        raise ValueError("expected '(' at call start")
    n = len(src)
    i = open_idx + 1
    paren_depth = 1
    brace_depth = 0
    template_expr_depths = []
    in_template = False
    prev_allows_regex = True
    prev_non_ws = "("

    def read_template():
        nonlocal i, in_template, prev_allows_regex, prev_non_ws
        while i < n:
            ch = src[i]
            if ch == "\\" and i + 1 < n:
                i += 2
                continue
            if ch == "`":
                i += 1
                in_template = False
                prev_allows_regex = False
                prev_non_ws = "`"
                return
            if ch == "$" and i + 1 < n and src[i + 1] == "{":
                i += 2
                template_expr_depths.append(brace_depth)
                in_template = False
                prev_allows_regex = True
                prev_non_ws = "{"
                return
            i += 1
        raise ValueError("unterminated template literal in call")

    while i < n:
        if in_template:
            read_template()
            continue
        ch = src[i]
        if ch in ("'", '"'):
            quote = ch
            i += 1
            while i < n:
                c = src[i]
                if c == "\\" and i + 1 < n:
                    i += 2
                    continue
                i += 1
                if c == quote:
                    break
            else:
                raise ValueError(f"unterminated string literal {quote} in call")
            prev_allows_regex = False
            prev_non_ws = quote
            continue
        if ch == "`":
            i += 1
            in_template = True
            read_template()
            continue
        if ch == "/" and prev_allows_regex:
            i += 1
            in_class = False
            while i < n:
                c = src[i]
                if c == "\\" and i + 1 < n:
                    i += 2
                    continue
                if c == "[":
                    in_class = True
                elif c == "]":
                    in_class = False
                elif c == "\n":
                    raise ValueError("unterminated regex literal in call")
                i += 1
                if c == "/" and not in_class:
                    break
            else:
                raise ValueError("unterminated regex literal in call")
            prev_allows_regex = False
            prev_non_ws = "/"
            continue
        if ch.isalpha() or ch in ("_", "$"):
            start = i
            i += 1
            while i < n and (src[i].isalnum() or src[i] in ("_", "$")):
                i += 1
            ident = src[start:i]
            prev_allows_regex = (prev_non_ws != "." and ident in _JS_REGEX_KEYWORDS)
            prev_non_ws = ident[-1]
            continue
        if ch.isdigit():
            i += 1
            while i < n and (src[i].isalnum() or src[i] in (".", "_")):
                i += 1
            prev_allows_regex = False
            prev_non_ws = src[i - 1]
            continue
        if ch == "{":
            brace_depth += 1
        elif ch == "}":
            if template_expr_depths and brace_depth == template_expr_depths[-1]:
                template_expr_depths.pop()
                i += 1
                in_template = True
                read_template()
                continue
            brace_depth -= 1
        elif ch == "(":
            paren_depth += 1
        elif ch == ")":
            paren_depth -= 1
            if paren_depth == 0:
                if template_expr_depths:
                    raise ValueError("unclosed template expression in call")
                return src[open_idx:i + 1]
        i += 1
        if not ch.isspace():
            prev_non_ws = ch
            prev_allows_regex = ch in _JS_REGEX_PREV_CHARS
    raise ValueError("unterminated http.createServer(...) call")


def _tokenize_js_expr(src):
    """Tokenize comment-stripped JS into (kind, text) tokens, preserving newlines and skipping spaces."""
    tokens = []
    n = len(src)
    i = 0
    brace_depth = 0
    template_expr_depths = []
    in_template = False
    tmpl_start = 0
    tmpl_has_interp = False
    prev_allows_regex = True
    prev_non_ws = ""

    def read_template():
        nonlocal i, in_template, tmpl_has_interp, prev_allows_regex, prev_non_ws
        while i < n:
            ch = src[i]
            if ch == "\\" and i + 1 < n:
                i += 2
                continue
            if ch == "`":
                i += 1
                in_template = False
                prev_allows_regex = False
                prev_non_ws = "`"
                if not template_expr_depths:
                    kind = "tmpl_dyn" if tmpl_has_interp else "tmpl"
                    tokens.append((kind, src[tmpl_start:i]))
                return
            if ch == "$" and i + 1 < n and src[i + 1] == "{":
                tmpl_has_interp = True
                i += 2
                template_expr_depths.append(brace_depth)
                in_template = False
                prev_allows_regex = True
                prev_non_ws = "{"
                return
            i += 1
        raise ValueError("unterminated template literal in server handler")

    while i < n:
        if in_template:
            read_template()
            continue
        ch = src[i]
        if ch == "\n":
            if not template_expr_depths:
                tokens.append(("nl", "\n"))
            i += 1
            continue
        if ch.isspace():
            i += 1
            continue
        if ch in ("'", '"'):
            start = i
            quote = ch
            i += 1
            while i < n:
                c = src[i]
                if c == "\\" and i + 1 < n:
                    i += 2
                    continue
                i += 1
                if c == quote:
                    break
            else:
                raise ValueError(f"unterminated string literal {quote} in server handler")
            if not template_expr_depths:
                tokens.append(("str", src[start:i]))
            prev_allows_regex = False
            prev_non_ws = quote
            continue
        if ch == "`":
            if not template_expr_depths:
                tmpl_start = i
                tmpl_has_interp = False
            i += 1
            in_template = True
            read_template()
            continue
        if ch == "/" and prev_allows_regex:
            start = i
            i += 1
            in_class = False
            while i < n:
                c = src[i]
                if c == "\\" and i + 1 < n:
                    i += 2
                    continue
                if c == "[":
                    in_class = True
                elif c == "]":
                    in_class = False
                elif c == "\n":
                    raise ValueError("unterminated regex literal in server handler")
                i += 1
                if c == "/" and not in_class:
                    break
            else:
                raise ValueError("unterminated regex literal in server handler")
            if not template_expr_depths:
                tokens.append(("regex", src[start:i]))
            prev_allows_regex = False
            prev_non_ws = "/"
            continue
        if ch.isalpha() or ch in ("_", "$"):
            start = i
            i += 1
            while i < n and (src[i].isalnum() or src[i] in ("_", "$")):
                i += 1
            ident = src[start:i]
            if not template_expr_depths:
                tokens.append(("ident", ident))
            prev_allows_regex = (prev_non_ws != "." and ident in _JS_REGEX_KEYWORDS)
            prev_non_ws = ident[-1]
            continue
        if ch.isdigit():
            start = i
            i += 1
            while i < n and (src[i].isalnum() or src[i] in (".", "_")):
                i += 1
            if not template_expr_depths:
                tokens.append(("num", src[start:i]))
            prev_allows_regex = False
            prev_non_ws = src[i - 1]
            continue
        if ch == "{":
            brace_depth += 1
        elif ch == "}":
            if template_expr_depths and brace_depth == template_expr_depths[-1]:
                template_expr_depths.pop()
                i += 1
                in_template = True
                read_template()
                continue
            brace_depth -= 1
        if src.startswith(("===", "!=="), i):
            op = src[i:i + 3]
            i += 3
        elif src.startswith(("==", "!=", "&&", "||"), i):
            op = src[i:i + 2]
            i += 2
        else:
            op = ch
            i += 1
        if not template_expr_depths:
            tokens.append(("op", op))
        prev_non_ws = op[-1]
        prev_allows_regex = prev_non_ws in _JS_REGEX_PREV_CHARS
    return tokens


def _static_route_from_tokens(operand_tokens):
    """Return static route string if operand_tokens is a single unescaped string/backtick literal, else None."""
    if len(operand_tokens) != 1:
        return None
    kind, raw = operand_tokens[0]
    if kind not in ("str", "tmpl"):
        return None
    body = raw[1:-1]
    if "\\" in body or "${" in body:
        return None
    if not body.startswith("/"):
        return None
    return body


def check_web_shaders_exemptions(root):
    """Verify web-shaders-metal neither reads, serves, nor references exempted web JS files."""
    errors = []
    # Self-check comment stripping handles block comments, trailing comments, inline comments, regexes, and templates.
    for sample, token, want_present in (
        ("/* pion_host_bridge */ const ok = 1;", "pion_host_bridge", False),
        ("const ok = 1; // pion_wasm_rt_web", "pion_wasm_rt_web", False),
        ("const x = 'pion_host_bridge'; // trailing comment", "pion_host_bridge", True),
        ("const x = 'a' /* note */ + 'pion_wasm_rt_web';", "pion_wasm_rt_web", True),
        ("const r = /\\/\\//; import('./pion_host_bridge.mjs');", "pion_host_bridge", True),
        ("const t = `${/* pion_host_bridge */ 'ok'} ${'pion_wasm_rt_web'}`;", "pion_host_bridge", False),
        ("const t = `${/* pion_host_bridge */ 'ok'} ${'pion_wasm_rt_web'}`;", "pion_wasm_rt_web", True),
    ):
        stripped = strip_js_comments(sample)
        if (token in stripped) != want_present:
            errors.append(f"strip_js_comments mismatch for {sample!r}: {token!r} -> {token in stripped}")

    for rel in ("scripts/check-web-shaders.mjs", "web/host.js", "web/host_webgpu.js"):
        raw = (root / rel).read_text(encoding="utf-8")
        try:
            code = strip_js_comments(raw)
        except ValueError as exc:
            errors.append(f"strip_js_comments failed on {rel}: {exc}")
            continue
        for lineno, line in enumerate(code.splitlines(), 1):
            for token in ("pion_host_bridge", "pion_wasm_rt_web"):
                if token in line:
                    errors.append(f"{rel}:{lineno} mentions {token} (cannot exempt from web_shaders)")
        if rel == "scripts/check-web-shaders.mjs":
            allowed_web_files = {"host.js", "host_webgpu.js"}
            found_web_files = set()
            for m in re.finditer(r"path\.(?:join|resolve)\(\s*REPO_ROOT\s*,\s*([^)]*)\)", code):
                args = m.group(1)
                pair = re.fullmatch(r"""(['"])web\1\s*,\s*(['"])([^'"]+)\2""", args.strip())
                single = re.fullmatch(r"""(['"])web/([^'"]+)\1""", args.strip())
                if pair:
                    target = pair.group(3)
                elif single:
                    target = single.group(2)
                else:
                    errors.append(f"{rel}: non-allowlisted REPO_ROOT path expression: {m.group(0)}")
                    continue
                if target not in allowed_web_files:
                    errors.append(f"{rel}: unexpected web path {target!r} (allowed: {sorted(allowed_web_files)})")
                else:
                    found_web_files.add(target)
            if found_web_files != allowed_web_files:
                errors.append(f"{rel}: expected web paths {sorted(allowed_web_files)}, found {sorted(found_web_files)}")

            srv_matches = list(re.finditer(r"http\.createServer\s*\(", code))
            if not srv_matches:
                errors.append(f"{rel}: could not locate http.createServer(")
            else:
                allowed_get_routes = {"/", "/index.html", "/compact-check", "/host-check", "/host.js", "/host_webgpu.js"}
                allowed_all_routes = allowed_get_routes | {"/result"}
                found_get_routes = set()
                rhs_delims = frozenset({"&&", "||", ")", ",", ";", "?", ":", "{", "}"})
                lhs_delims = frozenset({"&&", "||", "(", ",", ";", "?", ":", "{", "}"})
                route_re = re.compile(r"""reqPath\s*===?\s*(?:(['"])(/[^'"]*)\1|`((?:\\.|[^`])*)`)""")
                for sm in srv_matches:
                    open_idx = sm.end() - 1
                    try:
                        srv_block = _extract_js_paren_block(code, open_idx)
                        tokens = _tokenize_js_expr(srv_block)
                    except ValueError as exc:
                        errors.append(f"{rel}: {exc}")
                        continue
                    for idx, (kind, text) in enumerate(tokens):
                        if kind == "ident" and text == "reqPath" and idx + 1 < len(tokens):
                            nxt_kind, nxt_text = tokens[idx + 1]
                            if nxt_kind == "op" and nxt_text in (".", "["):
                                errors.append(f"{rel}: dynamic reqPath access (reqPath{nxt_text}...) in server handler")
                        if kind == "op" and text in ("==", "==="):
                            if idx > 0 and tokens[idx - 1] == ("ident", "reqPath"):
                                j = idx + 1
                                while j < len(tokens) and tokens[j][0] != "nl" and not (
                                    tokens[j][0] == "op" and tokens[j][1] in rhs_delims
                                ):
                                    j += 1
                                rhs = tokens[idx + 1:j]
                                route = _static_route_from_tokens(rhs)
                                if route is None:
                                    expr_text = " ".join(t[1] for t in rhs) or "<empty>"
                                    errors.append(f"{rel}: non-static reqPath comparison: reqPath {text} {expr_text}")
                                elif route not in allowed_all_routes:
                                    errors.append(f"{rel}: unexpected HTTP route {route!r} in server handler")
                            elif idx + 1 < len(tokens) and tokens[idx + 1] == ("ident", "reqPath"):
                                j = idx - 1
                                while j >= 0 and tokens[j][0] != "nl" and not (
                                    tokens[j][0] == "op" and tokens[j][1] in lhs_delims
                                ):
                                    j -= 1
                                lhs = tokens[j + 1:idx]
                                route = _static_route_from_tokens(lhs)
                                if route is None:
                                    expr_text = " ".join(t[1] for t in lhs) or "<empty>"
                                    errors.append(f"{rel}: non-static reqPath comparison: {expr_text} {text} reqPath")
                                elif route not in allowed_all_routes:
                                    errors.append(f"{rel}: unexpected HTTP route {route!r} in server handler")
                    for m in re.finditer(r"""req\.method\s*===?\s*(['"`])GET\1[^\{]*""", srv_block):
                        cond = m.group(0)
                        for rm in route_re.finditer(cond):
                            tmpl = rm.group(3)
                            route = tmpl if tmpl is not None else rm.group(2)
                            if route in allowed_get_routes:
                                found_get_routes.add(route)
                            elif "${" not in route:
                                errors.append(f"{rel}: unexpected GET static route {route!r}")
                if not {"/host.js", "/host_webgpu.js"}.issubset(found_get_routes):
                    errors.append(f"{rel}: missing expected GET routes, found {sorted(found_get_routes)}")
    return errors


def self_test_web_shaders_exemptions():
    """Unit-test check_web_shaders_exemptions on synthetic JS servers (including >4000-char handlers and templates)."""
    errors = []
    base_prefix = (
        "const a = path.join(REPO_ROOT, 'web', 'host.js');\n"
        "const b = path.join(REPO_ROOT, 'web', 'host_webgpu.js');\n"
    )
    filler = "const pad = '" + ("x" * 4200) + "';\nconst traps = [')', \")\", `)`, /)/, `${')'}`];\n"

    def run_case(label, server_src, want_ok, want_substr=None):
        with tempfile.TemporaryDirectory() as tmp:
            troot = Path(tmp)
            (troot / "scripts").mkdir()
            (troot / "web").mkdir()
            (troot / "web/host.js").write_text("export const ok = 1;\n", encoding="utf-8")
            (troot / "web/host_webgpu.js").write_text("export const ok = 2;\n", encoding="utf-8")
            (troot / "scripts/check-web-shaders.mjs").write_text(base_prefix + server_src, encoding="utf-8")
            got = check_web_shaders_exemptions(troot)
        if want_ok and got:
            errors.append(f"web_shaders_exemptions {label}: unexpected errors {got}")
        elif not want_ok and not got:
            errors.append(f"web_shaders_exemptions {label}: expected error, got none")
        elif want_substr and not any(want_substr in e for e in got):
            errors.append(f"web_shaders_exemptions {label}: expected {want_substr!r} in {got}")

    run_case(
        "over-4000-valid",
        "http.createServer((req, res) => {\n"
        + filler
        + "if (req.method === 'GET' && reqPath === '/host.js') {}\n"
        + "if (req.method === 'GET' && reqPath === '/host_webgpu.js') {}\n"
        + "});\n",
        True,
    )
    run_case(
        "over-4000-unexpected-route",
        "http.createServer((req, res) => {\n"
        + filler
        + "if (req.method === 'GET' && reqPath === '/host.js') {}\n"
        + "if (req.method === 'GET' && reqPath === '/host_webgpu.js') {}\n"
        + "if (req.method === 'GET' && reqPath === '/evil.mjs') {}\n"
        + "});\n",
        False,
        "/evil.mjs",
    )
    run_case(
        "backtick-static-valid",
        "http.createServer((req, res) => {\n"
        + "if (req.method === 'GET' && reqPath === `/host.js`) {}\n"
        + "if (req.method === 'GET' && reqPath === `/host_webgpu.js`) {}\n"
        + "});\n",
        True,
    )
    run_case(
        "backtick-static-unexpected",
        "http.createServer((req, res) => {\n"
        + "if (req.method === 'GET' && reqPath === `/host.js`) {}\n"
        + "if (req.method === 'GET' && reqPath === `/host_webgpu.js`) {}\n"
        + "if (req.method === 'GET' && reqPath === `/unexpected`) {}\n"
        + "});\n",
        False,
        "/unexpected",
    )
    run_case(
        "backtick-dynamic-interpolation",
        "http.createServer((req, res) => {\n"
        + "if (req.method === 'GET' && reqPath === '/host.js') {}\n"
        + "if (req.method === 'GET' && reqPath === '/host_webgpu.js') {}\n"
        + "if (req.method === 'GET' && reqPath === `/assets/${name}`) {}\n"
        + "});\n",
        False,
        "non-static reqPath comparison",
    )
    run_case(
        "backtick-dynamic-prefix",
        "http.createServer((req, res) => {\n"
        + "if (req.method === 'GET' && reqPath === '/host.js') {}\n"
        + "if (req.method === 'GET' && reqPath === '/host_webgpu.js') {}\n"
        + "if (req.method === 'GET' && reqPath === `${prefix}/host.js`) {}\n"
        + "});\n",
        False,
        "non-static reqPath comparison",
    )
    for dyn_label, expr, want_err in (
        ("env-route", "if (req.method === 'GET' && reqPath === process.env.ROUTE) {}\n", "non-static reqPath comparison"),
        ("concat-route", "if (req.method === 'GET' && reqPath === '/host.js' + '.map') {}\n", "non-static reqPath comparison"),
        ("reverse-unexpected-route", "if (req.method === 'GET' && '/evil.mjs' === reqPath) {}\n", "/evil.mjs"),
        ("reverse-concat-route", "if (req.method === 'GET' && '/host.js' + '.map' === reqPath) {}\n", "non-static reqPath comparison"),
        ("var-route", "const r = '/host.js'; if (req.method === 'GET' && reqPath === r) {}\n", "non-static reqPath comparison"),
        ("method-startswith", "if (req.method === 'GET' && reqPath.startsWith('/host')) {}\n", "dynamic reqPath access"),
        ("bracket-access", "if (req.method === 'GET' && reqPath['startsWith']('/host')) {}\n", "dynamic reqPath access"),
    ):
        run_case(
            dyn_label,
            "http.createServer((req, res) => {\n"
            + "if (req.method === 'GET' && reqPath === '/host.js') {}\n"
            + "if (req.method === 'GET' && reqPath === '/host_webgpu.js') {}\n"
            + expr
            + "});\n",
            False,
            want_err,
        )
    run_case(
        "unterminated-createServer",
        "http.createServer((req, res) => {\n"
        + "if (req.method === 'GET' && reqPath === '/host.js') {}\n",
        False,
        "unterminated",
    )
    return errors


def check_pr_workflows(root, gate):
    """Run the workflow shell with fixture API responses, including the actual jq filters."""
    errors = []
    ready = (root / ".github/workflows/macos-ready.yml").read_text(encoding="utf-8")
    for guard in ("types: [labeled, ready_for_review]", "!github.event.pull_request.draft",
                  "github.event.action == 'ready_for_review'",
                  "github.event.action == 'labeled' && github.event.label.name == 'ci:macos'",
                  "ACTION: ${{ github.event.action }}", "actions: write"):
        if guard not in ready:
            errors.append(f"macos-ready.yml missing {guard}")
    # Start after the two self-tests so Decide cannot recursively run this check.
    decide = gate.split("python3 scripts/ci-main-reuse.py --self-test\n", 1)[1].split("\n      - name:", 1)[0]
    rerun = ready.split("        run: |\n", 1)[1].split("\n      - name:", 1)[0]
    with tempfile.TemporaryDirectory() as tmp:
        output = Path(tmp, "output")
        gh = Path(tmp, "gh")
        gh.write_text(r'''#!/bin/bash
set -eu
case "$*" in
  *"/pulls/7/files?"*) [ "${DENY:-}" != files ] || exit 1; echo "$FILES" ;;
  *"/pulls/7 "*) [ "${DENY:-}" != pull ] || exit 1; jq -r "${!#}" <<< "$PULL" ;;
  *"/issues/7/labels"*) [ "${DENY:-}" != labels ] || exit 1; jq -r ".labels | ${!#}" <<< "$PULL" ;;
  *"/ci.yml/runs?"*) echo "42 $STATUS $CONCLUSION 1" ;;
  *"/runs/42 "*) echo completed ;;
  *"/runs/42/jobs?"*) jq -r "${!#}" <<< "$JOBS" ;;
  "api -X POST repos/r/r/actions/jobs/1/rerun") echo rerun >> "$GITHUB_OUTPUT" ;;
  *) echo "Unexpected request $*" >&2; exit 1 ;;
esac
''')
        gh.chmod(0o755)

        def run(script, draft, labelled, **env):
            output.write_text("")
            pull = {"head": {"sha": "abc"}, "draft": draft, "state": "open",
                    "labels": [{"name": "ci:macos"}] if labelled else []}
            result = subprocess.run(
                ["bash", "-euo", "pipefail", "-c", script], cwd=root, capture_output=True, text=True, timeout=10,
                env={"PATH": f"{tmp}:{os.environ['PATH']}", "REPO": "r/r", "GITHUB_OUTPUT": str(output),
                     "PULL": json.dumps(pull), **env})
            if result.returncode:
                errors.append(f"macOS workflow exit {result.returncode}: {result.stdout} {result.stderr}")
            return output.read_text().splitlines(), result.stdout

        for path, draft, labelled, arm, smoke, lanes in (
            (".github/workflows/ci.yml", True, True, False, False, ""),
            ("web/host.js", True, False, False, False, ""),
            ("web/host.js", False, False, False, False, "web_shaders"),
            ("web/host_webgpu.js", False, True, True, True, "web_shaders"),
            ("scripts/check-web-shaders.mjs", False, False, False, False, "web_shaders"),
            ("packages/host/native/mac_app.m", False, False, True, True, "apple_native"),
            ("packages/updater_cli/pion.toml", False, False, False, True, ""),
            ("README.md", False, True, True, True, ""),
        ):
            lines, _ = run(decide, draft, labelled, EVENT="pull_request", PR="7", PR_HEAD="abc", FILES=json.dumps([_rec(path)]))
            out = dict(line.split("=", 1) for line in lines)
            want = {"run": arm, "run_smoke": smoke, "run_native": bool(lanes),
                    "run_apple_native": "apple_native" in lanes, "run_web_shaders": "web_shaders" in lanes}
            if any(out.get(k) != str(v).lower() for k, v in want.items()) or out.get("native_lanes", "") != lanes:
                errors.append(f"macos-gate {path} draft={draft} labelled={labelled}: {out}, want {want} lanes={lanes!r}")

        # An unreadable API response or draft state from a different head cannot justify a skip or reuse.
        for deny, head, draft in (("pull", "abc", True), ("labels", "abc", False), ("files", "abc", False),
                                  ("", "old", True), ("", "abc", None)):
            lines, _ = run(decide, draft, False, EVENT="pull_request", PR="7", PR_HEAD=head, DENY=deny,
                           FILES=json.dumps([_rec("README.md")]))
            out = dict(line.split("=", 1) for line in lines)
            keys = ("run", "run_smoke", "run_native", "run_apple_native", "run_web_shaders",
                    "run_host_remote", "run_update_kill")
            if any(out.get(k) != "true" for k in keys) or "native_lanes" in out:
                errors.append(f"macos-gate deny={deny} head={head} draft={draft}: expected all checks, got {out}")

        # Python bounds each shell run. The fake API needs no system timeout command or real sleep.
        fixtures = '''timeout() { [ "$1" = --foreground ] || return 2; shift 2; "$@"; }
sleep() { STATUS=completed; echo waited; }
'''
        # Conclusions in order: arm64, smoke, native. A job cut off at timeout-minutes can be cancelled.
        for action, draft, labelled, ends, status, want in (
            ("ready_for_review", False, False, "skipped skipped skipped", "completed", "rerun"),
            ("ready_for_review", False, True, "skipped skipped skipped", "in_progress", "rerun"),
            ("ready_for_review", False, True, "skipped skipped skipped", "cancelled", "warn"),
            ("ready_for_review", True, True, "skipped skipped skipped", "completed", "skip"),
            ("ready_for_review", False, True, "success success success", "completed", "skip"),
            ("ready_for_review", False, True, "success success skipped", "completed", "skip"),
            ("ready_for_review", False, True, "success success skipped", "in_progress", "skip"),
            ("ready_for_review", False, False, "skipped skipped in_progress", "in_progress", "skip"),
            ("ready_for_review", False, False, "skipped skipped success", "in_progress", "skip"),
            ("ready_for_review", False, True, "skipped skipped success", "in_progress", "rerun"),
            ("ready_for_review", False, True, "success in_progress skipped", "in_progress", "skip"),
            ("ready_for_review", False, False, "skipped skipped success", "completed", "skip"),
            ("ready_for_review", False, True, "skipped skipped success", "completed", "rerun"),
            ("ready_for_review", False, True, "success skipped success", "completed", "rerun"),
            ("ready_for_review", False, True, "failure success skipped", "completed", "warn"),
            ("ready_for_review", False, True, "failure success skipped", "in_progress", "warn"),
            ("ready_for_review", False, True, "success cancelled success", "completed", "warn"),
            ("ready_for_review", False, True, "success cancelled failure", "completed", "warn"),
            ("ready_for_review", False, True, "timed_out success skipped", "completed", "warn"),
            ("labeled", False, True, "skipped skipped success", "in_progress", "rerun"),
            ("labeled", False, True, "skipped skipped success", "completed", "rerun"),
            ("labeled", False, True, "skipped success skipped", "completed", "rerun"),
            ("labeled", False, True, "skipped skipped failure", "completed", "warn"),
            ("labeled", False, True, "skipped cancelled skipped", "in_progress", "warn"),
            ("labeled", False, True, "skipped skipped timed_out", "completed", "warn"),
            ("labeled", False, True, "success success skipped", "completed", "skip"),
            ("labeled", False, False, "skipped success success", "completed", "skip"),
            ("labeled", True, True, "skipped success success", "completed", "skip"),
        ):
            jobs = []
            for name, end in zip(("gate", "arm64", "smoke", "native"), ("success", *ends.split())):
                running = end == "in_progress"
                jobs.append({"name": f"macos-{name}", "id": len(jobs) + 1, "status": end if running else "completed",
                             "conclusion": None if running else end})
            lines, log = run(fixtures + rerun, draft, labelled, ACTION=action, PR_NUMBER="7", PR_HEAD_SHA="abc",
                             HEAD_REPO="r/r", JOB_START_EPOCH=str(int(time.time())), JOBS=json.dumps({"jobs": jobs}),
                             STATUS="in_progress" if status == "in_progress" else "completed",
                             CONCLUSION="cancelled" if status == "cancelled" else "success")
            if (lines != (["rerun"] if want == "rerun" else [])
                    or ("::warning::" in log and "push a fix" in log) != (want == "warn")
                    or ("waited" in log) != (status == "in_progress" and want == "rerun")):
                errors.append(f"macos-ready {action} draft={draft} labelled={labelled} {ends} ({status}): "
                              f"expected {want}, got {lines} {log}")
    return errors


def main(argv):
    if argv[1:] == ["--self-test"]:
        bad = [f"{p}: {not want} (want {want})" for p, want in SELF_TEST.items() if needs_macos(p) != want]
        bad += self_test_web_shaders_exemptions()
        # macos-gate has a sparse checkout. Both Linux gates run this on the full tree.
        root = Path(__file__).resolve().parents[1]
        if (root / ".github/workflows/ci.yml").is_file():
            checks = runpy.run_path(str(root / "scripts/ci-linux-relevant.py"))
            bad += check_pr_workflows(root, checks["workflow_job"](root, "macos-gate"))
            bad += checks["check_cas_inputs"](root, "macos")
            expected = APPLE_HASH_INPUTS + tuple("!" + p for p in APPLE_HASH_EXCLUDES)
            if checks["workflow_hash_patterns"](root, "macos-native", "NATIVE_HASH") != expected:
                bad.append("ci.yml macos-native NATIVE_HASH differs from Apple hash inputs")
            bad += check_web_shaders_exemptions(root)
            # check-mac-update-kill.sh: every header its test program reads and every path dependency of the updater it
            # builds must run it here. Those not the headers' run macos-smoke again on main.
            reuse = runpy.run_path(str(root / "scripts/ci-main-reuse.py"))
            files, unresolved = checks["include_closure"](root, UPDATE_KILL[:2], ("packages/host/compat", "packages/host/native"))
            deps, missing = checks["pion_dep_closure"](root, ["packages/updater_cli"])
            if unresolved or missing or len(files) < 20 or len(deps) < 2:
                bad.append(f"update_kill closure: {deps}, missing {missing}, unresolved {unresolved}; {files}")
            for p in [*files, *(d + f for d in deps for f in ("/pion.toml", "/src/a.pion")),
                      *(p.replace("**", "src/a.pion").replace("*", "mac_a") for p in UPDATE_KILL)]:
                if not needs_update_kill(p):
                    bad.append(f"update_kill closure: {p} does not run check-mac-update-kill.sh in macos-smoke")
                if not p.endswith(".h") and not reuse["path_invalidates_job"]("macos-smoke", "ci.yml", p):
                    bad.append(f"ci-main-reuse drift: {p} runs check-mac-update-kill.sh but not macos-smoke on main")
        for p in (*WINDOWS_TESTS, WINDOWS_DEVICE):
            if needs_macos(p) or any(scopes([p]).values()):
                bad.append(f"Windows-only input triggers macOS: {p}")
            other = p.replace("/iv_", "/nested/iv_")
            key = "host_remote" if p == WINDOWS_DEVICE else "apple_native"
            for records in ([_rec(p, other)], [_rec(other, p)], [_rec(p), _rec(other)]):
                d = pr_files_decision(json.dumps(records))
                if d["failopen"] or not d["macos"] or not d[key]:
                    bad.append(f"missing {key} for {records}")
        bad += [
            f"scopes {p}: {got} (want {want})"
            for p, want in SCOPE_SELF_TEST.items()
            if (got := (needs_apple_native(p), needs_web_shaders(p))) != want
        ]
        for name in ("android_sp_present_test.c", "mac_app_test.m", "apple_idle_test.m",
                     "egl_age_test.c", "hotkey_and_single_instance_test.c"):
            d = pr_files_decision(json.dumps([_rec(f"packages/host/tests/{name}")]))
            expected = not name.startswith("android_")
            if (d["macos"], d["apple_native"], d["web_shaders"], d["host_remote"]) != (
                expected, expected, False, False
            ):
                bad.append(f"unexpected host test scopes for {name}: {d}")
        both = scopes(["packages/ui/src/a.pion", "web/host.js", "packages/host/native/ios_app.m"])
        if both != {"apple_native": True, "web_shaders": True, "host_remote": False, "update_kill": False}:
            bad.append(f"scopes of a mixed change: {both}")
        if scopes([]) != {"apple_native": False, "web_shaders": False, "host_remote": False, "update_kill": False}:
            bad.append("scopes of no change must be all false")
        for path in (
            "packages/host/compat/pion_mb_compat.c", "packages/host/compat/moonbit.h",
            "packages/host/native/groups.h", "packages/host/native/apple.h",
            "packages/host/native/apple_backdrop_warp.h",
            "packages/host_remote/tests/check.sh", "packages/host/remote/iv_host.c",
            "packages/host/remote/iv_gpu.h", "packages/host/wire/iv_wire.c", "packages/host/native/apple_metal_core.h",
            "packages/host/native/apple_text.m", "packages/hostapi/src/host.pion",
            ".github/workflows/ci.yml", "scripts/ci-macos-relevant.py",
        ):
            d = pr_files_decision(json.dumps([_rec(path)]))
            if d["failopen"] or not d["macos"] or "host_remote=true" not in format_decision(d).splitlines():
                bad.append(f"missing host_remote check for {path}")
        renamed = pr_files_decision(json.dumps([_rec("old/check.sh", "packages/host_remote/tests/check.sh")]))
        if renamed["failopen"] or not renamed["macos"] or not renamed["host_remote"]:
            bad.append("renaming a host_remote file away must still run its tests")
        for path in (
            "packages/host_remote/README.md", "packages/host/wire/spec.md", "packages/host/compat/README.md",
            "packages/host/native/gles_render.h", "packages/host/native/win.h", "packages/host/native/win_render.h",
            "packages/host/native/linux.h", "packages/host/native/linux_idle.h", "packages/host/native/android_device.h",
            "packages/host/native/apple_render.m", "packages/host/native/mac_app.m", "web/host.js",
            "packages/ui/src/view_host.pion",
        ):
            if scopes([path])["host_remote"] or (path.endswith(".md") and needs_macos(path)):
                bad.append(f"unexpected check for {path}")
        for p in ("packages/host/native/apple_render.m", "packages/host/native/win_update.h", "packages/host/native/linux_update.h",
                  "packages/host/DESKTOP.md", "packages/ui/src/app.pion", "packages/updater/src/feed.pion",
                  "packages/host/tests/mac_updater_test.m"):
            if needs_update_kill(p):
                bad.append(f"{p} runs check-mac-update-kill.sh")
        for name, (text, macos, apple, web, failopen) in PR_FILES_SELF_TEST.items():
            d = pr_files_decision(text)
            got = (d["macos"], d["apple_native"], d["web_shaders"], bool(d["failopen"]))
            if got != (macos, apple, web, failopen):
                bad.append(f"pr-files {name}: {got} (want {(macos, apple, web, failopen)})")
            if failopen and not d["host_remote"]:
                bad.append(f"pr-files {name}: host_remote must fail open")
            if failopen and not d["update_kill"]:
                bad.append(f"pr-files {name}: update_kill must fail open")
            if "\n" in d["failopen"]:
                bad.append(f"pr-files {name}: failopen spans lines")
        bump = pr_files_decision(json.dumps(_PION_SHA_BUMP_FILES))
        if (bump["macos"], bump["host_remote"], bump["update_kill"],
                bump["apple_native"], bump["web_shaders"], bump["failopen"]) != (
            True, True, True, False, False, ""
        ):
            bad.append(f"pion sha bump (#3308 shape) unexpected decision: {bump}")
        for b in bad:
            print(f"FAIL: {b}", file=sys.stderr)
        if not bad:
            print(
                f"OK: ci-macos-relevant.py rules ({len(SELF_TEST)} paths, {len(SCOPE_SELF_TEST)} scope paths,"
                f" {len(PR_FILES_SELF_TEST)} pr-files cases)"
            )
        return 1 if bad else 0
    if argv[1:] == ["--pr-files"]:
        sys.stdout.write(format_decision(pr_files_decision(sys.stdin.read())))
        return 0
    hits = [p for p in (line.strip() for line in sys.stdin) if p and needs_macos(p)]
    for p in hits:
        print(p)
    return 0 if hits else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
