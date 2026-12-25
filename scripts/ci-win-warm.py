#!/usr/bin/env python3
"""Read what the first Windows compiles need from the cold system disk, ahead of them (stdlib only).

A fresh runner's C: answers some 500 small reads a second. The first four compiles ask it for the compiler and the
headers a few pages at a time, and wait some 20 s with the processors idle. Run in the background beside the steps
that wait for the network: the compiler's own files, then every header the sources reach by #include (a superset:
conditions are not judged), each read whole. It changes nothing: a file it misses, or gets to too late, is read by
whoever needs it, as before.
"""
import concurrent.futures as cf
import ctypes
import faulthandler
import os
from pathlib import Path
import re
import sys
import time

INCLUDE = re.compile(rb'^[ \t]*#[ \t]*(?:include|import)[ \t]*[<"]([^>"\n]+)[>"]', re.M)


def newest(root):
    def num(p):
        return [int(x) if x.isdigit() else -1 for x in p.name.split(".")]
    dirs = [p for p in Path(root).glob("*.*") if p.is_dir() and p.name[0].isdigit()] if Path(root).is_dir() else []
    return max(dirs, key=num) if dirs else None


def toolchain():
    """(programs, libraries, include directories) of the default MSVC tools and the newest Windows SDK."""
    programs, libs, dirs = [], [], []
    for vc in sorted(Path(r"C:\Program Files\Microsoft Visual Studio").glob("*/*/VC")):
        try:
            tools = vc / "Tools/MSVC" / (vc / "Auxiliary/Build/Microsoft.VCToolsVersion.default.txt").read_text().strip()
        except OSError:
            continue
        names = ("c1xx.dll", "c2.dll", "cl.exe", "c1.dll", "link.exe", "mspdbcore.dll", "msobj140.dll", "mspdbsrv.exe")
        programs += [p for p in (tools / "bin/Hostx64/x64" / n for n in names) if p.is_file()]
        libs += [p for p in (tools / "lib/x64" / n for n in ("libcmt.lib", "libcpmt.lib", "libvcruntime.lib",
                                                              "oldnames.lib")) if p.is_file()]
        dirs.append(tools / "include")
    sdk = Path(r"C:\Program Files (x86)\Windows Kits\10")
    inc, lib = newest(sdk / "Include"), newest(sdk / "Lib")
    if inc:
        dirs += [inc / d for d in ("ucrt", "shared", "um", "winrt")]
    if lib:
        libs += [p for p in [lib / "ucrt/x64/libucrt.lib"] + [lib / "um/x64" / n for n in (
            "kernel32.lib", "user32.lib", "gdi32.lib", "uuid.lib", "ole32.lib", "d3d11.lib", "dxgi.lib")] if p.is_file()]
    return programs, libs, dirs


def read(path):
    try:
        with open(path, "rb", buffering=0) as f:
            data = f.read()
            while True:
                more = f.read(1 << 22)
                if not more:
                    return data
                data += more
    except OSError:
        return None


def touch_image(path):
    """A program's pages as it will run from them (an image is cached apart from the same file read as bytes)."""
    try:
        k = ctypes.windll.kernel32
        k.LoadLibraryExW.restype = ctypes.c_void_p
        k.GetCurrentProcess.restype = ctypes.c_void_p
        h = k.LoadLibraryExW(str(path), None, 0x20)  # LOAD_LIBRARY_AS_IMAGE_RESOURCE: mapped, never run
        if not h:
            return 0
        base = h & ~0xFFFF
        pe = ctypes.c_uint32.from_address(base + 0x3C).value
        size = ctypes.c_uint32.from_address(base + pe + 0x50).value
        span = (ctypes.c_size_t * 2)(base, size)
        k.PrefetchVirtualMemory(ctypes.c_void_p(k.GetCurrentProcess()), ctypes.c_size_t(1), span, 0)
        return size
    except (OSError, AttributeError):
        return 0


def headers(pool, sources, own, system):
    """Reads the sources and all they include, wave by wave; (files, bytes)."""
    seen, count, size = {str(p).lower() for p in sources}, 0, 0
    waiting = {pool.submit(read, p): Path(p) for p in sources}
    asked = set()
    while waiting:
        done, _ = cf.wait(waiting, return_when=cf.FIRST_COMPLETED)
        for f in done:
            path, data = waiting.pop(f), f.result()
            if data is None:
                continue
            count, size = count + 1, size + len(data)
            for m in INCLUDE.finditer(data):
                name = m[1].decode("latin-1").strip()
                key = (str(path.parent).lower(), name.lower())
                if key in asked:
                    continue
                asked.add(key)
                for d in [path.parent] + own + system:
                    p = Path(os.path.normpath(d / name))
                    if str(p).lower() in seen:
                        break
                    if p.is_file():
                        seen.add(str(p).lower())
                        waiting[pool.submit(read, p)] = p
                        break
    return count, size


def main():
    log = open(os.path.join(os.environ["RUNNER_TEMP"], "warm.log"), "w", buffering=1)
    sys.stdout = sys.stderr = log
    faulthandler.enable(log)
    t0 = time.time()
    print(time.strftime("%H:%M:%S", time.gmtime()), "started")
    programs, libs, system = toolchain()
    own = [Path(p) for p in ("packages/host/native", "packages/host/compat", "packages/host/remote",
                             "packages/host_remote/native")]
    with cf.ThreadPoolExecutor(16) as pool:
        images = [pool.submit(touch_image, p) for p in programs]
        print(len(programs), 'programs', len(libs), 'libraries', *system)
        n, size = headers(pool, [Path(p) for p in sys.argv[1:]], own, system)
        t1 = time.time()
        mapped = sum(f.result() for f in images)
        data = sum(len(d) for d in pool.map(read, libs) if d)
    print(f"{time.strftime('%H:%M:%S', time.gmtime())} read ahead: {n} sources and headers, {size / 1e6:.0f} MB, by "
          f"{t1 - t0:.1f} s; {len(programs)} programs, {mapped / 1e6:.0f} MB; {len(libs)} libraries, {data / 1e6:.0f} MB; "
          f"over at {time.time() - t0:.1f} s", flush=True)


if __name__ == "__main__":
    main()
