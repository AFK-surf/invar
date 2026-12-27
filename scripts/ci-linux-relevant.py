#!/usr/bin/env python3
"""Which parts of Linux CI jobs a pull request's changed files can reach.

  ci-linux-relevant.py --pr-files < gh-output
                                            reads `gh api --paginate repos/R/pulls/N/files` (one JSON array per
                                            page) and prints, for linux-gate and linux-native scope steps:
                                              count=N             the files listed
                                              failopen=REASON     non-empty when nothing may be skipped
                                              linux_native=true|false
                                                                  whether an input of the Linux native host check
                                                                  (scripts/check-linux-host.sh) is touched
                                              linux_update_kill=true|false
                                                                  whether an input of linux-update-kill
                                                                  (scripts/check-linux-update-kill.sh) is touched
                                              gles_render=true|false
                                                                  whether an input of gles_render_test is touched
                                              static_wire=true|false
                                                                  whether an input of the standalone wire codec ASan/UBSan
                                                                  check (packages/host/wire) is touched
                                              static_web_js=true|false
                                                                  whether an input of the WebGL2 shader / Node JS bridge
                                                                  checks is touched
                                              static_android_java=true|false
                                                                  whether an input of the pure-JDK / Android static host
                                                                  checks is touched
                                              linux_x86_64=true|false
                                                                  whether linux-x86_64 must run on this PR (fail-open
                                                                  for every file outside LINUX_X86_64_IRRELEVANT)
                                              linux_web_android=true|false
                                                                  whether linux-web-android must run on this PR (fail-open
                                                                  for every file outside LINUX_WEB_ANDROID_IRRELEVANT)
                                              linux_static_js_java=true|false
                                                                  whether any of static_wire, static_web_js, or
                                                                  static_android_java is true
                                              webkit_probe=true|false
                                                                  whether an input of linux-native's live WebKitGTK
                                                                  unbridged egress probe (WEBKIT_PROBE) is touched
                                              native_incremental=true|false
                                                                  whether an input of linux-web-android's
                                                                  scripts/test-native-incremental.sh (NATIVE_INCREMENTAL)
                                                                  is touched
                                              hits=P1 P2 P3[ ...] the first linux_native inputs touched
                                            A renamed file counts under its old name too. An empty list, one of 3000
                                            files or more (GitHub's cap: it may be cut) or a malformed record fails
                                            open: failopen is set and every value is true.
  ci-linux-relevant.py --paths < list       the same output for a newline-separated list of changed paths (push:main
                                            feeds `git diff --name-only BEFORE HEAD`); an empty list fails open.
  ci-linux-relevant.py --self-test          checks the rules on fixed examples, include closures for gles_render_test,
                                            check-linux-host.sh, check-android-host.sh, iv_wire, every scripts/*.mjs
                                            invoked by linux-static-js-java and linux_grab_page_test, and
                                            cross-checks ci-main-reuse.py

linux-gate gates linux-x86_64, linux-native, linux-update-kill, linux-web-android, and linux-static-js-java on pull requests.
linux-native is skipped on a pull request only when linux_native is false AND main's native host cache holds this
exact NATIVE_HASH (main built all the test binaries); when linux-native runs it passes --skip-gles if gles_render
is false. native_incremental gates scripts/test-native-incremental.sh inside linux-web-android (on pull requests
via linux-gate, on push:main via `git diff --no-renames --name-only`).
When webkit_probe is true (a pull request's files, or on push:main the files the push changed) linux-native installs
WebKitGTK 6.0 and Xvfb and runs the live unbridged egress probe for real; otherwise it adds nothing.
push:main never skips via linux-gate. The lists err wide, as ci-macos-relevant.py's do.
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
    "!packages/host/tests/iv_d3d11_test.cpp",
    "!packages/host/tests/iv_d3d11_e2e_test.cpp",
    "!packages/host/tests/iv_win_text_remote_test.cpp",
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
# The inputs of linux-update-kill (scripts/check-linux-update-kill.sh): the test program and the headers it reads, the
# slot updater it builds with its path dependencies (the self-test walks both) and the toolchain that builds them.
LINUX_UPDATE_KILL = (
    ".github/workflows/ci.yml",
    "scripts/ci-linux-relevant.py",
    "scripts/ci-main-reuse.py",
    "pion.lock",
    "scripts/check-linux-update-kill.sh",
    "scripts/ci-install-linux-deps.sh",
    "scripts/ci-fetch-pion-prebuilt.sh",
    "scripts/ci-bootstrap-pion-linux.sh",
    "packages/host/tests/linux_updater_test.c",
    "packages/host/tests/linux_kill_step.c",
    "packages/host/compat/**",
    "packages/host/native/invar_env.h",
    "packages/host/native/linux_closing.h",
    "packages/host/native/linux_slot_path.h",
    "packages/host/native/linux_soup.h",
    "packages/host/native/linux_spawn_env.h",
    "packages/host/native/linux_update.h",
    "packages/host/native/mini_json.h",
    "packages/host/native/relaunch_argv.h",
    "packages/host/native/update_delta.h",
    "packages/updater_cli/**",
    "packages/updater_sys/pion.toml",
    "packages/updater_sys/src/**",
    "packages/updater_sys/native/updater_sys.*",
    "packages/updater_sys/native/updater_sys_posix.c",
    "packages/codec/**",
    "packages/collections/**",
)
LINUX_UPDATE_KILL_ROOTS = ("packages/host/tests/linux_updater_test.c", "packages/host/tests/linux_kill_step.c")
# The inputs of gles_render_test (a standalone C program: it links no libinvar_host_linux.a): its source, the GLES
# renderer and every local header they include (the self-test proves the closure is covered), linux_render.c (which
# drives the same renderer and shares MESA_SHADER_HASH with it), corner.sl (corner_sl.h is made from it), the compat
# headers on its include path, the script that builds and runs it and the CI that decides the skip.
GLES_RENDER = (
    "packages/host/native/gpu3d_exec.h",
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
    "packages/host/native/invar_env.h",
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

# Control files that decide or orchestrate linux-static-js-java scoping and reuse: any edit fails open to all 3 lanes.
STATIC_CONTROL = (
    ".github/workflows/ci.yml",
    "scripts/ci-linux-relevant.py",
    "scripts/ci-main-reuse.py",
)

# Standalone wire frame codec ASan/UBSan check (packages/host/wire/iv_wire.c + iv_wire_test.c).
STATIC_WIRE = (
    "packages/host/wire/**",
    "packages/host/native/groups.h",
    "packages/host/native/head_way.h",
    *STATIC_CONTROL,
)

# WebGL2 shader check (scripts/check-web-shaders.mjs) and all Node JS bridge tests in linux-static-js-java.
STATIC_WEB_JS = (
    # test-host-shader-prewarm.mjs checks embedded GLSL in the native and Android sources.
    "packages/host/native/gles_render.h",
    "packages/host/native/linux_render.c",
    "packages/host/native/corner_sl.h",
    # test-webview2-bridge.mjs runs the scripts in them.
    "packages/host/native/web_host_bridge.h",
    "android/app/src/main/java/dev/invar/NativeViews.java",
    "android/app/src/main/java/dev/invar/Streams.java",
    "web/**",
    "packages/host_web/**",
    "packages/lg_web/**",
    "packages/shader_source/**",
    "packages/hostapi/src/invar_ext.pion",
    "packages/hostapi/src/bridge_native.pion",
    "packages/hostapi/src/bridge_wasm.pion",
    "packages/host/native/corner.sl",
    "scripts/*.mjs",
    *STATIC_CONTROL,
)

# Pure-JDK Android unit tests + scripts/check-android-host.sh + fetch-android-compile-jars + ci-install-linux-deps tests.
# Uses ordered hashFiles-style negation so shared/Android headers under packages/host/native/** stay covered while
# clearly unrelated Apple/Windows/Linux-only native files are excluded.
STATIC_ANDROID_JAVA = (
    "android/**",
    "packages/host/native/**",
    "!packages/host/native/apple.h",
    "!packages/host/native/apple_*",
    "!packages/host/native/mac_*",
    "!packages/host/native/ios_*",
    "!packages/host/native/win.h",
    "!packages/host/native/win_*",
    "!packages/host/native/linux.h",
    "!packages/host/native/linux_*",
    "packages/host/compat/**",
    "packages/host/pion.toml",
    "packages/host/tests/egl_age_test.c",
    "packages/host/tests/android_*",
    "packages/host/src/*.pion",
    "packages/hostapi/native/**",
    "packages/film/**",
    "packages/host_web/**",
    "web/pion_host_bridge.mjs",
    "scripts/check-android-host.sh",
    "scripts/fetch-android-compile-jars.py",
    "scripts/test-fetch-android-compile-jars.sh",
    "scripts/test-ci-install-linux-deps.sh",
    "scripts/ci-install-linux-deps.sh",
    *STATIC_CONTROL,
)

# The live WebKitGTK unbridged egress probe (linux_grab_page_test with INVAR_LIVE_WEBKIT_PROBE=1 under Xvfb): the web
# views it drives, the test and the probe, how they are built and installed, and the CI that decides it. Every entry is
# a Linux native input too (the probe runs the binary linux-host built). The test's other local headers are pinned in
# WEBKIT_PROBE_CLOSURE_OTHERS: the self-test fails when that closure changes, so a new input is placed on purpose.
WEBKIT_PROBE = (
    "packages/host/native/linux_views.c",
    "packages/host/tests/linux_grab_page_test.c",
    "packages/host/tests/linux_unbridged_live_probe.h",
    "packages/host/tests/media_tap_page.h",
    "packages/host/tests/host_bridge_page.h",
    # (where an unbridged site's addresses are classed and its own network is set up)
    "packages/host/native/url_parts.h",
    "packages/host/native/linux_soup.h",
    # (the script a page's `invarHost` is: the test drives it in the live web view)
    "packages/host/native/web_host_bridge.h",
    "scripts/check-linux-host.sh",
    "scripts/ci-install-linux-deps.sh",
    "scripts/ci-linux-relevant.py",
    ".github/workflows/ci.yml",
)
WEBKIT_PROBE_ROOTS = ("packages/host/tests/linux_grab_page_test.c",)

# Inputs of scripts/test-native-incremental.sh (runs inside linux-web-android): the script itself, the helper and
# fingerprinter it sources/imports, check-ios-host.sh (line 378 checks COMPILER_ID), and the CI files that decide
# the skip.
NATIVE_INCREMENTAL = (
    "scripts/native-build-one.sh",
    "scripts/native-fingerprint.py",
    "scripts/test-native-incremental.sh",
    "scripts/check-ios-host.sh",
    "scripts/ci-linux-relevant.py",
    ".github/workflows/ci.yml",
)
WEBKIT_PROBE_CLOSURE_OTHERS = (
    "packages/host/compat/moonbit.h",
    "packages/host/native/browser_bridge.h",
    "packages/host/native/browser_dialog.h",
    "packages/host/native/browser_settings.h",
    "packages/host/native/download_guard.h",
    "packages/host/native/download_target.h",
    "packages/host/native/invar_env.h",
    "packages/host/native/linux.h",
    "packages/host/native/linux_browser_download.h",
    "packages/host/native/linux_gst.h",
    "packages/host/native/linux_page_keys.h",
    "packages/host/native/linux_player.h",
    "packages/host/native/mini_json.h",
    "packages/host/native/sha256.h",
    "packages/host/native/web_audio_hook.h",
)

WIRE_ROOTS = (
    "packages/host/wire/iv_wire.c",
    "packages/host/wire/iv_wire_test.c",
)

# Conservative PR-only skip list for linux-x86_64: any path NOT matched here fails open to True
# (including every .pion file, website/**, pion.toml, pion.lock, .pion-rev, .github/workflows/ci.yml,
# scripts/ci-linux-*, and scripts/invar).
# linux-gate runs the static audit whenever this job is skipped.
LINUX_X86_64_IRRELEVANT = (
    "**/*.md",
    # Pure Windows host sources, tests, tools, and workflows/scripts.
    "packages/host/native/win.h",
    "packages/host/native/win_*",
    "packages/host/native/webview2/**",
    "packages/host/tests/win_*",
    "!packages/host/tests/win_v19_portable_hlsl.h",  # film reads this fixture at runtime
    "packages/host/tools/bake_win_shaders.c",
    "packages/host/tools/fetch-webview2.sh",
    "examples/embed_host/host_win.c",
    ".github/workflows/win-shaders.yml",
    "scripts/ci-win-*",
    # Pure Apple host sources, tests, and workflows/scripts.
    "packages/host/native/apple.h",
    "packages/host/native/apple_*",
    "packages/host/native/mac_*",
    "packages/host/native/ios_*",
    "packages/host/tests/apple_*",
    "packages/host/tests/mac_*",
    "packages/host/tests/ios_*",
    "examples/embed_host/host.m",
    ".github/workflows/macos-ready.yml",
    "scripts/ci-macos-relevant.py",  # ci-macos-pkgs.py is loaded by scripts/ci-linux-pkgs.py.
    "scripts/check-ios-host.sh",
    "scripts/test-ios-edit-menu.sh",
    # Pure Android Java/native host sources, tests, and scripts.
    "android/**",
    "packages/host/native/android_*",
    "packages/host/native/android/**",
    "packages/host/tests/android_*",
    "scripts/check-android-host.sh",
    "scripts/fetch-android-compile-jars.py",
    "scripts/test-fetch-android-compile-jars.sh",
    # Web CLI steps run in linux-web-android, JS checks in linux-static-js-java.
    "web/**",
    "scripts/bench-web-backends.mjs",
    "scripts/check-webgpu-*.mjs",
    "scripts/check-web-shaders.mjs",
    "scripts/wasm-delta.mjs",
    "scripts/test-wasm-delta.mjs",
    "scripts/test-web-*.mjs",
    "scripts/test-host-*.mjs",
    "scripts/test-a11y-bridge.mjs",
    "scripts/test-http-bridge.mjs",
    "scripts/test-clipboard-bridge.mjs",
    "scripts/test-share-bridge.mjs",
    "scripts/test-pick-web.mjs",
    # Never skip compiler inputs, even under a platform-only directory.
    "!**/*.pion",
    "!**/pion.toml",
    "!**/pion.lock",
    "!**/.pion-rev",
)

# Conservative PR-only skip list for linux-web-android (wasm32 web check, website E2E, CLI web steps,
# reactive audit, test-web-fail-stop.mjs, test-native-incremental.sh): any path NOT matched here fails
# open to True. Shared shader corner.sl is excluded via `!` so web shader checks always run on it,
# and scripts/check-ios-host.sh stays covered because test-native-incremental.sh reads it directly.
# linux-gate runs ci-check-placement.py and check-first-window-entries.py on PRs, and ci-prune-caches.*
# never runs on PRs; the self-test proves the 8 linux-web-android roots' transitive pion.toml closure
# never reaches packages/host_remote, packages/host/remote, packages/kit, or packages/film.
LINUX_WEB_ANDROID_IRRELEVANT = (
    "**/*.md",
    "packages/host/native/**",
    "!packages/host/native/corner.sl",
    "packages/host/tests/**",
    "packages/host/wire/**",
    "packages/host/remote/**",
    "packages/host/tools/**",
    "packages/host_remote/**",
    "packages/hostapi/native/**",
    "packages/damage/parity/native/**",
    "packages/kit/**",
    "packages/film/**",
    "android/**",
    "examples/embed_host/**",
    ".github/workflows/win-shaders.yml",
    ".github/workflows/macos-ready.yml",
    "scripts/ci-win-*",
    "scripts/ci-macos-relevant.py",  # ci-macos-pkgs.py --self-test runs in ci-check-placement.py.
    "scripts/check-linux-host.sh",
    "scripts/check-android-host.sh",
    "scripts/ci-install-linux-deps.sh",
    "scripts/ci-ccache-stats.sh",
    "scripts/ci-linux-mesa-env.sh",
    "scripts/ci-prune-caches.*",
    "scripts/test-ci-prune-caches.py",
    "scripts/ci-check-placement.py",
    "scripts/check-first-window-entries.py",
    "scripts/fetch-android-compile-jars.py",
    "scripts/test-fetch-android-compile-jars.sh",
    "scripts/test-ios-edit-menu.sh",
)

# Roots built/checked by linux-web-android (web check, website, phone demo, menu probe, site, glass, fail-stop probe)
# and exempted packages whose transitive dependency reachability must stay empty.
LINUX_WEB_ANDROID_ROOTS = (
    "packages/lg_web",
    "website",
    "website/app",
    "website/phone_demo",
    "scripts/web_menu_probe",
    "packages/site",
    "packages/glass",
    "scripts/web_fail_stop_probe",
)
LINUX_WEB_ANDROID_FORBIDDEN_DEPS = (
    "packages/host_remote",
    "packages/host/remote",
    "packages/kit",
    "packages/film",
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


def needs_linux_update_kill(path):
    return match(path, LINUX_UPDATE_KILL) and not match(path, ("**/*.md",))


def needs_gles_render(path):
    return match(path, GLES_RENDER) and not match(path, ("**/*.md",))


def needs_static_wire(path):
    return match(path, STATIC_WIRE) and not match(path, ("**/*.md",))


def needs_static_web_js(path):
    return match(path, STATIC_WEB_JS) and not match(path, ("**/*.md",))


def needs_static_android_java(path):
    return hashed(path, STATIC_ANDROID_JAVA) and not match(path, ("**/*.md",))


def needs_webkit_probe(path):
    return match(path, WEBKIT_PROBE) and not match(path, ("**/*.md",))


def needs_native_incremental(path):
    return match(path, NATIVE_INCREMENTAL) and not match(path, ("**/*.md",))


def needs_linux_x86_64(path):
    return not hashed(path, LINUX_X86_64_IRRELEVANT)


def needs_linux_web_android(path):
    return not hashed(path, LINUX_WEB_ANDROID_IRRELEVANT)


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
    static_wire = any(needs_static_wire(p) for p in paths)
    static_web_js = any(needs_static_web_js(p) for p in paths)
    static_android_java = any(needs_static_android_java(p) for p in paths)
    return {
        "linux_native": bool(hits),
        "linux_update_kill": any(needs_linux_update_kill(p) for p in paths),
        "gles_render": any(needs_gles_render(p) for p in paths),
        "static_wire": static_wire,
        "static_web_js": static_web_js,
        "static_android_java": static_android_java,
        "linux_x86_64": any(needs_linux_x86_64(p) for p in paths),
        "linux_web_android": any(needs_linux_web_android(p) for p in paths),
        "linux_static_js_java": static_wire or static_web_js or static_android_java,
        "webkit_probe": any(needs_webkit_probe(p) for p in paths),
        "native_incremental": any(needs_native_incremental(p) for p in paths),
        "hits": hits,
    }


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
    return _decision(count, paths, failopen)


def paths_decision(text):
    """A newline-separated path list (`git diff --name-only`): an empty one fails open."""
    paths = [p.strip() for p in text.splitlines() if p.strip()]
    return _decision(len(paths), paths, "" if paths else "changed path list empty")


def _decision(count, paths, failopen):
    if failopen:
        return {
            "count": count,
            "failopen": " ".join(failopen.split()),
            "linux_native": True,
            "linux_update_kill": True,
            "gles_render": True,
            "static_wire": True,
            "static_web_js": True,
            "static_android_java": True,
            "linux_x86_64": True,
            "linux_web_android": True,
            "linux_static_js_java": True,
            "webkit_probe": True,
            "native_incremental": True,
            "hits": [],
        }
    return {"count": count, "failopen": "", **decide(paths)}


def format_decision(d):
    b = lambda v: "true" if v else "false"
    hits = " ".join(d["hits"][:3]) + (" ..." if len(d["hits"]) > 3 else "")
    return "\n".join([
        f"count={d['count']}",
        f"failopen={d['failopen']}",
        f"linux_native={b(d['linux_native'])}",
        f"linux_update_kill={b(d['linux_update_kill'])}",
        f"gles_render={b(d['gles_render'])}",
        f"static_wire={b(d['static_wire'])}",
        f"static_web_js={b(d['static_web_js'])}",
        f"static_android_java={b(d['static_android_java'])}",
        f"linux_x86_64={b(d['linux_x86_64'])}",
        f"linux_web_android={b(d['linux_web_android'])}",
        f"linux_static_js_java={b(d['linux_static_js_java'])}",
        f"webkit_probe={b(d['webkit_probe'])}",
        f"native_incremental={b(d['native_incremental'])}",
        f"hits={hits}",
    ]) + "\n"


_INCLUDE_RE = re.compile(r'^[ \t]*#[ \t]*(?:include|import)[ \t]*"([^"]+)"', re.M)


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


_ANDROID_REF_RE = re.compile(r"packages/[A-Za-z0-9_/.-]+\.(?:c|cc|cpp|h|pion|toml)\b")
_MJS_SCRIPT_RE = re.compile(r"\bscripts/[A-Za-z0-9_.-]+\.mjs\b")
_JS_IMPORT_RE = re.compile(r"""(?:import|export)\s+[^;\n]*?\bfrom\s+['"](\.[^'"]+)['"]""")


def android_host_closure(root):
    """Every packages/** file scripts/check-android-host.sh compiles or inspects, plus local C/C++ #include closure."""
    with open(os.path.join(root, "scripts", "check-android-host.sh"), encoding="utf-8") as f:
        text = f.read()
    refs = sorted({m for m in _ANDROID_REF_RE.findall(text) if os.path.isfile(os.path.join(root, m))})
    c_roots = [m for m in refs if m.endswith((".c", ".cc", ".cpp", ".h"))]
    inc_dirs = sorted(set(_INC_FLAG_RE.findall(text)))
    c_closure, unresolved = include_closure(root, c_roots, inc_dirs)
    return refs, sorted(set(refs) | set(c_closure)), unresolved


def wire_closure(root):
    """Every file packages/host/wire/iv_wire.c and iv_wire_test.c read through local `#include`."""
    return include_closure(root, WIRE_ROOTS, ())


def static_web_js_scripts(root):
    """Every scripts/*.mjs invoked by ci.yml's linux-static-js-java job, plus local relative JS imports."""
    direct = sorted(set(_MJS_SCRIPT_RE.findall(workflow_job(root, "linux-static-js-java"))))
    seen, todo = set(), list(direct)
    while todo:
        rel = todo.pop()
        if rel in seen:
            continue
        seen.add(rel)
        full = os.path.join(root, rel)
        if not os.path.isfile(full):
            continue
        with open(full, encoding="utf-8", errors="replace") as f:
            src = f.read()
        for imp in _JS_IMPORT_RE.findall(src):
            cand = os.path.normpath(os.path.join(os.path.dirname(rel), imp)).replace(os.sep, "/")
            if os.path.isfile(os.path.join(root, cand)):
                todo.append(cand)
    return direct, sorted(seen)


def cstub_closure(root, platform):
    """Read common, platform and test c_sources, then follow their local headers."""
    section_re = re.compile(rf"^link(?:\.test)?(?:\.(?:amd64_|arm64_)?{platform})?$")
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
                    if not section or not section_re.match(section):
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


def _iter_dep_tables(obj):
    """Yield every `[dependencies]`, `[dev-dependencies]`, or nested target dependency dict."""
    if not isinstance(obj, dict):
        return
    for key, val in obj.items():
        if key in ("dependencies", "dev-dependencies") and isinstance(val, dict):
            yield key, val
        elif isinstance(val, dict):
            yield from _iter_dep_tables(val)


def _load_workspace_deps(root):
    """Parse root `pion.toml` `[workspace.dependencies]` via `tomllib`."""
    import tomllib

    root_toml = os.path.join(root, "pion.toml")
    if not os.path.isfile(root_toml):
        return None, f"{root_toml}: missing root pion.toml"
    try:
        with open(root_toml, "rb") as f:
            data = tomllib.load(f)
    except Exception as exc:
        return None, f"pion.toml: parse failed: {exc}"
    ws = data.get("workspace")
    if not isinstance(ws, dict):
        return None, "pion.toml: missing [workspace] table"
    ws_deps = ws.get("dependencies", {})
    if not isinstance(ws_deps, dict):
        return None, "pion.toml: [workspace.dependencies] is not a table"
    return ws_deps, None


def pion_dep_closure(root, roots):
    """Transitive local path dependency closure from `roots` across [dependencies], [dev-dependencies],
    nested/target dependency tables, and `[workspace.dependencies]` (`workspace = true`, including
    `alias = { package = "orig", workspace = true }` matching `manifest_resolve_ws_dep`)."""
    import tomllib

    ws_deps, ws_err = _load_workspace_deps(root)
    if ws_err:
        return [], [ws_err]
    seen, missing = set(), []
    todo = list(roots)
    while todo:
        pkg = todo.pop()
        if pkg in seen:
            continue
        seen.add(pkg)
        toml_path = os.path.join(root, pkg, "pion.toml")
        if not os.path.isfile(toml_path):
            missing.append(pkg)
            continue
        try:
            with open(toml_path, "rb") as f:
                data = tomllib.load(f)
        except Exception as exc:
            missing.append(f"{pkg}/pion.toml: parse failed: {exc}")
            continue
        for tbl_name, deps in _iter_dep_tables(data):
            for dep_name, spec in deps.items():
                if not isinstance(spec, dict):
                    missing.append(f"{pkg}/pion.toml: {tbl_name}.{dep_name} has unexpected shape {type(spec).__name__}")
                    continue
                ws_flag = spec.get("workspace")
                if ws_flag is not None and not isinstance(ws_flag, bool):
                    missing.append(f"{pkg}/pion.toml: {tbl_name}.{dep_name} has non-boolean workspace={ws_flag!r}")
                    continue
                if "path" in spec:
                    raw_path = spec["path"]
                    if not isinstance(raw_path, str) or not raw_path:
                        missing.append(f"{pkg}/pion.toml: {tbl_name}.{dep_name} has invalid path={raw_path!r}")
                        continue
                    target = os.path.normpath(os.path.join(pkg, raw_path)).replace(os.sep, "/")
                    todo.append(target)
                elif ws_flag is True:
                    pkg_alias = spec.get("package")
                    if pkg_alias is not None and (not isinstance(pkg_alias, str) or not pkg_alias):
                        missing.append(f"{pkg}/pion.toml: {tbl_name}.{dep_name} has invalid package={pkg_alias!r}")
                        continue
                    resolved = ws_deps.get(dep_name)
                    if resolved is None and pkg_alias:
                        resolved = ws_deps.get(pkg_alias)
                    if not isinstance(resolved, dict):
                        label = f"{dep_name} (package={pkg_alias})" if pkg_alias else dep_name
                        missing.append(f"{pkg}/pion.toml: workspace dependency {label} not in root [workspace.dependencies]")
                        continue
                    if "path" in resolved:
                        raw_path = resolved["path"]
                        if not isinstance(raw_path, str) or not raw_path:
                            missing.append(f"pion.toml: workspace dep {dep_name} has invalid path={raw_path!r}")
                            continue
                        target = os.path.normpath(raw_path).replace(os.sep, "/")
                        todo.append(target)
                    elif "git" in resolved or resolved.get("std") is True:
                        continue
                    else:
                        missing.append(f"pion.toml: workspace dep {dep_name} has no local path, git, or std flag")
                elif "git" in spec or spec.get("std") is True:
                    continue
                else:
                    missing.append(f"{pkg}/pion.toml: {tbl_name}.{dep_name} has no local path, workspace, git, or std flag")
    return sorted(seen), missing


def workflow_job(root, job):
    with open(os.path.join(root, ".github", "workflows", "ci.yml"), encoding="utf-8") as f:
        text = f.read()
    m = re.search(r"^  " + re.escape(job) + r":\n(.*?)(?=^  [A-Za-z0-9_-]+:\n|\Z)", text, re.M | re.S)
    return m.group(1) if m else ""


def workflow_hash_patterns(root, job, var):
    """The hashFiles(...) patterns of `var:` in ci.yml's `job` (in order), or None."""
    v = re.search(r"^\s+" + re.escape(var) + r": \$\{\{ hashFiles\((.*)\) \}\}\s*$", workflow_job(root, job), re.M)
    return tuple(re.findall(r"'([^']*)'", v.group(1))) if v else None


def check_cas_inputs(root, platform):
    mac = platform == "macos"
    jobs = ("macos-arm64", "macos-smoke") if mac else ("linux-x86_64", "linux-web-android")
    native = ("packages/**/*.c",) + (("packages/**/*.m",) if mac else ()) + ("packages/**/*.h",)
    if mac:
        native += ("packages/host/native/corner.sl",)  # apple_views.m includes the scalar implementation
    excluded = (("win.h", "win_*", "android_*", "android/**", "linux.h", "linux_*", "ios_*")
                if mac else ("apple.h", "apple_*", "ios_*", "mac_*", "win.h", "win_*", "android_*", "android/**"))
    native += tuple("!packages/host/native/" + pattern for pattern in excluded)
    if mac:
        # Standalone test C/Obj-C sources and headers compiled by check scripts rather than pion.toml
        # (checked against cstub_closure below; guest/ax.m and tests/contract.m remain hashed).
        native += (
            "!packages/**/*_test.c",
            "!packages/**/*_test.m",
            "!packages/**/*_test.h",
            "!packages/host_remote/tests/consumer.m",
            "!packages/host_remote/tests/producer.m",
            "!packages/host_remote/tests/reliability.m",
            "!packages/host_remote/tests/target.m",
            "!packages/host_remote/tests/bench_hair/**",
        )
    manifests = ("packages/**/pion.toml", "examples/**/pion.toml")
    bad = []
    for job in jobs:
        web = job == "linux-web-android"
        expected = (("pion.toml",) + manifests + (("website/**/pion.toml",) if web else ())
                    + native + ("packages/**/*.pion", "examples/**/*.pion")
                    + (("website/**/*.pion",) if web else ()))
        if workflow_hash_patterns(root, job, "CAS_HASH") != expected:
            bad.append(f"{job}: CAS_HASH inputs drifted")
        if not web and workflow_hash_patterns(root, job, "CSTUB_HASH") != manifests + native:
            bad.append(f"{job}: CSTUB_HASH inputs drifted")
    if mac:
        count, files, missing = cstub_closure(root, platform)
        if not count or missing:
            bad.append(f"macOS cstub closure incomplete: {missing}")
        for path in files:
            if not hashed(path, native):
                bad.append(f"macOS cstub input missing from CAS_HASH and CSTUB_HASH: {path}")
    return bad


