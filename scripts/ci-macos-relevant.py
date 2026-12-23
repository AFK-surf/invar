#!/usr/bin/env python3
"""Select macos-arm64 + macos-smoke and their scoped checks independently from pull request files.

  ci-macos-relevant.py < changed-paths      prints the paths that need macOS; exit 0 when there are any, 1 when none
  ci-macos-relevant.py --pr-files < gh-output
                                            reads `gh api --paginate repos/R/pulls/N/files` (one JSON array per
                                            page) and prints, for macos-gate:
                                              count=N             the files listed
                                              failopen=REASON     non-empty when nothing may be skipped
                                              macos=true|false    whether a file only macOS can judge is touched
                                              hits=P1 P2 P3[ ...] the first of those
                                              apple_native=true|false, web_shaders=true|false
                                                                  whether macos-native must run apple-native
                                                                  (check-ios-host.sh) and web-shaders-metal
                                                                  (check-web-shaders.mjs)
                                              host_remote=true|false  whether macos-smoke must run host_remote tests
                                            A renamed file counts under its old name too. An empty list, one of 3000
                                            files or more (GitHub's cap: it may be cut) or a malformed record fails
                                            open: failopen is set and every value is true.
  ci-macos-relevant.py --self-test          checks the rules on fixed examples

A pull request that touches no NEED input runs macos-arm64 and macos-smoke when labelled ci:macos (MERGING.md: with its
`Ready for main:` comment) and on every push after that. The list errs wide: a file left off it means the author
learns of a macOS failure only at Ready.
"""
import fnmatch
from pathlib import Path
import runpy
import json
import sys

# What the macOS jobs alone build or run: the Apple native host and its tests (everything under the
# native directories but what only another platform reads), web/host.js's shaders (compiled under Metal by
# web-shaders-metal), shader_source's GLSL-to-MSL translation (its MSL is compiled by Metal on macOS alone: Linux
# compiles the GLSL), film's offscreen pictures, the host packages' Pion side (a hostapi function every native host
# must implement fails to link on macOS alone when mac_app.m lacks it), the apps and templates linked with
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
    "web/host.js",
    "web/host_webgpu.js",
    "examples/embed_host/**",
    "examples/jsx_app/**",
    "examples/worker_app/**",
    "examples/templates/**",
    "scripts/check-ios-host.sh",
    "scripts/native-fingerprint.py",
    "scripts/native-build-one.sh",
    "scripts/test-native-incremental.sh",
    "scripts/check-web-shaders.mjs",
    "scripts/test-invar-cli.sh",
    "scripts/test-invar-shot-preview.py",
    "scripts/ci-*",
    "scripts/build-*",
    "scripts/ci-macos-relevant.py",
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
    "packages/host/native/webview2/**",
    "packages/host/tests/linux_*",
    "packages/host/tests/gles_*",
    "packages/host/tests/win_*",
    *WINDOWS_TESTS,
    "packages/host/tests/android_*",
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
# the film files the script compiles and reads outside it, the scripts that drive it and the CI that decides the skip.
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
    "packages/film/native/**",
    "packages/film/pion.toml",
    "packages/film/src/film_native.pion",
    "scripts/test-native-incremental.sh",
    "scripts/test-ios-edit-menu.sh",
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
    "packages/host/tests/linux_*",
    "packages/host/tests/gles_*",
    "packages/host/tests/win_*",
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
# The inputs of web-shaders-metal (scripts/check-web-shaders.mjs reads web/host.js alone; the rest of web/ is kept on
# it so a new import is never missed).
WEB_SHADERS = (
    "web/**",
    "web/host_webgpu.js",
    "scripts/check-web-shaders.mjs",
    "scripts/test-web-shaders-retry.mjs",
    "scripts/ci-macos-relevant.py",
    ".github/workflows/ci.yml",
    ".github/workflows/macos-ready.yml",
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
    return match(path, WEB_SHADERS) and not match(path, ("**/*.md",))


def needs_host_remote(path):
    return match(path, HOST_REMOTE) and not match(path, OTHER_PLATFORM)


def scopes(paths):
    return {
        "apple_native": any(needs_apple_native(p) for p in paths),
        "host_remote": any(needs_host_remote(p) for p in paths),
        "web_shaders": any(needs_web_shaders(p) for p in paths),
    }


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
        return {"count": count, "failopen": failopen, "macos": True, "hits": [],
                "apple_native": True, "web_shaders": True, "host_remote": True}
    sc = scopes(paths)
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
    ]) + "\n"


