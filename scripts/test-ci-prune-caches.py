"""Offline retention and API boundary tests."""

import importlib.util
import os
import time
import unittest
from contextlib import redirect_stdout
from datetime import datetime, timedelta, timezone
from pathlib import Path
from io import BytesIO, StringIO
from unittest.mock import patch
from urllib.parse import parse_qs, urlsplit

spec = importlib.util.spec_from_file_location("prune", Path(__file__).with_name("ci-prune-caches.py"))
p = importlib.util.module_from_spec(spec)
spec.loader.exec_module(p)
PIN = "a" * 40
HEAD = "b" * 40
DIGEST = "c" * 64
NOW = datetime.now(timezone.utc).replace(microsecond=0)
RECENT = NOW.isoformat().replace("+00:00", "Z")
OLD = (NOW - timedelta(days=5)).strftime("%Y-%m-%dT%H:%M:%SZ")
EDGE = (NOW - timedelta(hours=72)).strftime("%Y-%m-%dT%H:%M:%SZ")
RETIRED = "invar-pion-windows-x64-rt-v1-" + HEAD
ENV = "win25-vs2026-20261213.340.1"
CPU = "ubuntu26-123456abcdef"
TAIL = CPU + "-" + DIGEST + "-1-1"


STALE = (NOW - timedelta(hours=25)).isoformat().replace("+00:00", "Z")


def queued(i, created_at=STALE, updated_at=STALE):
    return dict(id=i, status="queued", created_at=created_at, updated_at=updated_at)


def item(i, key=RETIRED, **fields):
    return dict(dict(id=i, key=key, ref=p.MAIN, version=DIGEST, size_in_bytes=100,
                     created_at=OLD, last_accessed_at=OLD), **fields)


PINS = [item(i, prefix + PIN) for i, prefix in enumerate(p.TOOLS, 1)]


def eligible(*rows):
    return p.candidates(PINS + list(rows), PIN, NOW)


