#!/usr/bin/env python3
"""Read changed paths on stdin and print true or false for --job shaders, host or embed.

Run --self-test from the same sparse checkout as win-gate (this file and the workflow).
"""
import argparse
import fnmatch
from pathlib import Path
import re
import sys

WORKFLOW = ".github/workflows/win-shaders.yml"
COMMON_ALL = (
    WORKFLOW,
    "scripts/ci-win-relevant.py",
    "scripts/ci-main-reuse.py",
    "packages/host/pion.toml",
    "packages/host/compat/**",
    "packages/host/native/**",
)
SHADERS_ONLY_NATIVE = (
    "packages/host/native/win_render.cpp",
    "packages/host/native/win_shaders_baked.h",
)
SHADER_TESTS = (
    "packages/host/tests/win_render_test.cpp",
    "packages/host/tests/win_vbuf_test.cpp",
    "packages/host/tests/win_v19_portable_hlsl.h",
    "packages/host/tests/win_display_capture_stream_test.h",
)
TEST_SCRIPTS = ("scripts/ci-win-build.ps1", "scripts/ci-win-run.ps1")
HOST_AND_EMBED = (
    "packages/host/tools/fetch-webview2.sh",
    "packages/updater_sys/native/**",
    "examples/embed_host/host_win.c",
)
INPUTS = {
    "shaders": COMMON_ALL + TEST_SCRIPTS + SHADER_TESTS + (
        "packages/host/tools/bake_win_shaders.c",
    ),
    # Include the shared C tests and the media files win_player_test reads at run time.
    "host": COMMON_ALL + HOST_AND_EMBED + TEST_SCRIPTS + (
        "scripts/ci-win-pe-entry-check.ps1",
        "packages/host/tests/**",
        "packages/film/native/film_bridge.*",
        "packages/film/tests/win_*",
    ),
    # The guest links hostapi's wake bridge as well as the Windows host. Keep all
    # package sources in scope so changes to transitive Pion dependencies count.
    "embed": COMMON_ALL + HOST_AND_EMBED + (
        "pion.toml",
        "pion.lock",
        "packages/**/pion.toml",
        "packages/**/*.pion",
        "packages/hostapi/native/**",
        "examples/embed_host/**",
        "scripts/ci-prune-caches.sh",
        "scripts/ci-trim-cas.py",
    ),
}
# Only exclude platform-specific files. In particular win_views.cpp includes
# web_audio_hook.h, and host and embed use the WebView2 SDK under native/webview2.
OTHER_PLATFORM = (
    "packages/host/native/apple.h",
    "packages/host/native/linux.h",
    "packages/host/native/android/**",
    "packages/host_web/**",
    "packages/lg_web/**",
    "packages/updater_sys/native/updater_sys_mac.m",
    "packages/updater_sys/native/updater_sys_posix.c",
    "examples/embed_host/host.m",
    "examples/embed_host/host_linux.c",
    "examples/embed_host/run_smoke.sh",
    "*.md",  # fnmatch also matches across directory separators.
) + tuple(
    f"packages/host/{directory}/{prefix}_*"
    for directory in ("native", "tests")
    for prefix in ("apple", "mac", "ios", "linux", "gles", "android")
)


def relevant(job, path):
    path = path.lower()  # Windows paths are case insensitive.
    if job == "host" and path in SHADERS_ONLY_NATIVE + SHADER_TESTS:
        return False
    return (any(fnmatch.fnmatchcase(path, p) for p in INPUTS[job])
            and not any(fnmatch.fnmatchcase(path, p) for p in OTHER_PLATFORM))


