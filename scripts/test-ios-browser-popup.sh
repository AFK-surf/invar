#!/usr/bin/env bash
# A browser's popups (`window_open`) on iOS's own WebKit, end to end on a simulator of its own
# (packages/host/tests/ios_browser_popup_app.m), as scripts/test-ios-edit-menu.sh runs its app: `POPUP PASS` or it fails.
set -euo pipefail
cd "$(dirname "$0")/.."
INVAR_IOS_TEST_SRC=packages/host/tests/ios_browser_popup_app.m INVAR_IOS_TEST_NAME=BrowserPopupTest INVAR_IOS_TEST_MARK=POPUP \
  exec bash scripts/test-ios-edit-menu.sh
