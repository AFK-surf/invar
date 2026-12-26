#!/usr/bin/env bash
# The system's back (AssistiveTouch's Back) asked of the iOS host from beside its app, end to end on a simulator of its
# own (packages/host/tests/ios_system_back_app.m), as scripts/test-ios-edit-menu.sh runs its app: `SYSBACK PASS` or it
# fails.
set -euo pipefail
cd "$(dirname "$0")/.."
INVAR_IOS_TEST_SRC=packages/host/tests/ios_system_back_app.m INVAR_IOS_TEST_NAME=SystemBackTest \
  INVAR_IOS_TEST_MARK=SYSBACK INVAR_IOS_TEST_EDGE=true exec bash scripts/test-ios-edit-menu.sh
