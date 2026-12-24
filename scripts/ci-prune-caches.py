"""Bounded maintenance of main Actions caches. Only recognized key shapes qualify."""

import json
import os
import re
import subprocess
import time
from collections import defaultdict
from datetime import datetime, timedelta, timezone
from urllib.error import HTTPError
from urllib.parse import urlencode
from urllib.request import Request, urlopen

REPO = "AFK-surf/invar"
MAIN = "refs/heads/main"
IDLE_RECHECK_S = 5.0
TOOLS = ("pion-v7-linux-x86_64-", "pion-v7-macos-arm64-", "invar-pion-windows-x64-rt-v2-")
WIN_BASE = "invar-pion-windows-x64-"
SHA = r"[0-9a-f]{40}"
TOOLCHAIN_KEY = re.compile(rf"(?:{'|'.join(re.escape(p) for p in (*TOOLS, WIN_BASE))}){SHA}")
HASH = r"[0-9a-f]{64}"
WIN = r"win[0-9]+-vs[0-9]+-[0-9]{8}\.[0-9]+\.[0-9]+"
LINUX = r"linux-x86_64-ubuntu26-cc-Ubuntu-[0-9.]+-[0-9]+ubuntu[0-9.]+-[0-9.]+-"
MAC = r"macos-arm64-macos15-Apple-clang-version-[0-9.]+-clang-[0-9]+"
SDK = r"-ios[0-9.]+--mac[0-9.]+-"
PLATFORM = r"ubuntu[0-9]+-[0-9a-f]{12}"
RUN = r"-[0-9]+-[0-9]+"
RETIRED = re.compile(
    rf"mesa-shader-v2-ubuntu26-[0-9a-f]{{12}}-{HASH}{RUN}"
    rf"|mesa-shader-v3-{PLATFORM}-{HASH}{RUN}(?:-x64)?"
    rf"|win-shaders-bin-v4-{WIN}-{HASH}"
    r"|linux-apt-debs-(?:v3-ubuntu26-gtk4-soup3-epoxy-mesa-ffmpeg-lld"
    r"|v4-ubuntu26-gtk4-soup3-epoxy-mesa-ffmpeg-lld-ccache)"
    rf"|native-host-(?:v4-{LINUX}|v3-{MAC}{SDK})-{HASH}"
    rf"|pion-v6-(?:linux-x86_64|macos-arm64)-{SHA}"
    rf"|pion-tree-v2-(?:{LINUX}|{MAC})-{HASH}"
    rf"|pion-cstub-cdylib-v1-{MAC}-mac[0-9.]+--{HASH}"
    rf"|{WIN_BASE}rt-v1-{SHA}"
)
MESA = re.compile(rf"mesa-shader-v4-(linux-native|linux-x86_64)-({PLATFORM})-{HASH}{RUN}")
WEB = LINUX.replace("x86_64", "web")
# Capture the restore namespace, excluding source hashes and run numbers.
ROLLING = (
    rf"(win-shaders-bake-bin-v1-{WIN})-{HASH}",
    rf"(win-shaders-bin-v5-{WIN})-(?:{SHA}-)?{HASH}",
    rf"(win-host-tests-bin-v1-{WIN})-{HASH}",
    rf"(invar-win-embed-cas-v2-{SHA})-{HASH}",
    rf"(invar-win-cstub-v1-clang-version-[0-9.]+-vc[0-9.]+-sdk[0-9.]+)-{HASH}",
    rf"(invar-win-vcvars-v1-win[0-9]+-(?:vs[0-9]+-)?[0-9]{{8}}\.[0-9]+\.[0-9]+)-{HASH}",
    rf"(native-host-v4-{MAC}{SDK}|native-host-v5-{LINUX}|ccache-v1-{LINUX})-{HASH}",
    rf"(pion-cstub-v1-{LINUX}|pion-cstub-v1-{MAC}-mac[0-9.]+-|pion-cstub-cdylib-v2-{MAC}-mac[0-9.]+-)-{HASH}",
    rf"(pion-cas-v6-(?:{LINUX}|{WEB}|{MAC})-{HASH})-{HASH}-(?:full|partial)(?:-run|-seed(?:-preseed)?)?{RUN}",
)


def git(*args):
    return subprocess.check_output(["git", *args], text=True, timeout=5).strip()


def read_pin():
    pins = []
    for name in ("ci", "win-shaders"):
        body = git("show", f"HEAD:.github/workflows/{name}.yml")
        lines = re.findall(r"^[ \t]*PION_SHA:([^\n]*)", body, re.M)
        if len(lines) != 1 or not re.fullmatch(SHA, lines[0].strip()):
            raise ValueError(f"Invalid Pion pin in {name}")
        pins.append(lines[0].strip())
    if pins[0] != pins[1]:
        raise ValueError("Pion pins disagree")
    return pins[0]


