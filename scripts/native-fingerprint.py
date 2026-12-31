#!/usr/bin/env python3
"""Decide whether one native compile or link command must run again, from what the compiler said it read.

  native-fingerprint.py check  <stamp> <compiler-id> <command> [args...]   exit 0: fresh, 1: run it
  native-fingerprint.py record <stamp> <compiler-id> <command> [args...]   after a successful run: write the stamp

The compiler names the files it reads: `record` takes the list the compile itself wrote (`-MD` into $NATIVE_DEPS), or
runs the same command once more with `-M` (preprocess only, `-o` dropped) when there is none. Both list every header,
the system's too. It keeps each listed file under the repository with its content hash, plus every file
argument (sources, objects, archives). So any way a file gets in (quoted or angle includes, macro includes,
`#include_next`, `-include`, `-iquote` / `-isystem` / `-I` directories, any suffix) is covered without guessing at it.

Every file the command names is kept too, inside the repository or not (an object built elsewhere).

A file new in (or gone from) a directory the compiler searches changes nothing it reads, unless its name is one the
compiler looks up. The stamp keeps that set of names, N, and for each repository directory searched (the directory
of every file read, then every search directory of the command line and of CPATH and its kin) the paths of the files
under it whose name is in N. Names are compared as file names only (`xpc/xpc.h` counts as `xpc.h`, wherever it
is under the directory: more rebuilds, never fewer), NFC-normalised and case-folded (a case-insensitive file system
finds `Foo.h` for `foo.h`). N is:
  - the file name of every file the dependency pass (-M) lists, the repository's and the system's: a new file of that
    name can only shadow it or be shadowed, whatever the lookup that found it (-I, -iquote, -isystem, -idirafter, -F
    and -iframework with a framework's Headers/, a quoted include from the including file's directory,
    #include_next, -include, a computed include);
  - the file name in every literal argument of __has_include / __has_include_next in any file read (comments left
    out), angle or quoted: an answer "no" reads nothing, so -M cannot list it;
  - module.modulemap and module.map.
The directory listing is the whole directory instead (every file, any name: the rule before N) when the target
reads a file that uses __has_embed or #embed, or __has_include with an argument that is not a literal (a macro), or
when the command line has a flag that adds a lookup this file does not model (header maps, -iprefix and its kin,
VFS overlays, modules: FULL_LISTING_FLAGS), or names a search path that is a file. Symbolic links under a listed
directory are kept by path and target in either mode.

Each way the compiler finds a file, and what covers it:
  -I / -iquote / -isystem / -idirafter dirs   listed (names in N); a dir that does not exist yet is kept as absent
  -F / -iframework (Foo.framework/Headers/x.h) listed; the header's file name x.h is in N
  quoted include, from the including file's dir every read file's directory is listed
  #include_next, computed #include, -include   the file found is in the -M list, its name in N
  __has_include / __has_include_next          literal argument: its file name in N; any other argument: whole listing
  __has_embed / #embed                        whole listing (what they may read is not limited to header names)
  CPATH / C_INCLUDE_PATH / ... dirs           listed like -I
  header maps, -iprefix..., VFS, modules      whole listing (FULL_LISTING_FLAGS); a search path naming a file: too
  module.modulemap / module.map               always in N
  a new directory holding a header            files are walked recursively: its x.h is a file of N under the dir
  symbolic links                              kept by path and target, whatever their name
Not covered, and not used by this repository's builds (each would be missed; none occurs in them today):
  an empty Foo.framework/ (no header yet) newly made in a -F / -iframework directory
  an empty CPATH segment (the compiler reads it as the current directory)
  a .pch beside a file named by -include (the compiler would take the precompiled header)
  a header map (.hmap) appearing later where a search path names it
  __has_include split by a line continuation inside the name, or spelled through token pasting (__has_ ## include)
  -include looking in the current directory before the search path
  a symbolic link to a directory outside the searched directories (kept as a link; what is under its target is not)
  an include through ../ ("../x/y.h"): a new y.h under an earlier search directory's ../x, a directory not listed

`check` says fresh only when the stamp exists, its key equals this command's, every recorded file still exists with
its recorded hash and every recorded directory holds the same files of N (the same files at all, for a whole
listing). Anything else (a stamp missing, unreadable or of another version included) means run it.
`record` writes no stamp when the dependency pass fails (the command then runs every time: never a stale binary).
"""
import functools
import hashlib
import json
import os
import re
import sys
import unicodedata