def _rec(fn, prev=None):
    r = {"filename": fn, "status": "renamed" if prev else "modified"}
    if prev:
        r["previous_filename"] = prev
    return r


# path: (linux_native, gles_render, static_wire, static_web_js, static_android_java, linux_x86_64, linux_web_android)
SELF_TEST = {
    "packages/ui/src/view_host.pion": (False, False, False, False, False, True, True),
    "packages/ui/src/app.pion": (False, False, False, False, False, True, True),
    "packages/lg/src/page_shell.pion": (False, False, False, False, False, True, True),
    "website/app/src/hero.pion": (False, False, False, False, False, True, True),
    "packages/host/src/host.pion": (False, False, False, False, True, True, True),
    "packages/host/src/host_native.pion": (False, False, False, False, True, True, True),
    "packages/hostapi/src/host.pion": (False, False, False, False, False, True, True),
    "packages/hostapi/src/invar_ext.pion": (False, False, False, True, False, True, True),
    "packages/hostapi/src/bridge_native.pion": (False, False, False, True, False, True, True),
    "packages/hostapi/src/bridge_wasm.pion": (False, False, False, True, False, True, True),
    "scripts/invar": (False, False, False, False, False, True, True),
    "web/host.js": (False, False, False, True, False, False, True),
    "web/host_webgpu.js": (False, False, False, True, False, False, True),
    "web/index.html": (False, False, False, True, False, False, True),
    "web/nested/main.pion": (False, False, False, True, False, True, True),
    "web/pion.toml": (False, False, False, True, False, True, True),
    "scripts/check-webgpu-core.mjs": (False, False, False, True, False, False, True),
    "web/pion_host_bridge.mjs": (False, False, False, True, True, False, True),
    "web/README.md": (False, False, False, False, False, False, False),
    "packages/host_web/src/host.pion": (False, False, False, True, True, True, True),
    "packages/lg_web/src/main.pion": (False, False, False, True, False, True, True),
    "packages/shader_source/src/shader_source.pion": (False, False, False, True, False, True, True),
    "packages/host/wire/iv_wire.c": (False, False, True, False, False, True, False),
    "packages/host/wire/iv_wire_test.c": (False, False, True, False, False, True, False),
    "packages/host/wire/README.md": (False, False, False, False, False, False, False),
    "android/app/src/main/java/dev/invar/Streams.java": (False, False, False, True, True, False, False),
    "android/app/src/main/java/dev/invar/FramePacer.java": (False, False, False, False, True, False, False),
    "android/README.md": (False, False, False, False, False, False, False),
    "packages/film/native/film_bridge.c": (False, False, False, False, True, True, False),
    "packages/film/src/film_native.pion": (False, False, False, False, True, True, False),
    "packages/film/pion.toml": (False, False, False, False, True, True, False),
    "packages/film/tests/win_film_bridge_test.c": (False, False, False, False, True, True, False),
    "packages/host_remote/src/main.pion": (False, False, False, False, False, True, False),
    "packages/host_remote/native/remote_win.cpp": (False, False, False, False, False, True, False),
    "packages/host/remote/iv_metal.m": (False, False, False, False, False, True, False),
    "packages/kit/src/kit.pion": (False, False, False, False, False, True, False),
    "packages/kit/pion.toml": (False, False, False, False, False, True, False),
    "scripts/ci-prune-caches.py": (False, False, False, False, False, True, False),
    "scripts/ci-prune-caches.sh": (False, False, False, False, False, True, False),
    "scripts/test-ci-prune-caches.py": (False, False, False, False, False, True, False),
    "scripts/ci-check-placement.py": (False, False, False, False, False, True, False),
    "scripts/check-first-window-entries.py": (False, False, False, False, False, True, False),
    "scripts/check-web-shaders.mjs": (False, False, False, True, False, False, True),
    "scripts/test-web-rt-sync.mjs": (False, False, False, True, False, False, True),
    "scripts/test-web-fail-stop.mjs": (False, False, False, True, False, False, True),
    "scripts/wasm-delta.mjs": (False, False, False, True, False, False, True),
    "scripts/check-android-host.sh": (False, False, False, False, True, False, False),
    "scripts/fetch-android-compile-jars.py": (False, False, False, False, True, False, False),
    "scripts/test-fetch-android-compile-jars.sh": (False, False, False, False, True, False, False),
    "scripts/test-ci-install-linux-deps.sh": (False, False, False, False, True, True, True),
    "scripts/native-build-one.sh": (False, False, False, False, False, True, True),
    "scripts/test-native-incremental.sh": (False, False, False, False, False, True, True),
    "scripts/ci-main-reuse.py": (False, False, True, True, True, True, True),
    "README.md": (False, False, False, False, False, False, False),
    "packages/host/native/linux_app.c": (True, False, False, False, False, True, False),
    "packages/host/native/linux_text.c": (True, False, False, False, False, True, False),
    "packages/host/native/linux_image.c": (True, False, False, False, False, True, False),
    "packages/host/native/wire_codec.c": (True, False, False, False, True, True, False),
    "packages/host/native/egl_age.h": (True, False, False, False, True, True, False),
    "packages/host/tests/linux_idle_test.c": (True, False, False, False, False, True, False),
    "packages/host/tests/groups_test.c": (True, False, False, False, False, True, False),
    "packages/host/tests/egl_age_test.c": (True, False, False, False, True, True, False),
    "packages/host/tests/android_corners_test.c": (True, False, False, False, True, False, False),
    "packages/hostapi/native/wake_bridge.c": (True, False, False, False, True, True, False),
    "packages/host/pion.toml": (True, False, False, False, True, True, True),
    "packages/host/native/gles_render.h": (True, True, False, True, True, True, False),
    "packages/host/native/groups.h": (True, True, True, False, True, True, False),
    "packages/host/native/head_way.h": (True, True, True, False, True, True, False),
    "packages/host/native/corner_sl.h": (True, True, False, True, True, True, False),
    "packages/host/native/corner.sl": (True, True, False, True, True, True, True),
    "packages/host/native/linux_render.c": (True, True, False, True, False, True, False),
    "packages/host/native/linux.h": (True, True, False, False, False, True, False),
    "packages/host/tests/gles_render_test.c": (True, True, False, False, False, True, False),
    "packages/host/compat/moonbit.h": (True, True, False, False, True, True, True),
    "packages/host/compat/pion_mb_compat.c": (True, True, False, False, True, True, True),
    "scripts/check-linux-host.sh": (True, True, False, False, False, True, False),
    "scripts/check-linux-update-kill.sh": (False, False, False, False, False, True, True),
    "packages/updater_cli/src/commands.pion": (False, False, False, False, False, True, True),
    "packages/updater_sys/native/updater_sys_posix.c": (False, False, False, False, False, True, True),
    "packages/updater_sys/native/updater_sys_win.c": (False, False, False, False, False, True, True),
    "scripts/ci-linux-mesa-env.sh": (True, True, False, False, False, True, False),
    "scripts/ci-linux-relevant.py": (True, True, True, True, True, True, True),
    ".github/workflows/ci.yml": (True, True, True, True, True, True, True),
    "packages/host/native/README.md": (False, False, False, False, False, False, False),
    "packages/host/native/apple_render.m": (False, False, False, False, False, False, False),
    "packages/host/native/apple_metal_core.h": (False, False, False, False, False, False, False),
    "packages/host/native/apple.h": (False, False, False, False, False, False, False),
    "packages/host/native/mac_app.m": (False, False, False, False, False, False, False),
    "packages/host/native/ios_app.m": (False, False, False, False, False, False, False),
    "packages/host/native/win_render.cpp": (False, False, False, False, False, False, False),
    "packages/host/native/win_d3d_core.h": (False, False, False, False, False, False, False),
    "packages/host/native/win_d3d_passes.h": (False, False, False, False, False, False, False),
    "packages/host/native/win_shaders_baked.h": (False, False, False, False, False, False, False),
    "packages/host/native/win_text.cpp": (False, False, False, False, False, False, False),
    "packages/host/native/win_backdrop.h": (True, False, False, False, False, False, False),
    "packages/host/native/win_cookie_buf.h": (True, False, False, False, False, False, False),
    "packages/host/native/win_app.c": (False, False, False, False, False, False, False),
    "scripts/ci-install-linux-deps.sh": (True, True, False, False, True, True, False),
    "packages/host/native/win.h": (False, False, False, False, False, False, False),
    "packages/host/native/android_host.c": (False, False, False, False, True, False, False),
    "packages/host/native/android/Foo.java": (False, False, False, False, True, False, False),
    "packages/host/tests/apple_idle_test.m": (False, False, False, False, False, False, False),
    "packages/host/tests/win_idle_test.c": (False, False, False, False, False, False, False),
    "examples/embed_host/host.m": (False, False, False, False, False, False, False),
    "examples/embed_host/host_win.c": (False, False, False, False, False, False, False),
    "scripts/check-ios-host.sh": (False, False, False, False, False, False, True),
    "scripts/ci-macos-relevant.py": (False, False, False, False, False, False, False),
    "scripts/ci-macos-pkgs.py": (False, False, False, False, False, True, True),
    ".github/workflows/win-shaders.yml": (False, False, False, False, False, False, False),
}