def _rec(fn, prev=None):
    r = {"filename": fn, "status": "renamed" if prev else "modified"}
    if prev:
        r["previous_filename"] = prev
    return r


# name: (gh output, want macos, want apple_native, want web_shaders, want failopen set)
PR_FILES_SELF_TEST = {
    "pion only": (json.dumps([_rec("packages/ui/src/view_host.pion")]), False, False, False, False),
    "web shader edit": (json.dumps([_rec("web/host.js")]), True, False, True, False),
    "web webgpu companion edit": (json.dumps([_rec("web/host_webgpu.js")]), True, False, True, False),
    "web host.js renamed out of web/": (json.dumps([_rec("old/host.js", "web/host.js")]), True, False, True, False),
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
    "packages/host/tests/apple_idle_test.m": True,
    "packages/host/tests/win_idle_test.c": False,
    "packages/host/tests/win_v19_portable_hlsl.h": True,
    "packages/host/tests/win_other.h": False,
    "packages/host/compat/pion_mb_compat.c": True,
    "packages/hostapi/native/wake_bridge.c": True,
    "packages/hostapi/src/host.pion": True,
    "packages/film/src/film.pion": True,
    "web/host.js": True,
    "web/host_webgpu.js": True,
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
    "packages/host/native/pointer_kinds.h": (True, False),
    "packages/host/native/egl_age.h": (True, False),
    "packages/host/native/gles_render.h": (False, False),
    "packages/host/native/win_render.cpp": (False, False),
    "packages/host/native/win_d3d_core.h": (False, False),
    "packages/host/native/win_d3d_passes.h": (False, False),
    "packages/host/native/android/Foo.java": (False, False),
    "packages/host/native/README.md": (False, False),
    "packages/host/tests/apple_idle_test.m": (True, False),
    "packages/host/tests/win_idle_test.c": (False, False),
    "packages/host/compat/pion_mb_compat.c": (True, False),
    "packages/hostapi/native/wake_bridge.c": (True, False),
    "packages/film/native/film_bridge.c": (True, False),
    "packages/film/src/film_native.pion": (True, False),
    "packages/film/src/film.pion": (False, False),
    "scripts/check-ios-host.sh": (True, False),
    "scripts/native-build-one.sh": (True, False),
    "scripts/test-ios-edit-menu.sh": (True, False),
    "web/host.js": (False, True),
    "web/host_webgpu.js": (False, True),
    "web/pion_host_bridge.mjs": (False, True),
    "web/README.md": (False, False),
    "scripts/check-web-shaders.mjs": (False, True),
    "scripts/test-web-shaders-retry.mjs": (False, True),
    "scripts/ci-macos-relevant.py": (True, True),
    ".github/workflows/ci.yml": (True, True),
    ".github/workflows/macos-ready.yml": (True, True),
    ".github/workflows/win-shaders.yml": (False, False),
    "scripts/ci-main-reuse.py": (False, False),
}


def main(argv):
    if argv[1:] == ["--self-test"]:
        bad = [f"{p}: {not want} (want {want})" for p, want in SELF_TEST.items() if needs_macos(p) != want]
        # macos-gate has a sparse checkout. Both Linux gates run this on the full tree.
        root = Path(__file__).resolve().parents[1]
        if (root / ".github/workflows/ci.yml").is_file():
            checks = runpy.run_path(str(root / "scripts/ci-linux-relevant.py"))
            bad += checks["check_cas_inputs"](root, "macos")
            expected = APPLE_HASH_INPUTS + tuple("!" + p for p in APPLE_HASH_EXCLUDES)
            if checks["workflow_hash_patterns"](root, "macos-native", "NATIVE_HASH") != expected:
                bad.append("ci.yml macos-native NATIVE_HASH differs from Apple hash inputs")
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
        if both != {"apple_native": True, "web_shaders": True, "host_remote": False}:
            bad.append(f"scopes of a mixed change: {both}")
        if scopes([]) != {"apple_native": False, "web_shaders": False, "host_remote": False}:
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
        for name, (text, macos, apple, web, failopen) in PR_FILES_SELF_TEST.items():
            d = pr_files_decision(text)
            got = (d["macos"], d["apple_native"], d["web_shaders"], bool(d["failopen"]))
            if got != (macos, apple, web, failopen):
                bad.append(f"pr-files {name}: {got} (want {(macos, apple, web, failopen)})")
            if failopen and not d["host_remote"]:
                bad.append(f"pr-files {name}: host_remote must fail open")
            if "\n" in d["failopen"]:
                bad.append(f"pr-files {name}: failopen spans lines")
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
