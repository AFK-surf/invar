#!/usr/bin/env python3
"""Read changed paths on stdin and print true or false for --job shaders-bake, shaders, host or embed.

Run --self-test from the same sparse checkout as win-gate (this file and the workflow).
"""

from __future__ import annotations

import argparse
import fnmatch
from pathlib import Path
import re
import sys
import tempfile

try:
    import tomllib
except ImportError:  # pragma: no cover - Python < 3.11 fallback
    tomllib = None

WORKFLOW = ".github/workflows/win-shaders.yml"
EMBED_ROOTS = (
    "examples/embed_host/guest",
    "examples/embed_host/remote_guest",
    "examples/backdrop_probe",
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
    "packages/flex",
    "packages/halt",
    "packages/headless",
    "packages/headless_core",
    "packages/host",
    "packages/host_gpu3d",
    "packages/host_remote",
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
    "packages/view",
)
EMBED_EXCLUDED = (
    "*_test.pion",
    "*_wbtest.pion",
    # Nested workspace packages outside EMBED_PION_PACKAGES.
    "packages/damage/judge/**",
    "packages/damage/parity/**",
    "packages/host_remote/tests/**",
)
COMMON_ALL = (
    WORKFLOW,
    "scripts/ci-win-relevant.py",
    "scripts/ci-win-vcvars.py",
    "scripts/ci-main-reuse.py",
    "packages/host/pion.toml",
    "packages/host/compat/**",
    "packages/host/native/**",
)
SHADERS_ONLY_NATIVE = (
    "packages/host/native/win_d3d_core.h",
    "packages/host/native/win_d3d_custom.h",
    "packages/host/native/win_d3d_mesh.h",
    "packages/host/native/win_d3d_passes.h",
    "packages/host/native/win_gpu3d_jobs.h",
    "packages/host/native/win_render.cpp",
    "packages/host/native/win_shaders_baked.h",
)
# Windows non-rendering sources/headers not transitively included by any `shaders` target
# (`win_render.cpp`, `win_render_test.cpp`, `win_vbuf_test.cpp`).
# Verified against the real `#include` closure in `self_test()` when `packages/host/native` is checked out.
SHADERS_EXCLUDED = (
    "packages/host/native/webview2/**",
    "packages/host/native/web_audio_hook.h",
    "packages/host/native/web_host_bridge.h",
    "packages/host/native/film_none.c",
    "packages/host/native/win_a11y.cpp",
    "packages/host/native/win_altgr.h",
    "packages/host/native/win_app.c",
    "packages/host/native/win_badge_sched.h",
    "packages/host/native/win_browser_download.h",
    "packages/host/native/win_browser_login.c",
    "packages/host/native/win_cf_html.h",
    "packages/host/native/win_clipboard_files.h",
    "packages/host/native/win_closing.h",
    "packages/host/native/win_cookie_buf.h",
    "packages/host/native/win_device.h",
    "packages/host/native/win_embed_key.h",
    "packages/host/native/win_fg_take.h",
    "packages/host/native/win_files.h",
    "packages/host/native/win_handover.h",
    "packages/host/native/win_idle.h",
    "packages/host/native/win_image.cpp",
    "packages/host/native/win_ime.h",
    "packages/host/native/win_key_codes.h",
    "packages/host/native/win_key_physical.h",
    "packages/host/native/win_key_trace.h",
    "packages/host/native/win_keys.h",
    "packages/host/native/win_launch_queue.h",
    "packages/host/native/win_life.h",
    "packages/host/native/win_listen.c",
    "packages/host/native/win_logs.h",
    "packages/host/native/win_mic.h",
    "packages/host/native/win_midi.h",
    "packages/host/native/win_notify.cpp",
    "packages/host/native/win_notify_activator.h",
    "packages/host/native/win_notify_queue.h",
    "packages/host/native/win_occlusion.h",
    "packages/host/native/win_panel_backdrop.cpp",
    "packages/host/native/win_panel_backdrop.h",
    "packages/host/native/win_passkeys.c",
    "packages/host/native/win_passwords.c",
    "packages/host/native/win_place.h",
    "packages/host/native/win_player.h",
    "packages/host/native/win_player_thread.h",
    "packages/host/native/win_pointer_route.h",
    "packages/host/native/win_put_away.h",
    "packages/host/native/win_quit.h",
    "packages/host/native/win_role_size.h",
    "packages/host/native/win_scrub.h",
    "packages/host/native/win_sound.h",
    "packages/host/native/win_stack.h",
    "packages/host/native/win_stepdown.h",
    "packages/host/native/win_stream.cpp",
    "packages/host/native/win_system_tip.h",
    "packages/host/native/win_tray_menu.h",
    "packages/host/native/win_update.h",
    "packages/host/native/win_views.cpp",
    "packages/host/native/win_webview.cpp",
    "packages/host/native/win_web*.h",
    "packages/host/native/win_window_act.h",
)
SHADERS_BAKE_ROOTS = (
    "packages/host/tools/win_bake_pass1.cpp",
    "packages/host/tools/bake_win_shaders.c",
)
SHADERS_ROOTS = (
    "packages/host/native/win_render.cpp",
    "packages/host/tests/win_render_test.cpp",
    "packages/host/tests/win_import_fixture.cpp",
    "packages/host/tests/win_vbuf_test.cpp",
    "packages/host/tests/win_gpu3d_test.cpp",
    "packages/host/tests/win_d3d_core_test.cpp",
    "packages/host/tests/win_d3d_passes_test.cpp",
    "packages/host/tests/iv_d3d11_test.cpp",
    "packages/host/remote/iv_d3d11.cpp",
    "packages/host/tests/iv_d3d11_e2e_test.cpp",
    "packages/host_remote/native/remote_win.cpp",
    "packages/host/native/win_text.cpp",
    "packages/host/remote/iv_host.c",
    "packages/host_remote/native/remote_common.c",
    "packages/host_remote/native/remote_ops.c",
)
SHADER_TESTS = (
    "packages/host/tests/win_render_test.cpp",
    "packages/host/tests/win_vbuf_test.cpp",
    "packages/host/tests/win_gpu3d_test.cpp",
    "packages/host/tests/win_d3d_core_test.cpp",
    "packages/host/tests/win_d3d_passes_test.cpp",
    "packages/host/tests/iv_d3d11_test.cpp",
    "packages/host/tests/iv_d3d11_e2e_test.cpp",
    "packages/host/tests/win_v19_portable_hlsl.h",
    "packages/host/tests/win_display_capture_stream_test.h",
    "packages/host/tests/win_layer_import_test.h",
)
IMPORT_FIXTURE = (
    "packages/host/tests/win_import_fixture.h",
    "packages/host/tests/win_import_fixture.cpp",
)
TEST_SCRIPTS = ("scripts/ci-win-build.ps1", "scripts/ci-win-run.ps1")
# The remote device on Direct3D 11 and the wire it decodes (iv_d3d11_test, built beside the passes' test).
REMOTE_D3D11 = (
    "packages/host/remote/iv_d3d11.cpp",
    "packages/host/remote/iv_g3d_late.h",
    "packages/host/remote/iv_gpu.h",
    "packages/host/wire/iv_wire.c",
    "packages/host/wire/iv_wire.h",
)
# The Windows producer replayed by the device end to end (iv_d3d11_e2e_test): its sources and the headers they
# include outside packages/host/native (win_text.cpp's DirectWrite text is under it).
REMOTE_E2E = (
    "packages/host/remote/iv_host.c",
    "packages/host/remote/iv_host.h",
    "packages/host/remote/iv_layout.h",
    "packages/host_remote/native/iv_remote.h",
    "packages/host_remote/native/remote_common.*",
    "packages/host_remote/native/remote_ops.*",
    "packages/host_remote/native/remote_win.cpp",
)
# The remote host's platform-neutral core and the headers it compiles with (remote_common_test), the remote
# producer's core and wire linked with DirectWrite text (iv_win_text_remote_test), and the Windows remote host
# (remote_win_test).
REMOTE_COMMON = (
    "packages/host/remote/iv_host.c",
    "packages/host/wire/iv_wire.c",
    "packages/host/remote/iv_host.h",
    "packages/host/remote/iv_gpu.h",
    "packages/host/remote/iv_layout.h",
    "packages/host/wire/iv_wire.h",
    "packages/host_remote/native/iv_remote.h",
    "packages/host_remote/native/remote_common.*",
    "packages/host_remote/tests/remote_common_test.c",
    "packages/host_remote/native/remote_ops.*",
    "packages/host_remote/tests/remote_ops_test.c",
    "packages/host_remote/native/remote_win.cpp",
    "packages/host_remote/tests/remote_win_test.cpp",
    "packages/host_remote/native/iv_ax.*",
    "packages/host_remote/tests/iv_ax_test.c",
)
HOST_AND_EMBED = (
    "packages/host/tools/fetch-webview2.sh",
    "packages/updater_sys/native/**",
    "examples/embed_host/host_win.c",
)
INPUTS = {
    "shaders-bake": (
        WORKFLOW,
        "scripts/ci-win-relevant.py",
        "scripts/ci-win-vcvars.py",
        "scripts/ci-main-reuse.py",
    ) + TEST_SCRIPTS + (
        "packages/host/native/win_d3d_core.h",
        "packages/host/native/win_shaders_baked.h",
        "packages/host/native/corner_sl.h",
        "packages/host/native/contained.h",
        "packages/host/native/update_delta.h",
        "packages/host/tools/win_bake_pass1.cpp",
        "packages/host/tools/bake_win_shaders.c",
    ),
    "shaders": COMMON_ALL + TEST_SCRIPTS + SHADER_TESTS + IMPORT_FIXTURE + REMOTE_D3D11 + REMOTE_E2E + (
        "packages/host_gpu3d/pion.toml",
        "pion.lock",
        "packages/host/remote/fetch_gpu_native.sh",
    ),
    # Include the shared C tests and the media files win_player_test reads at run time.
    "host": COMMON_ALL + HOST_AND_EMBED + TEST_SCRIPTS + (
        "scripts/ci-win-live-launch.cs",
        "scripts/ci-win-pe-entry-check.ps1",
        "packages/host/tests/**",
        "packages/film/native/film_bridge.*",
        "packages/film/tests/win_*",
    ) + REMOTE_COMMON,
    # The guest links hostapi's wake bridge as well as the Windows host, and the
    # smoke job builds examples/embed_host/guest, examples/backdrop_probe, and packages/updater_cli.
    # Keep all package manifests in scope so any dependency graph edit triggers
    # win-embed-smoke, while limiting `.pion` inputs to the exact transitive
    # `[dependencies]` closure (excluding test files and nested sub-packages).
    "embed": COMMON_ALL + HOST_AND_EMBED + IMPORT_FIXTURE + REMOTE_E2E + (
        "packages/host/remote/fetch_gpu_native.sh",
        "packages/host/remote/iv_d3d11.cpp",
        "packages/host/remote/iv_g3d_late.h",
        "packages/host/remote/iv_gpu.h",
        "packages/host/wire/iv_wire.c",
        "packages/host/wire/iv_wire.h",
        "scripts/ci-win-updater.ps1",
        "scripts/ci-win-embed.cmd",
        "pion.toml",
        "pion.lock",
        "packages/**/pion.toml",
        "packages/hostapi/native/**",
        "examples/embed_host/**",
        "examples/backdrop_probe/**",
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
    # Non-Windows headers/tests without a platform prefix (verified zero #include from Windows targets in self_test).
    "packages/host/native/audio_session_plan.h",
    "packages/host/native/avc.h",
    "packages/host/native/egl_age.h",
    "packages/host/native/frame_mail.h",
    "packages/host/native/gpu_tier.h",
    "packages/host/native/groups_test.c",
    "packages/host/native/layer_op_queue.h",
    "packages/host/native/present_settle.h",
    "packages/host/native/scroll_phase.h",
    "packages/host/tests/audio_session_test.c",
    "packages/host/tests/egl_age_test.c",
    "packages/host/tests/frame_late_test.c",
    "packages/host/tests/gpu3d_exec_test.c",
    "packages/host/tests/gpu3d_tex_lifetime_test.m",
    "packages/host/tests/gpu_tier_test.c",
    "packages/host/tests/layer_op_queue_test.c",
    "packages/host/tests/present_settle_test.c",
    "packages/host/tests/scroll_phase_test.c",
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
    if job == "shaders" and any(fnmatch.fnmatchcase(path, p) for p in SHADERS_EXCLUDED):
        return False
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


_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.M)


def _match_gitignore_glob(path: str, pattern: str) -> bool:
    """Match repo-relative POSIX path against a gitignore/sparse-checkout globstar pattern."""
    norm_path = path.lstrip("/")
    norm_pat = pattern.lstrip("/")
    i = 0
    n = len(norm_pat)
    parts = ["^"]
    while i < n:
        if norm_pat.startswith("**/", i):
            parts.append("(?:.*/)?")
            i += 3
        elif norm_pat.startswith("/**", i) and i + 3 == n:
            parts.append("(?:/.*)?")
            i += 3
        elif norm_pat.startswith("**", i):
            parts.append(".*")
            i += 2
        elif norm_pat[i] == "*":
            parts.append("[^/]*")
            i += 1
        elif norm_pat[i] == "?":
            parts.append("[^/]")
            i += 1
        else:
            parts.append(re.escape(norm_pat[i]))
            i += 1
    parts.append("$")
    return re.match("".join(parts), norm_path) is not None


def _sparse_covers(sparse_entries: list[str], rel_path: str) -> bool:
    covered = False
    for raw in sparse_entries:
        pat = raw.strip()
        if not pat:
            continue
        if pat.startswith("!"):
            if _match_gitignore_glob(rel_path, pat[1:]):
                covered = False
        elif _match_gitignore_glob(rel_path, pat):
            covered = True
    return covered


def _transitive_includes(
    repo_root: Path,
    start_rel_paths: list[str],
    *,
    include_missing_in_repo: bool = False,
) -> set[str]:
    """Return repo-relative POSIX paths transitively included via quoted `#include`.

    When include_missing_in_repo is True, unresolved quoted `#include` targets that
    normalize inside repo_root (for example, files outside a sparse checkout) are
    still returned so callers fail closed instead of silently skipping them.
    """
    root = repo_root.resolve()
    inc_dirs = [
        root / "packages/host/native",
        root / "packages/host/compat",
        root / "packages/film/native",
        root / "packages/updater_sys/native",
    ]
    seen: set[Path] = set()
    missing_in_repo: set[str] = set()
    queue: list[Path] = []
    for rel in start_rel_paths:
        p = (root / rel).resolve()
        if p.is_file() and p not in seen:
            seen.add(p)
            queue.append(p)
    while queue:
        cur = queue.pop()
        text = cur.read_text(encoding="utf-8", errors="replace")
        for match in _INCLUDE_RE.finditer(text):
            inc = match.group(1)
            found = False
            for base in [cur.parent] + inc_dirs:
                cand = (base / inc).resolve()
                if cand.is_file():
                    if cand not in seen:
                        seen.add(cand)
                        queue.append(cand)
                    found = True
                    break
            if not found and include_missing_in_repo:
                cand = (cur.parent / inc).resolve()
                try:
                    missing_in_repo.add(cand.relative_to(root).as_posix())
                except ValueError:
                    pass
    out: set[str] = set(missing_in_repo)
    for p in seen:
        try:
            out.add(p.relative_to(root).as_posix())
        except ValueError:
            pass
    return out


def _workflow_sparse_entries(workflow: str) -> list[str] | None:
    gate_block = workflow.partition("\n  win-gate:\n")[2].split("\n  win-", 1)[0]
    m_sparse = re.search(r"sparse-checkout:\s*\|\n((?:[ \t]+\S.*\n)+)", gate_block)
    if not m_sparse:
        return None
    return [line.strip() for line in m_sparse.group(1).splitlines() if line.strip()]


def _check_shaders_bake_closure(repo_root: Path, workflow: str) -> list[str]:
    """Fail-closed validation for SHADERS_BAKE_ROOTS existence, sparse checkout, relevance and hashFiles."""
    errors: list[str] = []
    root = repo_root.resolve()
    for rel in SHADERS_BAKE_ROOTS:
        if not (root / rel).is_file():
            errors.append(f"SHADERS_BAKE_ROOTS missing file: {rel}")
    bake_deps = sorted(_transitive_includes(root, list(SHADERS_BAKE_ROOTS), include_missing_in_repo=True))
    for dep in bake_deps:
        if not relevant("shaders-bake", dep):
            errors.append(f"shaders-bake target transitively includes excluded file: {dep}")
    sparse_entries = _workflow_sparse_entries(workflow)
    if sparse_entries is not None:
        for req in sorted(set(SHADERS_BAKE_ROOTS) | set(bake_deps)):
            if not _sparse_covers(sparse_entries, req):
                errors.append(f"win-gate sparse-checkout missing shaders-bake input: {req}")
    block = workflow.partition("\n  win-shaders-bake:\n")[2].split("\n  win-", 1)[0]
    keys = re.findall(r"hashFiles\(([^)]*)\)", block)
    if not keys:
        errors.append("win-shaders-bake: missing cache inputs")
    for key in keys:
        patterns = re.findall(r"'([^']+)'", key)
        for dep in bake_deps:
            if not any(fnmatch.fnmatchcase(dep.lower(), p.lower()) for p in patterns if not p.startswith("!")):
                errors.append(f"win-shaders-bake: hashFiles missing transitive include {dep}")
    return errors


def _self_test_bake_closure_negatives(workflow: str) -> list[str]:
    """Verify _check_shaders_bake_closure fails closed on missing roots and unregistered includes."""
    errors: list[str] = []
    with tempfile.TemporaryDirectory() as tmp:
        missing_root = Path(tmp) / "missing_root"
        (missing_root / "packages/host/tools").mkdir(parents=True)
        (missing_root / "packages/host/native").mkdir(parents=True)
        (missing_root / "packages/host/native/update_delta.h").write_text("", encoding="utf-8")
        (missing_root / "packages/host/tools/bake_win_shaders.c").write_text(
            '#include "../native/update_delta.h"\n', encoding="utf-8"
        )
        errs = _check_shaders_bake_closure(missing_root, workflow)
        if not any("SHADERS_BAKE_ROOTS missing file: packages/host/tools/win_bake_pass1.cpp" in e for e in errs):
            errors.append(f"negative test (missing root) did not fail as expected: {errs}")

        extra_root = Path(tmp) / "extra_inc"
        (extra_root / "packages/host/tools").mkdir(parents=True)
        (extra_root / "packages/host/native").mkdir(parents=True)
        (extra_root / "packages/host/native/update_delta.h").write_text("", encoding="utf-8")
        (extra_root / "packages/host/tools/unregistered_extra.h").write_text("", encoding="utf-8")
        (extra_root / "packages/host/tools/bake_win_shaders.c").write_text(
            '#include "../native/update_delta.h"\n', encoding="utf-8"
        )
        (extra_root / "packages/host/tools/win_bake_pass1.cpp").write_text(
            '#include "unregistered_extra.h"\n#include "../remote/unregistered.h"\n', encoding="utf-8"
        )
        errs = _check_shaders_bake_closure(extra_root, workflow)
        for bad in ("packages/host/tools/unregistered_extra.h", "packages/host/remote/unregistered.h"):
            if not any(f"excluded file: {bad}" in e for e in errs):
                errors.append(f"negative test (relevant) missed {bad}: {errs}")
            if not any(f"hashFiles missing transitive include {bad}" in e for e in errs):
                errors.append(f"negative test (hashFiles) missed {bad}: {errs}")

        no_sparse_wf = workflow.replace("            packages/host/tools/win_bake_pass1.cpp\n", "")
        errs = _check_shaders_bake_closure(extra_root, no_sparse_wf)
        if not any("win-gate sparse-checkout missing shaders-bake input: packages/host/tools/win_bake_pass1.cpp" in e for e in errs):
            errors.append(f"negative test (sparse-checkout) did not fail as expected: {errs}")
    return errors


# Expected jobs for each path, including changes outside the cache keys.
CASES = {
    ("shaders-bake", "shaders", "host", "embed"): (
        WORKFLOW, "scripts/ci-win-relevant.py", "scripts/ci-win-vcvars.py", "scripts/ci-main-reuse.py",
        "packages/host/native/corner_sl.h", "packages/host/native/contained.h",
        "packages/host/native/update_delta.h",
    ),
    ("shaders", "host", "embed"): (
        "packages/host/pion.toml",
        "packages/host/native/win.h", "packages/host/native/win_display_capture_stream.cpp",
        "packages/host/native/win_capture_support.h",
        "packages/host/native/win_text.cpp", "packages/host/native/win_orient.h",
        "packages/host/native/first_window.h",
        "packages/host/native/embed_flags.h",
        "packages/host/native/gpu3d_exec.h",
        "packages/host/compat/moonbit.h", "packages/host/compat/pion_mb_compat.c",
        "packages/host/tests/win_import_fixture.h", "packages/host/tests/win_import_fixture.cpp",
        "packages/host/remote/iv_gpu.h", "packages/host/wire/iv_wire.h", "packages/host/wire/iv_wire.c",
        "packages/host/remote/iv_host.h", "packages/host/remote/iv_layout.h",
        "packages/host_remote/native/iv_remote.h", "packages/host_remote/native/remote_common.c",
        "packages/host_remote/native/remote_common.h", "packages/host/remote/iv_host.c",
        "packages/host_remote/native/remote_ops.c", "packages/host_remote/native/remote_ops.h",
        "packages/host_remote/native/remote_win.cpp",
    ),
    ("shaders-bake", "shaders", "embed"): (
        "packages/host/native/win_d3d_core.h",
        "Packages/Host/Native/WIN_SHADERS_BAKED.H",
    ),
    ("shaders", "embed"): (
        "packages/host/native/win_render.cpp", "packages/host/native/win_gpu3d_jobs.h",
        "packages/host/remote/iv_d3d11.cpp", "packages/host/remote/iv_g3d_late.h",
        "pion.lock", "packages/host/remote/fetch_gpu_native.sh",
    ),
    ("shaders-bake", "shaders", "host"): (
        "scripts/ci-win-build.ps1", "scripts/ci-win-run.ps1",
    ),
    ("host", "embed"): (
        "packages/host/tools/fetch-webview2.sh", "examples/embed_host/host_win.c",
        "packages/host/native/win_app.c", "packages/host/native/win_views.cpp",
        "packages/host/native/win_webview.cpp",
        "packages/host/native/win_a11y.cpp", "packages/host/native/win_player.h",
        "packages/host/native/win_files.h", "packages/host/native/win_tray_menu.h",
        "packages/host/native/win_mic.h", "packages/host/native/win_midi.h",
        "packages/host/native/win_update.h", "packages/host/native/film_none.c",
        "packages/host/native/web_audio_hook.h", "packages/host/native/web_host_bridge.h",
        "packages/host/native/webview2/sdk/WebView2.h",
        "packages/updater_sys/native/updater_sys.h",
        "packages/updater_sys/native/updater_sys.c",
        "packages/updater_sys/native/updater_sys_win.c",
        "packages/updater_sys/native/updater_sys_test.c",
    ),
    ("shaders-bake",): (
        "packages/host/tools/win_bake_pass1.cpp",
        "packages/host/tools/bake_win_shaders.c",
    ),
    ("shaders",): (
        "packages/host/tests/win_render_test.cpp", "packages/host/tests/WIN_VBUF_TEST.CPP",
        "packages/host/tests/win_v19_portable_hlsl.h", "packages/host/tests/win_display_capture_stream_test.h",
        "packages/host/tests/win_layer_import_test.h",
        "packages/host/tests/iv_d3d11_test.cpp",
        "packages/host/tests/iv_d3d11_e2e_test.cpp",
    ),
    ("host",): (
        "scripts/ci-win-live-launch.cs", "scripts/ci-win-pe-entry-check.ps1",
        "packages/host/tests/win_text_test.cpp",
        "packages/host/tests/win_capture_support_test.cpp",
        "packages/host/tests/win_idle_test.c", "packages/host/tests/win_clipboard_files_test.h",
        "packages/host/tests/fixtures/playcheck-hold.mp4", "packages/host/tests/first_window_test.c",
        "packages/host/tests/embed_flags_test.c", "packages/host/tests/wake_slots_test.c",
        "packages/host/tests/embed_prepare_test.c",
        "packages/film/native/film_bridge.c", "packages/film/native/film_bridge.h",
        "packages/film/tests/win_film_bridge_test.c",
        "packages/host_remote/tests/remote_common_test.c",
        "packages/host_remote/tests/remote_ops_test.c", "packages/host_remote/tests/iv_ax_test.c",
        "packages/host/tests/iv_win_text_remote_test.cpp",
        "packages/host_remote/tests/remote_win_test.cpp",
    ),
    ("embed",): (
        "pion.toml", "packages/ui/pion.toml", "packages/nav/pion.toml",
        "packages/ui/src/a11y.pion", "packages/ui/src/app.pion",
        "packages/updater_cli/src/main.pion", "packages/hostapi/src/host.pion",
        "packages/hostapi/native/wake_bridge.c", "examples/embed_host/guest/pion.toml",
        "examples/embed_host/guest/src/main.pion", "examples/embed_host/remote_pixels_win.cpp",
        "examples/backdrop_probe/pion.toml",
        "examples/backdrop_probe/src/main.pion", "scripts/ci-prune-caches.sh",
        "scripts/ci-win-updater.ps1",
        "scripts/ci-win-embed.cmd",
        "scripts/ci-trim-cas.py",
    ),
    (): (
        "README.md", "packages/host/native/README.md", "examples/embed_host/README.md",
        "packages/host/native/apple.h", "packages/host/native/apple_render.m",
        "packages/host/native/mac_app.m", "packages/host/native/ios_app.m",
        "packages/host/native/android_host.c", "packages/host/native/android/Foo.java",
        "packages/host/native/linux.h", "packages/host/native/linux_app.c",
        "packages/host/native/gles_render.h", "packages/host/tests/gles_render_test.c",
        "packages/host/native/audio_session_plan.h", "packages/host/native/avc.h",
        "packages/host/native/egl_age.h", "packages/host/native/frame_mail.h",
        "packages/host/native/gpu_tier.h",
        "packages/host/native/groups_test.c", "packages/host/native/layer_op_queue.h",
        "packages/host/native/present_settle.h", "packages/host/native/scroll_phase.h",
        "packages/host/tests/audio_session_test.c", "packages/host/tests/egl_age_test.c",
        "packages/host/tests/frame_late_test.c",
        "packages/host/tests/gpu3d_exec_test.c", "packages/host/tests/gpu3d_tex_lifetime_test.m",
        "packages/host/tests/gpu_tier_test.c", "packages/host/tests/layer_op_queue_test.c",
        "packages/host/tests/present_settle_test.c", "packages/host/tests/scroll_phase_test.c",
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
        "packages/host_remote/native/remote.m", "packages/host_remote/tests/check.sh",
        "packages/host/remote/iv_mac.m", "packages/host/remote/iv_metal.m", "packages/host/remote/iv_host_test.m",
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

    includes_checked = False
    native_dir = repo_root / "packages/host/native"
    if native_dir.is_dir():
        includes_checked = True
        win_roots = [
            p.relative_to(repo_root).as_posix()
            for p in sorted(native_dir.glob("win_*"))
            if p.is_file() and p.suffix in (".c", ".cpp", ".h")
        ]
        tests_dir = repo_root / "packages/host/tests"
        if tests_dir.is_dir():
            win_roots.extend(
                p.relative_to(repo_root).as_posix()
                for p in sorted(tests_dir.glob("win_*"))
                if p.is_file() and p.suffix in (".c", ".cpp", ".h")
            )
        for extra in (
            "examples/embed_host/host_win.c",
            "examples/embed_host/remote_pixels_win.cpp",
            "packages/film/tests/win_film_bridge_test.c",
            "packages/host/tests/first_window_test.c",
            "packages/host/tests/bands_test.c",
            "packages/host/tests/raw_premul_test.c",
            "packages/host/tests/mic_dsp_test.c",
            "packages/host/tests/midi_buf_test.c",
            "packages/host/tests/hotkey_and_single_instance_test.c",
            "packages/host/tests/window_place_test.c",
            "packages/host/tests/locale_parse_test.c",
            "packages/host/tests/embed_flags_test.c",
            "packages/host/tests/wake_slots_test.c",
            "packages/host/tests/embed_prepare_test.c",
            "packages/host_remote/tests/remote_common_test.c",
            "packages/host_remote/native/remote_ops.c",
            "packages/host_remote/tests/remote_ops_test.c",
            "packages/host_remote/native/iv_ax.c",
            "packages/host_remote/tests/iv_ax_test.c",
            "packages/host/tests/iv_win_text_remote_test.cpp",
            "packages/host_remote/native/remote_win.cpp",
            "packages/host_remote/tests/remote_win_test.cpp",
            "packages/host/remote/iv_host.c",
            "packages/host/wire/iv_wire.c",
        ):
            if (repo_root / extra).is_file():
                win_roots.append(extra)
        for dep in sorted(_transitive_includes(repo_root, win_roots)):
            if any(fnmatch.fnmatchcase(dep.lower(), pat) for pat in OTHER_PLATFORM):
                errors.append(f"Windows target transitively includes OTHER_PLATFORM file: {dep}")
        for dep in sorted(_transitive_includes(repo_root, list(SHADERS_ROOTS))):
            # (iv_remote.h includes iv_mac.h under __APPLE__ alone: never compiled on Windows)
            if dep == "packages/host/remote/iv_mac.h":
                continue
            if not relevant("shaders", dep):
                errors.append(f"shaders target transitively includes excluded file: {dep}")

    workflow = (repo_root / WORKFLOW).read_text(encoding="utf-8")
    errors.extend(_check_shaders_bake_closure(repo_root, workflow))
    errors.extend(_self_test_bake_closure_negatives(workflow))
    sparse_entries = _workflow_sparse_entries(workflow)
    if sparse_entries is None:
        errors.append("win-gate: missing sparse-checkout list")
    else:
        for root in EMBED_ROOTS:
            manifest = f"{root}/pion.toml"
            if not _sparse_covers(sparse_entries, manifest):
                errors.append(f"win-gate sparse-checkout missing EMBED_ROOTS manifest: {manifest}")
        for bake_root in SHADERS_BAKE_ROOTS:
            if not _sparse_covers(sparse_entries, bake_root):
                errors.append(f"win-gate sparse-checkout missing SHADERS_BAKE_ROOTS file: {bake_root}")
    for job, name, rel_job in (
        ("shaders-bake", "win-shaders-bake", "shaders-bake"),
        ("shaders", "win-shaders", "shaders"),
        ("host", "win-host-tests", "host"),
        ("embed", "win-embed-smoke", "embed"),
    ):
        guard = f"  {name}:\n    needs: win-gate\n    if: needs.win-gate.outputs.{job} == 'true'\n"
        reused = f"steps.pr-reuse.outputs.{name.replace('-', '_')}"  # scripts/ci-pr-reuse.py's answer, if it gave one
        if guard not in workflow or f"      {job}: ${{{{ {reused} || steps.decide.outputs.{job} }}}}\n" not in workflow:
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
                if not pattern.startswith("!") and not relevant(rel_job, pattern.replace("*", "x")):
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
        parts = []
        if closure_checked:
            parts.append(f"{len(EMBED_PION_PACKAGES)}-package embed closure")
        else:
            parts.append("sparse checkout: skipped manifest closure check")
        if includes_checked:
            parts.append("native #include reverse check")
        else:
            parts.append("sparse checkout: skipped #include reverse check")
        parts.append("bake closure fail-closed + 3 synthetic negative cases")
        suffix = " (" + "; ".join(parts) + ")"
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