# name: (gh output, linux_native, gles_render, static_wire, static_web_js, static_android_java,
#        linux_x86_64, linux_web_android, linux_static_js_java, failopen set)
PR_FILES_SELF_TEST = {
    "pion only": (
        json.dumps([_rec("packages/ui/src/view_host.pion"), _rec("packages/lg/src/a.pion")]),
        False, False, False, False, False, True, True, False, False,
    ),
    "website hero.pion": (
        json.dumps([_rec("website/app/src/hero.pion")]),
        False, False, False, False, False, True, True, False, False,
    ),
    "pure ui app.pion": (
        json.dumps([_rec("packages/ui/src/app.pion")]),
        False, False, False, False, False, True, True, False, False,
    ),
    "docs only": (
        json.dumps([_rec("README.md"), _rec("packages/host/DESKTOP.md")]),
        False, False, False, False, False, False, False, False, False,
    ),
    "film HLSL fixture renamed away": (
        json.dumps([_rec("packages/host/native/win_old.h", "packages/host/tests/win_v19_portable_hlsl.h")]),
        False, False, False, False, False, True, False, False, False,
    ),
    "win_text.cpp only": (
        json.dumps([_rec("packages/host/native/win_text.cpp")]),
        False, False, False, False, False, False, False, False, False,
    ),
    "web host.js only": (
        json.dumps([_rec("web/host.js")]),
        False, False, False, True, False, False, True, True, False,
    ),
    "web pion_host_bridge.mjs": (
        json.dumps([_rec("web/pion_host_bridge.mjs")]),
        False, False, False, True, True, False, True, True, False,
    ),
    "metal only": (
        json.dumps([_rec("packages/host/native/apple_metal_core.h")]),
        False, False, False, False, False, False, False, False, False,
    ),
    "win renderer only": (
        json.dumps([_rec("packages/host/native/win_render.cpp")]),
        False, False, False, False, False, False, False, False, False,
    ),
    "pion renamed into web": (
        json.dumps([_rec("web/host.js", "packages/ui/src/app.pion")]),
        False, False, False, True, False, True, True, True, False,
    ),
    "android FramePacer.java only": (
        json.dumps([_rec("android/app/src/main/java/dev/invar/FramePacer.java")]),
        False, False, False, False, True, False, False, True, False,
    ),
    "wire iv_wire.c only": (
        json.dumps([_rec("packages/host/wire/iv_wire.c")]),
        False, False, True, False, False, True, False, True, False,
    ),
    "hostapi invar_ext.pion": (
        json.dumps([_rec("packages/hostapi/src/invar_ext.pion")]),
        False, False, False, True, False, True, True, True, False,
    ),
    "host_remote only": (
        json.dumps([_rec("packages/host_remote/src/main.pion")]),
        False, False, False, False, False, True, False, False, False,
    ),
    "host/remote only": (
        json.dumps([_rec("packages/host/remote/iv_metal.m")]),
        False, False, False, False, False, True, False, False, False,
    ),
    "kit only": (
        json.dumps([_rec("packages/kit/src/kit.pion")]),
        False, False, False, False, False, True, False, False, False,
    ),
    "film only": (
        json.dumps([_rec("packages/film/src/film_native.pion")]),
        False, False, False, False, True, True, False, True, False,
    ),
    "film renamed into ui": (
        json.dumps([_rec("packages/ui/src/moved.pion", "packages/film/src/film_native.pion")]),
        False, False, False, False, True, True, True, True, False,
    ),
    "ci-prune-caches.py only": (
        json.dumps([_rec("scripts/ci-prune-caches.py")]),
        False, False, False, False, False, True, False, False, False,
    ),
    "ci-prune-caches.sh only": (
        json.dumps([_rec("scripts/ci-prune-caches.sh")]),
        False, False, False, False, False, True, False, False, False,
    ),
    "test-ci-prune-caches.py only": (
        json.dumps([_rec("scripts/test-ci-prune-caches.py")]),
        False, False, False, False, False, True, False, False, False,
    ),
    "ci-check-placement.py only": (
        json.dumps([_rec("scripts/ci-check-placement.py")]),
        False, False, False, False, False, True, False, False, False,
    ),
    "check-first-window-entries.py only": (
        json.dumps([_rec("scripts/check-first-window-entries.py")]),
        False, False, False, False, False, True, False, False, False,
    ),
    "host host_native.pion": (
        json.dumps([_rec("packages/host/src/host_native.pion")]),
        False, False, False, False, True, True, True, True, False,
    ),
    "linux_app.c": (
        json.dumps([_rec("packages/host/native/linux_app.c")]),
        True, False, False, False, False, True, False, False, False,
    ),
    "linux_text.c": (
        json.dumps([_rec("packages/host/native/linux_text.c")]),
        True, False, False, False, False, True, False, False, False,
    ),
    "gles_render.h": (
        json.dumps([_rec("packages/host/native/gles_render.h")]),
        True, True, False, True, True, True, False, True, False,
    ),
    "groups.h": (
        json.dumps([_rec("packages/host/native/groups.h")]),
        True, True, True, False, True, True, False, True, False,
    ),
    "corner_sl.h": (
        json.dumps([_rec("packages/host/native/corner_sl.h")]),
        True, True, False, True, True, True, False, True, False,
    ),
    "corner.sl": (
        json.dumps([_rec("packages/host/native/corner.sl")]),
        True, True, False, True, True, True, True, True, False,
    ),
    "check-linux-host.sh": (
        json.dumps([_rec("scripts/check-linux-host.sh")]),
        True, True, False, False, False, True, False, False, False,
    ),
    "ci.yml": (
        json.dumps([_rec(".github/workflows/ci.yml")]),
        True, True, True, True, True, True, True, True, False,
    ),
    "apple only": (
        json.dumps([_rec("packages/host/native/mac_app.m"), _rec("packages/host/native/apple_render.m")]),
        False, False, False, False, False, False, False, False, False,
    ),
    "gles header renamed away": (
        json.dumps([_rec("old/groups.h", "packages/host/native/groups.h")]),
        True, True, True, False, True, True, True, True, False,
    ),
    "native file renamed in": (
        json.dumps([_rec("packages/host/native/linux_new.c", "tmp/x.c")]),
        True, False, False, False, False, True, True, False, False,
    ),
    "two pages": (
        json.dumps([_rec("docs/a.md")]) + "\n" + json.dumps([_rec("packages/host/native/linux_views.c")]),
        True, False, False, False, False, True, False, False, False,
    ),
    "empty list": ("[]", True, True, True, True, True, True, True, True, True),
    "empty output": ("", True, True, True, True, True, True, True, True, True),
    "3000 docs": (json.dumps([_rec(f"docs/{i}.md") for i in range(PR_FILES_CAP)]), True, True, True, True, True, True, True, True, True),
    "not json": ("<html>rate limited</html>", True, True, True, True, True, True, True, True, True),
    "object not array": (json.dumps({"message": "Not Found"}), True, True, True, True, True, True, True, True, True),
    "record without filename": (json.dumps([{"status": "added"}]), True, True, True, True, True, True, True, True, True),
    "empty filename": (json.dumps([_rec("")]), True, True, True, True, True, True, True, True, True),
    "blank filename": (json.dumps([{"filename": "   "}]), True, True, True, True, True, True, True, True, True),
    "renamed without previous_filename": (
        json.dumps([{"filename": "a.md", "status": "renamed"}]), True, True, True, True, True, True, True, True, True
    ),
    "renamed with null previous_filename": (
        json.dumps([{"filename": "a.md", "status": "renamed", "previous_filename": None}]),
        True, True, True, True, True, True, True, True, True,
    ),
    "renamed with blank previous_filename": (
        json.dumps([{"filename": "a.md", "status": "renamed", "previous_filename": "  "}]),
        True, True, True, True, True, True, True, True, True,
    ),
    "non-string previous_filename": (
        json.dumps([{"filename": "a.md", "previous_filename": 7}]), True, True, True, True, True, True, True, True, True
    ),
}


