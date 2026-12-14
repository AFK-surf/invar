#!/usr/bin/env python3
"""Which changed files only macos-arm64 can judge: a pull request touching any of them runs that job on every push.

  ci-macos-relevant.py < changed-paths      prints the paths that need macOS; exit 0 when there are any, 1 when none
  ci-macos-relevant.py --self-test          checks the rules on fixed examples

A pull request that touches none of them runs macos-arm64 once, when it is labelled ci:macos (MERGING.md: with its
`Ready for main:` comment) and on every push after that. The list errs wide: a file left off it means the author
learns of a macOS failure only at Ready.
"""
import fnmatch
import sys

# What the macOS job builds or runs and no other job does: the Apple native host and its tests (everything under the
# native directories but what only another platform reads), web/host.js's shaders (compiled under Metal by
# web-shaders-metal), shader_source's GLSL-to-MSL translation (its MSL is compiled by Metal on macOS alone: Linux
# compiles the GLSL), film's offscreen pictures, the host packages' Pion side (a hostapi function every native host
# must implement fails to link on macOS alone when mac_app.m lacks it), the apps and templates linked with
# [link.macos], and the scripts and workflow of the job itself. glass and paint are not on it: what they change reaches
# the GPU as instances that the Linux job's GLES film tests draw too, and over the two weeks to 2026-12-11 no pull
# request was red on macOS alone through them (of 9 runs red on macOS alone, 8 touched a file on this list, the 9th
# was a flaky tray-panel test).
NEED = (
    "packages/host/**",
    "packages/hostapi/**",
    "packages/film/**",
    "packages/shader_source/**",
    "web/host.js",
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
    "scripts/ci-*",
    "scripts/build-*",
    "scripts/ci-macos-relevant.py",
    ".github/workflows/ci.yml",
    ".github/workflows/macos-ready.yml",
)
# Files under those that only another platform builds, and documents. The other renderers (gles_render.h,
# win_render.cpp) are among them: a shader change is made in all four in lockstep (AGENTS.md 1.5), so it touches
# apple_render.m, which is on the list, and web/host.js, whose shaders only macOS compiles under Metal.
OTHER_PLATFORM = (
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
    "packages/host/tools/bake_win_shaders.c",
    "packages/host/tools/fetch-webview2.sh",
    "examples/embed_host/host_win.c",
    "examples/embed_host/host_linux.c",
    "**/*.md",
    "scripts/ci-bootstrap-pion-linux.sh",
    "scripts/ci-install-linux-deps.sh",
    "scripts/ci-ccache-stats.sh",
)
def match(path, patterns):
    return any(fnmatch.fnmatchcase(path, p) for p in patterns)


def needs_macos(path):
    return match(path, NEED) and not match(path, OTHER_PLATFORM)


SELF_TEST = {
    "packages/host/native/mac_app.m": True,
    "packages/host/native/apple_render.m": True,
    "packages/host/native/pointer_kinds.h": True,
    "packages/host/native/gles_render.h": False,
    "packages/host/native/win_render.cpp": False,
    "packages/host/DESKTOP.md": False,
    "examples/embed_host/host_win.c": False,
    "packages/host/tests/hotkey_and_single_instance_test.c": True,
    "packages/host/native/win_app.c": False,
    "packages/host/native/linux_idle.h": False,
    "packages/host/native/android/Foo.java": False,
    "packages/host/tests/apple_idle_test.m": True,
    "packages/host/tests/win_idle_test.c": False,
    "packages/host/compat/pion_mb_compat.c": True,
    "packages/hostapi/native/wake_bridge.c": True,
    "packages/hostapi/src/host.pion": True,
    "packages/film/src/film.pion": True,
    "web/host.js": True,
    "packages/shader_source/src/shader_source.pion": True,
    "packages/glass/src/liquid_lens.pion": False,
    "packages/paint/src/clip_depth.pion": False,
    "packages/view/src/view.pion": False,
    "packages/ui/src/a11y.pion": False,
    "packages/lg/pion.toml": False,
    "packages/host/pion.toml": True,
    "scripts/invar": False,
    "examples/embed_host/run_smoke.sh": True,
    "scripts/ci-trim-cas.py": True,
    "scripts/ci-main-reuse.py": True,
    "scripts/ci-install-linux-deps.sh": False,
    ".github/workflows/ci.yml": True,
    ".github/workflows/win-shaders.yml": False,
    "MERGING.md": False,
}


def main(argv):
    if argv[1:] == ["--self-test"]:
        bad = [f"{p}: {not want} (want {want})" for p, want in SELF_TEST.items() if needs_macos(p) != want]
        for b in bad:
            print(f"FAIL: {b}", file=sys.stderr)
        if not bad:
            print(f"OK: ci-macos-relevant.py rules ({len(SELF_TEST)} paths)")
        return 1 if bad else 0
    hits = [p for p in (line.strip() for line in sys.stdin) if p and needs_macos(p)]
    for p in hits:
        print(p)
    return 0 if hits else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