# Expected jobs for each path, including changes outside the cache keys.
CASES = {
    ("shaders", "host", "embed"): (
        WORKFLOW, "scripts/ci-win-relevant.py", "scripts/ci-main-reuse.py", "packages/host/pion.toml",
        "packages/host/native/win_app.c", "packages/host/native/win.h",
        "packages/host/native/film_none.c", "packages/host/native/first_window.h",
        "packages/host/native/embed_flags.h",
        "packages/host/native/web_audio_hook.h", "packages/host/native/webview2/sdk/WebView2.h",
        "packages/host/compat/moonbit.h", "packages/host/compat/pion_mb_compat.c",
    ),
    ("shaders", "embed"): (
        "packages/host/native/win_render.cpp", "Packages/Host/Native/WIN_SHADERS_BAKED.H",
    ),
    ("shaders", "host"): ("scripts/ci-win-build.ps1", "scripts/ci-win-run.ps1"),
    ("host", "embed"): (
        "packages/host/tools/fetch-webview2.sh", "examples/embed_host/host_win.c",
        "packages/updater_sys/native/updater_sys.h",
        "packages/updater_sys/native/updater_sys.c",
        "packages/updater_sys/native/updater_sys_win.c",
        "packages/updater_sys/native/updater_sys_test.c",
    ),
    ("shaders",): (
        "packages/host/tools/bake_win_shaders.c",
        "packages/host/tests/win_render_test.cpp", "packages/host/tests/WIN_VBUF_TEST.CPP",
        "packages/host/tests/win_v19_portable_hlsl.h", "packages/host/tests/win_display_capture_stream_test.h",
    ),
    ("host",): (
        "scripts/ci-win-pe-entry-check.ps1", "packages/host/tests/win_text_test.cpp",
        "packages/host/tests/win_idle_test.c", "packages/host/tests/win_clipboard_files_test.h",
        "packages/host/tests/fixtures/playcheck-hold.mp4", "packages/host/tests/first_window_test.c",
        "packages/host/tests/embed_flags_test.c", "packages/host/tests/wake_slots_test.c",
        "packages/film/native/film_bridge.c", "packages/film/native/film_bridge.h",
        "packages/film/tests/win_film_bridge_test.c",
    ),
    ("embed",): (
        "pion.toml", "pion.lock", "packages/ui/pion.toml", "packages/ui/src/a11y.pion",
        "packages/hostapi/native/wake_bridge.c", "examples/embed_host/guest/pion.toml",
        "examples/embed_host/guest/src/main.pion", "scripts/ci-prune-caches.sh",
        "scripts/ci-trim-cas.py",
    ),
    (): (
        "README.md", "packages/host/native/README.md", "examples/embed_host/README.md",
        "packages/host/native/apple.h", "packages/host/native/apple_render.m",
        "packages/host/native/mac_app.m", "packages/host/native/ios_app.m",
        "packages/host/native/android_host.c", "packages/host/native/android/Foo.java",
        "packages/host/native/linux.h", "packages/host/native/linux_app.c",
        "packages/host/native/gles_render.h", "packages/host/tests/gles_render_test.c",
        "packages/host/tests/apple_idle_test.m", "packages/host/tests/linux_idle_test.c",
        "packages/host_web/src/host.pion", "packages/lg_web/pion.toml", "web/host.js",
        "packages/updater_sys/native/updater_sys_mac.m",
        "packages/updater_sys/native/updater_sys_posix.c",
        "examples/embed_host/host.m", "examples/embed_host/host_linux.c",
        "examples/embed_host/run_smoke.sh", "examples/jsx_app/src/main.pion",
        "scripts/check-ios-host.sh", ".github/workflows/ci.yml",
    ),
}


def self_test():
    errors = []
    for expected, paths in CASES.items():
        for path in paths:
            actual = tuple(job for job in INPUTS if relevant(job, path))
            if actual != expected:
                errors.append(f"{path}: got {actual}, expected {expected}")

    workflow = (Path(__file__).resolve().parents[1] / WORKFLOW).read_text(encoding="utf-8")
    for job, name in (("shaders", "win-shaders"), ("host", "win-host-tests"), ("embed", "win-embed-smoke")):
        guard = f"  {name}:\n    needs: win-gate\n    if: needs.win-gate.outputs.{job} == 'true'\n"
        if guard not in workflow or f"      {job}: ${{{{ steps.decide.outputs.{job} }}}}" not in workflow:
            errors.append(f"{name} must use win-gate's {job} output")
        if f"--job {job} " not in workflow or f"reuse_args+=({name}={job})" not in workflow:
            errors.append(f"{name}: missing path or main reuse decision")
        # Check each positive cache pattern with a representative path, even
        # when the gate's sparse checkout has none of the source files.
        block = workflow.partition(f"\n  {name}:\n")[2].split("\n  win-", 1)[0]
        keys = re.findall(r"hashFiles\(([^)]*)\)", block)
        if not keys:
            errors.append(f"{name}: missing cache inputs")
        for key in keys:
            for pattern in re.findall(r"'([^']+)'", key):
                if not pattern.startswith("!") and not relevant(job, pattern.replace("*", "x")):
                    errors.append(f"{name}: uncovered cache input {pattern}")
    for error in errors:
        print(f"FAIL: {error}", file=sys.stderr)
    if not errors:
        print(f"OK: {sum(map(len, CASES.values()))} Windows paths, workflow guards and cache inputs")
    return int(bool(errors))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--self-test", action="store_true")
    mode.add_argument("--job", choices=INPUTS)
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    print("true" if any(relevant(args.job, line.rstrip("\n")) for line in sys.stdin) else "false")
    return 0


if __name__ == "__main__":
    sys.exit(main())