# path: webkit_probe
WEBKIT_PROBE_SELF_TEST = {
    "packages/host/native/linux_views.c": True,
    "packages/host/tests/linux_grab_page_test.c": True,
    "packages/host/tests/linux_unbridged_live_probe.h": True,
    "packages/host/native/url_parts.h": True,
    "packages/host/native/linux_soup.h": True,
    "packages/host/native/web_host_bridge.h": True,
    "scripts/check-linux-host.sh": True,
    "scripts/ci-install-linux-deps.sh": True,
    "scripts/ci-linux-relevant.py": True,
    ".github/workflows/ci.yml": True,
    "packages/host/native/linux_app.c": False,
    "packages/host/native/linux_render.c": False,
    "packages/host/native/gles_render.h": False,
    "packages/host/tests/gles_render_test.c": False,
    "packages/host/tests/linux_idle_test.c": False,
    "packages/ui/src/app.pion": False,
    "android/url/SitePolicyTest.java": False,
    "scripts/ci-main-reuse.py": False,
    "packages/host/native/README.md": False,
    "README.md": False,
}

# name: (input, mode, webkit_probe, failopen set)
WEBKIT_DECISION_SELF_TEST = {
    "pr linux_views.c": (json.dumps([_rec("packages/host/native/linux_views.c")]), "pr", True, False),
    "pr web_host_bridge.h": (json.dumps([_rec("packages/host/native/web_host_bridge.h")]), "pr", True, False),
    "pr probe header renamed away": (
        json.dumps([_rec("packages/host/tests/old_probe.h", "packages/host/tests/linux_unbridged_live_probe.h")]),
        "pr", True, False,
    ),
    "pr linux_app.c": (json.dumps([_rec("packages/host/native/linux_app.c")]), "pr", False, False),
    "pr pion only": (json.dumps([_rec("packages/ui/src/app.pion")]), "pr", False, False),
    "pr empty list": ("[]", "pr", True, True),
    "pr not json": ("<html>rate limited</html>", "pr", True, True),
    "paths linux_views.c": ("packages/ui/src/app.pion\npackages/host/native/linux_views.c\n", "paths", True, False),
    "paths ci.yml": (".github/workflows/ci.yml\n", "paths", True, False),
    "paths crlf": ("scripts/check-linux-host.sh\r\n", "paths", True, False),
    "paths unrelated": ("packages/host/native/linux_app.c\nREADME.md\n", "paths", False, False),
    "paths docs only": ("packages/host/native/README.md\n", "paths", False, False),
    "paths empty": ("", "paths", True, True),
    "paths blank lines": ("\n  \n", "paths", True, True),
}

