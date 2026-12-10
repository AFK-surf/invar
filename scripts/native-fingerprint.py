#!/usr/bin/env python3
"""Decide whether one native compile or link command must run again, from what the compiler said it read.

  native-fingerprint.py check  <stamp> <compiler-id> <command> [args...]   exit 0: fresh, 1: run it
  native-fingerprint.py record <stamp> <compiler-id> <command> [args...]   after a successful run: write the stamp

The compiler names the files it reads: `record` runs the same command once more with `-M` (preprocess only, every
header listed, `-o` dropped) and keeps each listed file under the repository with its content hash, plus every file
argument (sources, objects, archives). So any way a file gets in (quoted or angle includes, macro includes,
`#include_next`, `-include`, `-iquote` / `-isystem` / `-I` directories, any suffix) is covered without guessing at it.

Every file the command names is kept too, inside the repository or not (an object built elsewhere). And for each
repository directory a quoted include, `__has_include` or `__has_embed` searches (the directory of every file read,
then each search directory on the command line) the stamp keeps the names of every file under it, leaving out only
the build's own output (the stamp's directory, the output's directory, .git): any file added, removed or renamed
there is a change. A search directory that does not exist yet is kept as absent. The stamp also holds a key of what is not a file: the caller's compiler identity (compiler and SDK
versions), the whole command line, and the environment variables the compiler reads (include paths, SDK, deployment
targets).

`check` says fresh only when the stamp exists, its key equals this command's, every recorded file still exists with
its recorded hash and every recorded directory holds the same file names. Anything else (a stamp missing, unreadable
or of another version included) means run it.
`record` writes no stamp when the dependency pass fails (the command then runs every time: never a stale binary).
"""
import hashlib
import json
import os
import subprocess
import sys

VERSION = "native-fp-v4"
# What clang and gcc read from the environment that changes what a command compiles.
ENV_KEYS = (
    "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH", "OBJCPLUS_INCLUDE_PATH",
    "SDKROOT", "DEVELOPER_DIR", "MACOSX_DEPLOYMENT_TARGET", "IPHONEOS_DEPLOYMENT_TARGET",
    "TVOS_DEPLOYMENT_TARGET", "WATCHOS_DEPLOYMENT_TARGET", "XROS_DEPLOYMENT_TARGET",
    "GCC_EXEC_PREFIX", "COMPILER_PATH", "LIBRARY_PATH",
)
INC_FLAGS = ("-I", "-iquote", "-isystem", "-idirafter")
DEP_FLAGS_WITH_ARG = ("-MF", "-MT", "-MQ")
DEP_FLAGS = ("-M", "-MM", "-MD", "-MMD", "-MG", "-MP")