VERSION = "native-fp-v5"
# What clang and gcc read from the environment that changes what a command compiles.
ENV_KEYS = (
    "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH", "OBJCPLUS_INCLUDE_PATH",
    "SDKROOT", "DEVELOPER_DIR", "MACOSX_DEPLOYMENT_TARGET", "IPHONEOS_DEPLOYMENT_TARGET",
    "TVOS_DEPLOYMENT_TARGET", "WATCHOS_DEPLOYMENT_TARGET", "XROS_DEPLOYMENT_TARGET",
    "GCC_EXEC_PREFIX", "COMPILER_PATH", "LIBRARY_PATH",
)
INC_FLAGS = ("-I", "-iquote", "-isystem", "-idirafter", "-iframework", "-F")
# Environment variables whose directories the compiler searches like -I / -isystem.
ENV_INC_KEYS = ("CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH", "OBJCPLUS_INCLUDE_PATH")
# Flags that add a way to find a header this file does not model: the target keeps whole directory listings.
FULL_LISTING_FLAGS = ("-iprefix", "-iwithprefix", "-iwithsysroot", "-ivfsoverlay", "-index-header-map", "-I-",
                      "--include-directory", "-cxx-isystem", "-fmodules", "-fcxx-modules", "-fmodule-map-file",
                      "-fprebuilt-module-path", "-fimplicit-module-maps", "-fmodule-name", "-fapinotes", "-hmap")
# Names a lookup can find with no file read: the module maps clang looks for in a search directory.
ALWAYS_NAMES = ("module.modulemap", "module.map")

DEP_FLAGS_WITH_ARG = ("-MF", "-MT", "-MQ")
DEP_FLAGS = ("-M", "-MM", "-MD", "-MMD", "-MG", "-MP")