# path: native_incremental
NATIVE_INCREMENTAL_SELF_TEST = {
    "scripts/native-build-one.sh": True,
    "scripts/native-fingerprint.py": True,
    "scripts/test-native-incremental.sh": True,
    "scripts/check-ios-host.sh": True,
    "scripts/ci-linux-relevant.py": True,
    ".github/workflows/ci.yml": True,
    "packages/ui/src/app.pion": False,
    "website/app/src/hero.pion": False,
    "scripts/check-linux-host.sh": False,
    "scripts/ci-main-reuse.py": False,
    "web/host.js": False,
    "README.md": False,
}

# name: (input, mode, native_incremental, failopen set)
NATIVE_INCREMENTAL_DECISION_SELF_TEST = {
    "pr native-build-one.sh": (json.dumps([_rec("scripts/native-build-one.sh")]), "pr", True, False),
    "pr check-ios-host.sh renamed away": (
        json.dumps([_rec("scripts/old-ios.sh", "scripts/check-ios-host.sh")]),
        "pr", True, False,
    ),
    "pr pion only": (json.dumps([_rec("packages/ui/src/app.pion")]), "pr", False, False),
    "pr empty list": ("[]", "pr", True, True),
    "pr not json": ("<html>rate limited</html>", "pr", True, True),
    "paths native-fingerprint.py": ("packages/ui/src/app.pion\nscripts/native-fingerprint.py\n", "paths", True, False),
    "paths ci.yml": (".github/workflows/ci.yml\n", "paths", True, False),
    "paths crlf": ("scripts/test-native-incremental.sh\r\n", "paths", True, False),
    "paths unrelated": ("packages/ui/src/app.pion\nwebsite/app/src/hero.pion\n", "paths", False, False),
    "paths docs only": ("README.md\n", "paths", False, False),
    "paths empty": ("", "paths", True, True),
    "paths blank lines": ("\n  \n", "paths", True, True),
}


