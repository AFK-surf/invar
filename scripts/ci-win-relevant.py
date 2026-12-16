#!/usr/bin/env python3
"""Read changed paths on stdin and print true or false for --job shaders, host or embed.

Run --self-test from the same sparse checkout as win-gate (this file and the workflow).
"""
import argparse
import fnmatch
from pathlib import Path
import re
import sys

try:
    import tomllib
except ImportError:  # pragma: no cover - Python < 3.11 fallback
    tomllib = None

WORKFLOW = ".github/workflows/win-shaders.yml"
EMBED_ROOTS = (
    "examples/embed_host/guest",
    "packages/updater_cli",
)
# Exact transitive `[dependencies]` closure of EMBED_ROOTS under `packages/`.
# `pionc build` ignores `[dev-dependencies]` and `*_test.pion` / `*_wbtest.pion`.
# Verified against `pion.toml` manifests in `self_test()` whenever manifests are checked out.
EMBED_PION_PACKAGES = (
    "packages/causal",
    "packages/codec",
    "packages/collections",
    "packages/color",
    "packages/damage",
    "packages/dmath",
    "packages/flex",
    "packages/halt",
    "packages/headless",
    "packages/headless_core",
    "packages/host",
    "packages/hostapi",
    "packages/icons",
    "packages/lg",
    "packages/motion",
    "packages/paint",
    "packages/pixels",
    "packages/redacted",
    "packages/shader_source",
    "packages/signals",
    "packages/skia",
    "packages/text",
    "packages/ui",
    "packages/ui_context",
    "packages/ui_effect",
    "packages/updater_cli",
    "packages/updater_sys",
    "packages/utf16",
    "packages/view",
    "packages/zip",
)
EMBED_EXCLUDED = (
    "*_test.pion",
    "*_wbtest.pion",
    # Nested workspace package under packages/damage that is outside EMBED_PION_PACKAGES.
    "packages/damage/parity/**",
)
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
    # The guest links hostapi's wake bridge as well as the Windows host, and the
    # smoke job builds only examples/embed_host/guest and packages/updater_cli.
    # Keep all package manifests in scope so any dependency graph edit triggers
    # win-embed-smoke, while limiting `.pion` inputs to the exact transitive
    # `[dependencies]` closure (excluding test files and nested sub-packages).
    "embed": COMMON_ALL + HOST_AND_EMBED + (
        "pion.toml",
        "pion.lock",
        "packages/**/pion.toml",
        "packages/hostapi/native/**",
        "examples/embed_host/**",
        "scripts/ci-prune-caches.sh",
        "scripts/ci-trim-cas.py",
    ) + tuple(f"{pkg}/*.pion" for pkg in EMBED_PION_PACKAGES),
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
    if job == "embed" and any(fnmatch.fnmatchcase(path, p) for p in EMBED_EXCLUDED):
        return False
    return (any(fnmatch.fnmatchcase(path, p) for p in INPUTS[job])
            and not any(fnmatch.fnmatchcase(path, p) for p in OTHER_PLATFORM))


def _parse_local_deps(pkg_dir: Path) -> list[Path]:
    """Return resolved local path dependencies from `[dependencies]` only."""
    text = (pkg_dir / "pion.toml").read_text(encoding="utf-8")
    if tomllib is not None:
        data = tomllib.loads(text)
        deps_table = data.get("dependencies", {})
        if not isinstance(deps_table, dict):
            return []
        return [
            (pkg_dir / spec["path"]).resolve()
            for spec in deps_table.values()
            if isinstance(spec, dict) and isinstance(spec.get("path"), str)
        ]
    deps = []
    in_deps = False
    for raw in text.splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        sec = re.match(r"^\[([^\]]+)\]$", line)
        if sec:
            in_deps = sec.group(1).strip().lower() == "dependencies"
            continue
        if in_deps:
            for match in re.finditer(r'\bpath\s*=\s*"([^"]+)"', line):
                deps.append((pkg_dir / match.group(1)).resolve())
    return deps


