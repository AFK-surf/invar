# Sourced by both macOS remote checks. Bash 3.2 has whole-second offsets but
# its time keyword also measures functions and their children to milliseconds.
SECONDS=0
timed() {
  local label=$1 TIMEFORMAT="$1 $SECONDS %3R %3U %3S"
  shift
  # Keep the command's stderr in its own log. Only time writes to the side file.
  { time "$@" 2>&8; } 8>&2 2>"$out/time.$label"
}

report_timings() {
  local files=("$out"/time.*)
  [[ -f ${files[0]} ]] || return 0
  LC_ALL=C awk '
    BEGIN { printf "stages (s, start+wall/cpu):" }
    NF == 5 { printf " %s=%s+%s/%.3f", $1, $2, $3, $4+$5 }
    END { print "" }
  ' "${files[@]}" || true
}