def file_hash(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def under(root, path):
    try:
        root = os.path.realpath(root)
        return os.path.commonpath([root, os.path.realpath(path)]) == root
    except ValueError:
        return False


def include_dirs(cmd):
    dirs = []
    for i, a in enumerate(cmd):
        for flag in INC_FLAGS:
            if a == flag:
                if i + 1 < len(cmd):
                    dirs.append(cmd[i + 1])
                break
            if a.startswith(flag):
                dirs.append(a[len(flag):])
                break
    return dirs


def key_of(compiler_id, cmd):
    h = hashlib.sha256()
    h.update(f"{VERSION}\n{compiler_id}\n".encode())
    h.update("\0".join(cmd).encode() + b"\n")
    for k in ENV_KEYS:
        h.update(f"{k}={os.environ.get(k, '<unset>')}\n".encode())
    return h.hexdigest()


def dir_listing(path, skip):
    """Every file under a directory (names relative to it), but the build's own output: a new file anywhere in a
    directory the compiler searches can shadow a header found later, or answer a __has_include / __has_embed, so no
    file is told apart by its name. `skip`: absolute directories left out (stamps, the output's directory, .git)."""
    found = []
    path = os.path.realpath(path)
    for base, dirs, files in os.walk(path):
        dirs[:] = sorted(d for d in dirs if d != ".git" and os.path.join(base, d) not in skip)
        for f in files:
            found.append(os.path.relpath(os.path.join(base, f), path))
    return hashlib.sha256("\n".join(sorted(found)).encode()).hexdigest()


def output_dir(cmd):
    for i, a in enumerate(cmd):
        if a == "-o" and i + 1 < len(cmd):
            return os.path.dirname(os.path.realpath(cmd[i + 1]))
    return None


def skip_dirs(stamp, cmd):
    skip = {os.path.dirname(os.path.realpath(stamp))}
    out = output_dir(cmd)
    if out:
        skip.add(out)
    return skip


def stamp_path(root, f):
    """How a file is kept in the stamp: relative inside the repository, absolute outside it."""
    ap = os.path.abspath(f)
    return os.path.relpath(ap, root) if under(root, ap) else ap


def file_args(cmd):
    out, skip = [], False
    for i, a in enumerate(cmd):
        if skip:
            skip = False
            continue
        if a in ("-o",) + DEP_FLAGS_WITH_ARG:
            skip = True
            continue
        if i > 0 and not a.startswith("-") and os.path.isfile(a):
            out.append(a)
    return out


LINK_FLAGS_WITH_ARG = ("-framework", "-weak_framework", "-rpath", "-Xlinker")
LINK_SUFFIXES = (".o", ".a", ".so", ".dylib", ".tbd")


def dep_command(cmd):
    """The command with its output, dependency and link-only arguments dropped, and -M added. -Wno-error: a flag the
    preprocessor does not use (one left for the link) only warns, so -Werror cannot fail the pass."""
    out, skip = [], False
    for i, a in enumerate(cmd):
        if skip:
            skip = False
            continue
        if a in ("-o",) + DEP_FLAGS_WITH_ARG + LINK_FLAGS_WITH_ARG:
            skip = True
            continue
        if a in DEP_FLAGS or a == "-c":
            continue
        if i > 0 and (a.startswith(("-l", "-L", "-Wl,")) or (not a.startswith("-") and a.endswith(LINK_SUFFIXES))):
            continue
        out.append(a)
    return out + ["-M", "-Wno-error"]


def parse_make_deps(text):
    text = text.replace("\\\n", " ")
    files = []
    for line in text.splitlines():
        if ":" not in line:
            continue
        _, rhs = line.split(":", 1)
        # (escaped spaces in paths: "\ " joins a name)
        cur, parts, i = "", [], 0
        while i < len(rhs):
            c = rhs[i]
            if c == "\\" and i + 1 < len(rhs) and rhs[i + 1] == " ":
                cur += " "
                i += 2
                continue
            if c.isspace():
                if cur:
                    parts.append(cur)
                cur = ""
            else:
                cur += c
            i += 1
        if cur:
            parts.append(cur)
        files.extend(parts)
    return files


def record(stamp, compiler_id, cmd, root):
    try:
        os.remove(stamp)
    except FileNotFoundError:
        pass
    p = subprocess.run(dep_command(cmd), capture_output=True, text=True)
    if p.returncode != 0 or ":" not in p.stdout:
        sys.stderr.write(f"native-fingerprint: dependency pass failed ({p.returncode}); this target is rebuilt every run\n")
        return 0
    files = set()
    # Every repository file the compiler read; system headers are covered by the compiler identity.
    for f in parse_make_deps(p.stdout):
        ap = os.path.abspath(f)
        if under(root, ap) and os.path.isfile(ap):
            files.add(stamp_path(root, ap))
    # Every file the command names (sources, objects, archives), wherever it is.
    for f in file_args(cmd):
        files.add(stamp_path(root, f))
    # The directories a quoted include, __has_include or __has_embed looks in: each read file's own directory, then
    # each search directory named on the command line. Those in the repository are listed whole (a search directory
    # that does not exist yet is kept as absent: its appearing is a change); the rest are the system's.
    dirs = {os.path.dirname(os.path.join(root, f)) for f in files}
    dirs |= {os.path.abspath(d) for d in include_dirs(cmd)}
    skip = skip_dirs(stamp, cmd)
    listing = {}
    for d in sorted(dirs):
        if under(root, d):
            listing[os.path.relpath(d, root)] = dir_listing(d, skip) if os.path.isdir(d) else "absent"
    data = {"version": VERSION, "key": key_of(compiler_id, cmd), "cmd": cmd,
            "files": {f: file_hash(os.path.join(root, f)) for f in sorted(files)},
            "dirs": listing}
    tmp = stamp + ".tmp"
    with open(tmp, "w") as f:
        json.dump(data, f, sort_keys=True)
    os.replace(tmp, stamp)
    return 0


def check(stamp, compiler_id, cmd, root):
    try:
        with open(stamp) as f:
            data = json.load(f)
    except (OSError, ValueError):
        return 1
    if data.get("version") != VERSION or data.get("key") != key_of(compiler_id, cmd):
        return 1
    files, dirs = data.get("files"), data.get("dirs")
    if not isinstance(files, dict) or not files or not isinstance(dirs, dict):
        return 1
    for f, digest in files.items():
        path = os.path.join(root, f)
        if not os.path.isfile(path) or file_hash(path) != digest:
            return 1
    skip = skip_dirs(stamp, cmd)
    for d, listing in dirs.items():
        path = os.path.join(root, d)
        now = dir_listing(path, skip) if os.path.isdir(path) else "absent"
        if now != listing:
            return 1
    return 0


def main(argv):
    if len(argv) < 5 or argv[1] not in ("check", "record"):
        print(__doc__.strip().splitlines()[2], file=sys.stderr)
        return 2
    mode, stamp, compiler_id, cmd = argv[1], argv[2], argv[3], argv[4:]
    root = os.getcwd()
    return check(stamp, compiler_id, cmd, root) if mode == "check" else record(stamp, compiler_id, cmd, root)


if __name__ == "__main__":
    sys.exit(main(sys.argv))
