#!/usr/bin/env bash
# Invoked inside xvfb-run. Give both GTK and the app a private home.
set -euo pipefail
SECONDS=0
root=$(mktemp -d)
wm=
cm=
cleanup() {
  local status=$?
  if [[ $cm =~ ^[1-9][0-9]*$ ]]; then
    if grep -qx "PPid:[[:space:]]*$BASHPID" "/proc/$cm/status" 2>/dev/null; then
      kill -TERM -- "$cm" 2>/dev/null || :
    fi
    wait "$cm" 2>/dev/null || :
  fi
  if [[ $wm =~ ^[1-9][0-9]*$ ]]; then
    if grep -qx "PPid:[[:space:]]*$BASHPID" "/proc/$wm/status" 2>/dev/null; then
      kill -TERM -- "$wm" 2>/dev/null || :
    fi
    wait "$wm" 2>/dev/null || :
  fi
  rm -rf "$root" || :
  echo "  [timing] linux_role_size_test: ${SECONDS}s"
  exit "$status"
}
trap cleanup EXIT
export HOME="$root" XDG_CONFIG_HOME="$root/config" XDG_DATA_HOME="$root/data" XDG_STATE_HOME="$root/state"
export INVAR_APP_ID=dev.invar.WindowTest INVAR_NO_SINGLE_INSTANCE=1 GTK_A11Y=none GDK_BACKEND=x11 GDK_SCALE=1
unset INVAR_WINDOW INVAR_WINDOW_OF INVAR_DRIVE INVAR_DRIVE_B64 INVAR_SCRIPT INVAR_RECORD INVAR_BENCH INVAR_SHOT_DIR INVAR_WIN
"$1" busy-close
"$1" reuse-close
"$1" ask-close
"$1" fast
"$1" reopen
GDK_SCALE=2 INVAR_APP_ID=dev.invar.Scale "$1" fast
INVAR_APP_ID=dev.invar.Scale "$1" reopen
"$1" large
GDK_SCALE=2 "$1" small
# INVAR_WIN (else window_setup's size) is the drawing area's, with GTK's decorations, its title bar or none
INVAR_WIN=390x844 "$1" area-inset
INVAR_WIN=390x844 "$1" area-framed
GTK_CSD=1 INVAR_WIN=390x844 "$1" area-framed
INVAR_WIN=390x844 INVAR_FRAME=none "$1" area-inset
INVAR_WIN=390x844 "$1" area-held
INVAR_WIN=390x844 "$1" area-min
GDK_SCALE=2 INVAR_WIN=390x460 "$1" area-inset
GDK_SCALE=2 INVAR_WIN=390x460 "$1" area-min
INVAR_APP_ID=dev.invar.AreaSetup "$1" area-inset
# Composited, GTK draws its decorations' shadow outside the window, and its own title bar where asked (GTK_CSD=1)
if command -v xcompmgr >/dev/null; then
  xcompmgr >/dev/null 2>&1 &
  cm=$!
  sleep 0.5
  INVAR_WIN=390x844 "$1" area-inset
  GTK_CSD=1 INVAR_WIN=390x844 "$1" area-framed
  GTK_CSD=1 INVAR_WIN=390x844 "$1" area-min
  kill -TERM -- "$cm" 2>/dev/null || :
  wait "$cm" 2>/dev/null || :
  cm=
else
  echo 'linux_role_size_test: SKIP composited area sizes (no xcompmgr)'
fi
if command -v openbox >/dev/null; then
  # A maximize request sent before Openbox owns the display can be lost.
  openbox --sm-disable --startup "touch \"$root/wm-ready\"" >/dev/null 2>&1 &
  wm=$!
  deadline=$((SECONDS + 8))
  while [[ ! -e $root/wm-ready ]]; do
    if ! kill -0 "$wm" 2>/dev/null || (( SECONDS >= deadline )); then
      echo 'linux_role_size_test: Openbox did not start' >&2
      exit 1
    fi
    sleep 0.02
  done
fi
file="$XDG_STATE_HOME/$INVAR_APP_ID/window-sizes"
shopt -s nullglob
chmod 0644 "$file"
"$1" save
test -s "$file"
[[ -f $file && ! -L $file && $(stat -c %a "$file") == 600 ]]
leftovers=("$file".*)
(( ${#leftovers[@]} == 0 ))
if [[ -n $wm ]]; then
  "$1" maximize
  "$1" fullscreen
  "$1" minimize
  "$1" levels
  INVAR_WIN=390x844 "$1" area-inset
  INVAR_WIN=390x844 "$1" area-framed
  GTK_CSD=1 INVAR_WIN=390x844 "$1" area-min
  places="$XDG_STATE_HOME/dev.invar.PlaceTest/window-places"
  INVAR_APP_ID=dev.invar.PlaceTest "$1" place-save
  test -s "$places"
  [[ -f $places && ! -L $places && $(stat -c %a "$places") == 600 ]]
  places_leftovers=("$places".*)
  (( ${#places_leftovers[@]} == 0 ))
  INVAR_APP_ID=dev.invar.PlaceTest "$1" place-reopen
  INVAR_APP_ID=dev.invar.PlaceTest "$1" place-reopen
  INVAR_APP_ID=dev.invar.PlaceTest "$1" place-set-frame
  INVAR_APP_ID=dev.invar.PlaceTest "$1" place-max-save
  INVAR_APP_ID=dev.invar.PlaceTest "$1" place-max-reopen
  INVAR_APP_ID=dev.invar.PlaceTest "$1" place-max-reopen-held
  INVAR_APP_ID=dev.invar.PlaceTest "$1" place-max-reopen-hidden
  printf broken > "$places"
  INVAR_APP_ID=dev.invar.PlaceTest "$1" default
else
  echo 'linux_role_size_test: SKIP WM transitions (no openbox)'
fi
cp "$file" "$root/saved"
INVAR_APP_ID=dev.invar.Other "$1" default
INVAR_WIN=600x400 "$1" default
INVAR_WINDOW=standalone "$1" default
INVAR_APP_ID='' "$1" default
cmp "$file" "$root/saved"
"$1" verify
"$1" minimum
"$1" oversize
printf broken > "$file"
"$1" default
XDG_STATE_HOME="$root/saved" "$1" default
# A directory at the destination makes rename fail, even when run as root.
rm "$file"
mkdir "$file"
"$1" default
[[ -d $file ]]
leftovers=("$file".*)
(( ${#leftovers[@]} == 0 ))
echo 'linux_role_size_test: ok'