def timestamp(value):
    if not isinstance(value, str) or not re.fullmatch(
            r"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}(?:\.[0-9]{1,6})?Z", value):
        raise ValueError("Invalid UTC timestamp")
    return datetime.fromisoformat(value[:-1] + "+00:00")


def candidates(rows, pin, now):
    needed = {prefix + pin for prefix in TOOLS}
    protected = needed | {WIN_BASE + pin}
    groups = defaultdict(list)
    ready = []
    cutoff = now - timedelta(hours=72)
    for row in rows:
        if row["ref"] != MAIN:
            continue
        key, version = row["key"], row["version"]
        try:
            created = timestamp(row["created_at"])
            accessed = timestamp(row["last_accessed_at"])
        except (KeyError, TypeError, ValueError):
            continue
        size = row["size_in_bytes"]
        if (type(size) is not int or size <= 0 or not re.fullmatch(HASH, version)
                or not created <= accessed <= now):
            continue
        needed.discard(key)
        old = accessed < cutoff and key not in protected
        if RETIRED.fullmatch(key):
            if old:
                ready.append(row)
        else:
            if match := MESA.fullmatch(key):
                group = match.groups()
            else:
                group = next((p for p in (*TOOLS, WIN_BASE) if re.fullmatch(p + SHA, key)), None)
                if not group:
                    group = next((m[1] for pattern in ROLLING if (m := re.fullmatch(pattern, key))), None)
            if group:
                groups[group, version].append((created, row["id"], old, row))
    if needed:
        raise ValueError("Missing current toolchain cache")
    for entries in groups.values():
        ready.extend(row for _, _, old, row in sorted(entries, reverse=True)[2:] if old)
    return sorted(ready, key=lambda r: (not RETIRED.fullmatch(r["key"]), -r["size_in_bytes"], r["id"]))


def batch(rows):
    result = []
    left = 1024 * 1024**2
    for row in rows:
        if row["size_in_bytes"] <= left:
            result.append(row)
            left -= row["size_in_bytes"]
            if len(result) == 120:
                break
    return result


class BudgetExpired(Exception):
    pass


class ConcurrentChange(Exception):
    pass


def is_toolchain(key):
    return bool(TOOLCHAIN_KEY.fullmatch(key))


def api(path, deadline, method="GET"):
    remaining = deadline - time.monotonic()
    if remaining < 1:
        raise BudgetExpired("Maintenance budget exhausted")
    request = Request(f"https://api.github.com/repos/{REPO}/{path}", method=method, headers={
        "Accept": "application/vnd.github+json",
        "X-GitHub-Api-Version": "2022-11-28",
    })
    request.add_unredirected_header("Authorization", "Bearer " + os.environ["GH_TOKEN"])
    try:
        response = urlopen(request, timeout=min(15, remaining))
    except HTTPError as error:
        with error:
            headers = error.headers or {}
            if error.code == 429 or headers.get("Retry-After") is not None:
                raise BudgetExpired("Rate limited by API") from None
            remaining_hdr = headers.get("X-RateLimit-Remaining")
            if remaining_hdr is not None:
                try:
                    if int(remaining_hdr) < 200:
                        raise BudgetExpired("Low API quota") from None
                except ValueError:
                    pass
            if error.code == 403:
                try:
                    body = error.read(4096).decode("utf-8", "replace").lower()
                except OSError:
                    body = ""
                if "rate limit" in body:
                    raise BudgetExpired("Rate limited by API") from None
        raise
    with response:
        if int(response.headers["X-RateLimit-Remaining"]) < 200:
            raise BudgetExpired("Low API quota")
        if method == "GET":
            return json.load(response)
        if response.status != 204:
            raise ValueError("Unexpected deletion response")


def verify_entry(row, deadline):
    # GitHub filters by key prefix. Match the original ID and all retention fields.
    query = urlencode(dict(ref=MAIN, key=row["key"], per_page=100))
    data = api("actions/caches?" + query, deadline)
    rows = data["actions_caches"]
    count = data["total_count"]
    if type(count) is not int or count < 0 or not isinstance(rows, list):
        raise ValueError("Invalid cache verification response")
    matches = [entry for entry in rows if entry.get("id") == row["id"]]
    if len(matches) > 1:
        raise ValueError("Duplicate cache identity")
    fields = ("key", "ref", "version", "size_in_bytes", "created_at", "last_accessed_at")
    cutoff = datetime.now(timezone.utc) - timedelta(hours=72)
    if (count != len(rows) or len(matches) != 1
            or any(matches[0].get(field) != row[field] for field in fields)
            or timestamp(row["last_accessed_at"]) >= cutoff):
        print(f"Cache {row['id']} changed or vanished, skipping")
        return False
    return True


