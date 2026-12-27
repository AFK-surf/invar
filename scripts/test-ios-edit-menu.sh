#!/usr/bin/env bash
# The iOS host's field edit menu end to end on a simulator of its own (packages/host/tests/ios_edit_menu_app.m): the
# host archive (scripts/check-ios-host.sh) linked into a stand-in app, run on a fresh simulator this script creates,
# boots and deletes; passes where the launch ends 0 within its time and the app printed `EDITMENU PASS` (as it exits 0)
# and no `EDITMENU FAIL`. No screenshots.
#   INVAR_IOS_SIM_TYPE          the device type (default: the newest iPhone the runtime has)
#   INVAR_IOS_EDIT_MENU_SECONDS how long the app may run (default 300)
# The same for another stand-in app of the host's tests (scripts/test-ios-drive.sh): INVAR_IOS_TEST_SRC its source,
# INVAR_IOS_TEST_NAME its name (an app and bundle of its own), INVAR_IOS_TEST_MARK the word its lines start with; or
# INVAR_IOS_TEST_PKG a Pion package built for the simulator as the app (PIONC, and PION_SRC for its runtime).
# INVAR_IOS_TEST_EDGE=true: the app laid out edge to edge (its Info.plist's InvarEdge).
set -euo pipefail
SRC="${INVAR_IOS_TEST_SRC:-packages/host/tests/ios_edit_menu_app.m}"
NAME="${INVAR_IOS_TEST_NAME:-EditMenuTest}"
MARK="${INVAR_IOS_TEST_MARK:-EDITMENU}"
BUNDLE="surf.afk.invar.$(printf '%s' "$NAME" | tr '[:upper:]' '[:lower:]')"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
OUT="${INVAR_IOS_OUT:-$ROOT/target/ios-host}"
APP="$OUT/$NAME.app"

bash scripts/check-ios-host.sh --incremental >/dev/null
SDK="$(xcrun --sdk iphonesimulator --show-sdk-path)"
rm -rf "$APP"
mkdir -p "$APP"
FW=(Foundation UIKit Metal QuartzCore CoreText CoreGraphics CoreImage ImageIO CoreFoundation AVFoundation CoreMedia
  CoreVideo VideoToolbox WebKit Security Network AuthenticationServices UniformTypeIdentifiers UserNotifications
  GameController CoreMotion PhotosUI SafariServices CoreMIDI)
LINK=()
for f in "${FW[@]}"; do LINK+=(-framework "$f"); done
if [ -n "${INVAR_IOS_TEST_PKG:-}" ]; then
  "${PIONC:?PIONC: the Pion compiler}" build --release --target ios_sim_arm64 "$INVAR_IOS_TEST_PKG" -o "$APP/$NAME" \
    >"$OUT/$NAME.build.log" 2>&1 || { tail -40 "$OUT/$NAME.build.log" >&2; exit 1; }
else
  xcrun --sdk iphonesimulator clang -isysroot "$SDK" -arch arm64 -mios-simulator-version-min=16.0 -fobjc-arc -O2 \
    -Wall -Werror -Ipackages/host/compat -Ipackages/host/native "$SRC" packages/host/tests/ios_last_words.m \
    "$OUT/libinvar_host_ios.a" "${LINK[@]}" -lz -o "$APP/$NAME"
fi
cat >"$APP/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>$BUNDLE</string>
<key>CFBundleExecutable</key><string>$NAME</string>
<key>CFBundleName</key><string>$NAME</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleShortVersionString</key><string>1.0</string>
<key>CFBundleVersion</key><string>1</string>
<key>LSRequiresIPhoneOS</key><true/>
<key>InvarEdge</key><${INVAR_IOS_TEST_EDGE:-false}/>
<key>UILaunchScreen</key><dict/>
<key>MinimumOSVersion</key><string>16.0</string>
</dict></plist>
PLIST
codesign -s - --force "$APP" >/dev/null 2>&1

# (the newest iOS runtime, and the newest iPhone it runs: its supported types come newest first)
read -r RUNTIME TYPE < <(xcrun simctl list runtimes -j | python3 -c '
import json, sys
r = [x for x in json.load(sys.stdin)["runtimes"] if x["platform"] == "iOS" and x["isAvailable"]][-1]
t = [d["identifier"] for d in r.get("supportedDeviceTypes", []) if d.get("productFamily") == "iPhone"]
print(r["identifier"], t[0])')
TYPE="${INVAR_IOS_SIM_TYPE:-$TYPE}"
DEV="$(xcrun simctl create "invar-$NAME-$$" "$TYPE" "$RUNTIME")"
cleanup() {
  xcrun simctl shutdown "$DEV" >/dev/null 2>&1 || true
  xcrun simctl delete "$DEV" >/dev/null 2>&1 || true
}
trap cleanup EXIT
xcrun simctl boot "$DEV"
xcrun simctl bootstatus "$DEV" >/dev/null
xcrun simctl install "$DEV" "$APP"
LOG="$OUT/$NAME.log"
# `simctl launch --console-pty` waits for the app to end and exits 0 however it ended: its exit code and a signal that
# ended it are not passed on (iOS 27.0: exit(1), exit(3) and abort() alike 0); it is not 0 where simctl itself failed
# (no device, no app) or was ended past the app's time (142). So both are asked: the launch's 0, and
# the app's own word for how it ended, `EDITMENU PASS` printed just before its exit(0) (finish), none after a crash.
set +e
# (past its time: simctl is sent TERM, which it passes on to the app, then KILL, which it cannot catch; 142)
perl -e 'my $s = shift; my $p = fork() // die "fork: $!"; if (!$p) { exec @ARGV or die "exec: $!" }
  $SIG{ALRM} = sub { kill "TERM", $p; sleep 2; kill "KILL", $p; waitpid $p, 0; exit 142 };
  alarm $s; waitpid $p, 0; exit($? & 127 ? 128 + ($? & 127) : $? >> 8)' "${INVAR_IOS_EDIT_MENU_SECONDS:-300}" \
  xcrun simctl launch --console-pty --terminate-running-process "$DEV" "$BUNDLE" >"$LOG" 2>&1
RC=$?
set -e
grep "^$MARK" "$LOG" || true
if [ "$RC" -ne 0 ]; then
  echo "test-ios-edit-menu: simctl launch ended $RC (142: past ${INVAR_IOS_EDIT_MENU_SECONDS:-300} s)" >&2
  exit 1
fi
if grep -q "^$MARK FAIL" "$LOG" || ! grep -q "^$MARK PASS" "$LOG"; then
  echo "test-ios-edit-menu: no $MARK PASS, or a check failed (the app's log: $LOG)" >&2
  exit 1
fi
