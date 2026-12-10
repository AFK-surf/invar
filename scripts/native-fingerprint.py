#!/usr/bin/env python3
"""Print the input fingerprint of one native compile or link command.

Usage: native-fingerprint.py <compiler-id> <command> [args...]

The fingerprint covers the compiler identity (caller supplied: clang version, SDK versions), the
whole command line, and the content of every input it reads from the repository: each file argument
(sources, objects, archives) and every header or source reached through quoted `#include "..."` /
`#import "..."`, resolved like the compiler does (the including file's directory, then each -I).
System headers (`<...>`) are covered by the compiler identity. The file after `-o` is the output and
is left out. When a quoted include cannot be resolved the command is not fingerprinted: it prints an
empty line, so the caller rebuilds (fail closed, never a stale binary).
"""
import hashlib
import os
import re
import sys

VERSION = "native-fp-v1"
INCLUDE_RE = re.compile(r'^\s*#\s*(?:include|import)\s*"([^"]+)"')
SOURCE_EXTS = (".c", ".m", ".mm", ".cc", ".cpp", ".h")


def main(argv):
    if len(argv) < 3:
        print("usage: native-fingerprint.py <compiler-id> <command> [args...]", file=sys.stderr)
        return 2
    compiler_id, cmd = argv[1], argv[2:]
    root = os.getcwd()
    inc_dirs, inputs = [], []
    skip_next = False
    for i, a in enumerate(cmd):
        if skip_next:
            skip_next = False
            continue
        if a == "-o":
            skip_next = True
            continue
        if a == "-I" and i + 1 < len(cmd):
            inc_dirs.append(os.path.abspath(cmd[i + 1]))
            skip_next = True
            continue
        if a.startswith("-I"):
            inc_dirs.append(os.path.abspath(a[2:]))
            continue
        if i > 0 and not a.startswith("-") and os.path.isfile(a):
            inputs.append(os.path.abspath(a))

    seen = set()
    queue = list(inputs)
    for p in queue:
        seen.add(p)
    while queue:
        cur = queue.pop()
        if not cur.endswith(SOURCE_EXTS):
            continue
        cur_dir = os.path.dirname(cur)
        with open(cur, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                m = INCLUDE_RE.match(line)
                if not m:
                    continue
                inc = m.group(1)
                resolved = None
                for d in [cur_dir] + inc_dirs:
                    cand = os.path.normpath(os.path.join(d, inc))
                    if os.path.isfile(cand):
                        resolved = cand
                        break
                if resolved is None:
                    print("")
                    return 0
                if resolved not in seen:
                    seen.add(resolved)
                    queue.append(resolved)

    h = hashlib.sha256()
    h.update(f"{VERSION}\n{compiler_id}\n".encode())
    h.update("\0".join(cmd).encode())
    h.update(b"\n")
    for p in sorted(seen):
        with open(p, "rb") as f:
            digest = hashlib.sha256(f.read()).hexdigest()
        h.update(f"{os.path.relpath(p, root)}={digest}\n".encode())
    print(h.hexdigest())
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