class Retention(unittest.TestCase):
    def test_pin_parse(self):
        valid = "  PION_SHA: " + PIN
        with patch.object(p, "git", return_value=valid):
            self.assertEqual(p.read_pin(), PIN)
        for other in ("", valid + "0", valid + "\n" + valid, "PION_SHA: " + HEAD, "# " + valid):
            with patch.object(p, "git", side_effect=[valid, other]), self.assertRaises(ValueError):
                p.read_pin()

    def test_missing_tool(self):
        for i in range(3):
            rows = PINS.copy()
            rows[i] = dict(rows[i], ref="refs/pull/1/merge")
            with self.assertRaises(ValueError):
                p.candidates(rows, PIN, NOW)

    def test_protected(self):
        for prefix in ("invar-webview2-v1-", "android-compile-jars-v1-", "linux-apt-debs-v5-",
                       "linux-apt-debs-webkit-v1-", "win-shaders-baked-ok-v1-", "unknown-", RETIRED):
            self.assertFalse(eligible(*(item(i, prefix + DIGEST) for i in range(4, 8))))
        linux_apt = "linux-apt-debs-v5-ubuntu26-gtk4-soup3-epoxy-mesa-ffmpeg-lld-ccache-gst"
        webkit = "linux-apt-debs-webkit-v1-ubuntu26-webkit6-xvfb-atspi"
        for key in (linux_apt, webkit, "invar-webview2-v1-" + DIGEST,
                    f"invar-win-embed-sources-v1-{DIGEST}-{PIN}", "invar-gpu-native-v1-" + PIN,
                    "android-compile-jars-v1-" + DIGEST, "win-shaders-baked-ok-v1-" + DIGEST):
            self.assertTrue(p.is_managed(key), key)
            self.assertFalse(eligible(item(4, key)), key)
        self.assertFalse(p.is_managed("unknown-" + DIGEST))
        for field, value in [("ref", "refs/heads/other"), ("version", ""), ("size_in_bytes", -1),
                             ("created_at", "bad"), ("last_accessed_at", None),
                             ("last_accessed_at", EDGE), ("last_accessed_at", "2099-01-01T00:00:00Z")]:
            self.assertFalse(eligible(item(4, **{field: value})))
        self.assertFalse(eligible(item(4, created_at=EDGE, last_accessed_at=EDGE)))
        self.assertTrue(eligible(item(4)))

    def test_toolchains(self):
        for prefix in (*p.TOOLS, p.WIN_BASE):
            rows = [item(i, prefix + f"{i:040x}") for i in range(5, 8)]
            self.assertEqual(eligible(item(4, prefix + PIN), *rows), rows[:1])

    def test_mesa(self):
        legacy = item(4, "mesa-shader-v3-" + TAIL)
        legacy_x64 = item(9, "mesa-shader-v3-" + TAIL + "-x64")
        a = item(5, "mesa-shader-v4-linux-native-" + TAIL)
        b = item(6, "mesa-shader-v4-linux-x86_64-" + TAIL)
        # Retired mesa-shader-v3 entries qualify once >=72h unaccessed even without v4 pair coverage.
        self.assertEqual(eligible(legacy), [legacy])
        self.assertEqual(eligible(legacy_x64, a), [legacy_x64])
        self.assertFalse(eligible(dict(legacy, last_accessed_at=EDGE), a, b))
        self.assertEqual(eligible(a, b, dict(a, id=7), dict(a, id=8)), [a])

    def test_windows_groups(self):
        edge_1h = (NOW - timedelta(hours=1)).strftime("%Y-%m-%dT%H:%M:%SZ")
        recent_2h = (NOW - timedelta(hours=2)).strftime("%Y-%m-%dT%H:%M:%SZ")
        for prefix in ("win-shaders-bake-bin-v1-", "win-shaders-bin-v5-", "win-host-tests-bin-v1-"):
            rows = [item(i, prefix + ENV + "-" + f"{i:064x}",
                         created_at=recent_2h, last_accessed_at=recent_2h) for i in range(4, 7)]
            other = item(7, prefix + ENV.replace("340", "335") + "-" + DIGEST)
            # Does not wait 72h: oldest beyond newest 2 is eligible once past 1h grace.
            self.assertEqual(eligible(*rows, other), rows[:1])
            fresh = dict(rows[0], last_accessed_at=edge_1h)
            self.assertFalse(eligible(fresh, *rows[1:], other))
        for env_fp in (ENV, "win22-20261213.394.1"):
            rows = [item(i, "invar-win-vcvars-v1-" + env_fp + "-" + f"{i:064x}") for i in range(4, 7)]
            other = item(7, "invar-win-vcvars-v1-" + env_fp.replace("13", "12") + "-" + DIGEST)
            self.assertEqual(eligible(*rows, other), rows[:1], env_fp)

    def test_non_main_stale(self):
        old_8d = (NOW - timedelta(days=8)).strftime("%Y-%m-%dT%H:%M:%SZ")
        edge_7d = (NOW - timedelta(hours=168)).strftime("%Y-%m-%dT%H:%M:%SZ")
        stale_nm = item(4, "unknown-pr-cache", ref="refs/pull/42/merge",
                        created_at=old_8d, last_accessed_at=old_8d)
        border_nm = item(5, "unknown-pr-cache", ref="refs/pull/43/merge",
                         created_at=old_8d, last_accessed_at=edge_7d)
        recent_nm = item(6, "unknown-pr-cache", ref="refs/pull/44/merge",
                         created_at=OLD, last_accessed_at=OLD)
        # Non-main stale >=168h is deleted even if key is unrecognized, before main retired/rolling.
        self.assertEqual(eligible(item(7), stale_nm, border_nm, recent_nm), [stale_nm, item(7)])
        # Invalid ref or missing size still skipped.
        self.assertFalse(eligible(dict(stale_nm, ref=""), dict(stale_nm, size_in_bytes=0)))

    def test_other_rolling(self):
        linux = "linux-x86_64-ubuntu26-cc-Ubuntu-15.2.0-16ubuntu1-15.2.0--"
        mac = "macos-arm64-macos15-Apple-clang-version-17.0.0-clang-170-"
        for key in ("ccache-v1-" + linux + DIGEST, "native-host-v5-" + linux + DIGEST,
                    "pion-cstub-v1-" + linux + DIGEST,
                    "pion-cstub-v1-" + linux + DIGEST + "-run-1-1",
                    "pion-cstub-v1-" + mac + "mac15.5--" + DIGEST,
                    "pion-cstub-cdylib-v2-" + mac + "mac15.5--" + DIGEST,
                    "pion-qbe-rt-v3-" + linux + DIGEST,
                    "pion-qbe-rt-v4-" + mac + DIGEST,
                    "invar-win-embed-cas-v2-" + PIN + "-" + DIGEST,
                    "invar-win-cstub-v1-clang-version-20.1.8-vc14.44.35207-sdk10.0.26100.0-" + DIGEST,
                    "pion-cas-v6-" + linux + DIGEST + "-" + DIGEST + "-full-run-1-1"):
            rows = [item(i, key) for i in range(4, 7)]
            self.assertEqual(eligible(*rows), rows[:1], key)

    def test_limits_and_order(self):
        rows = [item(i) for i in range(4, 130)]
        self.assertEqual(len(p.batch(rows)), 120)
        large = item(131, size_in_bytes=1024 * 1024**2)
        self.assertEqual(p.batch(eligible(*rows, large)), [large])
        self.assertEqual(p.batch([dict(large, size_in_bytes=1025 * 1024**2)]), [])
        tools = [item(i, p.WIN_BASE + f"{i:040x}", size_in_bytes=200) for i in range(140, 143)]
        self.assertEqual(eligible(*tools, rows[0]), [rows[0], tools[0]])


    def test_seed_keys(self):
        base = "pion-cas-v6-linux-web-ubuntu26-cc-Ubuntu-15.2.0-16ubuntu1-15.2.0--"
        for suffix in ("full-seed", "partial-seed-preseed", "full-seed-preseed", "partial-seed"):
            key = f"{base}{DIGEST}-{DIGEST}-{suffix}"
            rows = [item(i, f"{key}-{i}-1") for i in range(4, 7)]
            self.assertEqual(eligible(*rows), rows[:1])
            rows[0]["last_accessed_at"] = EDGE
            self.assertFalse(eligible(*rows))

    def test_rate_limit(self):
        with patch.dict(os.environ, GH_TOKEN="test"), patch.object(p, "urlopen") as request:
            response = request.return_value
            response.headers = {"X-RateLimit-Remaining": "199"}
            with self.assertRaises(p.BudgetExpired):
                p.api("actions/caches", time.monotonic() + 20)
            response.headers["X-RateLimit-Remaining"] = "200"
            response.read.return_value = b"{}"
            self.assertEqual(p.api("actions/caches", time.monotonic() + 20), {})
            self.assertEqual(request.call_args.kwargs["timeout"], 15)
            request.side_effect = p.HTTPError("https://api.github.com", 403, "quota",
                                             {"X-RateLimit-Remaining": "0"}, BytesIO())
            with self.assertRaises(p.BudgetExpired):
                p.api("actions/caches", time.monotonic() + 20)
            request.side_effect = p.HTTPError("https://api.github.com", 429, "too many",
                                             {"X-RateLimit-Remaining": "500"}, BytesIO())
            with self.assertRaises(p.BudgetExpired):
                p.api("actions/caches", time.monotonic() + 20)
            request.side_effect = p.HTTPError("https://api.github.com", 403, "forbidden",
                                             {"X-RateLimit-Remaining": "500", "Retry-After": "60"}, BytesIO())
            with self.assertRaises(p.BudgetExpired):
                p.api("actions/caches", time.monotonic() + 20)
            request.side_effect = p.HTTPError(
                "https://api.github.com", 403, "forbidden",
                {"X-RateLimit-Remaining": "500"},
                BytesIO(b'{"message":"You have exceeded a secondary rate limit."}'))
            with self.assertRaises(p.BudgetExpired):
                p.api("actions/caches", time.monotonic() + 20)
            request.side_effect = p.HTTPError(
                "https://api.github.com", 403, "forbidden",
                {"X-RateLimit-Remaining": "500"},
                BytesIO(b'{"message":"Resource not accessible by integration"}'))
            with self.assertRaises(p.HTTPError):
                p.api("actions/caches", time.monotonic() + 20)

    def test_deadline(self):
        with patch.object(p, "urlopen") as request:
            with self.assertRaises(p.BudgetExpired):
                p.api("actions/caches/4", time.monotonic(), "DELETE")
            request.assert_not_called()

    def test_retired(self):
        linux = "linux-x86_64-ubuntu26-cc-Ubuntu-15.2.0-16ubuntu1-15.2.0--"
        mac = "macos-arm64-macos15-Apple-clang-version-17.0.0-clang-170-"
        apt = "ubuntu26-gtk4-soup3-epoxy-mesa-ffmpeg-lld"
        for key in ("mesa-shader-v2-" + TAIL, "mesa-shader-v3-" + TAIL, "mesa-shader-v3-" + TAIL + "-x64",
                    "win-shaders-bin-v4-" + ENV + "-" + DIGEST,
                    "linux-apt-debs-v3-" + apt, "linux-apt-debs-v4-" + apt + "-ccache",
                    "linux-apt-debs-webkit-v1-ubuntu26-webkit6-xvfb",
                    "native-host-v4-" + linux + DIGEST, "native-host-v3-" + mac + "ios18.5--mac15.5--" + DIGEST,
                    "pion-v6-linux-x86_64-" + HEAD, "pion-v6-macos-arm64-" + HEAD,
                    "pion-v5-linux-x86_64-" + HEAD, "pion-v5-macos-arm64-" + HEAD,
                    "win-shaders-bin-v2-" + ENV + "-" + DIGEST,
                    "pion-tree-v2-" + linux + DIGEST, "pion-tree-v2-" + mac + DIGEST,
                    "pion-cstub-cdylib-v1-" + mac + "mac15.5--" + DIGEST, RETIRED):
            self.assertTrue(eligible(item(4, key)), key)
            self.assertFalse(eligible(item(4, key + "-extra")))
            self.assertFalse(eligible(item(4, key, last_accessed_at=EDGE)))


