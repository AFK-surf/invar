#!/usr/bin/env python3
"""Fetch and SHA-256 verify the locked AndroidX / Media3 compile jars for scripts/check-android-host.sh.

Downloads only the 11 minimal public Google Maven artifacts (~5.0 MB total) needed to
compile all production Android host sources (including Folds.java and NativeViews.java)
plus ExternalNativeViewsApiCompileTest.java with javac and zero stubs.

Every artifact pins both the archive SHA-256 and the extracted classes.jar SHA-256.
Re-running on a warm directory verifies all 11 jars offline in ~0.1s with zero network calls.
"""

import argparse
import concurrent.futures
import hashlib
import io
import os
import sys
import tempfile
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

DEFAULT_BASE_URL = "https://dl.google.com/dl/android/maven2"
DEFAULT_OUT_DIR = os.path.join(os.path.expanduser("~"), ".cache", "invar", "android-compile-jars")

# (group, artifact, version, ext, archive_sha256, jar_sha256)
ARTIFACTS = (
    (
        "androidx.core",
        "core",
        "1.16.0",
        "aar",
        "6bf03d39dbe3744acce227d3b697374c3625aae1025fbec8ad9fd7bd58bce431",
        "691fa34887252a71dbbe90a16c15185819fa8f9547170835cb2a8e02274ffe7a",
    ),
    (
        "androidx.window",
        "window",
        "1.5.1",
        "aar",
        "3c3061966f012fc22f2e99701f683e82e732435ae2f2a1d5b2f99d82bb7b8864",
        "8e04b7eefc677c5646b2ebcf7b927e44976f61dcd5524d1f21016e7b93c7c950",
    ),
    (
        "androidx.window",
        "window-core-android",
        "1.5.1",
        "aar",
        "b289ce85090f1f976569fa92bbac84011f54ba1b21f0ce883655b34c8f9f9eea",
        "3bb598a2de291cf683c20c5287e1b6bdbab5b764740743b8d75478bc89b39f9d",
    ),
    (
        "androidx.window",
        "window-java",
        "1.5.1",
        "aar",
        "ac1e1515590ac3f26f2fef898b8eca0418723eb0bc73fec5349dfaf60d9545af",
        "1398c48f22ecd19792db97391703b335bea7bd9192b5df5382acb27287f16295",
    ),
    (
        "androidx.annotation",
        "annotation-experimental",
        "1.4.1",
        "aar",
        "6bd4c7c7476f8260cd3bdbb81183583e93fc9f790c27dea7dc314181cbf87aa0",
        "f97daae3e5fa12312593041412661117b7d82fa70ff2a1db45bb7092f1ce19ee",
    ),
    (
        "androidx.annotation",
        "annotation-jvm",
        "1.9.1",
        "jar",
        "1e343917ebf27ba96fe4dc52b1cad7fd32b738fbc6355bb6cd5b3b305d7212d0",
        "1e343917ebf27ba96fe4dc52b1cad7fd32b738fbc6355bb6cd5b3b305d7212d0",
    ),
    (
        "androidx.webkit",
        "webkit",
        "1.14.0",
        "aar",
        "265604786ea1c9679e3f860f7f13072375c141f46db9092ed8ef5ecd599a516d",
        "7ab072324a84b56a23fdbf31040adb6d0f97c64fb5ad0965ff7834849ffea5ce",
    ),
    (
        "androidx.media3",
        "media3-common",
        "1.8.0",
        "aar",
        "001efb6ce0d21965a32c17b9c5be317c07c8722fb680601b19906f64064536b2",
        "0b5c16eb4ef834579e3f2bb9bccfe766cee19c7a550284c4051de0e87dbb97af",
    ),
    (
        "androidx.media3",
        "media3-datasource",
        "1.8.0",
        "aar",
        "9bb676ab1f259b822b30f00755879c6111d7e88466622f9041d588fc7aeb6915",
        "752dce39b51bcf5c6bc63adf77b1487a868485fb94f085f1f9990d8df1a92ff0",
    ),
    (
        "androidx.media3",
        "media3-exoplayer",
        "1.8.0",
        "aar",
        "606275b20c57e5991834470457a23576ffd0e92db5bfa2a4562ac1782d2166fb",
        "0a90699e6f468ce80da811bbecb01890b5fb7dbae0b6b86c8ed705abd96e828b",
    ),
    (
        "androidx.media3",
        "media3-extractor",
        "1.8.0",
        "aar",
        "778312cd8a9975debd50c86a20ae4ed7b0770ff43e9b72acfb6664b6ed36d3ae",
        "5c90a60b138263c5ec6170ba0d847a9bac823aed88dea915172d71cbdf67570e",
    ),
)


def jar_filename(group: str, artifact: str, version: str) -> str:
    return f"{group}_{artifact}-{version}.jar"