def file_hash(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


@functools.lru_cache(maxsize=None)
def _real_dir(d):
    return os.path.realpath(d)


def real_path(path):
    """os.path.realpath, with each directory resolved once: a target reads some 2000 system headers from a few
    hundred directories, and resolving every component of every one of them cost seconds."""
    path = os.path.abspath(path)
    if os.path.islink(path):
        return os.path.realpath(path)
    return os.path.join(_real_dir(os.path.dirname(path)), os.path.basename(path))


def under(root, path):
    try:
        root = _real_dir(root)
        return os.path.commonpath([root, real_path(path)]) == root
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
    for k in ENV_INC_KEYS:
        dirs.extend(d for d in os.environ.get(k, "").split(os.pathsep) if d)
    return dirs


def key_of(compiler_id, cmd):
    h = hashlib.sha256()
    h.update(f"{VERSION}\n{compiler_id}\n".encode())
    h.update("\0".join(cmd).encode() + b"\n")
    for k in ENV_KEYS:
        h.update(f"{k}={os.environ.get(k, '<unset>')}\n".encode())
    return h.hexdigest()


def norm_name(name):
    """How a file name is compared: NFC, case-folded (what a case-insensitive file system treats as the same)."""
    return unicodedata.normalize("NFC", name).casefold()


def dir_listing(path, skip, names=None):
    """The files under a directory (paths relative to it) whose name is in `names`, or every file when `names` is
    None; and every symbolic link, with its target, whatever its name. Leaves out the build's own output: `skip`,
    absolute directories (stamps, the output's directory), and .git."""
    found = []
    path = os.path.realpath(path)
    for base, dirs, files in os.walk(path):
        dirs[:] = sorted(d for d in dirs if d != ".git" and os.path.join(base, d) not in skip)
        for e in dirs + files:
            full = os.path.join(base, e)
            if os.path.islink(full):
                found.append(os.path.relpath(full, path) + " -> " + os.readlink(full))
        for f in files:
            if names is None or norm_name(f) in names:
                found.append(os.path.relpath(os.path.join(base, f), path))
    return hashlib.sha256("\n".join(sorted(found)).encode()).hexdigest()


# __has_include scan: comments out (string literals kept, so a quoted argument stays), then each use classified.
_SCAN_TOKEN = re.compile(rb"__has_include_next|__has_include|__has_embed|#[ \t]*embed\b")
_SCAN_COMMENT = re.compile(rb'//(?:[^\n\\]|\\.)*|/\*.*?\*/|"(?:[^"\\\n]|\\.)*"|\'(?:[^\'\\\n]|\\.)*\'', re.S)
_SCAN_SPACE = rb"(?:[ \t]|\\\r?\n)*"
_SCAN_LITERAL = re.compile(_SCAN_SPACE + rb"\(" + _SCAN_SPACE + rb'(<[^>\n]+>|"[^"\n]+")' + _SCAN_SPACE + rb"\)")
# Uses that query nothing: `defined(__has_include)`, `#ifdef` / `#ifndef` / `#undef __has_include`, and a header's
# fallback `#define __has_include(x) 0` for compilers without it.
_SCAN_DEFINED = re.compile(rb"defined[ \t]*\(?[ \t]*$")
_SCAN_IFDEF = re.compile(rb"^[ \t]*#[ \t]*(?:ifdef|ifndef|undef)[ \t]+$")
_SCAN_DEFINE = re.compile(rb"^[ \t]*#[ \t]*define[ \t]+$")
_SCAN_DEFINE_ARGS = re.compile(rb"\([ \t]*[A-Za-z_]\w*[ \t]*\)")


def scan_lookups(data):
    """(names, whole): the file names a file asks __has_include / __has_include_next about, and whether it does
    something the names cannot stand for (__has_embed, #embed, a __has_include whose argument is not a literal)."""
    data = _SCAN_COMMENT.sub(lambda m: m.group(0) if m.group(0)[:1] in (b'"', b"'") else b" ", data)
    names, whole = set(), False
    for m in _SCAN_TOKEN.finditer(data):
        tok = m.group(0)
        if tok not in (b"__has_include", b"__has_include_next"):
            whole = True
            continue
        lit = _SCAN_LITERAL.match(data, m.end())
        if lit:
            names.add(norm_name(os.path.basename(lit.group(1)[1:-1].decode("utf-8", "surrogateescape"))))
            continue
        before = data[data.rfind(b"\n", 0, m.start()) + 1:m.start()]
        if _SCAN_DEFINED.search(before) or _SCAN_IFDEF.match(before):
            continue
        if _SCAN_DEFINE.match(before) and _SCAN_DEFINE_ARGS.match(data, m.end()):
            continue
        whole = True
    return names, whole


def read_scan_cache(cache_path):
    """The scan cache's entries, if it was written by this VERSION: a scan_lookups() that changes comes with a new
    VERSION, and must not take what an older one found."""
    try:
        with open(cache_path) as f:
            data = json.load(f)
    except (OSError, ValueError):
        return {}
    if not isinstance(data, dict) or data.get("version") != VERSION or not isinstance(data.get("entries"), dict):
        return {}
    return data["entries"]


def scan_files(paths, root, cache_path):
    """scan_lookups over every file read. Files outside the repository (the SDK's headers) are cached by path, size
    and modification time in `cache_path`: an SDK update changes them all and they are scanned again."""
    cache = read_scan_cache(cache_path)
    names, whole, added = set(), False, {}
    for p in paths:
        try:
            st = os.stat(p)
        except OSError:
            continue
        key = real_path(p)
        tag = [st.st_size, st.st_mtime_ns]
        hit = cache.get(key)
        if not under(root, key) and isinstance(hit, list) and len(hit) == 3 and hit[0] == tag:
            n, w = hit[1], hit[2]
        else:
            with open(p, "rb") as f:
                n, w = scan_lookups(f.read())
            n = sorted(n)
            if not under(root, key):
                added[key] = [tag, n, w]
        names.update(n)
        whole = whole or bool(w)
    if added:
        # Another target may have written it meanwhile: keep its entries too; losing a race only costs a rescan.
        cache.update(read_scan_cache(cache_path))
        cache.update(added)
        tmp = f"{cache_path}.{os.getpid()}.tmp"
        try:
            with open(tmp, "w") as f:
                json.dump({"version": VERSION, "entries": cache}, f)
            os.replace(tmp, cache_path)
        except OSError:
            pass
    return names, whole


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


def compiler_list():
    """The list the compile itself wrote (-MD, into the file $NATIVE_DEPS names), or None: ask with -M."""
    try:
        with open(os.environ.get("NATIVE_DEPS") or "", errors="surrogateescape") as f:
            text = f.read()
    except OSError:
        return None
    return text if ":" in text else None


def record(stamp, compiler_id, cmd, root):
    try:
        os.remove(stamp)
    except FileNotFoundError:
        pass
    listed = compiler_list()
    if listed is None:
        import subprocess
        p = subprocess.run(dep_command(cmd), capture_output=True, text=True)
        if p.returncode != 0 or ":" not in p.stdout:
            sys.stderr.write(f"native-fingerprint: dependency pass failed ({p.returncode}); this target is rebuilt every run\n")
            return 0
        listed = p.stdout
    files, read = set(), []
    # Every file the compiler read: the repository's are kept with their hash (system headers are covered by the
    # compiler identity); all of them name N and are scanned for __has_include.
    for f in parse_make_deps(listed):
        ap = os.path.abspath(f)
        if os.path.isfile(ap):
            read.append(ap)
            if under(root, ap):
                files.add(stamp_path(root, ap))
    # Every file the command names (sources, objects, archives), wherever it is.
    for f in file_args(cmd):
        files.add(stamp_path(root, f))
    # The directories a lookup searches: each read file's own directory, then each search directory named on the
    # command line or in CPATH and its kin. Those in the repository are listed (a search directory that does not
    # exist yet is kept as absent: its appearing is a change); the rest are the system's.
    dirs = {os.path.dirname(os.path.join(root, f)) for f in files}
    search = [os.path.abspath(d) for d in include_dirs(cmd)]
    dirs |= set(search)
    skip = skip_dirs(stamp, cmd)
    asked, whole = scan_files(read, root, os.path.join(os.path.dirname(os.path.abspath(stamp)), "scan-cache.json"))
    whole = whole or any(a.startswith(FULL_LISTING_FLAGS) for a in cmd[1:]) or any(os.path.isfile(d) for d in search)
    names = None
    if not whole:
        names = {norm_name(os.path.basename(f)) for f in read} | asked | set(ALWAYS_NAMES)
        names |= {norm_name(os.path.basename(f)) for f in file_args(cmd)}
    listing = {}
    for d in sorted(dirs):
        if under(root, d):
            listing[os.path.relpath(d, root)] = dir_listing(d, skip, names) if os.path.isdir(d) else "absent"
    for d in search:
        if os.path.isfile(d) and under(root, d):
            files.add(stamp_path(root, d))
    data = {"version": VERSION, "key": key_of(compiler_id, cmd), "cmd": cmd,
            "files": {f: file_hash(os.path.join(root, f)) for f in sorted(files)},
            "dirs": listing, "names": None if names is None else sorted(names)}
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
    files, dirs, names = data.get("files"), data.get("dirs"), data.get("names")
    if not isinstance(files, dict) or not files or not isinstance(dirs, dict):
        return 1
    if not (names is None or isinstance(names, list)):
        return 1
    names = None if names is None else set(names)
    for f, digest in files.items():
        path = os.path.join(root, f)
        if not os.path.isfile(path) or file_hash(path) != digest:
            return 1
    skip = skip_dirs(stamp, cmd)
    for d, listing in dirs.items():
        path = os.path.join(root, d)
        now = dir_listing(path, skip, names) if os.path.isdir(path) else "absent"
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