def compute_embed_closure(repo_root: Path) -> tuple[str, ...]:
    """Compute the sorted `packages/*` transitive `[dependencies]` closure of EMBED_ROOTS."""
    root = repo_root.resolve()
    visited: set[Path] = set()
    queue = [(root / rel).resolve() for rel in EMBED_ROOTS]
    while queue:
        cur = queue.pop()
        if cur in visited:
            continue
        visited.add(cur)
        for dep in _parse_local_deps(cur):
            if dep not in visited:
                queue.append(dep)
    pkgs = []
    for directory in visited:
        rel = directory.relative_to(root).as_posix()
        if rel.startswith("packages/"):
            pkgs.append(rel)
    return tuple(sorted(pkgs))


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
        "pion.toml", "pion.lock", "packages/ui/pion.toml", "packages/nav/pion.toml",
        "packages/ui/src/a11y.pion", "packages/ui/src/app.pion",
        "packages/updater_cli/src/main.pion", "packages/hostapi/src/host.pion",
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
        "packages/nav/src/stack.pion", "packages/font/src/cff.pion",
        "packages/damage/parity/src/x.pion", "packages/editor/src/buf.pion",
        "packages/ui/src/app_test.pion", "packages/signals/src/signals_wbtest.pion",
        "examples/embed_host/guest/src/guest_test.pion",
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

    repo_root = Path(__file__).resolve().parents[1]
    closure_checked = False
    if (repo_root / "examples/embed_host/guest/pion.toml").is_file() and (repo_root / "packages").is_dir():
        closure_checked = True
        computed = compute_embed_closure(repo_root)
        if EMBED_PION_PACKAGES != computed:
            missing = sorted(set(computed) - set(EMBED_PION_PACKAGES))
            extra = sorted(set(EMBED_PION_PACKAGES) - set(computed))
            errors.append(
                f"EMBED_PION_PACKAGES out of sync with pion.toml closure "
                f"(missing={missing}, extra={extra})"
            )
        embed_set = set(EMBED_PION_PACKAGES)
        for manifest in sorted((repo_root / "packages").rglob("pion.toml")):
            rel = manifest.parent.relative_to(repo_root).as_posix()
            if rel in embed_set:
                continue
            if any(rel.startswith(f"{pkg}/") for pkg in embed_set):
                probe = f"{rel}/src/probe.pion"
                if relevant("embed", probe):
                    errors.append(f"nested non-closure package {rel} leaks into embed ({probe})")

    workflow = (repo_root / WORKFLOW).read_text(encoding="utf-8")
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
        embed_pion_keys = 0
        for key in keys:
            patterns = re.findall(r"'([^']+)'", key)
            for pattern in patterns:
                if not pattern.startswith("!") and not relevant(job, pattern.replace("*", "x")):
                    errors.append(f"{name}: uncovered cache input {pattern}")
            if job == "embed":
                pkg_patterns = sorted(
                    p for p in patterns if p.startswith("packages/") and p.endswith("/**/*.pion")
                )
                if not pkg_patterns:
                    # Native-only cache keys (e.g. Windows cstub) intentionally exclude .pion sources.
                    continue
                embed_pion_keys += 1
                expected_patterns = sorted(f"{pkg}/**/*.pion" for pkg in EMBED_PION_PACKAGES)
                if pkg_patterns != expected_patterns:
                    missing = sorted(set(expected_patterns) - set(pkg_patterns))
                    extra = sorted(set(pkg_patterns) - set(expected_patterns))
                    errors.append(
                        f"{name}: hashFiles package patterns out of sync with EMBED_PION_PACKAGES "
                        f"(missing={missing}, extra={extra})"
                    )
                for req_excl in (
                    "!packages/**/*_test.pion",
                    "!packages/**/*_wbtest.pion",
                    "!packages/damage/parity/**",
                ):
                    if req_excl not in patterns:
                        errors.append(f"{name}: hashFiles missing exclusion {req_excl}")
        if job == "embed" and embed_pion_keys == 0:
            errors.append(f"{name}: missing .pion CAS hashFiles key")
    for error in errors:
        print(f"FAIL: {error}", file=sys.stderr)
    if not errors:
        suffix = (
            f" and {len(EMBED_PION_PACKAGES)}-package embed closure"
            if closure_checked
            else " (sparse checkout; skipped manifest closure check)"
        )
        print(f"OK: {sum(map(len, CASES.values()))} Windows paths, workflow guards, cache inputs{suffix}")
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
