#!/usr/bin/env bash
# End-to-end iOS Simulator test for browser_prewarm (packages/host/tests/ios_browser_prewarm_app.m),
# running on an isolated simulator via scripts/test-ios-edit-menu.sh: `PREWARM PASS` or it fails.
set -euo pipefail
cd "$(dirname "$0")/.."
INVAR_IOS_TEST_SRC=packages/host/tests/ios_browser_prewarm_app.m INVAR_IOS_TEST_NAME=BrowserPrewarmTest INVAR_IOS_TEST_MARK=PREWARM \
  exec bash scripts/test-ios-edit-menu.sh
