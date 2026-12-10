#!/usr/bin/env bash
# Holds the incremental native build (scripts/native-build-one.sh + scripts/native-fingerprint.py) to its rules,
# with a real compiler ($CC, default cc). A target is rebuilt when anything it reads changes; a stale binary is worse
# than a slow build, so every doubt must rebuild:
#   - every way a file gets into a compile: quoted and angle includes (through -I, -iquote, -isystem), a macro
#     include, an include after a comment, a continued line, #include_next, #embed, -include, a header reached
#     through a .inc file, a new header that shadows one found later on the path;
#   - the command line, the compiler or SDK identity, the environment the compiler reads (CPATH, SDKROOT,
#     MACOSX_DEPLOYMENT_TARGET);
#   - fail closed: no stamp, an unreadable stamp, a dependency pass that fails, a missing output;
# and changing a file it does not read leaves it fresh.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC="${CC:-cc}"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/native-incr.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"

REUSE_ARCHIVE=0
INCREMENTAL=1
STAMP_DIR="$WORK/stamps"
COMPILER_ID="cc 1|sdk 1"
NATIVE_FINGERPRINT="$ROOT/scripts/native-fingerprint.py"
cc_slot_acquire() { :; }
cc_slot_release() { :; }
# shellcheck source=native-build-one.sh
source "$ROOT/scripts/native-build-one.sh"
mkdir -p "$STAMP_DIR" inc q sys a b out

w() { mkdir -p "$(dirname "$1")"; printf '%b' "$2" > "$1"; }
w inc/pre.h '#define PRE 1\n'
w inc/angle.h '#define ANGLE 1\n'
w inc/macro.h '#define MACRO 1\n'
w inc/comment.h '#define COMMENT 1\n'
w inc/cont.h '#define CONT 1\n'
w a/nx.h '#include_next "nx.h"\n'
w b/nx.h '#define NEXT 1\n'
w b/shadow.h '#define SHADOW 1\n'
w q/quoted.h '#define QUOTED 1\n'
w sys/sysh.h '#define SYSH 1\n'
w inc/tbl.inc '#include "deep.h"\n'
w inc/deep.h '#define DEEP 1\n'
w inc/unused.h '#define UNUSED 1\n'
w main.c '#include <angle.h>\n#define HDR "macro.h"\n#include HDR\n/* c */ #include "comment.h"\n#include \\\n  "cont.h"\n#include "nx.h"\n#include "shadow.h"\n#include "quoted.h"\n#include <sysh.h>\n#include "tbl.inc"\nint main(void) { return PRE + ANGLE + MACRO + COMMENT + CONT + NEXT + SHADOW + QUOTED + SYSH + DEEP; }\n'

FLAGS=(-O0)
COMPILER="$CC"
FAILS=0
TARGET=main
# expect <REBUILD|FRESH> <case>: builds the target once and checks what build_one said.
expect() {
  local want="$1" what="$2" got
  if [ "$TARGET" = own ]; then
    got="$(build_one own out/own.o "$COMPILER" -c -o out/own.o src/own.c -Inewdir -Iinc -Ihdr "$OUTSIDE/obj.o" 2>/dev/null \
      | awk '{print $1}' || true)"
  elif [ "$TARGET" = link ]; then
    got="$(build_one link out/linkapp "$COMPILER" -Werror -Iinc linkapp.c -lm -o out/linkapp 2>/dev/null \
      | awk '{print $1}' || true)"
  elif [ "$TARGET" = main ]; then
    got="$(build_one main out/main.o "$COMPILER" -c -o out/main.o main.c "${FLAGS[@]}" -include inc/pre.h -Iinc -Ia -Ib \
      -iquote q -isystem sys 2>/dev/null | awk '{print $1}' || true)"
  else
    got="$(build_one embed out/embed.o "$COMPILER" -std=c23 -c -o out/embed.o embed.c 2>/dev/null | awk '{print $1}' || true)"
  fi
  if [ "$got" = "$want" ]; then
    echo "OK: $what -> $got"
  else
    echo "FAIL: $what -> ${got:-nothing} (want $want)" >&2
    FAILS=$((FAILS + 1))
  fi
}
# touch_and_expect <file> <case>: a changed input must rebuild once, then be fresh.
change() {
  printf '/* changed */\n' >> "$1"
  expect REBUILD "$2"
  expect FRESH "  then unchanged"
}

