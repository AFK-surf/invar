#!/usr/bin/env python3
"""Cache MSVC vcvars64 environment diff across Windows CI runs (stdlib only).

Subcommands:
  key       Compute exact VS/SDK cache key and write vcvars_key=... to GITHUB_OUTPUT.
  apply     Validate cached env.json and write GITHUB_ENV + LIFO-reversed GITHUB_PATH.
  snapshot  Save pre-msvc-dev-cmd environment and PATH outside the cache directory.
  capture   Diff current environment and PATH against snapshot and write env.json.
  --self-test  Run offline unit tests covering key, snapshot/capture, apply, and fail-open guards.

Every subcommand fails open (logs and exits 0) so callers fall back to ilammy/msvc-dev-cmd.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

KEY_PREFIX = "invar-win-vcvars-v1-"
SCHEMA_VERSION = 1
KEY_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
REQUIRED_VARS = ("VCToolsVersion", "VCToolsInstallDir", "WindowsSDKVersion", "INCLUDE", "LIB")
REQUIRED_TOOLS = ("cl.exe", "link.exe", "dumpbin.exe")
SKIP_EXACT = frozenset(k.upper() for k in (
    "Path", "PSModulePath", "CI", "PWD", "OLDPWD", "_", "PROMPT",
    "INVOCATION_ID", "JOB_START_EPOCH", "TMP", "TEMP", "TMPDIR", "ENV_FP", "PION_SHA",
))
SKIP_PREFIXES = ("GITHUB_", "RUNNER_", "STATE_", "ACTIONS_", "INPUT_", "WT_", "__VSCMD_PREINIT_")


def _has_ctl(value):
    return "\r" in value or "\n" in value or "\x00" in value


def _env_get_ci(env, name, default=""):
    target = name.upper()
    for k, v in env.items():
        if k.upper() == target:
            return v
    return default


def _env_map_ci(env):
    return {k.upper(): v for k, v in env.items()}


def _is_skipped_key(key):
    up = key.upper()
    return up in SKIP_EXACT or up.startswith(SKIP_PREFIXES)


def _append_utf8_no_bom(path, text):
    if not path:
        return
    with open(path, "ab") as f:
        f.write(text.encode("utf-8"))


def _write_output(name, value):
    _append_utf8_no_bom(os.environ.get("GITHUB_OUTPUT", ""), f"{name}={value}\n")


def _default_cache_dir():
    return Path(os.environ.get("RUNNER_TEMP", tempfile.gettempdir())) / "vcvars-env"


def _default_snap_path():
    return Path(os.environ.get("RUNNER_TEMP", tempfile.gettempdir())) / "vcvars-before.json"


def _norm_dir(entry):
    stripped = entry.strip().rstrip("\\/")
    return stripped.lower() if os.name == "nt" else stripped


def _norm_prefix_path(entry):
    s = entry.strip().replace("\\", "/").rstrip("/")
    return s.lower() if os.name == "nt" else s


def _is_under_vs_path(vc_tools_dir, vs_path):
    vc_norm = _norm_prefix_path(vc_tools_dir)
    vs_norm = _norm_prefix_path(vs_path)
    if not vc_norm or not vs_norm:
        return False
    return vc_norm == vs_norm or vc_norm.startswith(vs_norm + "/")


def _dedup_norms(items):
    out = []
    seen = set()
    for norm in items:
        if norm and norm not in seen:
            seen.add(norm)
            out.append(norm)
    return out


def _has_required_tools(paths):
    for tool in REQUIRED_TOOLS:
        if not any((Path(d) / tool).is_file() for d in paths):
            return tool
    return ""


def compute_key(env=None, run_vswhere=None):
    if env is None:
        env = os.environ
    os_name = _env_get_ci(env, "ImageOS") or "windows"
    ver = _env_get_ci(env, "ImageVersion") or "unknown"
    fp = re.sub(r"[^A-Za-z0-9._-]", "-", f"{os_name}-{ver}")
    pf86 = _env_get_ci(env, "ProgramFiles(x86)")
    if not pf86:
        raise ValueError("missing ProgramFiles(x86)")
    if run_vswhere is None:
        vswhere = Path(pf86) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
        if not vswhere.is_file():
            raise FileNotFoundError(f"missing {vswhere}")

        def run_vswhere():
            proc = subprocess.run(
                [
                    str(vswhere),
                    "-latest",
                    "-products", "*",
                    "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                    "-format", "json",
                    "-utf8",
                ],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=15,
                check=False,
            )
            if proc.returncode != 0:
                raise RuntimeError(f"vswhere exited {proc.returncode}")
            return proc.stdout

    vs_data = json.loads(run_vswhere())
    if not isinstance(vs_data, list) or not vs_data or not isinstance(vs_data[0], dict):
        raise ValueError("vswhere returned no VC x86/x64 installation")
    vs_path = str(vs_data[0].get("installationPath") or "").strip()
    vs_ver = str(vs_data[0].get("installationVersion") or "").strip()
    if not vs_path or not vs_ver:
        raise ValueError("vswhere missing installationPath or installationVersion")
    vc_default_file = Path(vs_path) / "VC" / "Auxiliary" / "Build" / "Microsoft.VCToolsVersion.default.txt"
    vc_default = vc_default_file.read_text(encoding="utf-8-sig").strip() if vc_default_file.is_file() else "missing"
    kits_inc_dir = Path(pf86) / "Windows Kits" / "10" / "Include"
    if kits_inc_dir.is_dir():
        kits_inc = ",".join(sorted(p.name for p in kits_inc_dir.iterdir() if p.is_dir()))
    else:
        kits_inc = "missing"
    raw = f"{os_name}|{ver}|{vs_path}|{vs_ver}|{vc_default}|{kits_inc}|x64"
    digest = hashlib.sha256(raw.encode("utf-8")).hexdigest()
    key = f"{KEY_PREFIX}{fp}-{digest}"
    if len(key) > 512:
        raise ValueError(f"cache key too long: {len(key)}")
    return key, raw, vs_path


def take_snapshot(snap_path, env=None, path_sep=os.pathsep):
    if env is None:
        env = os.environ
    env_out = {
        k: v for k, v in env.items()
        if isinstance(k, str) and isinstance(v, str) and KEY_RE.match(k)
    }
    raw_path = _env_get_ci(env, "PATH", "")
    paths = [p.strip() for p in raw_path.split(path_sep) if p.strip()]
    snap_path = Path(snap_path)
    snap_path.parent.mkdir(parents=True, exist_ok=True)
    snap_path.write_text(json.dumps({"env": env_out, "paths": paths}), encoding="utf-8")


def capture_diff(snap_path, cache_dir, env=None, path_sep=os.pathsep, expected_vs_path=None):
    if env is None:
        env = os.environ
    snap_path = Path(snap_path)
    try:
        if not snap_path.is_file():
            raise FileNotFoundError(f"missing {snap_path}")
        before = json.loads(snap_path.read_text(encoding="utf-8"))
        if not isinstance(before, dict) or not isinstance(before.get("env"), dict) or not isinstance(before.get("paths"), list):
            raise ValueError("malformed snapshot")
        before_env = _env_map_ci({str(k): str(v) for k, v in before["env"].items()})
        before_existing_norms = []
        before_seen = set()
        for raw_p in before["paths"]:
            p = str(raw_p).strip()
            if not p or _has_ctl(p):
                continue
            norm = _norm_dir(p)
            if not norm or norm in before_seen:
                continue
            before_seen.add(norm)
            if Path(p).is_dir():
                before_existing_norms.append(norm)
        diff_env = {}
        for k in sorted(env.keys()):
            v = env[k]
            if not isinstance(k, str) or not isinstance(v, str):
                continue
            if not KEY_RE.match(k) or _is_skipped_key(k) or _has_ctl(v):
                continue
            up = k.upper()
            if up not in before_env or before_env[up] != v:
                diff_env[k] = v
        after_unique = []
        after_seen = set()
        for raw in _env_get_ci(env, "PATH", "").split(path_sep):
            d = raw.strip()
            if not d:
                continue
            if _has_ctl(d):
                raise ValueError("control char in PATH")
            norm = _norm_dir(d)
            if not norm or norm in after_seen:
                continue
            after_seen.add(norm)
            if Path(d).is_dir():
                after_unique.append((norm, d))
        after_norms = [norm for norm, _ in after_unique]
        split = None
        for k in range(len(after_norms) + 1):
            prefix_set = set(after_norms[:k])
            if after_norms[k:] == [n for n in before_existing_norms if n not in prefix_set]:
                split = k
                break
        if split is None:
            raise ValueError("cannot preserve PATH order via prepend prefix")
        new_paths = [d for _, d in after_unique[:split]]
        replay_norms = _dedup_norms([_norm_dir(d) for d in new_paths] + before_existing_norms)
        if replay_norms != after_norms:
            raise ValueError("PATH order mismatch after replay")
        diff_ci = _env_map_ci(diff_env)
        for req in REQUIRED_VARS:
            if not str(diff_ci.get(req.upper(), "")).strip():
                raise ValueError(f"missing {req} in diff")
        if diff_ci.get("VSCMD_ARG_TGT_ARCH") != "x64":
            raise ValueError(f"unexpected arch: {diff_ci.get('VSCMD_ARG_TGT_ARCH')}")
        if not expected_vs_path or not _is_under_vs_path(diff_ci["VCTOOLSINSTALLDIR"], expected_vs_path):
            raise ValueError(f"VCToolsInstallDir {diff_ci['VCTOOLSINSTALLDIR']!r} not under VS path {expected_vs_path!r}")
        missing_tool = _has_required_tools(new_paths)
        if missing_tool:
            raise ValueError(f"missing {missing_tool} in captured vcvars paths")
        out_dir = Path(cache_dir)
        out_dir.mkdir(parents=True, exist_ok=True)
        payload = {"version": SCHEMA_VERSION, "env": diff_env, "paths": new_paths}
        (out_dir / "env.json").write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        return len(diff_env), len(new_paths), diff_ci["VCTOOLSVERSION"], diff_ci["WINDOWSSDKVERSION"]
    finally:
        try:
            snap_path.unlink(missing_ok=True)
        except OSError:
            pass


def apply_cache(cache_dir, github_env_path, github_path_path):
    env_file = Path(cache_dir) / "env.json"
    if not env_file.is_file():
        raise FileNotFoundError(f"missing {env_file}")
    data = json.loads(env_file.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise ValueError("env.json is not an object")
    if type(data.get("version")) is not int or data["version"] != SCHEMA_VERSION:
        raise ValueError(f"unsupported schema version: {data.get('version')!r}")
    env_map = data.get("env")
    paths = data.get("paths")
    if not isinstance(env_map, dict) or not isinstance(paths, list) or not paths:
        raise ValueError("empty env or paths")
    env_ci = {}
    env_lines = []
    for k, v in env_map.items():
        if not isinstance(k, str) or not isinstance(v, str):
            raise ValueError(f"non-string env entry: {k!r}")
        if not KEY_RE.match(k):
            raise ValueError(f"invalid env key: {k}")
        if _is_skipped_key(k):
            raise ValueError(f"disallowed env key: {k}")
        if _has_ctl(v):
            raise ValueError(f"control char in env value for {k}")
        env_ci[k.upper()] = v
        env_lines.append(f"{k}={v}")
    for req in REQUIRED_VARS:
        if not str(env_ci.get(req.upper(), "")).strip():
            raise ValueError(f"missing {req}")
    if env_ci.get("VSCMD_ARG_TGT_ARCH") != "x64":
        raise ValueError(f"unexpected arch: {env_ci.get('VSCMD_ARG_TGT_ARCH')}")
    clean_paths = []
    for p in paths:
        if not isinstance(p, str):
            raise ValueError("non-string path entry")
        d = p.strip()
        if not d or _has_ctl(d):
            raise ValueError("invalid path entry")
        if not Path(d).is_dir():
            raise ValueError(f"missing cached dir: {d}")
        clean_paths.append(d)
    missing_tool = _has_required_tools(clean_paths)
    if missing_tool:
        raise ValueError(f"missing {missing_tool} in cached vcvars paths")
    if not github_env_path or not github_path_path:
        raise ValueError("missing GITHUB_ENV or GITHUB_PATH")
    _append_utf8_no_bom(github_env_path, "".join(f"{line}\n" for line in env_lines))
    # GITHUB_PATH prepends each line sequentially (LIFO), so reverse to preserve vcvarsall priority.
    _append_utf8_no_bom(github_path_path, "".join(f"{d}\n" for d in reversed(clean_paths)))
    return len(env_lines), len(clean_paths), env_ci["VCTOOLSVERSION"], env_ci["WINDOWSSDKVERSION"]


def self_test():
    checks = 0
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        pf86 = root / "pf86"
        vs_path = pf86 / "VS"
        vc_def = vs_path / "VC" / "Auxiliary" / "Build" / "Microsoft.VCToolsVersion.default.txt"
        vc_def.parent.mkdir(parents=True)
        vc_def.write_text("14.44.35207\n", encoding="utf-8")
        (pf86 / "Windows Kits" / "10" / "Include" / "10.0.26100.0").mkdir(parents=True)
        (pf86 / "Windows Kits" / "10" / "Include" / "10.0.22621.0").mkdir(parents=True)

        fake_env = {
            "ImageOS": "win25",
            "ImageVersion": "vs2026-20261213.340.1",
            "ProgramFiles(x86)": str(pf86),
        }
        key1, raw1, vs1 = compute_key(
            fake_env,
            lambda: json.dumps([{"installationPath": str(vs_path), "installationVersion": "17.14.0"}]),
        )
        assert re.fullmatch(r"invar-win-vcvars-v1-win[0-9]+-vs[0-9]+-[0-9]{8}\.[0-9]+\.[0-9]+-[0-9a-f]{64}", key1), key1
        assert "10.0.22621.0,10.0.26100.0" in raw1, raw1
        assert "14.44.35207" in raw1, raw1
        assert vs1 == str(vs_path), vs1
        checks += 1

        # Different image version produces a different key.
        fake_env2 = dict(fake_env, ImageVersion="vs2026-20261214.341.0")
        key2, _, _ = compute_key(
            fake_env2,
            lambda: json.dumps([{"installationPath": str(vs_path), "installationVersion": "17.14.0"}]),
        )
        assert key2 != key1
        checks += 1

        # vswhere failure raises (CLI catches and writes empty vcvars_key).
        for bad in (lambda: (_ for _ in ()).throw(RuntimeError("boom")), lambda: "[]", lambda: "not-json"):
            try:
                compute_key(fake_env, bad)
            except Exception:
                checks += 1
            else:
                raise AssertionError("expected compute_key failure")

        # Prepare fake toolchain dirs for snapshot -> capture -> apply.
        pre = root / "pre"
        b1 = root / "bin1"
        b2 = root / "bin2"
        b3 = root / "bin3"
        for d in (pre, b1, b2, b3):
            d.mkdir()
        (b1 / "cl.exe").write_bytes(b"")
        (b1 / "link.exe").write_bytes(b"")
        (b2 / "dumpbin.exe").write_bytes(b"")

        snap = root / "vcvars-before.json"
        cache_dir = root / "vcvars-env"
        before_env = {
            "PATH": str(pre),
            "KEEP": "same",
            "CHANGE": "old",
            "TMP": "/tmp/a",
            "GITHUB_TOKEN": "secret",
            "PSModulePath": "old_ps",
        }
        take_snapshot(snap, before_env, path_sep=";")
        assert snap.is_file()
        checks += 1

        after_env = {
            "PATH": ";".join([str(b1), f"{b2}/", str(b1), str(b3), f"{pre}/", str(root / "missing")]),
            "KEEP": "same",
            "CHANGE": "new",
            "TMP": "/tmp/b",
            "TEMP": "/tmp/c",
            "GITHUB_TOKEN": "changed",
            "GITHUB_ENV": "/gh/env",
            "RUNNER_TEMP": "/gh/tmp",
            "STATE_FOO": "1",
            "ACTIONS_BAR": "1",
            "INPUT_BAZ": "1",
            "WT_SESSION": "1",
            "__VSCMD_PREINIT_PATH": "old",
            "JOB_START_EPOCH": "999",
            "ENV_FP": "fp",
            "PION_SHA": "abc",
            "CI": "true",
            "PWD": "/work",
            "OLDPWD": "/",
            "_": "py",
            "PROMPT": "$P$G",
            "INVOCATION_ID": "123",
            "PSModulePath": "new_ps",
            "BAD_NL": "line1\nline2",
            "BAD-NAME": "x",
            "VCTOOLSVERSION": "14.44.35207",
            "VCToolsInstallDir": str(vs_path),
            "WINDOWSSDKVERSION": "10.0.26100.0\\",
            "INCLUDE": r"C:\inc",
            "LIB": r"C:\lib",
            "VSCMD_ARG_TGT_ARCH": "x64",
        }
        n_vars, n_paths, vc_v, sdk_v = capture_diff(
            snap, cache_dir, after_env, path_sep=";", expected_vs_path=str(vs_path)
        )
        assert not snap.exists(), "snapshot must be removed after capture"
        assert (n_vars, n_paths, vc_v, sdk_v) == (7, 3, "14.44.35207", "10.0.26100.0\\"), (n_vars, n_paths)
        raw_json = (cache_dir / "env.json").read_bytes()
        assert not raw_json.startswith(b"\xef\xbb\xbf")
        saved = json.loads(raw_json.decode("utf-8"))
        assert saved["env"]["CHANGE"] == "new"
        assert "KEEP" not in saved["env"] and "GITHUB_TOKEN" not in saved["env"] and "BAD_NL" not in saved["env"]
        assert saved["paths"] == [str(b1), f"{b2}/", str(b3)], saved["paths"]
        checks += 1

        # Promoted PATH entry (A;SDK -> VC;SDK;A) must be retained so replay preserves SDK ahead of A.
        dir_a = root / "dirA"
        dir_sdk = root / "dirSDK"
        dir_a.mkdir()
        dir_sdk.mkdir()
        promo_before = {"PATH": f"{dir_a};{dir_sdk}"}
        promo_after = dict(
            after_env,
            PATH=f"{b1};{b2};{dir_sdk};{dir_a}",
        )
        promo_dir = root / "promo-env"
        take_snapshot(snap, promo_before, path_sep=";")
        capture_diff(snap, promo_dir, promo_after, path_sep=";", expected_vs_path=str(vs_path))
        promo_saved = json.loads((promo_dir / "env.json").read_text(encoding="utf-8"))
        assert promo_saved["paths"] == [str(b1), str(b2), str(dir_sdk)], promo_saved["paths"]
        replayed = _dedup_norms(
            [_norm_dir(p) for p in promo_saved["paths"]] + [_norm_dir(str(dir_a)), _norm_dir(str(dir_sdk))]
        )
        assert replayed == [_norm_dir(str(b1)), _norm_dir(str(b2)), _norm_dir(str(dir_sdk)), _norm_dir(str(dir_a))]
        checks += 1

        # Dropped existing PATH directory cannot be faithfully replayed via prepend -> refuse to cache.
        take_snapshot(snap, {"PATH": f"{dir_a};{dir_sdk}"}, path_sep=";")
        try:
            capture_diff(snap, root / "drop-env", dict(after_env, PATH=f"{b1};{b2};{dir_a}"), path_sep=";", expected_vs_path=str(vs_path))
        except ValueError:
            assert not snap.exists()
            checks += 1
        else:
            raise AssertionError("dropped existing PATH dir was not rejected")

        # VCToolsInstallDir outside vswhere installationPath (including sibling prefix trap) -> refuse to cache.
        take_snapshot(snap, before_env, path_sep=";")
        try:
            capture_diff(
                snap,
                root / "bad-vs-env",
                dict(after_env, VCToolsInstallDir=str(vs_path) + "_other\\VC\\Tools"),
                path_sep=";",
                expected_vs_path=str(vs_path),
            )
        except ValueError:
            assert not snap.exists()
            checks += 1
        else:
            raise AssertionError("mismatched VCToolsInstallDir was not rejected")

        # Apply happy path: LIFO-reversed GITHUB_PATH and UTF-8 no-BOM GITHUB_ENV.
        gh_env = root / "gh_env"
        gh_path = root / "gh_path"
        an_vars, an_paths, _, _ = apply_cache(cache_dir, str(gh_env), str(gh_path))
        assert (an_vars, an_paths) == (7, 3)
        env_bytes = gh_env.read_bytes()
        path_bytes = gh_path.read_bytes()
        assert not env_bytes.startswith(b"\xef\xbb\xbf") and not path_bytes.startswith(b"\xef\xbb\xbf")
        assert b"\r" not in env_bytes and b"\r" not in path_bytes
        assert "CHANGE=new" in env_bytes.decode("utf-8").splitlines()
        assert path_bytes.decode("utf-8").splitlines() == [str(b3), f"{b2}/", str(b1)]
        checks += 1

        # Reject invalid/tampered env.json without touching GITHUB_ENV / GITHUB_PATH.
        def make_bad(mutator):
            bad_dir = root / "bad"
            bad_dir.mkdir(exist_ok=True)
            obj = json.loads((cache_dir / "env.json").read_text(encoding="utf-8"))
            obj = mutator(obj)
            (bad_dir / "env.json").write_text(json.dumps(obj), encoding="utf-8")
            return bad_dir

        bad_cases = [
            lambda o: dict(o, version=2),
            lambda o: dict(o, version=True),
            lambda o: dict(o, paths=[]),
            lambda o: dict(o, env={k: v for k, v in o["env"].items() if k.upper() != "INCLUDE"}),
            lambda o: dict(o, env=dict(o["env"], VSCMD_ARG_TGT_ARCH="x86")),
            lambda o: dict(o, env=dict(o["env"], **{"BAD-KEY": "1"})),
            lambda o: dict(o, env=dict(o["env"], GITHUB_TOKEN="evil")),
            lambda o: dict(o, env=dict(o["env"], PATH="evil")),
            lambda o: dict(o, env=dict(o["env"], CHANGE="a\nb")),
            lambda o: dict(o, env=dict(o["env"], CHANGE="a\rb")),
            lambda o: dict(o, env=dict(o["env"], CHANGE="a\x00b")),
            lambda o: dict(o, paths=[str(b1), str(root / "gone")]),
            lambda o: dict(o, paths=[f"{b1}\n{b2}"]),
            lambda o: dict(o, paths=[str(b2)]),  # missing cl.exe/link.exe
        ]
        for idx, mut in enumerate(bad_cases):
            bdir = make_bad(mut)
            ge = root / f"ge_{idx}"
            gp = root / f"gp_{idx}"
            try:
                apply_cache(bdir, str(ge), str(gp))
            except ValueError:
                assert not ge.exists() and not gp.exists()
                checks += 1
            else:
                raise AssertionError(f"bad case {idx} was not rejected")

        # Missing snapshot / missing env.json fail cleanly; capture still removes snapshot on error.
        take_snapshot(snap, before_env, path_sep=";")
        try:
            capture_diff(snap, root / "bad_out", {"PATH": str(pre)}, path_sep=";", expected_vs_path=str(vs_path))
        except ValueError:
            assert not snap.exists()
            checks += 1
        else:
            raise AssertionError("incomplete capture was not rejected")

        try:
            apply_cache(root / "nonexistent", str(root / "ge_none"), str(root / "gp_none"))
        except FileNotFoundError:
            checks += 1
        else:
            raise AssertionError("missing env.json was not rejected")

        # CLI key fail-open writes empty vcvars_key and vs_path and exits 0.
        gh_out = root / "gh_out"
        old_env = os.environ.copy()
        try:
            os.environ["GITHUB_OUTPUT"] = str(gh_out)
            os.environ["ProgramFiles(x86)"] = str(root / "no-pf86")
            rc = main(["key"])
            assert rc == 0
            assert gh_out.read_bytes() == b"vcvars_key=\nvs_path=\n"
            checks += 1
        finally:
            os.environ.clear()
            os.environ.update(old_env)

    print(f"OK: ci-win-vcvars.py self-test ({checks} checks)")
    return 0


def main(argv):
    if argv == ["--self-test"]:
        return self_test()
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("key")
    p_apply = sub.add_parser("apply")
    p_apply.add_argument("--cache-dir", default=str(_default_cache_dir()))
    p_snap = sub.add_parser("snapshot")
    p_snap.add_argument("--snap", default=str(_default_snap_path()))
    p_cap = sub.add_parser("capture")
    p_cap.add_argument("--snap", default=str(_default_snap_path()))
    p_cap.add_argument("--cache-dir", default=str(_default_cache_dir()))
    p_cap.add_argument("--vs-path", default=os.environ.get("VCVARS_VS_PATH", ""))
    args = parser.parse_args(argv)

    if args.cmd == "key":
        key = ""
        vs_path = ""
        try:
            key, raw, vs_path = compute_key()
            if _has_ctl(key) or _has_ctl(vs_path):
                raise ValueError("control char in key or vs_path")
            print(f"vcvars fingerprint: {raw} -> {key}")
        except Exception as exc:
            key = ""
            vs_path = ""
            print(f"vcvars cache key disabled (fallback to msvc-dev-cmd): {exc}")
        _write_output("vcvars_key", key)
        _write_output("vs_path", vs_path)
        return 0
    if args.cmd == "apply":
        ok = "false"
        try:
            n_vars, n_paths, vc_v, sdk_v = apply_cache(
                args.cache_dir, os.environ.get("GITHUB_ENV", ""), os.environ.get("GITHUB_PATH", "")
            )
            print(f"Applied vcvars cache: {n_vars} vars, {n_paths} paths (VCTools={vc_v}, SDK={sdk_v})")
            ok = "true"
        except Exception as exc:
            print(f"vcvars cache rejected (fallback to msvc-dev-cmd): {exc}")
        _write_output("ok", ok)
        return 0
    if args.cmd == "snapshot":
        try:
            take_snapshot(args.snap)
        except Exception as exc:
            print(f"vcvars env snapshot skipped: {exc}")
        return 0
    if args.cmd == "capture":
        ok = "false"
        try:
            n_vars, n_paths, vc_v, sdk_v = capture_diff(
                args.snap, args.cache_dir, expected_vs_path=args.vs_path
            )
            print(f"Captured vcvars cache: {n_vars} vars, {n_paths} paths (VCTools={vc_v}, SDK={sdk_v})")
            ok = "true"
        except Exception as exc:
            print(f"vcvars cache capture skipped: {exc}")
        _write_output("ok", ok)
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
