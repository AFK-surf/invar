#!/usr/bin/env python3
"""Unit and end-to-end tests for generalized `invar shot` + `film::preview`."""

import concurrent.futures
import contextlib
import importlib.machinery
import importlib.util
import io
import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
INVAR_ROOT = os.path.dirname(SCRIPT_DIR)
INVAR_CLI = os.path.join(SCRIPT_DIR, "invar")
# How the tests start it: test-invar-cli.sh hands them a wrapper that runs it from bytecode it keeps.
INVAR_RUN = os.environ.get("INVAR_RUN") or INVAR_CLI


def _load_invar_module():
    loader = importlib.machinery.SourceFileLoader("invar_cli_mod", INVAR_RUN)
    spec = importlib.util.spec_from_loader(loader.name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


INVAR_MOD = _load_invar_module()


UNIT_ONLY = False


def _run_shot_inprocess(argv):
    out_buf = io.StringIO()
    err_buf = io.StringIO()
    with contextlib.redirect_stdout(out_buf), contextlib.redirect_stderr(err_buf):
        rc = INVAR_MOD.main(["shot", *argv])
    return subprocess.CompletedProcess(
        args=["shot", *argv],
        returncode=0 if rc is None else int(rc),
        stdout=out_buf.getvalue(),
        stderr=err_buf.getvalue(),
    )


def _write_external_manifest(pkg_dir, manifest):
    with open(os.path.join(pkg_dir, "pion.toml"), "w", encoding="utf-8") as f:
        f.write(manifest)
    lock = os.path.join(INVAR_ROOT, "pion.lock")
    if os.path.isfile(lock):
        shutil.copy2(lock, pkg_dir)


@contextlib.contextmanager
def _preview_work_dir():
    raw = os.environ.get("INVAR_CLI_TEST_TMP_DIR", "").strip()
    if not raw:
        with tempfile.TemporaryDirectory(prefix="invar_ext_preview_app_") as td:
            yield td
        return
    cand = os.path.realpath(os.path.abspath(raw))
    home = os.path.realpath(os.path.expanduser("~")) if os.environ.get("HOME") else ""
    cwd = os.path.realpath(os.getcwd())
    root_real = os.path.realpath(INVAR_ROOT)

    def _is_same_or_ancestor(a, b):
        if not a or not b:
            return False
        try:
            return os.path.commonpath([a, b]) == a
        except ValueError:
            return False

    if (
        cand == os.path.sep
        or raw in (".", "..")
        or _is_same_or_ancestor(cand, home)
        or _is_same_or_ancestor(cand, root_real)
        or _is_same_or_ancestor(cand, cwd)
        or _is_same_or_ancestor(root_real, cand)
    ):
        raise RuntimeError(f"FAIL: unsafe INVAR_CLI_TEST_TMP_DIR={raw} (resolved={cand})")

    td = os.path.join(cand, "shot_preview")
    shutil.rmtree(td, ignore_errors=True)
    os.makedirs(td, exist_ok=True)
    try:
        yield td
    finally:
        shutil.rmtree(td, ignore_errors=True)


def _make_solid_png(path, w, h, rgba_pixel):
    buf = bytearray(rgba_pixel * (w * h))
    INVAR_MOD.encode_png_rgba(path, w, h, buf)


class TestInvarShotPreviewUnit(unittest.TestCase):
    def test_external_manifest_copies_workspace_lock(self):
        with tempfile.TemporaryDirectory() as pkg_dir:
            manifest = '[package]\nname = "preview"\n'
            _write_external_manifest(pkg_dir, manifest)
            with open(os.path.join(pkg_dir, "pion.toml"), encoding="utf-8") as f:
                self.assertEqual(f.read(), manifest)
            with open(os.path.join(INVAR_ROOT, "pion.lock"), "rb") as source:
                with open(os.path.join(pkg_dir, "pion.lock"), "rb") as copied:
                    self.assertEqual(copied.read(), source.read())

    def test_detect_shot_backend(self):
        with mock.patch.object(INVAR_MOD.platform, "system", return_value="Darwin"):
            self.assertEqual(INVAR_MOD._detect_shot_backend({}), "metal")
        with mock.patch.object(INVAR_MOD.platform, "system", return_value="Linux"):
            self.assertEqual(INVAR_MOD._detect_shot_backend({}), "gles-llvmpipe")
            self.assertEqual(INVAR_MOD._detect_shot_backend({"LIBGL_ALWAYS_SOFTWARE": "1"}), "gles-llvmpipe")
            self.assertEqual(INVAR_MOD._detect_shot_backend({"GALLIUM_DRIVER": "llvmpipe"}), "gles-llvmpipe")
            self.assertEqual(INVAR_MOD._detect_shot_backend({"DISPLAY": ":0"}), "gles-egl")

    def test_parse_preview_output(self):
        sample = "\n".join([
            "some diagnostic line",
            'INVAR_PREVIEW_JSON:{"name":"demo","w":320,"h":200,"scale":2,"theme":"light","ok":true,"faults":[],"fault_boxes":[]}',
            "INVAR_PREVIEW_JSON:{not-valid-json",
            "INVAR_PREVIEW_ERROR:invalid INVAR_SHOT_THEMES",
        ])
        vps, errs = INVAR_MOD._parse_preview_output(sample)
        self.assertEqual(len(vps), 1)
        self.assertEqual(vps[0]["name"], "demo")
        self.assertEqual(len(errs), 2)
        self.assertIn("malformed", errs[0])
        self.assertIn("INVAR_SHOT_THEMES", errs[1])

        # P2-3: Unicode line separators (U+2028 / U+2029 / U+0085) inside JSON strings must not split protocol lines
        u_line = 'INVAR_PREVIEW_JSON:{"name":"sep","w":100,"h":80,"scale":1,"theme":"light","ok":true,"faults":["中文\u2028分段\u2029继续\u0085完成"],"fault_boxes":[]}'
        u_vps, u_errs = INVAR_MOD._parse_preview_output(u_line)
        self.assertEqual(u_errs, [])
        self.assertEqual(len(u_vps), 1)
        self.assertEqual(u_vps[0]["faults"], ["中文\u2028分段\u2029继续\u0085完成"])

    def test_sheet_and_strip_and_fault_box_overlay(self):
        with tempfile.TemporaryDirectory(prefix="invar_shot_unit_") as td:
            p_light = os.path.join(td, "demo_120x80_light.png")
            p_dark = os.path.join(td, "demo_120x80_dark.png")
            f0 = os.path.join(td, "demo_120x80_light_f0.png")
            f3 = os.path.join(td, "demo_120x80_light_f3.png")
            f6 = os.path.join(td, "demo_120x80_light_f6.png")
            _make_solid_png(p_light, 120, 80, b"\xf5\xf7\xfa\xff")
            _make_solid_png(p_dark, 120, 80, b"\x18\x20\x2c\xff")
            _make_solid_png(f0, 120, 80, b"\x3b\x82\xf6\xff")
            _make_solid_png(f3, 120, 80, b"\x63\x66\xf1\xff")
            _make_solid_png(f6, 120, 80, b"\x10\xb9\x81\xff")

            vps = [
                {
                    "name": "demo",
                    "w": 120,
                    "h": 80,
                    "scale": 1,
                    "theme": "light",
                    "ok": True,
                    "png": p_light,
                    "faults": [],
                    "fault_boxes": [],
                    "frames": [
                        {"frame": 0, "file": f0, "drawn_count": 4},
                        {"frame": 3, "file": f3, "drawn_count": 4},
                        {"frame": 6, "file": f6, "drawn_count": 4},
                    ],
                },
                {
                    "name": "demo",
                    "w": 120,
                    "h": 80,
                    "scale": 1,
                    "theme": "dark",
                    "ok": False,
                    "png": p_dark,
                    "faults": ["synthetic fault on #7"],
                    "fault_boxes": [{"x": 10, "y": 10, "w": 40, "h": 24, "label": "#7", "fault_index": 0}],
                    "frames": [],
                },
            ]

            sheet_path = os.path.join(td, "sheet.png")
            # P2-2: include a negative-x fault box on the right cell to verify strict clipping (zero leak into left white cell)
            vps[1]["fault_boxes"].append({"x": -65, "y": 10, "w": 30, "h": 20, "label": "#neg", "fault_index": 0})
            got_sheet = INVAR_MOD._build_preview_sheet(vps, sheet_path)
            self.assertEqual(got_sheet, sheet_path)
            sw, sh, srgba = INVAR_MOD.decode_png_rgba(sheet_path)
            self.assertGreater(sw, 240)
            self.assertGreater(sh, 100)
            # Left cell image interior (x in [18..138), y in [46..126)) must have 0 red pixels (no cross-cell bleed)
            left_red = 0
            for y in range(46, 126):
                for x in range(18, 138):
                    o = (y * sw + x) * 4
                    if srgba[o] == 0xEF and srgba[o + 1] == 0x44 and srgba[o + 2] == 0x44:
                        left_red += 1
            self.assertEqual(left_red, 0, f"negative fault box leaked {left_red} red pixels into left cell")
            # Right cell image interior (excluding 2px outer border) must contain fault box red pixels
            right_x0 = 16 + 124 + 16 + 2
            right_red = 0
            for y in range(46, 126):
                for x in range(right_x0, right_x0 + 120):
                    o = (y * sw + x) * 4
                    if srgba[o] == 0xEF and srgba[o + 1] == 0x44 and srgba[o + 2] == 0x44:
                        right_red += 1
            self.assertGreater(right_red, 40, f"expected fault box red pixels inside right cell interior, got {right_red}")

            strip_path = os.path.join(td, "strip_demo_120x80_light.png")
            got_strip = INVAR_MOD._build_preview_strip(vps[0], strip_path)
            self.assertEqual(got_strip, strip_path)
            tw, th, _ = INVAR_MOD.decode_png_rgba(strip_path)
            self.assertGreater(tw, 360)
            self.assertGreater(th, 100)

    def test_missing_at_drive_file_rejected(self):
        with tempfile.TemporaryDirectory(prefix="invar_shot_missing_drive_") as td:
            missing = os.path.join(td, "does_not_exist.drive")
            res = _run_shot_inprocess(["--drive", f"@{missing}", "--out", td, "--json"])
            self.assertNotEqual(res.returncode, 0)
            data = json.loads(res.stdout)
            self.assertFalse(data["ok"])
            self.assertIn("drive script file not found", data["error"])

    def test_missing_bare_drive_file_and_flag_conflicts_rejected(self):
        with tempfile.TemporaryDirectory(prefix="invar_shot_conflicts_") as td:
            missing = os.path.join(td, "missing_flow.drive")
            r1 = _run_shot_inprocess(["--drive", missing, "--out", td, "--json"])
            self.assertNotEqual(r1.returncode, 0)
            d1 = json.loads(r1.stdout)
            self.assertFalse(d1["ok"])
            self.assertIn("drive script file not found", d1["error"])

            r2 = _run_shot_inprocess(["--all", "--sizes", "320x200", "--out", td, "--json"])
            self.assertNotEqual(r2.returncode, 0)
            d2 = json.loads(r2.stdout)
            self.assertFalse(d2["ok"])
            self.assertIn("--all cannot be combined", d2["error"])

            r3 = _run_shot_inprocess(["--sizes", "320x200", "--w", "400", "--out", td, "--json"])
            self.assertNotEqual(r3.returncode, 0)
            d3 = json.loads(r3.stdout)
            self.assertFalse(d3["ok"])
            self.assertIn("--sizes cannot be combined", d3["error"])

            # P1-1: --only / --list cannot combine with preview flags
            r4 = _run_shot_inprocess(["--only", "preset", "--sizes", "320x200", "--out", td, "--json"])
            self.assertNotEqual(r4.returncode, 0)
            d4 = json.loads(r4.stdout)
            self.assertFalse(d4["ok"])
            self.assertIn("--only cannot be combined", d4["error"])

            # P2-6: --no-audit + --strict / --contrast rejected
            r5 = _run_shot_inprocess(["--no-audit", "--strict", "--out", td, "--json"])
            self.assertNotEqual(r5.returncode, 0)
            d5 = json.loads(r5.stdout)
            self.assertFalse(d5["ok"])
            self.assertIn("--no-audit cannot be combined", d5["error"])

            # P2-5: missing .drive path with spaces rejected; non-UTF-8 byte in @path emits valid UTF-8 JSON
            missing_sp = os.path.join(td, "my flow.drive")
            r6 = _run_shot_inprocess(["--drive", missing_sp, "--out", td, "--json"])
            self.assertNotEqual(r6.returncode, 0)
            d6 = json.loads(r6.stdout)
            self.assertFalse(d6["ok"])
            self.assertIn("drive script file not found", d6["error"])

            r6b = _run_shot_inprocess(["--drive", "wait 50.drive", "--out", td, "--json"])
            self.assertNotEqual(r6b.returncode, 0)
            d6b = json.loads(r6b.stdout)
            self.assertFalse(d6b["ok"])
            self.assertIn("drive script file not found", d6b["error"])

            bad_utf8_arg = os.fsdecode(b"@missing-\xff.drive")
            r7 = subprocess.run(
                [sys.executable, INVAR_RUN, "shot", "--drive", bad_utf8_arg, "--out", td, "--json"],
                capture_output=True,
            )
            self.assertNotEqual(r7.returncode, 0)
            d7 = json.loads(r7.stdout.decode("utf-8"))
            self.assertFalse(d7["ok"])
            self.assertIn("drive script file not found", d7["error"])

    def test_explicit_preview_rejects_non_preview_binary_and_updates_audit(self):
        with tempfile.TemporaryDirectory(prefix="invar_shot_non_preview_") as td:
            # Create a mock legacy binary that writes a PNG but emits no INVAR_PREVIEW_JSON
            mock_bin = os.path.join(td, "mock_legacy.py")
            with open(mock_bin, "w", encoding="utf-8") as f:
                f.write(
                    "#!/usr/bin/env python3\n"
                    "import os, sys\n"
                    f"sys.path.insert(0, {SCRIPT_DIR!r})\n"
                    "import importlib.machinery, importlib.util\n"
                    f"loader = importlib.machinery.SourceFileLoader('inv', {INVAR_RUN!r})\n"
                    "spec = importlib.util.spec_from_loader(loader.name, loader)\n"
                    "mod = importlib.util.module_from_spec(spec)\n"
                    "loader.exec_module(mod)\n"
                    "out = os.environ['INVAR_LG_OUT']\n"
                    "mod.encode_png_rgba(os.path.join(out, 'legacy.png'), 8, 8, bytearray(b'\\xff\\xff\\xff\\xff' * 64))\n"
                )
            os.chmod(mock_bin, 0o755)
            out_dir = os.path.join(td, "out")
            os.makedirs(out_dir, exist_ok=True)
            # Pre-seed a stale ok=True audit.json (P1-5)
            audit_p = os.path.join(out_dir, "audit.json")
            with open(audit_p, "w", encoding="utf-8") as af:
                json.dump({"ok": True}, af)

            res = subprocess.run(
                [sys.executable, INVAR_RUN, "shot", "--prebuilt-bin", mock_bin, "--sizes", "200x120", "--out", out_dir, "--json"],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res.returncode, 0, "explicit preview flags against non-preview binary must hard-fail")
            d = json.loads(res.stdout)
            self.assertFalse(d["ok"])
            self.assertIn("INVAR_PREVIEW_JSON", d["error"])
            with open(audit_p, "r", encoding="utf-8") as af:
                ad = json.load(af)
            self.assertFalse(ad["ok"], "stale audit.json must be overwritten with ok=False on failure")

    def test_box_filter_downscale_averages_pixels(self):
        # 4x4 checkerboard of black (0) and white (255) downscaled to 2x2 must average to ~128, not 0 or 255.
        src = bytearray(4 * 4 * 4)
        for y in range(4):
            for x in range(4):
                v = 255 if (x + y) % 2 == 0 else 0
                o = (y * 4 + x) * 4
                src[o:o + 4] = bytes((v, v, v, 255))
        dst = INVAR_MOD._resize_rgba_box(src, 4, 4, 2, 2)
        for p in range(4):
            r = dst[p * 4]
            self.assertTrue(120 <= r <= 135, f"expected box-filtered mid-gray ~128, got {r}")

    def test_collect_fresh_media_filters_tmp_keeps_dot_prefixed_outputs(self):
        with tempfile.TemporaryDirectory(prefix="invar_shot_fresh_dot_") as td:
            _make_solid_png(os.path.join(td, ".demo_200x120_light.png"), 8, 8, b"\xff\xff\xff\xff")
            _make_solid_png(os.path.join(td, ".foo.123.tmp.png"), 8, 8, b"\xff\xff\xff\xff")
            with open(os.path.join(td, ".demo_200x120_light.mp4"), "wb") as f:
                f.write(b"mp4data")
            with open(os.path.join(td, ".foo.123.tmp.mp4"), "wb") as f:
                f.write(b"tmpdata")
            pngs, mp4s = INVAR_MOD._collect_fresh_media(td, {}, 0)
            self.assertEqual([os.path.basename(p["file"]) for p in pngs], [".demo_200x120_light.png"])
            self.assertEqual([os.path.basename(v["file"]) for v in mp4s], [".demo_200x120_light.mp4"])

    def test_parse_font_output_takes_last_unions_failures_and_validates(self):
        self.assertEqual(INVAR_MOD._parse_font_output("no font line here"), ([], [], []))
        sample = "\n".join([
            'INVAR_FONT_JSON:[{"kind":"path","face":1,"name":"first.ttf","weight":400,"bytes":0,"ok":false,"seq":1}]',
            "log noise",
            'INVAR_FONT_JSON:[{"kind":"path","face":1,"name":"second.ttf","weight":400,"bytes":0,"ok":true,"seq":2}]',
        ])
        fonts, missing, errs = INVAR_MOD._parse_font_output(sample)
        self.assertEqual(errs, [])
        self.assertEqual([f["name"] for f in fonts], ["second.ttf"])
        self.assertEqual([m["name"] for m in missing], ["first.ttf"])

        _, _, bad_json = INVAR_MOD._parse_font_output("INVAR_FONT_JSON:{oops")
        self.assertEqual(len(bad_json), 1)
        self.assertIn("malformed", bad_json[0])
        _, _, not_arr = INVAR_MOD._parse_font_output('INVAR_FONT_JSON:{"ok":true}')
        self.assertEqual(len(not_arr), 1)
        _, _, not_objs = INVAR_MOD._parse_font_output('INVAR_FONT_JSON:["x"]')
        self.assertEqual(len(not_objs), 1)
        # An earlier malformed snapshot must not be masked by a later valid snapshot.
        _, _, early_bad = INVAR_MOD._parse_font_output(
            "INVAR_FONT_JSON:{oops\nINVAR_FONT_JSON:[]"
        )
        self.assertEqual(len(early_bad), 1)

        # Error message identifies missing bytes font, fallback rendering, and comparison warning.
        bytes_missing = [
            {"kind": "bytes", "face": 2, "name": "", "weight": 500, "bytes": 128, "ok": False, "seq": 1},
        ]
        msg = INVAR_MOD._format_missing_fonts_error(bytes_missing)
        self.assertIn("bytes(128 B, face=2, weight=500)", msg)
        self.assertIn("fallback font", msg)
        self.assertIn("do not use this image for visual comparison", msg)
        feat_msg = INVAR_MOD._format_font_entry({
            "kind": "family",
            "face": 1,
            "name": "Inter",
            "features_declared": True,
            "features": "",
        })
        self.assertIn("features=none", feat_msg)
        feat_msg2 = INVAR_MOD._format_font_entry({
            "kind": "path",
            "face": 1,
            "name": "Inter.ttf",
            "weight": 400,
            "features_declared": False,
            "features": "cv11=1,ss01=1",
        })
        self.assertIn("features=cv11=1,ss01=1", feat_msg2)

    def _write_mock_shot_bin(self, path, body):
        with open(path, "w", encoding="utf-8") as f:
            f.write(
                "#!/usr/bin/env python3\n"
                "import json, os, sys\n"
                f"sys.path.insert(0, {SCRIPT_DIR!r})\n"
                "import importlib.machinery, importlib.util\n"
                f"loader = importlib.machinery.SourceFileLoader('inv', {INVAR_RUN!r})\n"
                "spec = importlib.util.spec_from_loader(loader.name, loader)\n"
                "mod = importlib.util.module_from_spec(spec)\n"
                "loader.exec_module(mod)\n"
                + body
            )
        os.chmod(path, 0o755)

    def test_drive_notes_reach_stderr_once_and_leave_stdout_alone(self):
        note = "DRIVE note: tap Viewer in 2 places: 50,20 50,60; took 50,60 (tap_unique fails instead)"
        with tempfile.TemporaryDirectory(prefix="invar_shot_notes_") as td:
            mock = os.path.join(td, "mock_notes.py")
            self._write_mock_shot_bin(
                mock,
                "if os.environ.get('INVAR_LG_LIST') == '1':\n"
                "    print('shots presets: one')\n"
                "    sys.exit(0)\n"
                "out = os.environ.get('INVAR_LG_OUT') or os.environ['INVAR_SHOT_OUT']\n"
                "mod.encode_png_rgba(os.path.join(out, 'one.png'), 8, 8, bytearray(b'\\xff\\xff\\xff\\xff' * 64))\n"
                f"print({note!r})\n"
                f"print({note!r})\n",
            )
            for flags, want in (([], note), (["--all"], "one: " + note)):
                r = subprocess.run(
                    [sys.executable, INVAR_RUN, "shot", "--prebuilt-bin", mock, *flags, "--out", os.path.join(td, "out"), "--json"],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertTrue(json.loads(r.stdout)["ok"])
                self.assertEqual([ln for ln in r.stderr.splitlines() if "DRIVE" in ln], [want])

    def test_shot_font_fault_preview_non_preview_and_all_keep_png(self):
        with tempfile.TemporaryDirectory(prefix="invar_shot_fonts_") as td:
            # 1) Preview binary: env gate forced to "1" even when parent has "0", missing font fails but keeps PNG.
            prev_bin = os.path.join(td, "mock_preview_font_fail.py")
            prev_out = os.path.join(td, "prev_out")
            self._write_mock_shot_bin(
                prev_bin,
                "assert os.environ.get('INVAR_SHOT_FONT_REPORT') == '1'\n"
                "out = os.environ['INVAR_SHOT_OUT']\n"
                "png = os.path.join(out, 'demo_120x80_light.png')\n"
                "mod.encode_png_rgba(png, 8, 8, bytearray(b'\\xff\\xff\\xff\\xff' * 64))\n"
                "print('INVAR_PREVIEW_JSON:' + json.dumps({\n"
                "    'name': 'demo', 'w': 120, 'h': 80, 'scale': 1, 'theme': 'light',\n"
                "    'ok': True, 'drive_ok': True, 'png': png, 'video': '',\n"
                "    'frames': [], 'missing_frames': [], 'total_frames': 1, 'drawn_count': 1,\n"
                "    'faults': [], 'fault_boxes': [], 'error': '',\n"
                "}))\n"
                "print('INVAR_FONT_JSON:' + json.dumps([\n"
                "    {'kind': 'path', 'face': 1, 'name': 'missing-preview-reg.ttf', 'weight': 400, 'bytes': 0, 'ok': False, 'seq': 1},\n"
                "    {'kind': 'path', 'face': 1, 'name': 'wrong-weight.ttf', 'weight': 700, 'bytes': 0, 'ok': True, 'seq': 2},\n"
                "]))\n",
            )
            env = os.environ.copy()
            env["INVAR_SHOT_FONT_REPORT"] = "0"
            r_prev = subprocess.run(
                [sys.executable, INVAR_RUN, "shot", "--prebuilt-bin", prev_bin, "--sizes", "120x80", "--themes", "light", "--out", prev_out, "--json"],
                capture_output=True,
                text=True,
                env=env,
            )
            self.assertNotEqual(r_prev.returncode, 0)
            d_prev = json.loads(r_prev.stdout)
            self.assertFalse(d_prev["ok"])
            self.assertEqual(len(d_prev["fonts"]), 2)
            self.assertEqual([m["name"] for m in d_prev["missing_fonts"]], ["missing-preview-reg.ttf"])
            self.assertIn("missing-preview-reg.ttf", d_prev["error"])
            self.assertIn("fallback font", d_prev["error"])
            self.assertIn("visual comparison", d_prev["error"])
            self.assertTrue(os.path.isfile(os.path.join(prev_out, "demo_120x80_light.png")))
            with open(os.path.join(prev_out, "audit.json"), "r", encoding="utf-8") as af:
                audit_d = json.load(af)
            self.assertFalse(audit_d["ok"])
            self.assertEqual([m["name"] for m in audit_d["missing_fonts"]], ["missing-preview-reg.ttf"])

            # 1b) Preview --frames 0: frame 0 snapshot misses font, later viewport snapshot only has ok=true -> STILL fails.
            prev_f0_bin = os.path.join(td, "mock_preview_frame0_fail.py")
            prev_f0_out = os.path.join(td, "prev_f0_out")
            self._write_mock_shot_bin(
                prev_f0_bin,
                "out = os.environ['INVAR_SHOT_OUT']\n"
                "f0 = os.path.join(out, 'demo_120x80_light_f0.png')\n"
                "png = os.path.join(out, 'demo_120x80_light.png')\n"
                "mod.encode_png_rgba(f0, 8, 8, bytearray(b'\\xff\\xff\\xff\\xff' * 64))\n"
                "print('INVAR_FONT_JSON:' + json.dumps([\n"
                "    {'kind': 'family', 'face': 1, 'name': 'Frame0Missing', 'weight': 0, 'bytes': 0, 'ok': False, 'seq': 1},\n"
                "]))\n"
                "mod.encode_png_rgba(png, 8, 8, bytearray(b'\\xff\\xff\\xff\\xff' * 64))\n"
                "print('INVAR_PREVIEW_JSON:' + json.dumps({\n"
                "    'name': 'demo', 'w': 120, 'h': 80, 'scale': 1, 'theme': 'light',\n"
                "    'ok': True, 'drive_ok': True, 'png': png, 'video': '',\n"
                "    'frames': [{'frame': 0, 'file': f0, 'drawn_count': 1}], 'missing_frames': [], 'total_frames': 2, 'drawn_count': 1,\n"
                "    'faults': [], 'fault_boxes': [], 'error': '',\n"
                "}))\n"
                "print('INVAR_FONT_JSON:' + json.dumps([\n"
                "    {'kind': 'path', 'face': 1, 'name': 'recovered-later.ttf', 'weight': 0, 'bytes': 0, 'ok': True, 'seq': 2},\n"
                "]))\n",
            )
            r_f0 = subprocess.run(
                [sys.executable, INVAR_RUN, "shot", "--prebuilt-bin", prev_f0_bin, "--sizes", "120x80", "--themes", "light", "--frames", "0", "--out", prev_f0_out, "--json"],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(r_f0.returncode, 0)
            d_f0 = json.loads(r_f0.stdout)
            self.assertFalse(d_f0["ok"])
            self.assertEqual([f["name"] for f in d_f0["fonts"]], ["recovered-later.ttf"])
            self.assertEqual([m["name"] for m in d_f0["missing_fonts"]], ["Frame0Missing"])
            self.assertTrue(os.path.isfile(os.path.join(prev_f0_out, "demo_120x80_light_f0.png")))
            self.assertTrue(os.path.isfile(os.path.join(prev_f0_out, "demo_120x80_light.png")))

            # 2) Two shots in one process where only the second shot recovers the font must STILL fail;
            #    same-name retry before saving the image passes.
            np_two_shot_bin = os.path.join(td, "mock_np_two_shot.py")
            np_two_shot_out = os.path.join(td, "np_two_shot_out")
            self._write_mock_shot_bin(
                np_two_shot_bin,
                "out = os.environ['INVAR_LG_OUT']\n"
                "mod.encode_png_rgba(os.path.join(out, 'shot1.png'), 8, 8, bytearray(b'\\xff\\xff\\xff\\xff' * 64))\n"
                "print('INVAR_FONT_JSON:' + json.dumps([\n"
                "    {'kind': 'path', 'face': 1, 'name': 'sys.ttf', 'weight': 400, 'bytes': 0, 'ok': False, 'seq': 1},\n"
                "]))\n"
                "mod.encode_png_rgba(os.path.join(out, 'shot2.png'), 8, 8, bytearray(b'\\xff\\xff\\xff\\xff' * 64))\n"
                "print('INVAR_FONT_JSON:' + json.dumps([\n"
                "    {'kind': 'path', 'face': 1, 'name': 'bundled.ttf', 'weight': 400, 'bytes': 0, 'ok': True, 'seq': 2},\n"
                "]))\n",
            )
            r_np_two = subprocess.run(
                [sys.executable, INVAR_RUN, "shot", "--prebuilt-bin", np_two_shot_bin, "--out", np_two_shot_out, "--json"],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(r_np_two.returncode, 0)
            d_np_two = json.loads(r_np_two.stdout)
            self.assertFalse(d_np_two["ok"])
            self.assertEqual([f["name"] for f in d_np_two["fonts"]], ["bundled.ttf"])
            self.assertEqual([m["name"] for m in d_np_two["missing_fonts"]], ["sys.ttf"])
            self.assertTrue(os.path.isfile(os.path.join(np_two_shot_out, "shot1.png")))
            self.assertTrue(os.path.isfile(os.path.join(np_two_shot_out, "shot2.png")))

            np_ok_bin = os.path.join(td, "mock_np_ok.py")
            np_ok_out = os.path.join(td, "np_ok_out")
            self._write_mock_shot_bin(
                np_ok_bin,
                "out = os.environ['INVAR_LG_OUT']\n"
                "mod.encode_png_rgba(os.path.join(out, 'shot.png'), 8, 8, bytearray(b'\\xff\\xff\\xff\\xff' * 64))\n"
                "print('INVAR_FONT_JSON:' + json.dumps([\n"
                "    {'kind': 'path', 'face': 1, 'name': 'same.ttf', 'weight': 400, 'bytes': 0, 'ok': True, 'seq': 2},\n"
                "]))\n",
            )
            r_np_ok = subprocess.run(
                [sys.executable, INVAR_RUN, "shot", "--prebuilt-bin", np_ok_bin, "--out", np_ok_out, "--json"],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r_np_ok.returncode, 0, r_np_ok.stdout + r_np_ok.stderr)
            d_np_ok = json.loads(r_np_ok.stdout)
            self.assertTrue(d_np_ok["ok"])
            self.assertEqual(len(d_np_ok["fonts"]), 1)
            self.assertEqual(d_np_ok["missing_fonts"], [])

            np_fail_bin = os.path.join(td, "mock_np_fail.py")
            np_fail_out = os.path.join(td, "np_fail_out")
            self._write_mock_shot_bin(
                np_fail_bin,
                "out = os.environ['INVAR_LG_OUT']\n"
                "mod.encode_png_rgba(os.path.join(out, 'shot.png'), 8, 8, bytearray(b'\\xff\\xff\\xff\\xff' * 64))\n"
                "print('INVAR_FONT_JSON:' + json.dumps([\n"
                "    {'kind': 'path', 'face': 1, 'name': 'missing-reg.ttf', 'weight': 400, 'bytes': 0, 'ok': False, 'seq': 1},\n"
                "]))\n",
            )
            r_np_fail = subprocess.run(
                [sys.executable, INVAR_RUN, "shot", "--prebuilt-bin", np_fail_bin, "--out", np_fail_out, "--json"],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(r_np_fail.returncode, 0)
            d_np_fail = json.loads(r_np_fail.stdout)
            self.assertFalse(d_np_fail["ok"])
            self.assertEqual([m["name"] for m in d_np_fail["missing_fonts"]], ["missing-reg.ttf"])
            self.assertIn("fallback font", d_np_fail["error"])
            self.assertTrue(os.path.isfile(os.path.join(np_fail_out, "shot.png")))

            # 3) --all presets: preset reporting isolates missing fonts and keeps PNG on disk.
            all_bin = os.path.join(td, "mock_all.py")
            all_out = os.path.join(td, "all_out")
            self._write_mock_shot_bin(
                all_bin,
                "if os.environ.get('INVAR_LG_LIST') == '1':\n"
                "    print('shots presets: good, bad')\n"
                "else:\n"
                "    preset = os.environ['INVAR_LG_ONLY']\n"
                "    out = os.environ['INVAR_LG_OUT']\n"
                "    mod.encode_png_rgba(os.path.join(out, preset + '.png'), 8, 8, bytearray(b'\\xff\\xff\\xff\\xff' * 64))\n"
                "    if preset == 'bad':\n"
                "        print('INVAR_FONT_JSON:' + json.dumps([\n"
                "            {'kind': 'family', 'face': 1, 'name': 'BadPresetFont', 'weight': 0, 'bytes': 0, 'ok': False, 'seq': 1},\n"
                "        ]))\n"
                "    else:\n"
                "        print('INVAR_FONT_JSON:[]')\n",
            )
            r_all = subprocess.run(
                [sys.executable, INVAR_RUN, "shot", "--prebuilt-bin", all_bin, "--all", "--out", all_out, "--json"],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(r_all.returncode, 0)
            d_all = json.loads(r_all.stdout)
            self.assertFalse(d_all["ok"])
            self.assertEqual(d_all["failed"], ["bad"])
            by_p = {p["preset"]: p for p in d_all["presets"]}
            self.assertTrue(by_p["good"]["ok"])
            self.assertFalse(by_p["bad"]["ok"])
            self.assertEqual([m["name"] for m in by_p["bad"]["missing_fonts"]], ["BadPresetFont"])
            self.assertEqual(d_all["missing_fonts"][0]["preset"], "bad")
            self.assertTrue(os.path.isfile(os.path.join(all_out, "bad", "bad.png")))


class TestInvarShotPreviewE2E(unittest.TestCase):
    def test_external_package_shot_preview_positive_and_negative(self):
        if UNIT_ONLY or os.environ.get("INVAR_SHOT_UNIT_ONLY", "") == "1":
            self.skipTest("skipped in --unit-only mode")
        self._exercise_preview(build_only=False)

    def _exercise_preview(self, *, build_only):
        pionc = INVAR_MOD.resolve_pionc()
        if not pionc["found"]:
            self.fail("pionc not found (set PIONC or add to PATH); pass --unit-only to run unit tests only")

        with _preview_work_dir() as td:
            _write_external_manifest(
                td,
                '[workspace]\nmembers = ["ext_preview_app"]\n',
            )
            pkg_dir = os.path.join(td, "ext_preview_app")
            src_dir = os.path.join(pkg_dir, "src")
            os.makedirs(src_dir, exist_ok=True)

            # External package referencing this invar checkout via absolute path deps
            pion_toml = (
                '[package]\n'
                'name = "ext_preview_app"\n'
                'version = "0.1.0"\n'
                'edition = "2026"\n\n'
                '[dependencies]\n'
                f'film = {{ path = "{os.path.join(INVAR_ROOT, "packages", "film")}" }}\n'
                f'host = {{ path = "{os.path.join(INVAR_ROOT, "packages", "host")}" }}\n'
                f'hostapi = {{ path = "{os.path.join(INVAR_ROOT, "packages", "hostapi")}" }}\n'
                f'paint = {{ path = "{os.path.join(INVAR_ROOT, "packages", "paint")}" }}\n'
                f'signals = {{ path = "{os.path.join(INVAR_ROOT, "packages", "signals")}" }}\n'
                f'ui = {{ path = "{os.path.join(INVAR_ROOT, "packages", "ui")}" }}\n'
                f'view = {{ path = "{os.path.join(INVAR_ROOT, "packages", "view")}" }}\n'
            )
            _write_external_manifest(pkg_dir, pion_toml)

            main_pion = """import "film"
import "host"
import "hostapi"
import "paint"
import "signals"
import "ui"
import "view"

fn app(root : view::View) -> Unit {
  let active = signals::signal(false)
  let dark = hostapi::system_dark()
  let card_bg = if dark { ui::rgba(31, 41, 55, 255) } else { ui::rgba(255, 255, 255, 255) }
  let ink = if dark { ui::rgba(243, 244, 246, 255) } else { ui::rgba(17, 24, 39, 255) }
  <ui::Box in={root} fill pad={12.0} gap={10.0}>
    <ui::Box pad={10.0} radius={10.0} bg={card_bg} gap={8.0}>
      <ui::Text text="External Preview" size={14.0} color={ink} />
      <ui::Box
        pad={8.0}
        radius={8.0}
        bg=>{
          if active.get() {
            ui::rgba(16, 185, 129, 255)
          } else {
            ui::rgba(37, 99, 235, 255)
          }
        }
        on_press=>{ active.toggle() }
      >
        <ui::Text text="Activate" size={12.0} color={ui::rgba(255, 255, 255, 255)} />
      </ui::Box>
      <ui::Text
        text=>{ if active.get() { "Status: Active" } else { "Status: Idle" } }
        size={12.0}
        color={ink}
      />
    </ui::Box>
    <ui::Canvas width={90.0} height={28.0} draw={fn(w : Double, h : Double, pen : paint::Pen) -> Unit {
      pen.round_rect(0.0, 0.0, w, h, 6.0)
      pen.fill(ui::rgba(99, 102, 241, 255))
    }} />
  </ui::Box>
}

fn semantic_mix(root : view::View) -> Unit {
  let dark = hostapi::system_dark()
  let _ = root.box(fn(b : view::View) {
    let _ = b.fill().padding((12.0, 12.0, 12.0, 12.0))
    let _ = b.box(fn(btn : view::View) {
      let lbl = if dark { "" } else { "Save" }
      let _ = btn
        .width(64.0)
        .height(36.0)
        .ground(ui::rgba(59, 130, 246, 255))
        .says(view::said(.Button, label=lbl, actions=[view::Action::Activate]))
        .on_press(fn() { () })
    })
  })
}

fn two_viewers(root : view::View) -> Unit {
  let _ = root.box(fn(b : view::View) {
    let _ = b.fill()
    for _k in 0..<2 {
      let _ = b.box(fn(btn : view::View) {
        let _ = btn.width(100.0).height(40.0).on_press(fn() { () })
        let _ = btn.words("Viewer", look=view::words_plain)
      })
    }
  })
}

pub fn main() -> Int {
  if host::native_host().env("INVAR_TEST_TWO_VIEWERS") == "1" {
    return film::preview(two_viewers, name="viewers")
  }
  if host::native_host().env("INVAR_TEST_SEM_MIX") == "1" {
    return film::preview(semantic_mix, name="semmix")
  }
  film::preview(app, name="extdemo")
}
"""
            with open(os.path.join(src_dir, "main.pion"), "w", encoding="utf-8") as f:
                f.write(main_pion)

            if build_only:
                raw_jobs = os.environ.get("INVAR_SHOT_BUILD_JOBS", "4").strip()
                if not raw_jobs.isascii() or not raw_jobs.isdigit() or int(raw_jobs) <= 0:
                    raise RuntimeError(f"FAIL: invalid INVAR_SHOT_BUILD_JOBS={raw_jobs!r}")
                subprocess.run([pionc["path"], "build", "--jobs", raw_jobs, pkg_dir,
                                "-o", os.path.join(td, "preview")], check=True)
                return

            drive_path = os.path.join(td, "flow.drive")
            with open(drive_path, "w", encoding="utf-8") as f:
                f.write("wait 34\ntap =Activate\nwait 120\n")

            def _run_shot(args, env=None):
                return subprocess.run(
                    [sys.executable, INVAR_RUN, "shot", *args],
                    env={**os.environ, "INVAR_TEST_SEM_MIX": "0", **(env or {})},
                    capture_output=True,
                    text=True,
                )

            out_ok = os.path.join(td, "out_ok")
            bin_cache = os.path.join(td, "ext_preview_bin")
            out_sem = os.path.join(td, "out_sem_mix")
            out_fail = os.path.join(td, "out_fail")
            out_dir_err = os.path.join(td, "out_sheet_dir_err")
            out_reuse = os.path.join(td, "out_reuse")
            out_dot = os.path.join(td, "out_dot_name")

            reuse_cases = [
                ("list", ["--list"]),
                ("all", ["--all"]),
                ("only", ["--only", "abc"]),
            ]
            reuse_inprocess_cases = [
                ("sheet_conflict", ["--sheet", "--no-sheet"]),
                ("drive_empty", ["--drive", ""]),
                ("drive_spaces", ["--drive", "   "]),
            ]

            def _run_reuse_group():
                proc_seed = _run_shot([
                    "--prebuilt-bin", bin_cache,
                    "--sizes", "240x160",
                    "--themes", "light",
                    "--scale", "1",
                    "--out", out_reuse,
                    "--json",
                ])
                if proc_seed.returncode != 0:
                    return proc_seed, [], []
                pngs_before = sorted(fn for fn in os.listdir(out_reuse) if fn.endswith(".png"))
                case_results = []
                for cname, extra_flags in reuse_cases:
                    # Re-seed audit.json to ok=True before each check so we prove every failure overwrites it
                    with open(os.path.join(out_reuse, "audit.json"), "w", encoding="utf-8") as af:
                        json.dump({"ok": True}, af)
                    proc_c = _run_shot([
                        "--prebuilt-bin", bin_cache,
                        *extra_flags,
                        "--out", out_reuse,
                        "--json",
                    ])
                    with open(os.path.join(out_reuse, "audit.json"), "r", encoding="utf-8") as af:
                        audit_ok = json.load(af)["ok"]
                    pngs_after = sorted(fn for fn in os.listdir(out_reuse) if fn.endswith(".png"))
                    case_results.append((cname, proc_c, audit_ok, pngs_after))
                return proc_seed, pngs_before, case_results

            # Build the preview binary once and verify out_ok before the stale-output case.
            proc = _run_shot([
                "--pkg", pkg_dir,
                "--out-bin", bin_cache,
                "--sizes", "240x160,320x200",
                "--themes", "light,dark",
                "--scale", "1",
                "--drive", drive_path,
                "--frames", "0,3,6",
                "--out", out_ok,
                "--json",
            ])
            self.assertEqual(proc.returncode, 0, f"positive E2E shot failed: stdout={proc.stdout}\nstderr={proc.stderr}")
            res = json.loads(proc.stdout)
            self.assertTrue(res["ok"], f"expected ok=True: {res}")
            sys_name = platform.system().lower()
            if sys_name == "darwin":
                self.assertEqual(res["backend"], "metal")
            elif sys_name == "linux" and not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"):
                self.assertEqual(res["backend"], "gles-llvmpipe")
            self.assertEqual(len(res["viewports"]), 4)
            self.assertEqual(res["total_faults"], 0)
            self.assertTrue(os.path.isfile(res["sheet"]))
            self.assertEqual(len(res["strips"]), 4)
            for sp in res["strips"]:
                self.assertTrue(os.path.isfile(sp))
            self.assertTrue(os.path.isfile(res["audit_json"]))
            with open(res["audit_json"], "r", encoding="utf-8") as af:
                audit = json.load(af)
            self.assertTrue(audit["ok"])
            self.assertEqual(audit["total_faults"], 0)
            self.assertEqual(len(audit["viewports"]), 4)

            max_workers = min(3, os.cpu_count() or 2)
            with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as pool:
                fut_sem = pool.submit(_run_shot, [
                    "--prebuilt-bin", bin_cache,
                    "--sizes", "200x120",
                    "--themes", "light,dark",
                    "--scale", "1",
                    "--drive", "wait 50",
                    "--video",
                    "--strict",
                    "--out", out_sem,
                    "--json",
                ], env={"INVAR_TEST_SEM_MIX": "1"})
                os.makedirs(os.path.join(out_dir_err, "sheet.png"), exist_ok=True)
                fut_fail = pool.submit(_run_shot, [
                    "--prebuilt-bin", bin_cache,
                    "--sizes", "240x160",
                    "--themes", "light",
                    "--scale", "1",
                    "--drive", "wait 50",
                    "--frames", "999",
                    "--video",
                    "--out", out_fail,
                    "--json",
                ])
                fut_stale = pool.submit(_run_shot, [
                    "--prebuilt-bin", bin_cache,
                    "--drive", f"@{os.path.join(td, 'gone.drive')}",
                    "--out", out_ok,
                    "--json",
                ])
                fut_sheet_err = pool.submit(_run_shot, [
                    "--prebuilt-bin", bin_cache,
                    "--sizes", "240x160",
                    "--themes", "light",
                    "--scale", "1",
                    "--sheet",
                    "--out", out_dir_err,
                    "--json",
                ])
                fut_reuse = pool.submit(_run_reuse_group)
                drive_suffix_cases = (
                    ("multiline_drive_suffix", "wait 24\\ngone =x.drive"),
                    ("log_drive_suffix", "log doc.drive"),
                )
                fut_drive_suffix = [
                    (
                        d_name,
                        pool.submit(_run_shot, [
                            "--prebuilt-bin", bin_cache,
                            "--sizes", "240x160",
                            "--themes", "light",
                            "--scale", "1",
                            "--drive", d_script,
                            "--out", os.path.join(td, f"out_{d_name}"),
                            "--json",
                        ]),
                    )
                    for d_name, d_script in drive_suffix_cases
                ]
                fut_dot = pool.submit(_run_shot, [
                    "--prebuilt-bin", bin_cache,
                    "--name", ".demo",
                    "--sizes", "200x120",
                    "--themes", "light",
                    "--scale", "1",
                    "--drive", "wait 40",
                    "--video",
                    "--out", out_dot,
                    "--json",
                ])

                fut_note = pool.submit(_run_shot, [
                    "--prebuilt-bin", bin_cache,
                    "--sizes", "200x120",
                    "--themes", "light",
                    "--scale", "1",
                    "--drive", "wait 34\\ntap Viewer\\nwait 34",
                    "--no-audit",
                    "--out", os.path.join(td, "out_note"),
                    "--json",
                ], {"INVAR_TEST_TWO_VIEWERS": "1"})

                # Collect all results and run every assertion on the main thread.
                proc_note = fut_note.result()
                proc_fail = fut_fail.result()
                proc_stale = fut_stale.result()
                proc_sheet_err = fut_sheet_err.result()
                proc_seed, pngs_before, reuse_results = fut_reuse.result()
                drive_suffix_results = [(d_name, f.result()) for d_name, f in fut_drive_suffix]
                proc_sem = fut_sem.result()
                proc_dot = fut_dot.result()

            # A passing script that tapped one of two things called the same says so, on stderr alone.
            self.assertEqual(proc_note.returncode, 0, f"stdout={proc_note.stdout}\nstderr={proc_note.stderr}")
            self.assertTrue(json.loads(proc_note.stdout)["ok"])
            self.assertRegex(proc_note.stderr, r"(?m)^DRIVE note: tap Viewer in 2 places: \d+,\d+ \d+,\d+; took \d+,\d+ \(tap_unique fails instead\)$")

            # Pure CLI validation reuse cases run in-process on the main thread (no redirect_stdout race).
            if proc_seed.returncode == 0:
                for cname, extra_flags in reuse_inprocess_cases:
                    with open(os.path.join(out_reuse, "audit.json"), "w", encoding="utf-8") as af:
                        json.dump({"ok": True}, af)
                    proc_c = _run_shot_inprocess([
                        "--prebuilt-bin", bin_cache,
                        *extra_flags,
                        "--out", out_reuse,
                        "--json",
                    ])
                    with open(os.path.join(out_reuse, "audit.json"), "r", encoding="utf-8") as af:
                        audit_ok = json.load(af)["ok"]
                    pngs_after = sorted(fn for fn in os.listdir(out_reuse) if fn.endswith(".png"))
                    reuse_results.append((cname, proc_c, audit_ok, pngs_after))

            # Negative run reusing prebuilt binary: out-of-range frame + --video must hard-fail,
            # write audit.json with video="", and leave no stale MP4 on disk.
            self.assertNotEqual(proc_fail.returncode, 0, "out-of-range frame must exit non-zero")
            res_fail = json.loads(proc_fail.stdout)
            self.assertFalse(res_fail["ok"])
            audit_fail_path = os.path.join(out_fail, "audit.json")
            self.assertTrue(os.path.isfile(audit_fail_path), "audit.json must be written even on failure")
            with open(audit_fail_path, "r", encoding="utf-8") as af:
                audit_fail = json.load(af)
            self.assertFalse(audit_fail["ok"])
            self.assertEqual(audit_fail["viewports"][0]["missing_frames"], [999])
            self.assertEqual(audit_fail["viewports"][0]["video"], "")
            self.assertFalse(any(fn.endswith(".mp4") for fn in os.listdir(out_fail)))

            # P1-5 (a): re-running same successful out_ok dir with missing @gone.drive must overwrite audit.json to ok=False
            self.assertNotEqual(proc_stale.returncode, 0)
            res_stale = json.loads(proc_stale.stdout)
            self.assertFalse(res_stale["ok"])
            with open(os.path.join(out_ok, "audit.json"), "r", encoding="utf-8") as af:
                self.assertFalse(json.load(af)["ok"], "stale ok=True audit.json must be overwritten with ok=False")

            # P1-5 (b): blocking sheet.png as a directory must return valid JSON (ok=False) and write audit.json (ok=False)
            self.assertNotEqual(proc_sheet_err.returncode, 0)
            res_sheet_err = json.loads(proc_sheet_err.stdout)
            self.assertFalse(res_sheet_err["ok"])
            self.assertIn("sheet.png", res_sheet_err["error"])
            with open(os.path.join(out_dir_err, "audit.json"), "r", encoding="utf-8") as af:
                self.assertFalse(json.load(af)["ok"])

            # P1-1 reverse + P1-2 + P2-1 + P2-3: reusing a successful out_dir with --list, --all, --only,
            # --sheet --no-sheet, --drive '', --drive '  ' must all exit 1, emit ok=False JSON, overwrite
            # audit.json to ok=False, and (--list/--all) must not render any new PNGs.
            self.assertEqual(proc_seed.returncode, 0, f"out_reuse seed failed: {proc_seed.stdout}\n{proc_seed.stderr}")
            for cname, proc_c, audit_ok, pngs_after in reuse_results:
                self.assertNotEqual(proc_c.returncode, 0, f"{cname} must fail with non-zero exit code")
                res_c = json.loads(proc_c.stdout)
                self.assertFalse(res_c["ok"], f"{cname} must emit ok=False JSON")
                self.assertFalse(audit_ok, f"{cname} must overwrite audit.json to ok=False")
                if cname in ("list", "all"):
                    self.assertEqual(pngs_after, pngs_before, f"{cname} must not render extra PNGs")

            # P2-2: inline multiline script ending in .drive and `log doc.drive` succeed
            for d_name, proc_d in drive_suffix_results:
                self.assertEqual(proc_d.returncode, 0, f"{d_name} should succeed: {proc_d.stdout}\n{proc_d.stderr}")
                self.assertTrue(json.loads(proc_d.stdout)["ok"])

            # P1-1 E2E: explicit unnamed Button+Activate in dark theme only + --strict --drive --video
            # must NOT panic (returns both viewports in JSON, dark has [UNNAMED_PRESS] & video="", no .tmp.mp4 left)
            self.assertNotEqual(proc_sem.returncode, 0)
            res_sem = json.loads(proc_sem.stdout)
            self.assertFalse(res_sem["ok"])
            self.assertEqual(len(res_sem["viewports"]), 2, f"both viewports must complete without panic: {res_sem}")
            by_theme = {v["theme"]: v for v in res_sem["viewports"]}
            self.assertTrue(by_theme["light"]["ok"])
            self.assertTrue(by_theme["light"]["video"].endswith(".mp4"))
            self.assertFalse(by_theme["dark"]["ok"])
            self.assertEqual(by_theme["dark"]["video"], "")
            self.assertTrue(any("UNNAMED_PRESS" in f for f in by_theme["dark"]["faults"]))
            self.assertFalse(any(".tmp.mp4" in m["file"] for m in res_sem["mp4s"]))
            self.assertFalse(any(fn.endswith(".tmp.mp4") for fn in os.listdir(out_sem)))

            # P2-1 regression: --name .demo must keep dot-prefixed PNG & MP4 while excluding .tmp.*
            self.assertEqual(proc_dot.returncode, 0, f"--name .demo failed: {proc_dot.stdout}\n{proc_dot.stderr}")
            res_dot = json.loads(proc_dot.stdout)
            self.assertTrue(res_dot["ok"])
            self.assertGreaterEqual(len(res_dot["pngs"]), 1)
            self.assertEqual(len(res_dot["mp4s"]), 1)


if __name__ == "__main__":
    if sys.argv[1:] == ["--build-only"]:
        TestInvarShotPreviewE2E()._exercise_preview(build_only=True)
        sys.exit(0)
    if "--unit-only" in sys.argv:
        UNIT_ONLY = True
        sys.argv.remove("--unit-only")
    unittest.main(verbosity=2)
