# Sourced by scripts/check-ios-host.sh (and scripts/test-native-incremental.sh): one native target, rebuilt
# only when it has to be. The caller sets REUSE_ARCHIVE, INCREMENTAL, STAMP_DIR, COMPILER_ID and defines
# cc_slot_acquire / cc_slot_release. What counts as a change is scripts/native-fingerprint.py's (the files the
# compiler itself lists for the command, the command line, the compiler and SDK, the environment), run from the
# repo root.
NATIVE_FINGERPRINT="${NATIVE_FINGERPRINT:-scripts/native-fingerprint.py}"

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
    && python3 "$NATIVE_FINGERPRINT" check "$stamp" "$COMPILER_ID" "$@"; then
    echo "  FRESH   $name"
    return 0
  fi
  rm -f "$stamp"
  local t0 rc=0
  cc_slot_acquire
  t0=$SECONDS
  "$@" || rc=$?
  cc_slot_release
  # (after the slot: the dependency pass only preprocesses, and in the slot it doubled a cold build's time.
  # INVAR_NATIVE_RECORD=0: a build whose stamps nobody keeps, a pull request's, skips it)
  if [ "$rc" -eq 0 ] && [ "$INCREMENTAL" = "1" ] && [ "${INVAR_NATIVE_RECORD:-1}" = "1" ]; then
    python3 "$NATIVE_FINGERPRINT" record "$stamp" "$COMPILER_ID" "$@"
  fi
  if [ "$rc" -ne 0 ]; then
    echo "  FAILED  $name (rc=$rc)"
    return "$rc"
  fi
  echo "  REBUILD $name ($((SECONDS - t0))s)"
}