expect REBUILD "first build"
expect FRESH "nothing changed"
printf '#define UNUSED 2\n' > inc/unused.h
expect FRESH "a header it does not include changed"
change inc/angle.h "an angle include found through -I"
change inc/macro.h "a macro include"
change inc/comment.h "an include after a block comment"
change inc/cont.h "an include continued on the next line"
change b/nx.h "the header #include_next reaches"
change inc/pre.h "the file -include names"
change q/quoted.h "a header found through -iquote"
change sys/sysh.h "a header found through -isystem"
change inc/deep.h "a header included by a .inc file"
w a/shadow.h '#define SHADOW 2\n'
expect REBUILD "a new header shadows the one found later on the path"
expect FRESH "  then unchanged"
FLAGS=(-O0 -DNEW_FLAG)
expect REBUILD "its command line changed"
expect FRESH "  then unchanged"
COMPILER_ID="cc 1|sdk 2"
expect REBUILD "the SDK identity changed"
COMPILER_ID="cc 2|sdk 2"
expect REBUILD "the compiler identity changed"
expect FRESH "  then unchanged"
# (values the compiler still works with: an empty include directory, the same SDK path spelled with a trailing /,
# another deployment target)
SDK_NOW="${SDKROOT:-$(xcrun --show-sdk-path 2>/dev/null || echo /usr)}"
for var in CPATH SDKROOT MACOSX_DEPLOYMENT_TARGET; do
  old="${!var-}"
  case "$var" in
    CPATH) new="$WORK/empty-include-dir" ;;
    SDKROOT) new="$SDK_NOW/" ;;
    MACOSX_DEPLOYMENT_TARGET) new="13.0"; [ "$old" != 13.0 ] || new=14.0 ;;
  esac
  mkdir -p "$WORK/empty-include-dir"
  export "$var=$new"
  expect REBUILD "\$$var changed"
  if [ -n "$old" ]; then export "$var=$old"; else unset "$var"; fi
  expect REBUILD "  and back"
done
rm out/main.o
expect REBUILD "its output is gone"
rm -f "$STAMP_DIR/main"
expect REBUILD "its stamp is gone"
printf 'not json' > "$STAMP_DIR/main"
expect REBUILD "its stamp cannot be read"
expect FRESH "  then unchanged"
# a compiler whose dependency pass (-M) fails: never stamped fresh
cat > failm <<EOF
#!/bin/sh
for a in "\$@"; do [ "\$a" = -M ] && exit 1; done
exec "$CC" "\$@"
EOF
chmod +x failm
COMPILER="$WORK/failm"
expect REBUILD "the dependency pass fails"
expect REBUILD "  and still fails (never fresh)"
COMPILER="$CC"
expect REBUILD "back to a working compiler"
expect FRESH "  then unchanged"

# A source in a directory of its own, built without -I for it (as the test programs are): a quoted include and
# __has_include look in the including file's own directory first, so a header new there must rebuild, and so must one
# new next to an included header; and an object given on the command line from outside the repository is an input too.
mkdir -p src hdr
w hdr/inner.h '#include "leaf.h"\n'
w hdr/leaf.h '#define LEAF 1\n'
w src/own.c '#include "foo.h"\n#include "inner.h"\n#if __has_include("opt.h")\n#define OPT 1\n#else\n#define OPT 0\n#endif\nint own(void) { return VAL + LEAF + OPT; }\n'
w inc/foo.h '#define VAL 0\n'
OUTSIDE="$(mktemp -d "${TMPDIR:-/tmp}/native-incr-out.XXXXXX")"
printf 'int outside_v = 1;\n' > "$OUTSIDE/obj.c"
"$CC" -c -o "$OUTSIDE/obj.o" "$OUTSIDE/obj.c"
TARGET=own
expect REBUILD "first build of a source in its own directory, with an object from outside the repository"
expect FRESH "  then unchanged"
w src/foo.h '#define VAL 1\n'
expect REBUILD "a new header beside the source shadows the -I one"
expect FRESH "  then unchanged"
w src/opt.h '#define OPTV 1\n'
expect REBUILD "a new header __has_include looks for appears beside the source"
expect FRESH "  then unchanged"
w hdr/leaf2.h '\n'
expect REBUILD "a new file beside an included header (its directory is searched for its quoted includes)"
expect FRESH "  then unchanged"
# Any file new in a searched directory counts, whatever its name: no suffix, a source suffix, an upper-case suffix,
# a name that differs from a read file only in case, a file __has_embed could find; and a search directory named on
# the command line that did not exist yet.
for f in src/config src/extra.c src/Bar.H src/blob.bin; do
  printf 'x\n' > "$f"
  expect REBUILD "a new file $f in the source's directory"
  expect FRESH "  then unchanged"