def self_test(root):
    bad = check_cas_inputs(root, "linux")
    for path in (
        "packages/host/tests/iv_d3d11_test.cpp",
        "packages/host/tests/iv_d3d11_e2e_test.cpp",
        "packages/host/tests/iv_win_text_remote_test.cpp",
    ):
        if needs_linux_native(path) or hashed(path, LINUX_NATIVE_HASH):
            bad.append(f"Windows test invalidates Linux: {path}")
        other = path.replace("/iv_", "/nested/iv_")
        for records in ([_rec(path, other)], [_rec(other, path)], [_rec(path), _rec(other)]):
            result = pr_files_decision(json.dumps(records))
            if result["failopen"] or not result["linux_native"]:
                bad.append(f"missing Linux native input: {records}")
    for p, want in SELF_TEST.items():
        got = (
            needs_linux_native(p),
            needs_gles_render(p),
            needs_static_wire(p),
            needs_static_web_js(p),
            needs_static_android_java(p),
            needs_linux_x86_64(p),
            needs_linux_web_android(p),
        )
        if got != want:
            bad.append(f"{p}: {got} (want {want})")
    for name, (text, native, gles, wire, web_js, android_java, x86_64, web_android, static_all, failopen) in PR_FILES_SELF_TEST.items():
        d = pr_files_decision(text)
        got = (
            d["linux_native"],
            d["gles_render"],
            d["static_wire"],
            d["static_web_js"],
            d["static_android_java"],
            d["linux_x86_64"],
            d["linux_web_android"],
            d["linux_static_js_java"],
            bool(d["failopen"]),
        )
        want = (native, gles, wire, web_js, android_java, x86_64, web_android, static_all, failopen)
        if got != want:
            bad.append(f"pr-files {name}: {got} (want {want})")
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
    # ci.yml's Linux NATIVE_HASH is exactly LINUX_NATIVE_HASH in both linux-gate and linux-native (the skip trusts
    # main's cache under that key).
    if workflow_hash_patterns(root, "linux-x86_64", "NATIVE_HASH") is not None:
        bad.append("ci.yml linux-x86_64 still computes NATIVE_HASH")
    for job in ("linux-gate", "linux-native"):
        got = workflow_hash_patterns(root, job, "NATIVE_HASH")
        if got != LINUX_NATIVE_HASH:
            bad.append(f"ci.yml {job} NATIVE_HASH differs from LINUX_NATIVE_HASH: {got}")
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
    n_pkgs, cstub_files, unresolved = cstub_closure(root, "linux")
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
            if not needs_linux_x86_64(p):
                bad.append(f"linux cstub closure: {p} does not trigger linux_x86_64")
    # Every scripts/*.mjs invoked by linux-static-js-java (plus local relative JS imports) hits STATIC_WEB_JS.
    mjs_direct, mjs_closure = static_web_js_scripts(root)
    if len(mjs_direct) < 25:
        bad.append(f"linux-static-js-java invokes only {len(mjs_direct)} scripts/*.mjs: workflow scan broke")
    for p in mjs_closure:
        if not needs_static_web_js(p):
            bad.append(f"static web-js closure: {p} does not trigger static_web_js")
    # Every packages/** source/header check-android-host.sh compiles or inspects (plus local #include closure)
    # hits STATIC_ANDROID_JAVA.
    android_refs, android_files, unresolved = android_host_closure(root)
    if len(android_refs) < 10:
        bad.append(f"check-android-host.sh names only {len(android_refs)} packages/** files: scan broke")
    for rel, name in unresolved:
        bad.append(f"android-host include closure: {rel} includes \"{name}\", which resolves to no file")
    for p in android_files:
        if not needs_static_android_java(p):
            bad.append(f"android-host closure: {p} does not trigger static_android_java")
    # Every file iv_wire.c and iv_wire_test.c read through local #include hits STATIC_WIRE.
    wire_files, unresolved = wire_closure(root)
    for rel, name in unresolved:
        bad.append(f"wire include closure: {rel} includes \"{name}\", which resolves to no file")
    for p in wire_files:
        if not needs_static_wire(p):
            bad.append(f"wire closure: {p} does not trigger static_wire")
    # Cross-check with scripts/ci-main-reuse.py so push:main unchanged-input reuse can never drift narrower
    # than linux-static-js-java's PR scope rules.
    main_reuse_path = os.path.join(root, "scripts", "ci-main-reuse.py")
    if os.path.isfile(main_reuse_path):
        import importlib.util
        spec = importlib.util.spec_from_file_location("_ci_main_reuse", main_reuse_path)
        mod = importlib.util.module_from_spec(spec)
        sys.modules["_ci_main_reuse"] = mod
        spec.loader.exec_module(mod)
        sources = set(SELF_TEST) | set(cstub_files)
        sources.update("packages/host/native/" + f for f in os.listdir(os.path.join(root, "packages/host/native")))
        for job, needs in (("linux-x86_64", needs_linux_x86_64), ("linux-web-android", needs_linux_web_android)):
            for path in sources:
                if mod.unrelated_linux_source(job, path) and needs(path):
                    bad.append(f"{job}: baseline skip exceeds PR scope: {path}")
            for name in ("android_host.c", "mac_app.m", "win_app.c", "win_render.cpp", "win_shaders_baked.h",
                         "web_audio_hook.h", "linux_app.c"):
                expected = name in ("android_host.c", "mac_app.m") or (name == "win_app.c" and job == "linux-x86_64")
                if mod.unrelated_linux_source(job, "packages/host/native/" + name) != expected:
                    bad.append(f"{job}: unsafe baseline classification for {name}")
        for p in sorted(set(SELF_TEST) | set(mjs_closure) | set(android_files) | set(wire_files)):
            if needs_static_wire(p) or needs_static_web_js(p) or needs_static_android_java(p):
                if not mod.path_invalidates_job("linux-static-js-java", "ci.yml", p):
                    bad.append(f"ci-main-reuse drift: {p} triggers linux-static-js-java PR scope but not main reuse")
        for p in LINUX_UPDATE_KILL:
            p = p.replace("**", "src/a.pion").replace("*", "c")
            if not mod.path_invalidates_job("linux-update-kill", "ci.yml", p):
                bad.append(f"ci-main-reuse drift: {p} triggers linux-update-kill PR scope but not main reuse")
    # linux-update-kill: every header its test program reads and every path dependency of the updater it builds.
    kill_files, unresolved = include_closure(root, LINUX_UPDATE_KILL_ROOTS, ("packages/host/compat", "packages/host/native"))
    for rel, name in unresolved:
        bad.append(f"update-kill include closure: {rel} includes \"{name}\", which resolves to no file")
    kill_deps, kill_missing = pion_dep_closure(root, ["packages/updater_cli"])
    if kill_missing or len(kill_deps) < 4 or len(kill_files) < 8:
        bad.append(f"update-kill closure: {kill_deps}, missing {kill_missing}; {kill_files}")
    for p in [*kill_files, *(d + f for d in kill_deps for f in ("/pion.toml", "/src/a.pion"))]:
        if not decide([p])["linux_update_kill"]:
            bad.append(f"update-kill closure: {p} does not trigger linux_update_kill")
    for p in ("packages/host/native/gles_render.h", "packages/ui/src/app.pion", "packages/updater_sys/native/updater_sys_win.c"):
        if decide([p])["linux_update_kill"]:
            bad.append(f"{p} triggers linux_update_kill")
    if not pr_files_decision("[]")["linux_update_kill"]:
        bad.append("an empty file list fails open without linux_update_kill")
    # Automated dependency closure guard: none of the 8 linux-web-android roots (nor the web-app
    # scaffold template generated by `scripts/invar` for `test-invar-cli.sh --only-web`; E012/E013
    # are additionally covered by `ci.yml`'s `linux-x86_64` `invar audit --json --require-reactive`)
    # may transitively depend on the exempted packages (including via `[workspace.dependencies]`).
    lwa_roots = list(LINUX_WEB_ANDROID_ROOTS)
    invar_cli_path = os.path.join(root, "scripts", "invar")
    if os.path.isfile(invar_cli_path):
        with open(invar_cli_path, encoding="utf-8") as f:
            invar_src = f.read()
        m_tpl = re.search(r"else:\s*#\s*web-app\b(.*?)(?=files\[['\"]src/)", invar_src, re.S)
        if not m_tpl:
            bad.append("linux_web_android template guard: could not locate web-app pion.toml in scripts/invar")
        else:
            tpl_pkgs = sorted({"packages/" + p for p in re.findall(r"\{pkgs_path\}/([A-Za-z0-9_]+)", m_tpl.group(1))})
            if len(tpl_pkgs) < 4:
                bad.append(f"linux_web_android template guard: suspiciously few web-app deps: {tpl_pkgs}")
            lwa_roots.extend(tpl_pkgs)
    lwa_deps, lwa_missing = pion_dep_closure(root, lwa_roots)
    if lwa_missing:
        bad.append(f"linux_web_android dep closure: missing pion.toml for {lwa_missing}")
    if len(lwa_deps) < 30:
        bad.append(f"linux_web_android dep closure suspiciously small ({len(lwa_deps)}): {lwa_deps}")
    for p in lwa_deps:
        for forbidden in LINUX_WEB_ANDROID_FORBIDDEN_DEPS:
            if p == forbidden or p.startswith(forbidden + "/"):
                bad.append(f"linux_web_android dep closure reaches exempted package {p} (rule {forbidden})")
    # Synthetic negative tests for workspace inheritance (`workspace = true`, `package` alias, and
    # unresolved workspace dependency fail-closed) in a temporary directory.
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        os.makedirs(os.path.join(td, "packages", "root_pkg"))
        os.makedirs(os.path.join(td, "packages", "kit"))
        with open(os.path.join(td, "pion.toml"), "w", encoding="utf-8") as f:
            f.write('[workspace.dependencies]\nkit = { path = "packages/kit" }\n')
        with open(os.path.join(td, "packages", "kit", "pion.toml"), "w", encoding="utf-8") as f:
            f.write('[package]\nname = "kit"\nversion = "0.1.0"\n')
        for label, dep_line, want_hit, want_miss in (
            ("workspace_direct", 'kit = { workspace = true }', True, False),
            ("workspace_alias", 'my_kit = { package = "kit", workspace = true }', True, False),
            ("workspace_missing", 'ghost = { workspace = true }', False, True),
            ("workspace_bad_flag", 'kit = { workspace = "true" }', False, True),
        ):
            with open(os.path.join(td, "packages", "root_pkg", "pion.toml"), "w", encoding="utf-8") as f:
                f.write(f'[package]\nname = "root_pkg"\nversion = "0.1.0"\n[dependencies]\n{dep_line}\n')
            got_deps, got_miss = pion_dep_closure(td, ("packages/root_pkg",))
            if ("packages/kit" in got_deps) != want_hit or bool(got_miss) != want_miss:
                bad.append(f"pion_dep_closure negative {label}: deps={got_deps} miss={got_miss}")
    # Regression guards for cross-job inputs read by test-native-incremental.sh and invar audit.
    if not needs_linux_web_android("scripts/check-ios-host.sh"):
        bad.append("linux_web_android drift: scripts/check-ios-host.sh is read by test-native-incremental.sh")
    if ("        if: steps.decide.outputs.linux_x86_64 == 'false'\n"
            "        run: python3 scripts/invar audit --no-reactive\n") not in workflow_job(root, "main-gate"):
        bad.append("main-gate must audit static inputs on reuse")
    gate = workflow_job(root, "linux-gate")
    if ("        if: steps.decide.outputs.run_x86_64 == 'false'\n"
            "        run: python3 scripts/invar audit --no-reactive\n") not in gate:
        bad.append("linux-gate must run the static audit when linux-x86_64 is skipped")
    if "python3 scripts/invar audit --json --require-reactive" not in workflow_job(root, "linux-x86_64"):
        bad.append("linux-x86_64 must run the full typed audit")
    # The live WebKit probe's scope: its rules, pr-files and --paths decisions, every input a Linux native one (the probe
    # runs what linux-host built), each named input still there, and linux_grab_page_test's local include closure
    # exactly WEBKIT_PROBE's sources plus the pinned others (a new header is placed on purpose, never missed).
    for p, want in WEBKIT_PROBE_SELF_TEST.items():
        if needs_webkit_probe(p) != want:
            bad.append(f"webkit_probe {p}: {not want} (want {want})")
    for name, (text, mode, want, failopen) in WEBKIT_DECISION_SELF_TEST.items():
        d = pr_files_decision(text) if mode == "pr" else paths_decision(text)
        if (d["webkit_probe"], bool(d["failopen"])) != (want, failopen):
            bad.append(f"webkit decision {name}: {(d['webkit_probe'], bool(d['failopen']))} (want {(want, failopen)})")
        if "webkit_probe=" + ("true" if want else "false") not in format_decision(d).splitlines():
            bad.append(f"webkit decision {name}: webkit_probe missing from the output")
    for name, (text, *_rest, failopen) in PR_FILES_SELF_TEST.items():
        if failopen and not pr_files_decision(text)["webkit_probe"]:
            bad.append(f"pr-files {name}: fails open without webkit_probe")
    for p in WEBKIT_PROBE:
        if not needs_linux_native(p):
            bad.append(f"WEBKIT_PROBE input is not a Linux native input: {p}")
        if not os.path.isfile(os.path.join(root, p)):
            bad.append(f"WEBKIT_PROBE names a missing file: {p}")
    wk_closure, unresolved = include_closure(root, WEBKIT_PROBE_ROOTS, GLES_INCLUDE_DIRS)
    for rel, name in unresolved:
        bad.append(f"webkit probe include closure: {rel} includes \"{name}\", which resolves to no file")
    for p in ("packages/host/native/linux_views.c", "packages/host/tests/linux_unbridged_live_probe.h"):
        if p not in wk_closure:
            bad.append(f"webkit probe include closure lost {p}: the probe no longer drives it")
    expected = {p for p in WEBKIT_PROBE if p.startswith("packages/")} | set(WEBKIT_PROBE_CLOSURE_OTHERS)
    for p in sorted(set(wk_closure) - expected):
        bad.append(f"webkit probe include closure: {p} is new (add it to WEBKIT_PROBE or WEBKIT_PROBE_CLOSURE_OTHERS)")
    for p in sorted(expected - set(wk_closure)):
        bad.append(f"webkit probe include closure: {p} is no longer included (drop it from its list)")
    for p in wk_closure:
        if not needs_linux_native(p):
            bad.append(f"webkit probe include closure: {p} is not a Linux native input")
    # Each named file on GLES_RENDER still exists (a rename must move the rule with it).
    for p in GLES_RENDER:
        if not any(c in p for c in "*?[") and not os.path.isfile(os.path.join(root, p)):
            bad.append(f"GLES_RENDER names a missing file: {p}")
    # native_incremental scope rules, fail-open behavior, and coverage of linux-web-android.
    for p, want in NATIVE_INCREMENTAL_SELF_TEST.items():
        if needs_native_incremental(p) != want:
            bad.append(f"native_incremental {p}: {not want} (want {want})")
    for name, (text, mode, want, failopen) in NATIVE_INCREMENTAL_DECISION_SELF_TEST.items():
        d = pr_files_decision(text) if mode == "pr" else paths_decision(text)
        if (d["native_incremental"], bool(d["failopen"])) != (want, failopen):
            bad.append(f"native_incremental decision {name}: {(d['native_incremental'], bool(d['failopen']))} (want {(want, failopen)})")
        if "native_incremental=" + ("true" if want else "false") not in format_decision(d).splitlines():
            bad.append(f"native_incremental decision {name}: native_incremental missing from the output")
    for name, (text, *_rest, failopen) in PR_FILES_SELF_TEST.items():
        if failopen and not pr_files_decision(text)["native_incremental"]:
            bad.append(f"pr-files {name}: fails open without native_incremental")
    for p in NATIVE_INCREMENTAL:
        if not needs_linux_web_android(p):
            bad.append(f"NATIVE_INCREMENTAL input is not a linux_web_android input: {p}")
        if not os.path.isfile(os.path.join(root, p)):
            bad.append(f"NATIVE_INCREMENTAL names a missing file: {p}")
    return bad, (len(closure), len(host_files), len(cstub_files), len(mjs_closure), len(android_files), len(wire_files),
                 len(wk_closure), len(lwa_deps))