class Maintenance(unittest.TestCase):
    def setUp(self):
        env = dict(GITHUB_REPOSITORY=p.REPO, GITHUB_REF=p.MAIN, GITHUB_RUN_ID="99",
                   GITHUB_SHA=HEAD, JOB_START_EPOCH=str(int(time.time())), DRY_RUN="false")
        self.enterContext(patch.dict(os.environ, env, clear=True))
        self.enterContext(patch.object(p, "git", return_value=HEAD))
        self.enterContext(patch.object(p, "read_pin", return_value=PIN))
        self.enterContext(patch.object(p, "api", side_effect=self.fake))
        self.rows = PINS + [item(4), item(5)]
        self.deleted = []
        self.head = HEAD
        self.queued = []
        self.running = [dict(id=99, status="in_progress")]
        self.change = None

    def fake(self, path, deadline, method="GET"):
        if method == "DELETE":
            ident = int(path.rsplit("/", 1)[1])
            self.deleted.append(path)
            self.rows = [r for r in self.rows if r["id"] != ident]
            if self.change:
                self.change()
        elif path.startswith("actions/runs?"):
            params = parse_qs(urlsplit(path).query)
            self.assertEqual(params["per_page"], ["100"])
            runs = {"queued": self.queued, "in_progress": self.running}[params["status"][0]]
            return dict(total_count=len(runs), workflow_runs=runs)
        elif path == "git/ref/heads/main":
            return {"object": {"sha": self.head}}
        else:
            self.assertTrue(path.startswith("actions/caches?"))
            params = parse_qs(urlsplit(path).query)
            self.assertEqual(params["per_page"], ["100"])
            rows = self.rows
            if "ref" in params:
                rows = [r for r in rows if r["ref"] == params["ref"][0]]
            if "key" in params:
                self.assertIn("ref", params)
                prefix = params["key"][0]
                rows = [r for r in rows if r["key"].startswith(prefix)]
            start = (int(params.get("page", ["1"])[0]) - 1) * 100
            return dict(total_count=len(rows), actions_caches=[r.copy() for r in rows[start:start + 100]])

    def test_apply_and_dry(self):
        for value in ("true", "", "False"):
            os.environ["DRY_RUN"] = value
            p.run()
            self.assertFalse(self.deleted)
        os.environ["DRY_RUN"] = "false"
        p.run()
        self.assertEqual(self.deleted, ["actions/caches/4", "actions/caches/5"])

    def test_context(self):
        for field in ("GITHUB_REPOSITORY", "GITHUB_REF", "GITHUB_SHA"):
            with patch.dict(os.environ, {field: "other"}), self.assertRaises(ValueError):
                p.run()
        with patch.dict(os.environ, JOB_START_EPOCH=str(int(time.time()) - 150)), self.assertRaises(TimeoutError):
            p.run()
        self.assertFalse(self.deleted)

    def test_stale_queue(self):
        tools = [item(i, p.WIN_BASE + f"{i:040x}", size_in_bytes=200) for i in range(6, 9)]
        self.rows = PINS + [item(4), item(5)] + tools
        self.queued = [queued(97), queued(98)]
        with patch("builtins.print") as log:
            p.run()
        for ident in (97, 98):
            log.assert_any_call(f"Ignoring stale queued run {ident}")
        self.assertEqual(self.deleted, ["actions/caches/4", "actions/caches/5", "actions/caches/6"])

    def test_busy_skips_toolchains_only(self):
        tools = [item(i, p.WIN_BASE + f"{i:040x}", size_in_bytes=200) for i in range(6, 9)]
        rolling = [item(i, f"native-host-v5-linux-x86_64-ubuntu26-cc-Ubuntu-15.2.0-16ubuntu1-15.2.0--{i:064x}")
                   for i in range(10, 13)]
        self.rows = PINS + [item(4)] + rolling + tools
        self.queued = [queued(97), queued(96, updated_at=RECENT)]
        p.run()
        self.assertEqual(self.deleted, ["actions/caches/4", "actions/caches/10"])
        self.deleted.clear()
        self.rows = PINS + [item(5)] + tools
        self.queued.clear()
        self.running.append(dict(queued(98), status="in_progress"))
        p.run()
        self.assertEqual(self.deleted, ["actions/caches/5"])

    def test_non_main_maintenance_and_verify_ttl(self):
        old_8d = (NOW - timedelta(days=8)).strftime("%Y-%m-%dT%H:%M:%SZ")
        old_5d = (NOW - timedelta(days=5)).strftime("%Y-%m-%dT%H:%M:%SZ")
        recent_2h = (NOW - timedelta(hours=2)).strftime("%Y-%m-%dT%H:%M:%SZ")
        nm_stale = item(10, "pr-foo-" + DIGEST, ref="refs/pull/99/merge",
                        created_at=old_8d, last_accessed_at=old_8d)
        nm_tool = item(11, p.WIN_BASE + HEAD, ref="refs/pull/100/merge",
                       created_at=old_8d, last_accessed_at=old_8d)
        nm_keep = item(12, "pr-keep-" + DIGEST, ref="refs/pull/101/merge",
                       created_at=old_5d, last_accessed_at=old_5d)
        wb_rows = [item(i, "win-host-tests-bin-v1-" + ENV + "-" + f"{i:064x}",
                        created_at=recent_2h, last_accessed_at=recent_2h) for i in range(20, 23)]
        self.rows = PINS + [nm_stale, nm_tool, nm_keep] + wb_rows
        self.running.append(dict(queued(98), status="in_progress"))
        p.run()
        # Busy main skips main toolchains only; stale non-main (even matching WIN_BASE) and win-bin >keep-2 run.
        self.assertEqual(self.deleted, ["actions/caches/10", "actions/caches/11", "actions/caches/20"])
        self.assertFalse(p.verify_entry(nm_keep, 0))

    def test_queue_boundary(self):
        for seconds in (-1, 0, 1):
            stamp = (NOW - timedelta(hours=24) + timedelta(seconds=seconds)).isoformat().replace("+00:00", "Z")
            for field in ("created_at", "updated_at"):
                with self.subTest(seconds=seconds, field=field):
                    self.queued = [queued(98, **{field: stamp})]
                    self.assertEqual(p.idle(time.monotonic() + 30, 99, HEAD, now=NOW), seconds < 0)

    def test_invalid_queue_timestamp(self):
        for field in ("created_at", "updated_at"):
            for value in (None, "not UTC", "2026-02-30T00:00:00Z"):
                with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                    self.queued = [queued(98, **{field: value})]
                    p.run()
        self.assertFalse(self.deleted)

    def test_transient_run_count(self):
        p.api.side_effect = [dict(total_count=1, workflow_runs=[]), dict(total_count=0, workflow_runs=[]),
                             dict(total_count=1, workflow_runs=self.running), {"object": {"sha": HEAD}}]
        with patch.object(p.time, "sleep") as sleep:
            self.assertTrue(p.idle(time.monotonic() + 30, 99, HEAD))
        sleep.assert_called_once_with(2)
        self.assertEqual(p.api.call_args_list[0].args[0], p.api.call_args_list[1].args[0])
        self.assertEqual(p.api.call_count, 4)

    def test_inconsistent_runs_skip_toolchains(self):
        tools = [item(i, p.WIN_BASE + f"{i:040x}", size_in_bytes=200) for i in range(6, 9)]
        self.rows = PINS + [item(4)] + tools
        for count, runs in ((1, []), (101, [queued(i) for i in range(101)]), (1, self.running)):
            with self.subTest(count=count), patch.object(p.time, "sleep") as sleep, patch("builtins.print") as log:
                self.deleted.clear()
                self.rows = PINS + [item(4)] + tools
                base_fake = self.fake
                bad_runs = [dict(total_count=count, workflow_runs=runs)] * 2

                def side(path, deadline, method="GET"):
                    if path.startswith("actions/runs?"):
                        return bad_runs.pop(0)
                    return base_fake(path, deadline, method)

                p.api.side_effect = side
                self.assertIsNone(p.run())
                sleep.assert_called_once_with(2)
                log.assert_any_call("Inconsistent workflow runs, deferring toolchain maintenance")
                self.assertEqual(self.deleted, ["actions/caches/4"])

    def test_no_time_for_retry(self):
        p.api.side_effect = [dict(total_count=1, workflow_runs=[])]
        with patch.object(p.time, "sleep") as sleep:
            self.assertFalse(p.idle(time.monotonic() + 2, 99, HEAD))
        sleep.assert_not_called()
        self.assertEqual(p.api.call_count, 1)

    def test_busy_before_toolchain_delete(self):
        tools = [item(i, p.WIN_BASE + f"{i:040x}", size_in_bytes=200) for i in range(6, 9)]
        self.rows = PINS + [item(4)] + tools
        self.change = lambda: self.running.append(dict(queued(98), status="in_progress"))
        p.run()
        self.assertEqual(self.deleted, ["actions/caches/4"])

    def test_toolchain_idle_recheck_throttled(self):
        # 7 entries under WIN_BASE (keep-2 preserves 11 and 12) -> 5 eligible (6..10).
        tools = [item(i, p.WIN_BASE + f"{i:040x}", size_in_bytes=200) for i in range(6, 13)]
        self.rows = PINS + tools
        run_checks = []
        clock = [100.0]
        base_fake = self.fake

        def side(path, deadline, method="GET"):
            if path.startswith("actions/runs?status=queued"):
                run_checks.append(clock[0])
                # Simulate the 2nd check (first toolchain delete) taking 2.0s before returning,
                # verifying last_idle_check is stamped after runs_idle() completes.
                if len(run_checks) == 2:
                    res = base_fake(path, deadline, method)
                    clock[0] += 2.0
                    return res
            return base_fake(path, deadline, method)

        def advance_on_delete():
            if len(self.deleted) == 1:
                # Turn busy immediately after the 1st delete: deletes within the <=5.0s window
                # reuse allow_toolchains, then the recheck at threshold stops remaining deletes.
                self.running.append(dict(queued(98), status="in_progress"))
                clock[0] += 1.0  # 103.0 (+1.0s since post-return 102.0)
            else:
                clock[0] += 2.0  # 105.0 (+3.0s since 102.0, though +5.0s since 100.0), then 107.0 (+5.0s)

        self.change = advance_on_delete
        p.api.side_effect = side
        with patch.object(p.time, "monotonic", side_effect=lambda: clock[0]):
            p.run()
        self.assertEqual(self.deleted, ["actions/caches/6", "actions/caches/7", "actions/caches/8"])
        self.assertEqual(run_checks, [100.0, 100.0, 107.0])

    def test_changed_entry_skips(self):
        self.rows = PINS + [item(4), item(5), item(6)]
        self.change = lambda: next(r for r in self.rows if r["id"] == 5).update(last_accessed_at=EDGE)
        p.run()
        self.assertEqual(self.deleted, ["actions/caches/4", "actions/caches/6"])

    def test_delete_404_skips(self):
        base_fake = self.fake

        def side(path, deadline, method="GET"):
            if method == "DELETE" and path == "actions/caches/4":
                raise p.HTTPError("https://api.github.com", 404, "not found", {}, BytesIO())
            return base_fake(path, deadline, method)

        p.api.side_effect = side
        p.run()
        self.assertEqual(self.deleted, ["actions/caches/5"])

    def test_delete_500_raises(self):
        base_fake = self.fake

        def side(path, deadline, method="GET"):
            if method == "DELETE" and path == "actions/caches/4":
                raise p.HTTPError("https://api.github.com", 500, "server error", {}, BytesIO())
            return base_fake(path, deadline, method)

        p.api.side_effect = side
        with self.assertRaises(p.HTTPError):
            p.run()
        self.assertEqual(self.deleted, [])

    def test_metadata(self):
        row = item(4)
        for field, value in dict(id=42, key=RETIRED + "-extra", ref="refs/heads/dev",
                                 version="f" * 64, size_in_bytes=1, created_at=EDGE,
                                 last_accessed_at=EDGE).items():
            self.rows = [dict(row, **{field: value})]
            self.assertFalse(p.verify_entry(row, 0))
        self.rows = []
        self.assertFalse(p.verify_entry(row, 0))
        self.rows = [row, row]
        with self.assertRaisesRegex(ValueError, "Duplicate cache identity"):
            p.verify_entry(row, 0)
        p.api.side_effect = [dict(total_count=2, actions_caches=[row])]
        self.assertFalse(p.verify_entry(row, 0))
        p.api.side_effect = [dict(total_count="bad", actions_caches=[row])]
        with self.assertRaises(ValueError):
            p.verify_entry(row, 0)

    def test_batch_requests(self):
        self.rows = (PINS
                     + [item(i, f"invar-pion-windows-x64-rt-v1-{i:040x}") for i in range(4, 130)]
                     + [item(i, "unknown") for i in range(130, 653)])
        with patch("builtins.print"):
            p.run()
        self.assertEqual(len(self.deleted), 120)
        # 1 pre-check, 2 run checks, 7 pages, 1 post-snapshot ref check, 120 GET/ref/DELETE triples
        self.assertEqual(p.api.call_count, 371)

    def test_head_moved_before_next_delete(self):
        self.rows = PINS + [item(i) for i in range(4, 11)]
        self.change = lambda: setattr(self, "head", PIN)
        self.assert_deferred([4])

    def assert_deferred(self, ids):
        output = StringIO()
        with redirect_stdout(output):
            self.assertIsNone(p.run())
        self.assertIn("Main moved, deferring maintenance", output.getvalue().splitlines())
        self.assertEqual(self.deleted, [f"actions/caches/{i}" for i in ids])
        # The ref check must be the last request, before any further verification or deletion.
        self.assertEqual(p.api.call_args.args[0], "git/ref/heads/main")

    def test_head_moved_between_verify_and_delete(self):
        self.rows = PINS + [item(4), item(5)]
        base_fake = self.fake

        def side(path, deadline, method="GET"):
            res = base_fake(path, deadline, method)
            if path.startswith("actions/caches?") and "key=" in path:
                self.head = PIN
            return res

        p.api.side_effect = side
        self.assert_deferred([])

    def test_head_moved_before_snapshot(self):
        self.head = PIN
        with patch.object(p, "snapshot_all") as snapshot:
            self.assert_deferred([])
            snapshot.assert_not_called()

    def test_head_moved_after_snapshot(self):
        snapshot = p.snapshot_all

        def move(deadline):
            rows = snapshot(deadline)
            self.head = PIN
            return rows

        with patch.object(p, "snapshot_all", side_effect=move):
            self.assert_deferred([])

    def test_invalid_main_sha(self):
        for value in (None, 123, "g" * 40, PIN[:-1], PIN + "0"):
            with self.subTest(value=value), self.assertRaisesRegex(ValueError, "Invalid main SHA"):
                self.head = value
                p.run()
        self.assertFalse(self.deleted)

    def test_invalid_main_response(self):
        for ref in (None, {}, {"object": None}, {"object": {}}):
            with self.subTest(ref=ref), self.assertRaisesRegex(ValueError, "Invalid main SHA"):
                p.api.side_effect = [ref]
                p.run()
        self.assertFalse(self.deleted)

    def test_snapshot_concurrent_change_defers(self):
        first = dict(total_count=101, actions_caches=[item(i) for i in range(1, 101)])
        for count, page in ((102, [item(101)]), (101, [item(1)]), (101, [])):
            with self.subTest(count=count, len=len(page)):
                p.api.side_effect = [{"object": {"sha": HEAD}},
                                     dict(total_count=0, workflow_runs=[]),
                                     dict(total_count=1, workflow_runs=self.running),
                                     first, dict(total_count=count, actions_caches=page)]
                output = StringIO()
                with redirect_stdout(output):
                    self.assertIsNone(p.run())
                self.assertIn("deferring maintenance", output.getvalue())
                self.assertFalse(self.deleted)

    def test_pagination_bad_data_raises(self):
        first = dict(total_count=101, actions_caches=[item(i) for i in range(1, 101)])
        for bad in (dict(total_count=101, actions_caches=[item(101, ref="refs/heads/dev")]),
                    dict(total_count="bad", actions_caches=[]),
                    dict(total_count=-1, actions_caches=[]),
                    dict(total_count=101, actions_caches="bad")):
            p.api.side_effect = [first, bad]
            with self.assertRaises(ValueError):
                p.snapshot(0)


if __name__ == "__main__":
    unittest.main()