done
w inc/Table.dat 'x\n'
expect REBUILD "a new file inc/Table.dat on the include path"
w src/table.dat 'x\n'
expect REBUILD "a new src/table.dat (inc/Table.dat but for case)"
expect FRESH "  then unchanged"
w newdir/foo.h '#define VAL 2\n'
expect REBUILD "a search directory that did not exist appears, with a shadowing header"
expect FRESH "  then unchanged"
# Not an enumeration: a file with a random name in a random directory the stamp covers must rebuild, and so must
# its removal.
mapfile -t DIRS < <(python3 -c 'import json,sys; print("\n".join(json.load(open(sys.argv[1]))["dirs"]))' "$STAMP_DIR/own")
SUFFIXES=("" ".h" ".c" ".H" ".inc" ".bin" ".dat")
for i in $(seq 1 12); do
  d="${DIRS[$((RANDOM % ${#DIRS[@]}))]}"
  mkdir -p "$d"
  n="$d/r${RANDOM}_$i${SUFFIXES[$((RANDOM % ${#SUFFIXES[@]}))]}"
  printf 'x\n' > "$n"
  expect REBUILD "random file $n"
  rm -f "$n"
  expect REBUILD "  and its removal"
done
expect FRESH "  then unchanged"
printf 'int outside_v = 2;\n' > "$OUTSIDE/obj.c"
"$CC" -c -o "$OUTSIDE/obj.o" "$OUTSIDE/obj.c"
expect REBUILD "the object from outside the repository was rebuilt"
expect FRESH "  then unchanged"
rm -rf "$OUTSIDE"
TARGET=main

# A test program built in one call (compile and link) with -Werror and a link-only flag (-lm): the dependency pass
# drops what only the link uses, so the program is stamped like any other target.
w linkapp.c '#include "deep.h"\nint main(void) { return DEEP - 1; }\n'
TARGET=link
expect REBUILD "first build of a compile-and-link program with -Werror -lm"
expect FRESH "  then unchanged"
printf '/* changed */\n' >> inc/deep.h
expect REBUILD "  a header it includes changed"
TARGET=main

# #embed (C23): only where the compiler has it
printf 'abc' > blob.bin
w embed.c 'static const unsigned char d[] = {\n#embed "blob.bin"\n};\nint embed_size(void) { return (int)sizeof d; }\n'
if "$CC" -std=c23 -c -o out/probe.o embed.c 2>/dev/null; then
  TARGET=embed
  expect REBUILD "first #embed build"
  expect FRESH "  then unchanged"
  printf 'abcd' > blob.bin
  expect REBUILD "the file #embed reads changed"
  TARGET=main
else
  echo "SKIP: $CC has no #embed"
fi

# The compiler identity check-ios-host.sh hands the fingerprint must name both clangs and both SDK versions.
ID_LINE="$(grep -E '^ *COMPILER_ID="\$\(' "$ROOT/scripts/check-ios-host.sh" || true)"
for part in '"$IOS_CLANG" --version' 'cc --version' 'IOS_SDK_VER' 'xcrun --sdk macosx --show-sdk-version'; do
  case "$ID_LINE" in
    *"$part"*) ;;
    *) echo "FAIL: check-ios-host.sh's COMPILER_ID does not include $part" >&2; FAILS=$((FAILS + 1)) ;;
  esac
done
[ "$FAILS" -ne 0 ] || echo "OK: check-ios-host.sh's COMPILER_ID names both clangs and both SDK versions"

if [ "$FAILS" -ne 0 ]; then
  echo "FAIL: $FAILS incremental native build case(s)" >&2
  exit 1
fi
echo "OK: incremental native build rebuilds on every input change and only then"
