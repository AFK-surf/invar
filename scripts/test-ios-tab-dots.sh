#!/usr/bin/env bash
# The dots over the iOS host's tab bar, as the bar comes, goes and comes back, end to end on a simulator of its own
# (packages/host/tests/ios_tab_dots_app.m), as scripts/test-ios-edit-menu.sh runs its app: `TABDOTS PASS` or it fails.
set -euo pipefail
cd "$(dirname "$0")/.."
INVAR_IOS_TEST_SRC=packages/host/tests/ios_tab_dots_app.m INVAR_IOS_TEST_NAME=TabDotsTest INVAR_IOS_TEST_MARK=TABDOTS \
  exec bash scripts/test-ios-edit-menu.sh
