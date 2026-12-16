#!/usr/bin/env bash
# A nav stack's slides drawn by the iOS host alone, the whole way from the app (packages/host/tests/ios_nav_drive: ui
# and nav handing frames over as on any host that moves headers by paths) to the real host on a simulator of its own,
# as scripts/test-ios-edit-menu.sh runs its app: `NAVDRIVE PASS` or it fails. Needs PIONC, and PION_SRC (a pion
# checkout) for the simulator's runtime.
set -euo pipefail
cd "$(dirname "$0")/.."
INVAR_IOS_TEST_PKG=packages/host/tests/ios_nav_drive INVAR_IOS_TEST_NAME=NavDriveTest INVAR_IOS_TEST_MARK=NAVDRIVE \
  exec bash scripts/test-ios-edit-menu.sh