def lock_key() -> str:
    h = hashlib.sha256()
    for row in ARTIFACTS:
        h.update("|".join(row).encode("utf-8"))
        h.update(b"\n")
    return h.hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def fetch_bytes(url: str, retries: int = 3) -> bytes:
    last_err = None
    for attempt in range(retries):
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "invar-android-compile-jars/1"})
            with urllib.request.urlopen(req, timeout=30) as resp:
                return resp.read()
        except (urllib.error.URLError, TimeoutError, OSError) as err:
            last_err = err
            if attempt + 1 < retries:
                time.sleep(1.0 * (2**attempt))
    raise RuntimeError(f"failed to fetch {url} after {retries} attempts: {last_err}")


def atomic_write(dest: Path, data: bytes) -> None:
    fd, tmp_name = tempfile.mkstemp(prefix=".tmp-", suffix=".jar", dir=str(dest.parent))
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        os.replace(tmp_name, dest)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def ensure_one(spec, out_dir: Path, base_url: str, check_only: bool) -> str:
    group, artifact, version, ext, archive_sha, jar_sha = spec
    dest = out_dir / jar_filename(group, artifact, version)
    if dest.is_file():
        actual = sha256_file(dest)
        if actual == jar_sha:
            return "cached"
        if check_only:
            raise RuntimeError(
                f"SHA-256 mismatch for {dest.name}: expected {jar_sha}, got {actual}"
            )
    elif check_only:
        raise RuntimeError(f"missing compile jar: {dest}")

    gpath = group.replace(".", "/")
    url = f"{base_url.rstrip('/')}/{gpath}/{artifact}/{version}/{artifact}-{version}.{ext}"
    raw = fetch_bytes(url)
    got_archive = hashlib.sha256(raw).hexdigest()
    if got_archive != archive_sha:
        raise RuntimeError(
            f"archive SHA-256 mismatch for {url}: expected {archive_sha}, got {got_archive}"
        )

    if ext == "aar":
        with zipfile.ZipFile(io.BytesIO(raw)) as zf:
            try:
                jar_bytes = zf.read("classes.jar")
            except KeyError as err:
                raise RuntimeError(f"{url} is missing classes.jar") from err
    else:
        jar_bytes = raw

    got_jar = hashlib.sha256(jar_bytes).hexdigest()
    if got_jar != jar_sha:
        raise RuntimeError(
            f"extracted jar SHA-256 mismatch for {url}: expected {jar_sha}, got {got_jar}"
        )

    atomic_write(dest, jar_bytes)
    return "fetched"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--out",
        default=os.environ.get("INVAR_ANDROID_JARS_DIR") or DEFAULT_OUT_DIR,
        help="Destination directory for verified compile jars",
    )
    parser.add_argument(
        "--base-url",
        default=DEFAULT_BASE_URL,
        help="Maven repository base URL (default: Google Maven)",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Verify offline that all pinned jars exist and match SHA-256 without downloading",
    )
    parser.add_argument(
        "--print-key",
        action="store_true",
        help="Print deterministic lock SHA-256 for the pinned artifact list and exit",
    )
    parser.add_argument(
        "--print-jars",
        action="store_true",
        help="Print the exact pinned jar paths under --out (one per line) and exit",
    )
    args = parser.parse_args()

    if args.print_key:
        print(lock_key())
        return 0

    out_dir = Path(args.out)
    if args.print_jars:
        for group, artifact, version, *_ in ARTIFACTS:
            print(out_dir / jar_filename(group, artifact, version))
        return 0

    if not args.check:
        out_dir.mkdir(parents=True, exist_ok=True)
    elif not out_dir.is_dir():
        print(f"ERROR: Android compile jars dir does not exist: {out_dir}", file=sys.stderr)
        return 1

    try:
        if args.check:
            statuses = [ensure_one(spec, out_dir, args.base_url, True) for spec in ARTIFACTS]
        else:
            with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                futs = [
                    pool.submit(ensure_one, spec, out_dir, args.base_url, False)
                    for spec in ARTIFACTS
                ]
                statuses = [f.result() for f in futs]
            expected_names = {
                jar_filename(group, artifact, version) for group, artifact, version, *_ in ARTIFACTS
            }
            for stale in out_dir.glob("androidx.*_*.jar"):
                if stale.name not in expected_names:
                    stale.unlink()
    except Exception as err:
        print(f"ERROR: {err}", file=sys.stderr)
        return 1

    fetched = statuses.count("fetched")
    cached = statuses.count("cached")
    mode = "verified" if args.check else f"ready ({cached} cached, {fetched} fetched)"
    print(f"  OK   Android compile jars {mode}: {len(ARTIFACTS)} jars in {out_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
