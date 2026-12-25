# Sourced by scripts/check-ios-host.sh (and scripts/test-native-incremental.sh): one native target, rebuilt
# only when it has to be. The caller sets REUSE_ARCHIVE, INCREMENTAL, STAMP_DIR, COMPILER_ID and calls
# native_slots once before starting workers. scripts/native-fingerprint.py checks the files the
# compiler itself lists for the command, the command line, the compiler and SDK, the environment, from the
# repo root.
NATIVE_FINGERPRINT="${NATIVE_FINGERPRINT:-scripts/native-fingerprint.py}"

# Bash 3.2: each newline is one token. Keep both ends open in the parent
# and its worker shells. Unlink the pipes as soon as the descriptors exist.
native_slots() {
  local dir="$1" i
  [ "$2" -gt 0 ] && [ "$3" -gt 0 ] || { echo "Invalid native job counts: $2 $3" >&2; return 1; }
  mkfifo "$dir/cc" "$dir/run"
  exec 7<>"$dir/cc" 8<>"$dir/run"
  rm "$dir/cc" "$dir/run" 7<&- 8<&-
  # There are fewer than 128 targets. Bound writes before any reader starts.
  for ((i=0; i<128; i++)); do
    if [ "$i" -lt "$2" ]; then printf '\n' >&7; fi
    if [ "$i" -lt "$3" ]; then printf '\n' >&8; fi
  done
}

# Only the shell owns the slot. A failed exec, nonzero exit or crash of
# the command must return the same byte before propagating its status.
native_with_slot() {
  local fd="$1" token rc=0
  shift
  IFS= read -r -n 1 -u "$fd" token || return 1
  NATIVE_SLOT_START=$SECONDS
  "$@" 7<&- 8<&- || rc=$?
  printf '\n' >&"$fd" || return 1
  return "$rc"
}

# Whether one run of this command, with -MD, can list all it reads: one source of a kind known here, and besides it only
# objects, archives and options (with their values). Of several sources, or one built for several architectures, each
# list would overwrite the last; a syntax check writes none. Anything not known here is a no: `record` then asks the
# compiler again (-M).
native_lists_itself() {
  local a value='' sources=0 archs=0
  shift
  for a in "$@"; do
    if [ -n "$value" ]; then value=''; continue; fi
    case "$a" in
      -fsyntax-only|-x*|-M*|@*) return 1 ;;
      -arch) archs=$((archs + 1)); value=1 ;;
      -o|-I|-D|-U|-L|-F|-include|-imacros|-iquote|-isystem|-idirafter|-iframework|-isysroot|-target|-framework|-weak_framework|-rpath|-Xlinker)
        value=1 ;;
      -*) ;;
      *.c|*.cc|*.cpp|*.cxx|*.m|*.mm) sources=$((sources + 1)) ;;
      *.o|*.a|*.dylib) ;;
      *) [ ! -e "$a" ] || return 1 ;;
    esac
  done
  [ "$sources" -eq 1 ] && [ "$archs" -le 1 ]
}

# build_one <name> <output, or - for a check that writes none> <command...>
# Runs the command in a slot, unless --reuse-archive trusts an existing output, or --incremental finds the
# output and a stamp that says nothing it reads has changed. Says REBUILD or FRESH for every target it looks at.
build_one() {
  local name="$1" out="$2"
  shift 2
  if [ "$REUSE_ARCHIVE" = "1" ] && { [ "$out" = "-" ] || [ -e "$out" ]; }; then
    return 0
  fi
  local stamp="$STAMP_DIR/$name"
  if [ "$INCREMENTAL" = "1" ] && { [ "$out" = "-" ] || [ -e "$out" ]; } \
    && python3 7<&- 8<&- "$NATIVE_FINGERPRINT" check "$stamp" "$COMPILER_ID" "$@"; then
    echo "  FRESH   $name"
    return 0
  fi
  rm -f "$stamp" 7<&- 8<&-
  local NATIVE_SLOT_START=$SECONDS rc=0 keep=0 deps=()
  # INVAR_NATIVE_RECORD=0: a build whose stamps nobody keeps, a pull request's, records nothing
  if [ "$INCREMENTAL" = "1" ] && [ "${INVAR_NATIVE_RECORD:-1}" = "1" ]; then
    keep=1
    if native_lists_itself "$@"; then deps=(-MD -MF "$stamp.d"); fi
  fi
  rm -f "$stamp.d" 7<&- 8<&-
  native_with_slot 7 "$@" ${deps[@]+"${deps[@]}"} || rc=$?
  # (after the slot: a dependency pass only preprocesses, and in the slot it doubled a cold build's time)
  if [ "$rc" -eq 0 ] && [ "$keep" = 1 ]; then
    NATIVE_DEPS="$stamp.d" python3 7<&- 8<&- "$NATIVE_FINGERPRINT" record "$stamp" "$COMPILER_ID" "$@"
  fi
  rm -f "$stamp.d" 7<&- 8<&-
  if [ "$rc" -ne 0 ]; then
    echo "  FAILED  $name (rc=$rc)"
    return "$rc"
  fi
  echo "  REBUILD $name ($((SECONDS - NATIVE_SLOT_START))s)"
}