def snapshot(deadline):
    rows = []
    seen = set()
    total = None
    while total is None or len(rows) < total:
        query = urlencode(dict(ref=MAIN, sort="created_at", direction="asc",
                               per_page=100, page=len(rows) // 100 + 1))
        data = api("actions/caches?" + query, deadline)
        count = data["total_count"]
        page = data["actions_caches"]
        if type(count) is not int or count < 0 or not isinstance(page, list):
            raise ValueError("Inconsistent cache pagination")
        if total not in (None, count) or len(page) != min(100, count - len(rows)):
            raise ConcurrentChange("Cache list changed during snapshot")
        total = count
        for row in page:
            ident = row["id"]
            if type(ident) is not int or ident <= 0 or row["ref"] != MAIN:
                raise ValueError("Unexpected cache identity")
            if ident in seen:
                raise ConcurrentChange("Cache list shifted during snapshot")
            seen.add(ident)
            rows.append(row)
    return rows


def runs_idle(deadline, run_id, now=None):
    cutoff = (now or datetime.now(timezone.utc)) - timedelta(hours=24)
    for status in ("queued", "in_progress"):
        # The index can briefly disagree with the page when a run changes status.
        for attempt in range(2):
            data = api(f"actions/runs?status={status}&per_page=100", deadline)
            runs = data["workflow_runs"]
            count = data["total_count"]
            if (type(count) is int and count == len(runs) <= 100
                    and all(run.get("status") == status for run in runs)):
                break
            if attempt or deadline - time.monotonic() < 3:  # sleep plus the API's one-second minimum
                print("Inconsistent workflow runs, deferring toolchain maintenance")
                return False
            time.sleep(2)
        for run in runs:
            if status == "queued":
                created = timestamp(run.get("created_at"))
                updated = timestamp(run.get("updated_at"))
                if max(created, updated) < cutoff:
                    print(f"Ignoring stale queued run {run['id']}")
                    continue
            if run["id"] != run_id:
                print("Other runs detected, deferring toolchain maintenance")
                return False
    return True


def main_unchanged(deadline, head):
    ref = api("git/ref/heads/main", deadline)
    try:
        current = ref["object"]["sha"]
    except (KeyError, TypeError):
        raise ValueError("Invalid main SHA") from None
    if not isinstance(current, str) or not re.fullmatch(SHA, current):
        raise ValueError("Invalid main SHA")
    if current != head:
        print("Main moved, deferring maintenance")
        return False
    return True


def idle(deadline, run_id, head, now=None):
    return runs_idle(deadline, run_id, now=now) and main_unchanged(deadline, head)


def run():
    env = os.environ
    if env["GITHUB_REPOSITORY"] != REPO or env["GITHUB_REF"] != MAIN:
        raise ValueError("Unexpected repository or ref")
    start = int(env["JOB_START_EPOCH"])
    elapsed = time.time() - start
    if not 0 <= elapsed < 150:
        raise TimeoutError("Invalid start time or expired budget")
    deadline = time.monotonic() + 150 - elapsed
    head = git("rev-parse", "HEAD")
    if head != env["GITHUB_SHA"] or not re.fullmatch(SHA, head):
        raise ValueError("Unexpected checkout")
    pin = read_pin()
    run_id = int(env["GITHUB_RUN_ID"])
    if not main_unchanged(deadline, head):
        return
    # Drain retired and rolling caches even during busy periods, while holding
    # older toolchain caches until no other active or recent queued runs exist.
    allow_toolchains = runs_idle(deadline, run_id)
    now = datetime.now(timezone.utc)
    try:
        rows = snapshot(deadline)
    except ConcurrentChange as exc:
        print(f"{exc}, deferring maintenance")
        return
    ready = candidates(rows, pin, now)
    if not allow_toolchains:
        ready = [row for row in ready if not is_toolchain(row["key"])]
    selected = batch(ready)
    if not main_unchanged(deadline, head):
        return
    dry = env.get("DRY_RUN") != "false"
    print(f"dry_run={dry} idle={allow_toolchains} main={len(rows)} eligible={len(ready)} "
          f"batch={len(selected)} bytes={sum(r['size_in_bytes'] for r in selected)}")
    # Re-check runs_idle before the first toolchain delete (after snapshot) and then at most every IDLE_RECHECK_S.
    last_idle_check = None
    for row in selected:
        print(f"Candidate {row['id']} {row['key']}")
        if dry:
            continue
        if is_toolchain(row["key"]):
            if not allow_toolchains:
                print(f"Skipping toolchain {row['id']} while other runs are active")
                continue
            if last_idle_check is None or time.monotonic() - last_idle_check >= IDLE_RECHECK_S:
                if not runs_idle(deadline, run_id):
                    allow_toolchains = False
                    print(f"Skipping toolchain {row['id']} while other runs are active")
                    continue
                last_idle_check = time.monotonic()
        if not verify_entry(row, deadline):
            continue
        if not main_unchanged(deadline, head):
            return
        try:
            api(f"actions/caches/{row['id']}", deadline, "DELETE")
        except HTTPError as error:
            if error.code == 404:
                print(f"Already removed {row['id']}")
                continue
            raise
        print(f"Removed {row['id']}")


if __name__ == "__main__":
    try:
        run()
    except BudgetExpired as exc:
        print(exc)
