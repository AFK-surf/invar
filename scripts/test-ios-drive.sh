#!/usr/bin/env bash
# The iOS host drawing a slide's frames alone (@hostapi.self_drive, groups.h's mb_drive) end to end on a simulator of its
# own (packages/host/tests/ios_drive_app.m), as scripts/test-ios-edit-menu.sh runs its app: `DRIVE PASS` or it fails.
set -euo pipefail
cd "$(dirname "$0")/.."
INVAR_IOS_TEST_SRC=packages/host/tests/ios_drive_app.m INVAR_IOS_TEST_NAME=DriveTest INVAR_IOS_TEST_MARK=DRIVE \
  exec bash scripts/test-ios-edit-menu.sh