def main(argv):
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    if argv[1:] == ["--self-test"]:
        bad, n = self_test(root)
        for b in bad:
            print(f"FAIL: {b}", file=sys.stderr)
        if not bad:
            print(
                f"OK: ci-linux-relevant.py rules ({len(SELF_TEST)} paths, {len(PR_FILES_SELF_TEST)} pr-files cases;"
                f" closures: gles_render_test {n[0]}, check-linux-host.sh {n[1]}, Linux cstubs {n[2]},"
                f" web-js {n[3]}, check-android-host.sh {n[4]}, wire {n[5]}, linux_grab_page_test {n[6]},"
                f" lwa_deps {n[7]} pkgs;"
                f" {len(WEBKIT_PROBE_SELF_TEST)} webkit_probe paths, {len(WEBKIT_DECISION_SELF_TEST)} webkit decisions;"
                f" {len(NATIVE_INCREMENTAL_SELF_TEST)} native_incremental paths, {len(NATIVE_INCREMENTAL_DECISION_SELF_TEST)} native_incremental decisions)"
            )
        return 1 if bad else 0
    if argv[1:] == ["--pr-files"]:
        sys.stdout.write(format_decision(pr_files_decision(sys.stdin.read())))
        return 0
    if argv[1:] == ["--paths"]:
        try:
            d = paths_decision(sys.stdin.read())
        except (OSError, UnicodeDecodeError) as exc:
            d = _decision(0, [], f"changed paths unreadable: {exc}")
        sys.stdout.write(format_decision(d))
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
