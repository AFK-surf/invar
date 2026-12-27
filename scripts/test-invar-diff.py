#!/usr/bin/env python3
"""Fast pure-stdlib unit tests for `invar diff` (single-file & directory batch modes)."""

import contextlib
import importlib.machinery
import importlib.util
import io
import json
import os
import struct
import subprocess
import sys
import tempfile
import time
import zlib


ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# How the tests start it: test-invar-cli.sh hands them a wrapper that runs it from bytecode it keeps.
INVAR_RUN = os.environ.get("INVAR_RUN") or os.path.join(ROOT, "scripts", "invar")


def load_invar_module():
    loader = importlib.machinery.SourceFileLoader("invar_cli_mod", INVAR_RUN)
    spec = importlib.util.spec_from_loader("invar_cli_mod", loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


def run_diff_subproc(*args):
    proc = subprocess.run(
        [sys.executable, INVAR_RUN, "diff", *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    return proc.returncode, proc.stdout, proc.stderr


def solid_rgba(w, h, r, g, b, a=255):
    return bytearray([r, g, b, a] * (w * h))


def mutate_pixels(buf, w, coords, rgba):
    out = bytearray(buf)
    for x, y in coords:
        o = (y * w + x) * 4
        out[o : o + 4] = bytes(rgba)
    return out


def main():
    invar_mod = load_invar_module()
    encode_png_rgba = invar_mod.encode_png_rgba
    if os.environ.get("INVAR_PIXEL_COMPARE_BIN"):
        # Require an actual native result, then check every integer statistic and
        # the entire RGBA heatmap against the Python implementation.
        w_native, h_native = 129, 66
        a = solid_rgba(w_native, h_native, 20, 50, 80, 100)
        b = mutate_pixels(a, w_native, [(0, 0), (63, 63), (64, 64), (128, 65)], (255, 70, 25, 80))
        for before, after in ((a, b), (b, a), (a, a)):
            for threshold in (0, 20, 235, 255):
                for heatmap in (False, True):
                    expected = invar_mod._python_diff_rgba(w_native, h_native, before, after, threshold, heatmap, 64)
                    actual = invar_mod._pion_diff_rgba(w_native, h_native, before, after, threshold, heatmap, 6)
                    assert actual == expected, (threshold, heatmap)
        print("OK: native RGBA metrics and heatmaps match Python")

    parser = invar_mod.build_parser()

    def run_diff(*args):
        out_buf = io.StringIO()
        err_buf = io.StringIO()
        try:
            with contextlib.redirect_stdout(out_buf), contextlib.redirect_stderr(err_buf):
                ns = parser.parse_args(["diff", *args])
                rc = invar_mod.cmd_diff(ns)
        except SystemExit as exc:
            rc = exc.code if isinstance(exc.code, int) else 1
        return rc, out_buf.getvalue(), err_buf.getvalue()

    with tempfile.TemporaryDirectory(prefix="invar_diff_test_") as tmp:
        # 1. Single-file compatibility (identical, changed + out/sbs, size mismatch)
        w, h = 16, 16
        base = solid_rgba(w, h, 30, 50, 70, 255)
        changed_4 = mutate_pixels(base, w, [(2, 3), (3, 3), (2, 4), (3, 4)], (130, 50, 70, 255))
        big = solid_rgba(20, 16, 30, 50, 70, 255)

        f_a = os.path.join(tmp, "a.png")
        f_b = os.path.join(tmp, "b.png")
        f_big = os.path.join(tmp, "big.png")
        encode_png_rgba(f_a, w, h, base)
        encode_png_rgba(f_b, w, h, changed_4)
        encode_png_rgba(f_big, 20, 16, big)

        rc, out, err = run_diff(f_a, f_a, "--json")
        assert rc == 0, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is True and d["same_size"] is True and d["identical"] is True
        assert d["changed_pixels"] == 0 and d["max_delta"] == 0

        f_out = os.path.join(tmp, "diff_out.png")
        f_sbs = os.path.join(tmp, "sbs_out.png")
        rc, out, err = run_diff_subproc(f_a, f_b, "--out", f_out, "--sbs", f_sbs, "--json")
        assert rc == 0, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is True and d["same_size"] is True and d["identical"] is False
        assert d["changed_pixels"] == 4 and d["max_delta"] == 100
        assert d["changed_bbox"] == [2, 3, 2, 2]
        assert d["diff_out"] == f_out and os.path.isfile(f_out)
        assert d["sbs_out"] == f_sbs and os.path.isfile(f_sbs)

        rc, out, err = run_diff(f_a, f_big, "--json")
        assert rc == 0, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is True and d["same_size"] is False
        assert d["before_size"] == [16, 16] and d["after_size"] == [20, 16]

        # 2. Dir vs file mismatch -> ok: false, exit 1
        d_only = os.path.join(tmp, "only_dir")
        os.makedirs(d_only, exist_ok=True)
        rc, out, err = run_diff_subproc(d_only, f_a, "--json")
        assert rc == 1, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is False and "directory" in d["error"].lower()

        rc, out, err = run_diff(f_a, d_only, "--json")
        assert rc == 1, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is False

        # 3. Directory byte-identical fast path: a pair the same to the byte is identical by its bytes and PNG
        # framing alone, its pixels never decoded (a frame body no decoder takes, said identical), and 485 such pairs
        # run in well under the guard below (a regression decoding them all takes many times it)
        def png_chunk(ctype, data):
            crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
            return struct.pack(">I", len(data)) + ctype + data + struct.pack(">I", crc)

        undecodable = (
            b"\x89PNG\r\n\x1a\n"
            + png_chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
            + png_chunk(b"IDAT", b"no deflate stream: a frame body no decoder takes")
            + png_chunk(b"IEND", b"")
        )
        f_undec = os.path.join(tmp, "undecodable.png")
        with open(f_undec, "wb") as fu:
            fu.write(undecodable)
        rc, out, err = run_diff(f_undec, f_undec, "--json")
        assert rc != 0, ("a frame body no decoder takes, decoded", rc, out, err)
        d_undec_a = os.path.join(tmp, "undec_a")
        d_undec_b = os.path.join(tmp, "undec_b")
        for dd in (d_undec_a, d_undec_b):
            os.makedirs(dd, exist_ok=True)
            with open(os.path.join(dd, "frame.png"), "wb") as fu:
                fu.write(undecodable)
        rc, out, err = run_diff(d_undec_a, d_undec_b, "--fail-above", "0.0", "--json")
        assert rc == 0, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is True and d["total"] == 1 and d["identical"] == 1 and d["changed"] == 0, d

        d_fast_a = os.path.join(tmp, "fast_a")
        d_fast_b = os.path.join(tmp, "fast_b")
        os.makedirs(d_fast_a, exist_ok=True)
        os.makedirs(d_fast_b, exist_ok=True)
        with open(f_a, "rb") as f:
            sample_bytes = f.read()
        for i in range(485):
            sub = f"g{i // 50}"
            os.makedirs(os.path.join(d_fast_a, sub), exist_ok=True)
            os.makedirs(os.path.join(d_fast_b, sub), exist_ok=True)
            rel = os.path.join(sub, f"shot_{i:03d}.png")
            with open(os.path.join(d_fast_a, rel), "wb") as fa:
                fa.write(sample_bytes)
            with open(os.path.join(d_fast_b, rel), "wb") as fb:
                fb.write(sample_bytes)

        t0 = time.monotonic()
        rc, out, err = run_diff_subproc(d_fast_a, d_fast_b, "--fail-above", "0.0", "--json")
        elapsed_ms = (time.monotonic() - t0) * 1000.0
        assert rc == 0, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is True and d["mode"] == "dir"
        assert d["total"] == 485 and d["identical"] == 485 and d["changed"] == 0
        assert d["size_mismatch"] == 0 and d["above_threshold"] == 0
        assert d["added"] == [] and d["removed"] == [] and d["top_drifts"] == []
        assert d["exceeded_fail_above"] is False
        # (the wall clock only a guard against decoding them all again: a loaded runner's stall is no failure)
        assert elapsed_ms < 10000.0, f"fast path too slow: {elapsed_ms:.1f}ms"

        # 4. Directory with single-pixel drift (below ratio-threshold 0.02, fail-above 0.01 passes, 0.0 fails)
        d_s1 = os.path.join(tmp, "single_a")
        d_s2 = os.path.join(tmp, "single_b")
        encode_png_rgba(os.path.join(d_s1, "same.png"), w, h, base)
        encode_png_rgba(os.path.join(d_s2, "same.png"), w, h, base)
        one_px = mutate_pixels(base, w, [(0, 0)], (80, 50, 70, 255))
        encode_png_rgba(os.path.join(d_s1, "nested", "one.png"), w, h, base)
        encode_png_rgba(os.path.join(d_s2, "nested", "one.png"), w, h, one_px)
        # Non-PNG files must be ignored
        with open(os.path.join(d_s1, "notes.txt"), "w") as f:
            f.write("before")
        with open(os.path.join(d_s2, "extra.json"), "w") as f:
            f.write("{}")

        # 1/256 = 0.00390625 < 0.02
        rc, out, err = run_diff(d_s1, d_s2, "--fail-above", "0.01", "--json")
        assert rc == 0, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is True and d["total"] == 2 and d["identical"] == 1 and d["changed"] == 1
        assert d["above_threshold"] == 0 and d["exceeded_fail_above"] is False
        assert len(d["top_drifts"]) == 1
        td = d["top_drifts"][0]
        assert td["path"] == "nested/one.png" and td["same_size"] is True
        assert td["changed_pixels"] == 1 and td["max_delta"] == 50
        assert td["tile_max_ratio"] == td["changed_ratio"]

        rc, out, err = run_diff_subproc(d_s1, d_s2, "--fail-above", "0.0", "--json")
        assert rc == 2, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is False and d["exceeded_fail_above"] is True

        # 5. Mixed directory: above ratio-threshold, size_mismatch, added, removed, --top, --sbs
        d_m1 = os.path.join(tmp, "mix_a")
        d_m2 = os.path.join(tmp, "mix_b")
        sbs_dir = os.path.join(tmp, "mix_sbs")

        # same.png: identical
        encode_png_rgba(os.path.join(d_m1, "same.png"), w, h, base)
        encode_png_rgba(os.path.join(d_m2, "same.png"), w, h, base)
        # tiny.png: 1/256 = 0.39% (< 2%)
        encode_png_rgba(os.path.join(d_m1, "tiny.png"), w, h, base)
        encode_png_rgba(os.path.join(d_m2, "tiny.png"), w, h, one_px)
        # med.png: 16/256 = 6.25% (>= 2%)
        med_px = mutate_pixels(base, w, [(x, 0) for x in range(16)], (200, 50, 70, 255))
        encode_png_rgba(os.path.join(d_m1, "sub", "med.png"), w, h, base)
        encode_png_rgba(os.path.join(d_m2, "sub", "med.png"), w, h, med_px)
        # high.png: 64/256 = 25% (>= 2%)
        high_px = mutate_pixels(base, w, [(x, y) for y in range(4) for x in range(16)], (250, 50, 70, 255))
        encode_png_rgba(os.path.join(d_m1, "high.png"), w, h, base)
        encode_png_rgba(os.path.join(d_m2, "high.png"), w, h, high_px)
        # mismatch.png: 16x16 vs 20x16
        encode_png_rgba(os.path.join(d_m1, "mismatch.png"), w, h, base)
        encode_png_rgba(os.path.join(d_m2, "mismatch.png"), 20, 16, big)
        # removed.png & added.png
        encode_png_rgba(os.path.join(d_m1, "removed.png"), w, h, base)
        encode_png_rgba(os.path.join(d_m2, "added.png"), w, h, base)

        # Without --fail-above -> exit 0, top=3 keeps [mismatch.png, high.png, sub/med.png]
        rc, out, err = run_diff(d_m1, d_m2, "--ratio-threshold", "0.02", "--top", "3", "--sbs", sbs_dir, "--json")
        assert rc == 0, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is True and d["mode"] == "dir"
        assert d["total"] == 5
        assert d["identical"] == 1
        assert d["changed"] == 4
        assert d["size_mismatch"] == 1
        assert d["above_threshold"] == 3  # mismatch + high + sub/med
        assert d["added"] == ["added.png"]
        assert d["removed"] == ["removed.png"]
        assert d["exceeded_fail_above"] is False
        assert [e["path"] for e in d["top_drifts"]] == ["mismatch.png", "high.png", "sub/med.png"]

        # Verify --sbs only generated for same_size entries in top_drifts
        assert "sbs" not in d["top_drifts"][0]  # mismatch.png
        for e in d["top_drifts"][1:]:
            sbs_path = e["sbs"]
            assert os.path.isfile(sbs_path), f"missing sbs: {sbs_path}"
            with open(sbs_path, "rb") as sf:
                hdr = sf.read(24)
            sw, sh = struct.unpack(">II", hdr[16:24])
            assert sw == w * 3 + 8 and sh == h, (sw, sh)
        assert not os.path.exists(os.path.join(sbs_dir, "tiny.png"))  # excluded by --top 3

        # With --fail-above 0.5 -> still exit 2 because of added/removed/size_mismatch
        rc, out, err = run_diff(d_m1, d_m2, "--fail-above", "0.5", "--json")
        assert rc == 2, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is False and d["exceeded_fail_above"] is True

        # --top 0 still enforces --fail-above across all files
        rc, out, err = run_diff(d_m1, d_m2, "--top", "0", "--fail-above", "0.1", "--json")
        assert rc == 2, (rc, out, err)
        d = json.loads(out)
        assert d["top_drifts"] == [] and d["exceeded_fail_above"] is True

        # Human-readable output smoke check
        rc, out, err = run_diff_subproc(d_m1, d_m2, "--top", "2")
        assert rc == 0, (rc, out, err)
        assert "total=5" in out and "identical=1" in out and "changed=4" in out
        assert "size_mismatch=1" in out and "added=1" in out and "removed=1" in out
        assert "mismatch.png" in out and "high.png" in out

        # 6. Exact boundary: ratio_threshold uses >= while fail_above uses >
        d_b1 = os.path.join(tmp, "bnd_a")
        d_b2 = os.path.join(tmp, "bnd_b")
        encode_png_rgba(os.path.join(d_b1, "four.png"), w, h, base)
        encode_png_rgba(os.path.join(d_b2, "four.png"), w, h, changed_4)  # 4/256 = 0.015625
        rc, out, err = run_diff(d_b1, d_b2, "--ratio-threshold", "0.015625", "--fail-above", "0.015625", "--json")
        assert rc == 0, (rc, out, err)
        d = json.loads(out)
        assert d["above_threshold"] == 1 and d["exceeded_fail_above"] is False and d["ok"] is True

        # 7. Isolated added / removed / size_mismatch each trigger --fail-above 1.0
        for case_name in ("added", "removed", "size_mismatch"):
            da = os.path.join(tmp, f"iso_{case_name}_a")
            db = os.path.join(tmp, f"iso_{case_name}_b")
            os.makedirs(da, exist_ok=True)
            os.makedirs(db, exist_ok=True)
            if case_name == "added":
                encode_png_rgba(os.path.join(db, "x.png"), w, h, base)
            elif case_name == "removed":
                encode_png_rgba(os.path.join(da, "x.png"), w, h, base)
            else:
                encode_png_rgba(os.path.join(da, "x.png"), w, h, base)
                encode_png_rgba(os.path.join(db, "x.png"), 20, 16, big)
            rc, out, err = run_diff(da, db, "--fail-above", "1.0", "--json")
            assert rc == 2, (case_name, rc, out, err)
            d = json.loads(out)
            assert d["ok"] is False and d["exceeded_fail_above"] is True

        # 8. Empty directories -> ok: true, total=0, exit 0
        de1 = os.path.join(tmp, "empty_a")
        de2 = os.path.join(tmp, "empty_b")
        os.makedirs(de1, exist_ok=True)
        os.makedirs(de2, exist_ok=True)
        rc, out, err = run_diff(de1, de2, "--fail-above", "0.0", "--json")
        assert rc == 0, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is True and d["total"] == 0 and d["exceeded_fail_above"] is False

        # 9. Regression: --sbs / --out must never overwrite input PNGs (dir & single-file)
        d_sbs_a = os.path.join(tmp, "sbs_guard_a")
        d_sbs_b = os.path.join(tmp, "sbs_guard_b")
        p_sbs_a = os.path.join(d_sbs_a, "nested", "frame.png")
        p_sbs_b = os.path.join(d_sbs_b, "nested", "frame.png")
        encode_png_rgba(p_sbs_a, w, h, base)
        encode_png_rgba(p_sbs_b, w, h, changed_4)
        orig_a_bytes = open(p_sbs_a, "rb").read()
        orig_b_bytes = open(p_sbs_b, "rb").read()

        for bad_sbs in (d_sbs_a, d_sbs_b, os.path.join(d_sbs_a, "sub_sbs"), tmp):
            rc, out, err = run_diff(d_sbs_a, d_sbs_b, "--sbs", bad_sbs, "--fail-above", "0", "--json")
            assert rc == 1, (bad_sbs, rc, out, err)
            d = json.loads(out)
            assert d["ok"] is False and "overlap" in d["error"].lower()
            assert open(p_sbs_a, "rb").read() == orig_a_bytes
            assert open(p_sbs_b, "rb").read() == orig_b_bytes
        assert not os.path.exists(os.path.join(d_sbs_a, "sub_sbs"))

        # Symlink alias inside sibling --sbs dir pointing to an input file -> reject before writing anything
        sbs_alias = os.path.join(tmp, "sbs_alias")
        os.makedirs(os.path.join(sbs_alias, "nested"), exist_ok=True)
        os.symlink(p_sbs_a, os.path.join(sbs_alias, "nested", "frame.png"))
        rc, out, err = run_diff(d_sbs_a, d_sbs_b, "--sbs", sbs_alias, "--json")
        assert rc == 1, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is False and "overwrite" in d["error"].lower()
        assert open(p_sbs_a, "rb").read() == orig_a_bytes

        # Single-file --out / --sbs aliasing before/after -> reject with zero writes
        for flag in ("--out", "--sbs"):
            for target in (p_sbs_a, p_sbs_b):
                rc, out, err = run_diff(p_sbs_a, p_sbs_b, flag, target, "--json")
                assert rc == 1, (flag, target, rc, out, err)
                d = json.loads(out)
                assert d["ok"] is False and "overwrite" in d["error"].lower()
                assert open(p_sbs_a, "rb").read() == orig_a_bytes
                assert open(p_sbs_b, "rb").read() == orig_b_bytes

        # 9b. Regression: hard links (dir --sbs & single-file --out/--sbs) must not overwrite input
        sbs_hardlink = os.path.join(tmp, "sbs_hardlink")
        os.makedirs(os.path.join(sbs_hardlink, "nested"), exist_ok=True)
        hl_dir_target = os.path.join(sbs_hardlink, "nested", "frame.png")
        os.link(p_sbs_a, hl_dir_target)
        rc, out, err = run_diff(d_sbs_a, d_sbs_b, "--sbs", sbs_hardlink, "--fail-above", "0", "--json")
        assert rc == 1, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is False and "overwrite" in d["error"].lower()
        assert open(p_sbs_a, "rb").read() == orig_a_bytes

        hl_single_a = os.path.join(tmp, "hl_single_a.png")
        os.link(p_sbs_a, hl_single_a)
        for flag in ("--out", "--sbs"):
            rc, out, err = run_diff(p_sbs_a, p_sbs_b, flag, hl_single_a, "--json")
            assert rc == 1, (flag, rc, out, err)
            d = json.loads(out)
            assert d["ok"] is False and "overwrite" in d["error"].lower()
            assert open(p_sbs_a, "rb").read() == orig_a_bytes

        # 9c. Regression: case-insensitive aliases (APFS / NTFS) for dir --sbs and single-file --out/--sbs
        upper_dir = os.path.join(tmp, "SBS_GUARD_A")
        if os.path.exists(upper_dir) and os.path.samefile(upper_dir, d_sbs_a):
            for bad_case_sbs in (upper_dir, os.path.join(upper_dir, "new_sub")):
                rc, out, err = run_diff(d_sbs_a, d_sbs_b, "--sbs", bad_case_sbs, "--fail-above", "0", "--json")
                assert rc == 1, (bad_case_sbs, rc, out, err)
                d = json.loads(out)
                assert d["ok"] is False and "overlap" in d["error"].lower()
                assert open(p_sbs_a, "rb").read() == orig_a_bytes
            assert not os.path.exists(os.path.join(d_sbs_a, "new_sub"))

        upper_file = os.path.join(os.path.dirname(p_sbs_a), "FRAME.PNG")
        if os.path.exists(upper_file) and os.path.samefile(upper_file, p_sbs_a):
            for flag in ("--out", "--sbs"):
                rc, out, err = run_diff(p_sbs_a, p_sbs_b, flag, upper_file, "--json")
                assert rc == 1, (flag, rc, out, err)
                d = json.loads(out)
                assert d["ok"] is False and "overwrite" in d["error"].lower()
                assert open(p_sbs_a, "rb").read() == orig_a_bytes

        # 9d. Regression: symlinked subdir or dangling symlink inside --sbs must not create files in input tree
        sbs_sub_link = os.path.join(tmp, "sbs_sub_link")
        os.makedirs(sbs_sub_link, exist_ok=True)
        os.symlink(d_sbs_a, os.path.join(sbs_sub_link, "nested"))
        rc, out, err = run_diff(d_sbs_a, d_sbs_b, "--sbs", sbs_sub_link, "--fail-above", "0", "--json")
        assert rc == 1, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is False
        assert not os.path.exists(os.path.join(d_sbs_a, "frame.png"))

        sbs_sub_child = os.path.join(tmp, "sbs_sub_child")
        os.makedirs(sbs_sub_child, exist_ok=True)
        os.symlink(os.path.join(d_sbs_a, "sub_new"), os.path.join(sbs_sub_child, "nested"))
        rc, out, err = run_diff(d_sbs_a, d_sbs_b, "--sbs", sbs_sub_child, "--fail-above", "0", "--json")
        assert rc == 1, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is False
        assert not os.path.exists(os.path.join(d_sbs_a, "sub_new"))

        sbs_dangling = os.path.join(tmp, "sbs_dangling")
        os.makedirs(os.path.join(sbs_dangling, "nested"), exist_ok=True)
        os.symlink(
            os.path.join(d_sbs_a, "created_via_dangling.png"),
            os.path.join(sbs_dangling, "nested", "frame.png"),
        )
        rc, out, err = run_diff(d_sbs_a, d_sbs_b, "--sbs", sbs_dangling, "--fail-above", "0", "--json")
        assert rc == 1, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is False
        assert not os.path.exists(os.path.join(d_sbs_a, "created_via_dangling.png"))

        # 10. Regression: os.walk permission errors must fail with exit 1 (never silent total=0)
        if not hasattr(os, "geteuid") or os.geteuid() != 0:
            nested_dirs = [os.path.dirname(p_sbs_a), os.path.dirname(p_sbs_b)]
            try:
                for nd in nested_dirs:
                    os.chmod(nd, 0o000)
                rc, out, err = run_diff(d_sbs_a, d_sbs_b, "--fail-above", "0", "--json")
                assert rc == 1, (rc, out, err)
                d = json.loads(out)
                assert d["ok"] is False and "nested" in d["error"]
            finally:
                for nd in nested_dirs:
                    os.chmod(nd, 0o700)

        # 11. Regression: non-finite / out-of-range --ratio-threshold and --fail-above rejected with strict JSON
        def _reject_const(v):
            raise ValueError(f"non-standard JSON constant: {v}")

        for bad_val in ("nan", "inf", "-inf", "-0.1", "1.5"):
            for flag in ("--ratio-threshold", "--fail-above"):
                for pair in ((d_sbs_a, d_sbs_b), (p_sbs_a, p_sbs_b)):
                    rc, out, err = run_diff(pair[0], pair[1], f"{flag}={bad_val}", "--json")
                    assert rc == 1, (pair, flag, bad_val, rc, out, err)
                    d = json.loads(out, parse_constant=_reject_const)
                    assert d["ok"] is False and flag in d["error"]

        # 12. Regression: 0-byte & 24-byte truncated PNG files in byte-equal fast path fail with "Not a PNG file"
        d_bad_a = os.path.join(tmp, "bad_png_a")
        d_bad_b = os.path.join(tmp, "bad_png_b")
        os.makedirs(d_bad_a, exist_ok=True)
        os.makedirs(d_bad_b, exist_ok=True)
        for bd in (d_bad_a, d_bad_b):
            with open(os.path.join(bd, "empty.png"), "wb") as bf:
                bf.write(b"")
        rc, out, err = run_diff(d_bad_a, d_bad_b, "--fail-above", "0.1", "--json")
        assert rc == 1, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is False and "Not a PNG file" in d["error"]

        # 24-byte truncated PNG (only sig + IHDR width/height, missing rest of IHDR/IDAT/IEND)
        d_trunc_a = os.path.join(tmp, "trunc_png_a")
        d_trunc_b = os.path.join(tmp, "trunc_png_b")
        os.makedirs(d_trunc_a, exist_ok=True)
        os.makedirs(d_trunc_b, exist_ok=True)
        trunc_24 = open(p_sbs_a, "rb").read()[:24]
        for td in (d_trunc_a, d_trunc_b):
            with open(os.path.join(td, "trunc.png"), "wb") as tf:
                tf.write(trunc_24)
        rc, out, err = run_diff(d_trunc_a, d_trunc_b, "--fail-above", "0.1", "--json")
        assert rc == 1, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is False and "Not a PNG file" in d["error"]

        # 13. Regression: --ratio-threshold 0 counts identical pairs (fast-path & decoded) under >=
        d_zero_a = os.path.join(tmp, "zero_thresh_a")
        d_zero_b = os.path.join(tmp, "zero_thresh_b")
        encode_png_rgba(os.path.join(d_zero_a, "same_fast.png"), w, h, base)
        encode_png_rgba(os.path.join(d_zero_b, "same_fast.png"), w, h, base)
        encode_png_rgba(os.path.join(d_zero_a, "diff.png"), w, h, base)
        encode_png_rgba(os.path.join(d_zero_b, "diff.png"), w, h, changed_4)
        # Decoded-identical pair: same pixels, different PNG byte stream (appended tEXt chunk before IEND)
        p_dec_a = os.path.join(d_zero_a, "same_decoded.png")
        p_dec_b = os.path.join(d_zero_b, "same_decoded.png")
        encode_png_rgba(p_dec_a, w, h, base)
        raw_png = open(p_dec_a, "rb").read()
        import zlib as _zlib
        text_data = b"k\x00v"
        text_chunk = struct.pack(">I", len(text_data)) + b"tEXt" + text_data + struct.pack(">I", _zlib.crc32(b"tEXt" + text_data) & 0xFFFFFFFF)
        with open(p_dec_b, "wb") as fdb:
            fdb.write(raw_png[:-12] + text_chunk + raw_png[-12:])
        rc, out, err = run_diff(d_zero_a, d_zero_b, "--ratio-threshold", "0", "--json")
        assert rc == 0, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is True and d["total"] == 3 and d["identical"] == 2 and d["changed"] == 1
        assert d["above_threshold"] == 3, d

        # 14. Regression: single-file human-readable output avoids double-rounding tile_max_diff_ratio
        # 3x41 with 5 changed pixels: 5/123 = 0.0406504... -> 4.07% (not round(..., 6) -> 0.04065 -> 4.06%)
        p_r1 = os.path.join(tmp, "round_a.png")
        p_r2 = os.path.join(tmp, "round_b.png")
        base_3x41 = solid_rgba(3, 41, 20, 30, 40, 255)
        chg_3x41 = mutate_pixels(base_3x41, 3, [(0, 0), (1, 0), (2, 0), (0, 1), (1, 1)], (200, 30, 40, 255))
        encode_png_rgba(p_r1, 3, 41, base_3x41)
        encode_png_rgba(p_r2, 3, 41, chg_3x41)
        rc, out, err = run_diff(p_r1, p_r2)
        assert rc == 0, (rc, out, err)
        assert "changed=5/123 (4.07%), tile_max=4.07%@[0, 0, 3, 41]" in out, out

        # 15. Regression: symlink/.. in directory argument must resolve like the kernel (not lexical abspath)
        sym_root = os.path.join(tmp, "sym_dotdot")
        rel_before = os.path.join(sym_root, "release", "before")
        rel_after = os.path.join(sym_root, "release", "after")
        decoy_before = os.path.join(sym_root, "before")
        p_rb = os.path.join(rel_before, "nested", "frame.png")
        p_ra = os.path.join(rel_after, "nested", "frame.png")
        p_decoy = os.path.join(decoy_before, "nested", "frame.png")
        encode_png_rgba(p_rb, 3, 41, base_3x41)
        encode_png_rgba(p_ra, 3, 41, chg_3x41)
        encode_png_rgba(p_decoy, 3, 41, chg_3x41)
        cur_link = os.path.join(sym_root, "current")
        os.symlink(rel_after, cur_link)
        via_symlink_before = os.path.join(cur_link, "..", "before")

        rc, out, err = run_diff(via_symlink_before, rel_after, "--fail-above", "0", "--json")
        assert rc == 2, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is False and d["changed"] == 1 and d["identical"] == 0, d

        # Hard link inside --sbs pointing to real release/before/nested/frame.png must be rejected
        sbs_dotdot = os.path.join(sym_root, "sbs_hl")
        os.makedirs(os.path.join(sbs_dotdot, "nested"), exist_ok=True)
        os.link(p_rb, os.path.join(sbs_dotdot, "nested", "frame.png"))
        rb_orig = open(p_rb, "rb").read()
        rc, out, err = run_diff(via_symlink_before, rel_after, "--sbs", sbs_dotdot, "--fail-above", "0", "--json")
        assert rc == 1, (rc, out, err)
        d = json.loads(out)
        assert d["ok"] is False
        assert open(p_rb, "rb").read() == rb_orig

        print(f"OK: invar diff unit tests passed (485-file fast path: {elapsed_ms:.1f} ms)")


if __name__ == "__main__":
    main()
